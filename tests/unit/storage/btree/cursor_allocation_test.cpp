#include <algorithm>
#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "tests/support/aligned_allocation.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace {

std::atomic<std::size_t> live_allocations = 0;
std::atomic<std::size_t> allocation_index = 0;
std::optional<std::size_t> failing_allocation;
void* first_allocation = nullptr;

void BeforeAllocation() {
  const std::size_t index = allocation_index.fetch_add(1, std::memory_order_relaxed);
  if (failing_allocation == index) {
    throw std::bad_alloc{};
  }
}

[[nodiscard]] void* Allocate(std::size_t size) {
  BeforeAllocation();
  if (void* memory = std::malloc(size == 0U ? 1U : size); memory != nullptr) {
    if (allocation_index.load(std::memory_order_relaxed) == 1U) {
      first_allocation = memory;
    }
    live_allocations.fetch_add(1, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

[[nodiscard]] void* AllocateAligned(std::size_t size, std::size_t alignment) {
  BeforeAllocation();
  void* memory = nullptr;
  if (modern_sqlite::test_support::AllocateAligned(&memory, alignment,
                                                   size == 0U ? alignment : size) == 0) {
    if (allocation_index.load(std::memory_order_relaxed) == 1U) {
      first_allocation = memory;
    }
    live_allocations.fetch_add(1, std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc{};
}

void Deallocate(void* memory, bool aligned = false) noexcept {
  if (memory != nullptr) {
    live_allocations.fetch_sub(1, std::memory_order_relaxed);
    if (aligned) {
      modern_sqlite::test_support::FreeAligned(memory);
    } else {
      std::free(memory);
    }
  }
}

template <typename T>
[[nodiscard]] T TakeValue(modern_sqlite::Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

void RequireStatus(modern_sqlite::Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

struct OperationResult {
  bool succeeded;
  bool equivalent;
  modern_sqlite::ErrorCode error;
};

[[nodiscard]] OperationResult Execute(modern_sqlite::IndexBtreeCursor& cursor,
                                      std::span<const modern_sqlite::SqlValue> key, bool seek) {
  if (seek) {
    const auto result = cursor.Seek(key, modern_sqlite::BtreeSeekMode::Equal);
    return OperationResult{
        .succeeded = result.has_value(),
        .equivalent = result.has_value() && *result,
        .error = result.has_value() ? modern_sqlite::ErrorCode::Generic : result.error().code(),
    };
  }
  const auto result = cursor.CompareCurrent(key);
  return OperationResult{
      .succeeded = result.has_value(),
      .equivalent = result.has_value() && *result == std::weak_ordering::equivalent,
      .error = result.has_value() ? modern_sqlite::ErrorCode::Generic : result.error().code(),
  };
}

struct Outcome {
  std::size_t allocations;
  bool invariant_holds;
};

template <typename Operation>
[[nodiscard]] Outcome ObserveAllocation(const char* name, Operation&& operation,
                                        std::optional<std::size_t> failure,
                                        std::optional<modern_sqlite::ErrorCode> expected_error,
                                        std::string_view expected_message = {}) {
  const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
  allocation_index.store(0, std::memory_order_relaxed);
  first_allocation = nullptr;
  failing_allocation = failure;
  bool correct = false;
  try {
    const auto result = operation();
    failing_allocation.reset();
    correct = expected_error.has_value()
                  ? !result.has_value() && result.error().code() == *expected_error &&
                        (expected_message.empty() || result.error().message() == expected_message)
                  : result.has_value();
  } catch (const std::bad_alloc&) {
    failing_allocation.reset();
    std::fprintf(stderr, "%s allocation %zu escaped std::bad_alloc\n", name, failure.value_or(0));
  }
  const std::size_t allocations = allocation_index.load(std::memory_order_relaxed);
  return Outcome{.allocations = allocations,
                 .invariant_holds =
                     correct && live_before == live_allocations.load(std::memory_order_relaxed)};
}

template <typename Operation>
[[nodiscard]] bool ExhaustOwnedAllocations(const char* name, Operation&& operation,
                                           std::size_t expected_allocations,
                                           std::optional<modern_sqlite::ErrorCode> expected_error,
                                           std::string_view expected_message = {}) {
  const Outcome baseline =
      ObserveAllocation(name, operation, std::nullopt, expected_error, expected_message);
  if (baseline.allocations > 16U) {
    return false;
  }
  bool correct = baseline.invariant_holds && baseline.allocations == expected_allocations;
  for (std::size_t failure = 0; failure < baseline.allocations; ++failure) {
    const Outcome outcome =
        ObserveAllocation(name, operation, failure, modern_sqlite::ErrorCode::OutOfMemory);
    correct = outcome.invariant_holds && correct;
  }
  const Outcome after_message =
      ObserveAllocation(name, operation, baseline.allocations, expected_error, expected_message);
  return after_message.invariant_holds && after_message.allocations == expected_allocations &&
         correct;
}

template <typename Operation>
[[nodiscard]] bool CheckDiagnostic(const char* name, Operation&& operation,
                                   modern_sqlite::ErrorCode expected_error) {
  const auto original = operation();
  if (original.has_value() || original.error().code() != expected_error) {
    return false;
  }
  return ExhaustOwnedAllocations(name, operation, 1, expected_error, original.error().message());
}

[[nodiscard]] bool CheckDatabaseOwnership() {
  using namespace modern_sqlite;
  const std::array openers{
      std::pair{"read-only database open",
                +[](Vfs& vfs) { return BtreeDatabase::Open(vfs, test::kWritePagerInputPath); }},
      std::pair{"writable database open",
                +[](Vfs& vfs) {
                  return BtreeDatabase::OpenWritable(vfs, test::kWritePagerDatabasePath);
                }},
      std::pair{"ephemeral-file database open",
                +[](Vfs& vfs) { return BtreeDatabase::OpenEphemeral(vfs); }},
      std::pair{"ephemeral-memory database open",
                +[](Vfs& vfs) { return BtreeDatabase::OpenEphemeralMemory(vfs); }},
  };
  for (const auto& [name, open_database] : openers) {
    test::WritePagerFixedVfs vfs;
    bool owner_allocated_first = true;
    const auto operation = [&] {
      auto result = open_database(vfs);
      if (result.has_value()) {
        owner_allocated_first = owner_allocated_first && result->get() == first_allocation;
      }
      return result;
    };
    const Outcome baseline = ObserveAllocation(name, operation, std::nullopt, std::nullopt);
    if (!baseline.invariant_holds || baseline.allocations == 0U ||
        !ExhaustOwnedAllocations(name, operation, baseline.allocations, std::nullopt) ||
        !owner_allocated_first || vfs.pathless_file_present()) {
      std::fprintf(stderr, "%s ownership/failure invariant failed (%zu allocations)\n", name,
                   baseline.allocations);
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::unique_ptr<modern_sqlite::BtreeDatabase> OpenNativeFixture(
    modern_sqlite::NativeVfs& vfs) {
  const auto path =
      std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path().parent_path() /
      "fixtures" / "btree_read" / "sqlite-3.54.0-btree-read.db";
  auto database = TakeValue(modern_sqlite::BtreeDatabase::Open(
      vfs, path.string(), modern_sqlite::PagerOptions{.cache_capacity_pages = 256}));
  RequireStatus(database->pager().BeginRead());
  return database;
}

[[nodiscard]] bool CheckComparisonInfoOwnership() {
  using namespace modern_sqlite;
  const std::array columns{IndexColumnOrder{},
                           IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                                            IndexNullPlacement::Last}};
  const bool created = ExhaustOwnedAllocations(
      "comparison info copy", [&] { return IndexComparisonInfo::CopyOf(columns); }, 1,
      std::nullopt);
  const IndexComparisonInfo original = TakeValue(IndexComparisonInfo::CopyOf(columns));
  const bool shared = ExhaustOwnedAllocations(
      "comparison info sharing",
      [&]() -> Status {
        auto copied = original;
        auto moved = std::move(copied);
        if (!copied.columns().empty() || moved.columns().data() != original.columns().data() ||
            moved.columns().size() != columns.size()) {
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "comparison info sharing changed its storage"));
        }
        return {};
      },
      0, std::nullopt);
  const bool empty = CheckDiagnostic(
      "empty comparison info", [] { return IndexComparisonInfo::CopyOf({}); }, ErrorCode::Misuse);
  return created && shared && empty;
}

[[nodiscard]] bool CheckUnpackedIndexOwnership() {
  using namespace modern_sqlite;
  const std::array columns{IndexColumnOrder{NoCaseCollation()}, IndexColumnOrder{}};
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(
      columns, IndexKeyShape{.key_field_count = 1U, .all_field_count = 4U}));
  const auto encoded = TakeValue(EncodeRecord(std::array{
      SqlValue::Text(std::string(1'024, 't')),
      SqlValue::Blob(ByteBuffer{ByteCount{2'048}}),
      SqlValue::Integer(7),
      SqlValue{},
  }));
  const bool decoded = ExhaustOwnedAllocations(
      "borrowed index unpack", [&] { return UnpackedIndexRecord::Decode(encoded.view(), info); }, 1,
      std::nullopt);
  const auto short_key = TakeValue(EncodeRecord(std::array{SqlValue::Integer(1)}));
  const bool short_decoded = ExhaustOwnedAllocations(
      "short borrowed index unpack",
      [&] { return UnpackedIndexRecord::Decode(short_key.view(), info); }, 1, std::nullopt);
  const auto full_info = TakeValue(IndexComparisonInfo::CopyOf(std::span{columns}.first(1)));
  const auto overwide =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(2)}));
  const bool malformed = ExhaustOwnedAllocations(
      "overwide index unpack",
      [&] { return UnpackedIndexRecord::Decode(overwide.view(), full_info); }, 2,
      ErrorCode::Corruption);
  return decoded && short_decoded && malformed;
}

[[nodiscard]] bool CheckIndexPeerSaveAndRestoreFailures() {
  using namespace modern_sqlite;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
  if (database == nullptr) {
    return false;
  }
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  const std::array columns{IndexColumnOrder{}, IndexColumnOrder{}};
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(columns));
  PageNumber root;
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto index = TakeValue(session.CreateIndexBtree(info));
    root = index.root_page();
    RequireStatus(index.Insert(std::array{SqlValue::Text("saved"), SqlValue::Integer(1)}));
  }
  RequireStatus(pager.Commit());
  {
    auto cursor = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    if (!TakeValue(cursor.First())) {
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const auto failed_save = BtreeDatabaseTestPeer::SaveCursors(*database, root);
    failing_allocation.reset();
    if (failed_save.has_value() || failed_save.error().code() != ErrorCode::OutOfMemory ||
        !cursor.valid() || pager.cache_pin_count() != 1U) {
      std::fprintf(stderr, "index save OOM released or invalidated the original path\n");
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    const std::size_t reads = vfs.total_database_reads();
    RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database, root));
    if (allocation_index.load(std::memory_order_relaxed) != 1U || pager.cache_pin_count() != 0U ||
        vfs.total_database_reads() != reads) {
      std::fprintf(stderr, "local index save did not use one raw key allocation and zero pins\n");
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const auto failed_restore = cursor.RestorePosition();
    failing_allocation.reset();
    if (failed_restore.has_value() || failed_restore.error().code() != ErrorCode::OutOfMemory ||
        cursor.HasPosition() || TakeValue(cursor.RestorePosition()) ||
        vfs.total_database_reads() != reads) {
      std::fprintf(stderr, "index unpack OOM lost its error or retried restoration\n");
      return false;
    }
    const auto saved = BtreeDatabaseTestPeer::Cursors(*database);
    if (saved.size() != 1U ||
        !BtreeDatabaseTestPeer::SavedIndexKey(*saved.front().identity).has_value()) {
      return false;
    }
    if (!TakeValue(cursor.First())) {
      return false;
    }
    if (BtreeDatabaseTestPeer::SavedIndexKey(*saved.front().identity).has_value()) {
      std::fprintf(stderr, "explicit index First retained obsolete raw-key ownership\n");
      return false;
    }
    RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database, root));
    const auto header = TakeValue(pager.ReadPage(PageNumber{1}));
    const std::size_t before_io = vfs.total_database_reads();
    vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
    const auto failed_io = cursor.RestorePosition();
    if (failed_io.has_value() || failed_io.error().code() != ErrorCode::Io ||
        cursor.HasPosition() || TakeValue(cursor.RestorePosition()) ||
        vfs.total_database_reads() != before_io + 1U) {
      std::fprintf(stderr, "index root I/O restore lost its error or retried\n");
      return false;
    }
    if (!TakeValue(cursor.Last())) {
      return false;
    }
  }
  {
    auto first = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    auto second = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    if (!TakeValue(first.First()) || !TakeValue(second.First())) {
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 1U;
    const auto partial = BtreeDatabaseTestPeer::SaveCursors(*database, root);
    failing_allocation.reset();
    if (partial.has_value() || partial.error().code() != ErrorCode::OutOfMemory || !first.valid() ||
        !second.HasMoved() || pager.cache_pin_count() != 1U) {
      std::fprintf(stderr, "index list-save OOM did not preserve the earlier successful save\n");
      return false;
    }
    const auto saved = BtreeDatabaseTestPeer::Cursors(*database);
    if (saved.size() != 2U || saved[0].phase != btree_internal::BtreeCursorPhase::RequireSeek ||
        saved[1].phase != btree_internal::BtreeCursorPhase::Valid ||
        !BtreeDatabaseTestPeer::SavedIndexKey(*saved[0].identity).has_value() ||
        BtreeDatabaseTestPeer::SavedIndexKey(*saved[1].identity).has_value() ||
        !TakeValue(second.RestorePosition())) {
      return false;
    }
  }
  RequireStatus(pager.BeginWrite());
  PageNumber other_root;
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    auto index = TakeValue(session.CreateIndexBtree(info));
    other_root = index.root_page();
    RequireStatus(index.Insert(std::array{SqlValue::Text("other"), SqlValue::Integer(2)}));
  }
  const auto savepoint = TakeValue(pager.CreateSavepoint());
  {
    auto tail = TakeValue(IndexBtreeCursor::Open(*database, root, info));
    auto head = TakeValue(IndexBtreeCursor::Open(*database, other_root, info));
    if (!TakeValue(tail.First()) || !TakeValue(head.First())) {
      return false;
    }
    const auto generation = pager.write_transaction_generation();
    const auto writes = vfs.total_journal_writes();
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 1U;
    const auto partial = database->RollbackToSavepoint(savepoint);
    failing_allocation.reset();
    if (partial.has_value() || partial.error().code() != ErrorCode::OutOfMemory || !tail.valid() ||
        !head.HasMoved() || pager.cache_pin_count() != 1U ||
        pager.write_transaction_generation() != generation ||
        vfs.total_journal_writes() != writes) {
      std::fprintf(stderr, "global savepoint OOM played back or lost an earlier saved index key\n");
      return false;
    }
    const auto saved = BtreeDatabaseTestPeer::Cursors(*database);
    if (saved.size() != 2U || saved[0].root == saved[1].root ||
        saved[0].phase != btree_internal::BtreeCursorPhase::RequireSeek ||
        saved[1].phase != btree_internal::BtreeCursorPhase::Valid ||
        !BtreeDatabaseTestPeer::SavedIndexKey(*saved[0].identity).has_value() ||
        BtreeDatabaseTestPeer::SavedIndexKey(*saved[1].identity).has_value() ||
        !TakeValue(head.RestorePosition())) {
      return false;
    }
  }
  RequireStatus(pager.Rollback());
  return pager.cache_pin_count() == 0U && pager.EndRead().has_value();
}

[[nodiscard]] bool CheckCursorTripAllocationsAndFailures() {
  using namespace modern_sqlite;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
  if (database == nullptr) {
    return false;
  }
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  const std::array columns{IndexColumnOrder{}, IndexColumnOrder{}};
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(columns));
  PageNumber table_root;
  PageNumber index_root;
  {
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    constexpr std::array payload{std::byte{0x41}};
    RequireStatus(table.Insert(1, payload));
    auto index = TakeValue(session.CreateIndexBtree(info));
    constexpr std::size_t kOverflowKeyBytes = test::kWritePagerPageSize * 3U;
    RequireStatus(index.Insert(
        std::array{SqlValue::Text(std::string(kOverflowKeyBytes, 'x')), SqlValue::Integer(1)}));
    table_root = table.root_page();
    index_root = index.root_page();
  }
  RequireStatus(pager.Commit());
  {
    auto table = TakeValue(TableBtreeCursor::Open(*database, table_root));
    auto index = TakeValue(IndexBtreeCursor::Open(*database, index_root, info));
    if (!TakeValue(table.First()) || !TakeValue(index.First())) {
      return false;
    }
    static_cast<void>(TakeValue(index.CopyPayload()));
    const auto cursors = BtreeDatabaseTestPeer::Cursors(*database);
    if (cursors.size() != 2U || cursors.front().root != index_root) {
      return false;
    }
    const auto& state = *cursors.front().identity;
    const auto cache = BtreeDatabaseTestPeer::OverflowPages(state);
    if (!cache.valid) {
      return false;
    }
    const auto pins = pager.cache_pin_count();
    const auto failed_save = ObserveAllocation(
        "saved overflow key",
        [&] { return BtreeDatabaseTestPeer::SaveCursors(*database, index_root); }, 0U,
        ErrorCode::OutOfMemory);
    if (!failed_save.invariant_holds || !index.valid() || pager.cache_pin_count() != pins ||
        BtreeDatabaseTestPeer::OverflowPages(state).valid ||
        BtreeDatabaseTestPeer::OverflowPages(state).pages.data() != cache.pages.data()) {
      std::fprintf(stderr, "failed key save did not invalidate and retain its overflow list\n");
      return false;
    }
    RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database, index_root));
    const auto reads = vfs.total_database_reads();
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const auto tripped = database->TripCursors(BtreeCursorTripMode::All);
    const auto cleared_table = table.ClearPosition();
    const auto cleared_index = index.ClearPosition();
    failing_allocation.reset();
    if (!tripped.has_value() || !cleared_table.has_value() || !cleared_index.has_value() ||
        allocation_index.load(std::memory_order_relaxed) != 0U ||
        vfs.total_database_reads() != reads || pager.cache_pin_count() != 0U) {
      std::fprintf(stderr, "all-cursor trip/clear allocated, read, or retained path pins\n");
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const auto failed_error = index.First();
    failing_allocation.reset();
    if (failed_error.has_value() || failed_error.error().code() != ErrorCode::OutOfMemory) {
      return false;
    }
    constexpr int kSqliteAbortRollback = 516;
    for (const auto& cursor : BtreeDatabaseTestPeer::Cursors(*database)) {
      if (BtreeDatabaseTestPeer::TripCode(*cursor.identity) != kSqliteAbortRollback ||
          BtreeDatabaseTestPeer::SavedIndexKey(*cursor.identity).has_value()) {
        return false;
      }
    }
    const auto repeated = index.First();
    if (repeated.has_value() || repeated.error().sqlite_code() != kSqliteAbortRollback) {
      return false;
    }
  }
  for (const bool fail_io : {false, true}) {
    RequireStatus(pager.BeginWrite());
    {
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      auto authority = TakeValue(session.OpenTableBtree(table_root));
      auto tail = TakeValue(IndexBtreeCursor::Open(*database, index_root, info));
      auto middle = TakeValue(authority.OpenMutationCursor());
      auto head = TakeValue(TableBtreeCursor::Open(*database, table_root));
      if (!TakeValue(tail.First()) || !TakeValue(middle.First()) || !TakeValue(head.First())) {
        return false;
      }
      const auto reads = vfs.total_database_reads();
      const auto writes = vfs.total_journal_writes();
      const auto generation = pager.write_transaction_generation();
      allocation_index.store(0, std::memory_order_relaxed);
      if (fail_io) {
        vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
      } else {
        failing_allocation = 0U;
      }
      const auto failed = database->TripCursors(BtreeCursorTripMode::WriteOnly);
      failing_allocation.reset();
      const auto cause = fail_io ? ErrorCode::Io : ErrorCode::OutOfMemory;
      if (failed.has_value() || failed.error().code() != cause || pager.cache_pin_count() != 0U ||
          vfs.total_journal_writes() != writes ||
          pager.write_transaction_generation() != generation ||
          vfs.total_database_reads() != reads + (fail_io ? 1U : 0U)) {
        std::fprintf(stderr, "read-save failure lost native all-cursor escalation/ordering\n");
        return false;
      }
      for (const auto& cursor : BtreeDatabaseTestPeer::Cursors(*database)) {
        if (cursor.phase != btree_internal::BtreeCursorPhase::Fault ||
            BtreeDatabaseTestPeer::TripCode(*cursor.identity) != ToSqlitePrimaryCode(cause) ||
            BtreeDatabaseTestPeer::SavedIndexKey(*cursor.identity).has_value()) {
          return false;
        }
      }
    }
    RequireStatus(pager.Rollback());
  }
  return pager.EndRead().has_value();
}

[[nodiscard]] bool CheckOpenFailures() {
  using namespace modern_sqlite;
  NativeVfs vfs;
  auto database = OpenNativeFixture(vfs);
  Pager* const pager = &database->pager();
  for (const PageNumber root : {PageNumber{2}, PageNumber{76}}) {
    const ReadPagePin warm = TakeValue(pager->ReadPage(root));
  }
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  const std::array custom_columns{IndexColumnOrder{NoCaseCollation()},
                                  IndexColumnOrder{BinaryCollation()}};
  const bool table = ExhaustOwnedAllocations(
      "table open", [&] { return TableBtreeCursor::Open(*database, PageNumber{2}); }, 1,
      std::nullopt);
  const bool index = ExhaustOwnedAllocations(
      "index open",
      [&] {
        return modern_sqlite::test::OpenIndexCursor(
            *database, PageNumber{76}, columns,
            modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                         .all_field_count = (columns).size()});
      },
      1, std::nullopt);
  const bool custom_index = ExhaustOwnedAllocations(
      "custom collation index open",
      [&] {
        return modern_sqlite::test::OpenIndexCursor(
            *database, PageNumber{76}, custom_columns,
            modern_sqlite::IndexKeyShape{.key_field_count = (custom_columns).size(),
                                         .all_field_count = (custom_columns).size()});
      },
      2, std::nullopt);
  const auto info = TakeValue(IndexComparisonInfo::CopyOf(columns));
  const bool shared_index = ExhaustOwnedAllocations(
      "shared-info index open",
      [&] { return IndexBtreeCursor::Open(*database, PageNumber{76}, info); }, 1, std::nullopt);
  const bool zero_root = CheckDiagnostic(
      "cursor misuse", [&] { return TableBtreeCursor::Open(*database, PageNumber{0}); },
      ErrorCode::Misuse);
  const bool released = pager->EndRead().has_value();
  return table && index && custom_index && shared_index && zero_root && released;
}

[[nodiscard]] bool CheckTablePeerSaveAndRestoreFailures() {
  using namespace modern_sqlite;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
  if (database == nullptr) {
    return false;
  }
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  PageNumber root;
  {
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    root = table.root_page();
    const ByteBuffer record =
        TakeValue(EncodeRecord(std::array{SqlValue::Text(std::string(2'000, 's'))}));
    RequireStatus(table.Insert(1, record.view()));
  }
  RequireStatus(pager.Commit());
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*database, root));
    if (!TakeValue(cursor.First()) || TakeValue(cursor.payload()).is_fully_local()) {
      return false;
    }
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const std::size_t reads = vfs.total_database_reads();
    const auto saved = BtreeDatabaseTestPeer::SaveCursors(*database, root);
    failing_allocation.reset();
    if (!saved.has_value() || allocation_index.load(std::memory_order_relaxed) != 0U ||
        pager.cache_pin_count() != 0U || vfs.total_database_reads() != reads) {
      std::fprintf(stderr, "table peer save allocated, read payload, or retained a path pin\n");
      return false;
    }
    const auto header = TakeValue(pager.ReadPage(PageNumber{1}));
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = 0U;
    const auto failed = cursor.RestorePosition();
    failing_allocation.reset();
    if (failed.has_value() || failed.error().code() != ErrorCode::OutOfMemory ||
        cursor.HasPosition() || TakeValue(cursor.RestorePosition()) ||
        pager.cache_pin_count() != 1U) {
      std::fprintf(stderr, "table peer OOM restore retried or retained an invalid position\n");
      return false;
    }
    if (!TakeValue(cursor.First()) || TakeValue(cursor.rowid()) != 1) {
      return false;
    }
    RequireStatus(BtreeDatabaseTestPeer::SaveCursors(*database, root));
    const std::size_t reads_before_failure = vfs.total_database_reads();
    vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
    const auto io_failed = cursor.RestorePosition();
    if (io_failed.has_value() || io_failed.error().code() != ErrorCode::Io ||
        cursor.HasPosition() || TakeValue(cursor.RestorePosition()) ||
        vfs.total_database_reads() != reads_before_failure + 1U) {
      std::fprintf(stderr, "table peer I/O restore lost its error or retried its root walk\n");
      return false;
    }
    if (!TakeValue(cursor.First()) || TakeValue(cursor.rowid()) != 1) {
      return false;
    }
  }
  return pager.cache_pin_count() == 0U && pager.EndRead().has_value();
}

template <typename Cursor>
[[nodiscard]] bool CheckCopies(Cursor& cursor, bool overflow) {
  using namespace modern_sqlite;
  const BtreePayloadView before = TakeValue(cursor.payload());
  if (before.is_fully_local() == overflow) {
    return false;
  }
  const ByteBuffer original = TakeValue(cursor.CopyPayload());
  const ByteBuffer local = ByteBuffer::CopyOf(before.local_bytes());
  const bool copied = ExhaustOwnedAllocations(
      overflow ? "overflow copy" : "local copy", [&] { return cursor.CopyPayload(); }, 1,
      std::nullopt);
  const BtreePayloadView after = TakeValue(cursor.payload());
  const ByteBuffer retry = TakeValue(cursor.CopyPayload());
  return copied && cursor.valid() && before.local_bytes().data() == after.local_bytes().data() &&
         std::ranges::equal(local.view(), after.local_bytes()) &&
         std::ranges::equal(original.view(), retry.view());
}

[[nodiscard]] bool CheckPayloadCopyFailures() {
  using namespace modern_sqlite;
  NativeVfs vfs;
  auto database = OpenNativeFixture(vfs);
  Pager* const pager = &database->pager();
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  bool correct = true;
  for (const bool overflow : {false, true}) {
    {
      auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
      if (!TakeValue(cursor.Seek(overflow ? 44 : 1, BtreeSeekMode::Equal))) {
        return false;
      }
      correct = CheckCopies(cursor, overflow) && correct;
    }
    {
      auto cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *database, PageNumber{overflow ? 102U : 76U}, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      if (!TakeValue(cursor.First())) {
        return false;
      }
      correct = CheckCopies(cursor, overflow) && correct;
    }
  }
  return pager->EndRead().has_value() && correct;
}

[[nodiscard]] bool CheckOverflowPageListAllocationsAndFailures() {
  using namespace modern_sqlite;
  const auto initial_live = live_allocations.load(std::memory_order_relaxed);
  {
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    if (database == nullptr) {
      return false;
    }
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    PageNumber root;
    {
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      RequireStatus(session.InitializeDatabase());
      auto table = TakeValue(session.CreateTableBtree());
      root = table.root_page();
      ByteBuffer small{ByteCount{test::kWritePagerPageSize * 3U}};
      ByteBuffer large{ByteCount{test::kWritePagerPageSize * 12U}};
      RequireStatus(table.Insert(1, small.view()));
      RequireStatus(table.Insert(2, large.view()));
      constexpr std::array local{std::byte{0x41}};
      RequireStatus(table.Insert(3, local));
    }
    {
      btree_internal::MutationPageOwner owner{pager};
      auto raw = TakeValue(btree_internal::WritableCursor::OpenTable(*database, owner, root));
      static_cast<void>(TakeValue(raw.SeekTable(1)));
      // BYTE_VECTOR_RESIZABLE_SCRATCH: the writable payload reader resizes overflow storage.
      std::vector<std::byte> scratch;
      static_cast<void>(TakeValue(raw.CurrentTableRow(scratch)));
      const auto list = BtreeDatabaseTestPeer::OverflowPages(raw);
      allocation_index.store(0, std::memory_order_relaxed);
      failing_allocation = 0U;
      auto moved = std::move(raw);
      failing_allocation.reset();
      if (allocation_index.load(std::memory_order_relaxed) != 0U ||
          !BtreeDatabaseTestPeer::OverflowPages(moved).valid ||
          BtreeDatabaseTestPeer::OverflowPages(moved).pages.data() != list.pages.data() ||
          !BtreeDatabaseTestPeer::OverflowPages(raw).pages.empty() ||
          BtreeDatabaseTestPeer::OverflowPages(raw).valid) {
        std::fprintf(stderr, "overflow list move allocated, duplicated, or lost its storage\n");
        return false;
      }
    }
    RequireStatus(pager.Commit());
    {
      auto cursor = TakeValue(TableBtreeCursor::Open(*database, root));
      const auto cursors = BtreeDatabaseTestPeer::Cursors(*database);
      if (cursors.size() != 1U) {
        return false;
      }
      const auto& state = *cursors.front().identity;
      const auto list = [&] { return BtreeDatabaseTestPeer::OverflowPages(state); };
      std::array<std::byte, 1> byte{};
      if (!TakeValue(cursor.Seek(3, BtreeSeekMode::Equal)) ||
          !ExhaustOwnedAllocations(
              "local overflow-list admission",
              [&] { return cursor.ReadPayload(ByteOffset{0}, byte); }, 0U, std::nullopt) ||
          list().capacity != 0U || list().valid ||
          !TakeValue(cursor.Seek(1, BtreeSeekMode::Equal))) {
        return false;
      }
      const auto small_offset = TakeValue(cursor.payload()).local_bytes().size();
      const auto read_small = [&] { return cursor.ReadPayload(ByteOffset{small_offset}, byte); };
      const auto reads = vfs.total_database_reads();
      const auto pins = pager.cache_pin_count();
      const auto cold =
          ObserveAllocation("cold overflow list", read_small, 0U, ErrorCode::OutOfMemory);
      if (!cold.invariant_holds || cold.allocations != 1U || list().capacity != 0U ||
          list().valid || !list().pages.empty() || vfs.total_database_reads() != reads ||
          pager.cache_pin_count() != pins || !cursor.valid()) {
        std::fprintf(stderr, "cold overflow-list OOM changed ownership, I/O, or position\n");
        return false;
      }
      allocation_index.store(0, std::memory_order_relaxed);
      RequireStatus(read_small());
      if (allocation_index.load(std::memory_order_relaxed) != 1U || !list().valid ||
          list().capacity < list().pages.size() * 2U ||
          !ExhaustOwnedAllocations("warm overflow list", read_small, 0U, std::nullopt)) {
        return false;
      }
      const auto old = list();
      const auto first_page = old.pages.front();
      if (!TakeValue(cursor.Seek(2, BtreeSeekMode::Equal))) {
        return false;
      }
      const auto large = TakeValue(cursor.payload());
      const auto read_large = [&] {
        return cursor.ReadPayload(ByteOffset{large.local_bytes().size()}, byte);
      };
      const auto growth =
          ObserveAllocation("overflow-list growth", read_large, 0U, ErrorCode::OutOfMemory);
      if (!growth.invariant_holds || growth.allocations != 1U || list().valid ||
          list().capacity != old.capacity || list().pages.data() != old.pages.data() ||
          list().pages.size() != old.pages.size() || list().pages.front() != first_page) {
        std::fprintf(stderr, "overflow-list growth OOM did not retain the old invalid array\n");
        return false;
      }
      const auto before_growth = live_allocations.load(std::memory_order_relaxed);
      allocation_index.store(0, std::memory_order_relaxed);
      RequireStatus(read_large());
      if (allocation_index.load(std::memory_order_relaxed) != 1U || !list().valid ||
          list().capacity < list().pages.size() * 2U ||
          before_growth != live_allocations.load(std::memory_order_relaxed)) {
        return false;
      }
      const auto capacity = list().capacity;
      if (!TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)) ||
          !ExhaustOwnedAllocations("high-water overflow-list reuse", read_small, 0U,
                                   std::nullopt) ||
          list().capacity != capacity || !list().valid) {
        return false;
      }
    }
    RequireStatus(pager.EndRead());
  }
  return initial_live == live_allocations.load(std::memory_order_relaxed);
}

[[nodiscard]] bool CheckCountAndBorrowedPrefixAllocations() {
  using namespace modern_sqlite;
  NativeVfs vfs;
  auto database = OpenNativeFixture(vfs);
  Pager* const pager = &database->pager();
  const std::array columns{IndexColumnOrder{BinaryCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  bool correct = true;
  {
    auto table = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    const auto expected = TakeValue(table.CountEntries());
    correct = expected == 166U && !table.valid() && correct;
    correct = ExhaustOwnedAllocations(
                  "warm table page count", [&] { return table.CountEntries(); }, 0, std::nullopt) &&
              correct;
    auto index = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *database, PageNumber{102}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    correct = TakeValue(index.CountEntries()) == expected && !index.valid() && correct;
    correct = ExhaustOwnedAllocations(
                  "warm index page count", [&] { return index.CountEntries(); }, 0, std::nullopt) &&
              correct;
    if (!TakeValue(index.First())) {
      return false;
    }
    const ByteCount size = TakeValue(index.payload()).size();
    const ByteBuffer warm = TakeValue(index.CopyPayload());
    correct = warm.size() == size && correct;
    ByteBuffer retained_prefix;
    static_cast<void>(TakeValue(index.ReadRecordPrefix(1, retained_prefix, size)));
    correct = ExhaustOwnedAllocations(
                  "borrowed overflow prefix",
                  [&]() -> Status {
                    ByteBuffer scratch;
                    const auto prefix = index.ReadRecordPrefix(1, scratch, size);
                    if (!prefix.has_value()) {
                      return std::unexpected(prefix.error());
                    }
                    return {};
                  },
                  1, std::nullopt) &&
              correct;
    correct =
        ExhaustOwnedAllocations(
            "reused overflow prefix",
            [&] { return index.ReadRecordPrefix(1, retained_prefix, size); }, 0, std::nullopt) &&
        correct;
    correct =
        CheckDiagnostic(
            "zero borrowed prefix",
            [&] { return index.ReadRecordPrefix(0, retained_prefix, size); }, ErrorCode::Misuse) &&
        correct;
    correct = CheckDiagnostic(
                  "limited borrowed prefix",
                  [&] { return index.ReadRecordPrefix(1, retained_prefix, ByteCount{0}); },
                  ErrorCode::TooLarge) &&
              correct;
  }
  return pager->EndRead().has_value() && correct;
}

void Write16(modern_sqlite::ByteBuffer& bytes, std::size_t offset, std::uint16_t value) {
  modern_sqlite::StoreBigEndian<std::uint16_t>(
      std::span<std::byte, 2>{bytes.mutable_view().data() + offset, 2}, value);
}

void Write32(modern_sqlite::ByteBuffer& bytes, std::size_t offset, std::uint32_t value) {
  modern_sqlite::StoreBigEndian<std::uint32_t>(
      std::span<std::byte, 4>{bytes.mutable_view().data() + offset, 4}, value);
}

[[nodiscard]] modern_sqlite::ByteBuffer DiagnosticPage(modern_sqlite::BtreePageType type,
                                                       std::size_t cell_offset = 512) {
  using namespace modern_sqlite;
  ByteBuffer page{ByteCount{512}};
  std::ranges::fill(page.mutable_view(), std::byte{0});
  page.mutable_view()[0] = static_cast<std::byte>(type);
  Write16(page, 5, static_cast<std::uint16_t>(cell_offset));
  if (cell_offset != 512) {
    Write16(page, 3, 1);
    const bool interior =
        type == BtreePageType::InteriorTable || type == BtreePageType::InteriorIndex;
    Write16(page, interior ? 12U : 8U, static_cast<std::uint16_t>(cell_offset));
  }
  return page;
}

[[nodiscard]] bool CheckPageDiagnostics() {
  using namespace modern_sqlite;
  const auto geometry = TakeValue(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}));
  bool correct = true;
  const auto check = [&]<typename Operation>(const char* name, Operation&& operation,
                                             ErrorCode code = ErrorCode::Corruption) {
    correct = CheckDiagnostic(name, operation, code) && correct;
  };
  ByteBuffer bad_type = DiagnosticPage(BtreePageType::LeafTable);
  bad_type.mutable_view()[0] = std::byte{0};
  check("page type propagation",
        [&] { return BtreePageView::Parse(bad_type.view(), PageNumber{2}, geometry); });
  const ByteBuffer right_child = DiagnosticPage(BtreePageType::InteriorTable);
  check("right child propagation",
        [&] { return BtreePageView::Parse(right_child.view(), PageNumber{2}, geometry); });

  const auto first_cell = [&](const ByteBuffer& bytes) -> Result<BtreeCellView> {
    auto page = BtreePageView::Parse(bytes.view(), PageNumber{2}, geometry);
    if (!page.has_value()) {
      return std::unexpected(std::move(page.error()));
    }
    return page->cell(0);
  };
  const ByteBuffer empty = DiagnosticPage(BtreePageType::LeafTable);
  check("cell range propagation", [&] { return first_cell(empty); }, ErrorCode::OutOfRange);
  ByteBuffer invalid_offset = DiagnosticPage(BtreePageType::LeafTable, 511);
  Write16(invalid_offset, 8, 512);
  check("cell offset propagation", [&] { return first_cell(invalid_offset); });
  ByteBuffer child = DiagnosticPage(BtreePageType::InteriorTable, 507);
  Write32(child, 8, 1);
  child.mutable_view()[511] = std::byte{0x80};
  check("left child propagation", [&] { return first_cell(child); });
  ByteBuffer interior_rowid = ByteBuffer::CopyOf(child.view());
  Write32(interior_rowid, 507, 1);
  check("interior rowid propagation", [&] { return first_cell(interior_rowid); });
  ByteBuffer payload = DiagnosticPage(BtreePageType::LeafTable, 511);
  payload.mutable_view()[511] = std::byte{0x80};
  check("payload varint propagation", [&] { return first_cell(payload); });
  const ByteBuffer rowid = DiagnosticPage(BtreePageType::LeafTable, 511);
  check("table rowid propagation", [&] { return first_cell(rowid); });
  ByteBuffer first_overflow = DiagnosticPage(BtreePageType::LeafTable, 466);
  first_overflow.mutable_view()[466] = std::byte{0x83};
  first_overflow.mutable_view()[467] = std::byte{0x74};
  first_overflow.mutable_view()[468] = std::byte{1};
  check("first overflow propagation", [&] { return first_cell(first_overflow); });

  ByteBuffer chain = DiagnosticPage(BtreePageType::LeafTable);
  Write32(chain, 0, 0xffffffffU);
  check("overflow link propagation",
        [&] { return OverflowPageView::Parse(chain.view(), geometry); });
  check("freelist link propagation",
        [&] { return FreelistTrunkView::Parse(chain.view(), geometry); });
  ByteBuffer trunk = DiagnosticPage(BtreePageType::LeafTable);
  Write32(trunk, 0, 0);
  Write32(trunk, 4, 1);
  check("freelist leaf propagation",
        [&] { return FreelistTrunkView::Parse(trunk.view(), geometry); });
  ByteBuffer map = DiagnosticPage(BtreePageType::LeafTable);
  std::ranges::fill(map.mutable_view(), std::byte{0});
  map.mutable_view()[0] = static_cast<std::byte>(PointerMapType::BtreeChild);
  check(
      "pointer map parse propagation",
      [&] { return PointerMapView::Parse(map.view(), PageNumber{0}, geometry); },
      ErrorCode::Misuse);
  const auto pointer_map = TakeValue(PointerMapView::Parse(map.view(), PageNumber{2}, geometry));
  check(
      "pointer map target propagation", [&] { return pointer_map.entry(PageNumber{0}); },
      ErrorCode::Misuse);
  check("pointer map parent propagation", [&] { return pointer_map.entry(PageNumber{3}); });
  return correct;
}

[[nodiscard]] Outcome RunCase(bool wide_header, bool seek, std::size_t requested_fields,
                              std::optional<std::size_t> failure,
                              std::optional<modern_sqlite::ErrorCode> expected_error) {
  using namespace modern_sqlite;
  failing_allocation.reset();
  test::WritePagerFixedVfs vfs{false};
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::OpenEphemeral(
      vfs, PagerOptions{
               .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
               .cache_capacity_pages = 32,
           }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  RequireStatus(pager->BeginWrite());
  const std::array<IndexColumnOrder, 3> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const std::array<SqlValue, 3> key{
      SqlValue::Text(std::string(1024, 'a')),
      SqlValue::Blob(ByteBuffer{ByteCount{8192}}),
      SqlValue::Integer(1),
  };
  const std::size_t field_count = wide_header ? 200U : 2U;
  PageNumber root;
  {
    std::vector<SqlValue> fields(field_count);
    fields.front() = SqlValue::Text(std::string(1024, 'a'));
    fields.back() = SqlValue::Blob(ByteBuffer{ByteCount{8192}});
    const ByteBuffer record = TakeValue(EncodeRecord(fields));
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*pager_database));
    RequireStatus(session.InitializeDatabase());
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        session, std::span{columns}.first(1),
        modern_sqlite::IndexKeyShape{.key_field_count = 1U, .all_field_count = field_count}));
    root = index.root_page();
    RequireStatus(index.InsertEncoded(record.view()));
  }
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      *pager_database, root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = std::max(columns.size(), field_count)}));
  if (!TakeValue(cursor.First()) || !cursor.CopyPayload().has_value()) {
    return Outcome{.allocations = 0, .invariant_holds = false};
  }

  std::size_t allocations = 0;
  for (std::size_t repetition = 0; repetition < 3U; ++repetition) {
    if (!TakeValue(cursor.First())) {
      return Outcome{.allocations = 0, .invariant_holds = false};
    }
    const std::size_t live_before = live_allocations.load(std::memory_order_relaxed);
    allocation_index.store(0, std::memory_order_relaxed);
    failing_allocation = failure;
    const OperationResult result = Execute(cursor, std::span{key}.first(requested_fields), seek);
    failing_allocation.reset();
    allocations = allocation_index.load(std::memory_order_relaxed);
    const bool released = live_before == live_allocations.load(std::memory_order_relaxed);
    const bool correct_result = expected_error.has_value()
                                    ? !result.succeeded && result.error == *expected_error
                                    : result.succeeded && result.equivalent;
    const bool correct_position = cursor.valid() == (!expected_error.has_value() || !seek);
    if (!released || !correct_result || !correct_position) {
      std::fprintf(stderr,
                   "cursor allocation invariant: wide=%d seek=%d fields=%zu "
                   "released=%d result=%d position=%d\n",
                   wide_header, seek, requested_fields, released, correct_result, correct_position);
      return Outcome{.allocations = allocations, .invariant_holds = false};
    }
  }
  RequireStatus(cursor.ClearPosition());
  return Outcome{.allocations = allocations, .invariant_holds = true};
}

[[nodiscard]] bool ExhaustAllocations(bool wide_header, bool seek, std::size_t requested_fields,
                                      std::optional<modern_sqlite::ErrorCode> expected_error) {
  const Outcome baseline =
      RunCase(wide_header, seek, requested_fields, std::nullopt, expected_error);
  if (!baseline.invariant_holds || baseline.allocations == 0) {
    return false;
  }
  for (std::size_t failure = 0; failure < baseline.allocations; ++failure) {
    const Outcome outcome = RunCase(wide_header, seek, requested_fields, failure,
                                    modern_sqlite::ErrorCode::OutOfMemory);
    if (!outcome.invariant_holds) {
      return false;
    }
  }
  return true;
}

}  // namespace

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return AllocateAligned(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* memory) noexcept { Deallocate(memory); }
void operator delete[](void* memory) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::size_t) noexcept { Deallocate(memory); }
void operator delete[](void* memory, std::size_t) noexcept { Deallocate(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { Deallocate(memory, true); }
void operator delete[](void* memory, std::align_val_t) noexcept { Deallocate(memory, true); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  Deallocate(memory, true);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  Deallocate(memory, true);
}

int main() try {
  if (!CheckComparisonInfoOwnership() || !CheckUnpackedIndexOwnership() ||
      !CheckDatabaseOwnership() || !CheckTablePeerSaveAndRestoreFailures() ||
      !CheckIndexPeerSaveAndRestoreFailures() || !CheckCursorTripAllocationsAndFailures() ||
      !CheckOverflowPageListAllocationsAndFailures()) {
    return 1;
  }
  for (const bool seek : {false, true}) {
    for (const bool wide_header : {false, true}) {
      if (!ExhaustAllocations(wide_header, seek, 1, std::nullopt)) {
        return 1;
      }
    }
    if (!ExhaustAllocations(false, seek, 3, modern_sqlite::ErrorCode::Corruption)) {
      return 1;
    }
  }
  const bool opened = CheckOpenFailures();
  const bool copied = CheckPayloadCopyFailures();
  const bool borrowed = CheckCountAndBorrowedPrefixAllocations();
  const bool diagnostics = CheckPageDiagnostics();
  return opened && copied && borrowed && diagnostics ? 0 : 1;
} catch (const std::exception& error) {
  std::fprintf(stderr, "cursor allocation fixture failure: %s\n", error.what());
  return 1;
}
