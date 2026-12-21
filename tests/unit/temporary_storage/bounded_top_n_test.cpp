#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "src/temporary_storage/temporary_storage_internal.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<BoundedTopN>);
static_assert(std::is_nothrow_move_constructible_v<BoundedTopN>);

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

class TopNEnvironment final {
 public:
  explicit TopNEnvironment(ByteCount threshold = ByteCount{1U << 20U})
      : pager_(TakeValue(Pager::Open(vfs_, test::kWritePagerInputPath))),
        factory_(TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                           TemporaryStorageOptions{
                                                               .mode = TemporaryStoreMode::Memory,
                                                               .sorter_memory_threshold = threshold,
                                                           }))),
        storage_(std::in_place, TakeValue(factory_.CreateStatementStorage())) {
    RequireStatus(pager_->BeginRead());
  }

  [[nodiscard]] StatementTemporaryStorage& storage() noexcept {
    if (!storage_.has_value()) {
      std::terminate();
    }
    return *storage_;
  }
  [[nodiscard]] test::WritePagerFixedVfs& vfs() noexcept { return vfs_; }

 private:
  test::WritePagerFixedVfs vfs_;
  std::unique_ptr<Pager> pager_;
  TemporaryStorageFactory factory_;
  std::optional<StatementTemporaryStorage> storage_;
};

class FileTopNEnvironment final {
 public:
  explicit FileTopNEnvironment(ByteCount threshold = ByteCount{256})
      : pager_(TakeValue(
            Pager::Open(vfs_, test::kWritePagerInputPath,
                        PagerOptions{
                            .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                            .cache_capacity_pages = 64,
                        }))),
        factory_(TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                           TemporaryStorageOptions{
                                                               .mode = TemporaryStoreMode::File,
                                                               .sorter_memory_threshold = threshold,
                                                           }))),
        storage_(std::in_place, TakeValue(factory_.CreateStatementStorage())) {
    RequireStatus(pager_->BeginRead());
  }

  [[nodiscard]] StatementTemporaryStorage& storage() noexcept {
    if (!storage_.has_value()) {
      std::terminate();
    }
    return *storage_;
  }
  [[nodiscard]] test::WritePagerFixedVfs& vfs() noexcept { return vfs_; }
  void ResetStorage() noexcept { storage_.reset(); }

 private:
  test::WritePagerFixedVfs vfs_;
  std::unique_ptr<Pager> pager_;
  TemporaryStorageFactory factory_;
  std::optional<StatementTemporaryStorage> storage_;
};

[[nodiscard]] RecordSorterDescriptor Descriptor() {
  return RecordSorterDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation()},
          },
  };
}

[[nodiscard]] RecordSorterDescriptor DescendingNoCaseDescriptor() {
  return RecordSorterDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                               IndexNullPlacement::Last},
          },
  };
}

[[nodiscard]] RecordSorterDescriptor WideDescriptor(std::size_t key_field_count) {
  return RecordSorterDescriptor{
      .field_count = key_field_count,
      .key_field_count = key_field_count,
      .key_columns =
          std::vector<IndexColumnOrder>(key_field_count, IndexColumnOrder{BinaryCollation()}),
  };
}

[[nodiscard]] EphemeralRelationDescriptor RelationDescriptor() {
  return EphemeralRelationDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation()},
          },
  };
}

[[nodiscard]] ByteBuffer Encode(std::span<const SqlValue> values) {
  return TakeValue(EncodeRecord(values));
}

[[nodiscard]] ByteBuffer Key(std::int64_t key) {
  const std::array<SqlValue, 1> values{SqlValue::Integer(key)};
  return Encode(values);
}

[[nodiscard]] ByteBuffer Row(std::int64_t key, std::int64_t payload) {
  const std::array<SqlValue, 2> values{
      SqlValue::Integer(key),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer TextKey(std::size_t size, char fill) {
  const std::array<SqlValue, 1> values{SqlValue::Text(std::string(size, fill))};
  return Encode(values);
}

[[nodiscard]] ByteBuffer TextRow(std::size_t size, char fill, std::int64_t payload) {
  const std::array<SqlValue, 2> values{
      SqlValue::Text(std::string(size, fill)),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

struct BlobRowSpec {
  std::int64_t key;
  std::size_t payload_size;
  std::byte fill;
};

class FailingPressureTarget final : public TemporaryStorageSpillTarget {
 public:
  void Attach(TemporaryMemoryAccount& account) noexcept { account_ = &account; }

  [[nodiscard]] std::size_t calls() const noexcept { return calls_; }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    return account_ == nullptr ? ByteCount{0} : account_->retained_bytes();
  }

  [[nodiscard]] Status SpillForPressure() override {
    ++calls_;
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "injected top-N pressure spill failure"));
  }

 private:
  TemporaryMemoryAccount* account_ = nullptr;
  std::size_t calls_ = 0;
};

[[nodiscard]] ByteBuffer BlobRow(BlobRowSpec spec) {
  ByteBuffer payload{ByteCount{spec.payload_size}};
  std::ranges::fill(payload.mutable_view(), spec.fill);
  std::array<SqlValue, 2> values{
      SqlValue::Integer(spec.key),
      SqlValue::Blob(std::move(payload)),
  };
  return Encode(values);
}

[[nodiscard]] std::int64_t IntegerField(const RecordView& record, std::size_t field) {
  return TakeValue(record.field(field)).integer_value().value_or(-1);
}

[[nodiscard]] ByteView BlobField(const RecordView& record, std::size_t field) {
  return TakeValue(record.field(field)).blob_value().value_or(ByteView{});
}

TEST(BoundedTopNApi, PublishesMoveOnlyLifecycleAndAdmissionResults) {
  EXPECT_EQ("writing", BoundedTopNStateName(BoundedTopNState::Writing));
  EXPECT_EQ("candidate_pending", BoundedTopNStateName(BoundedTopNState::CandidatePending));
  EXPECT_EQ("positioned", BoundedTopNStateName(BoundedTopNState::Positioned));
  EXPECT_EQ("exhausted", BoundedTopNStateName(BoundedTopNState::Exhausted));
  EXPECT_EQ("closed", BoundedTopNStateName(BoundedTopNState::Closed));
  EXPECT_EQ("unknown",
            BoundedTopNStateName(static_cast<BoundedTopNState>(255)));  // NOLINT

  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 2));
  EXPECT_TRUE(top_n.valid());
  EXPECT_EQ(BoundedTopNState::Writing, top_n.state());
  EXPECT_EQ(2U, top_n.bound());
  EXPECT_EQ(0U, top_n.record_count());
  EXPECT_FALSE(top_n.has_pending_candidate());

  BoundedTopN moved = std::move(top_n);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(top_n.valid());
  EXPECT_EQ(BoundedTopNState::Closed, top_n.state());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  moved.Close();
  EXPECT_FALSE(moved.valid());
}

TEST(BoundedTopNApi, ChecksSequenceExhaustionBeforeSignedConversion) {
  EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
            TakeValue(temporary_storage_detail::CheckedTopNSequence(
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))));
  const auto exhausted = temporary_storage_detail::CheckedTopNSequence(
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U);
  ASSERT_FALSE(exhausted.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, exhausted.error().code());
}

TEST(BoundedTopN, SequenceExhaustionPreservesTheFullQueueBeforeClosing) {
  TopNEnvironment environment{ByteCount{4U << 10U}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  BoundedTopN sibling = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(top_n.Insert(Row(2, 20)));

  BtreeDatabase& relation_database =
      temporary_storage_detail::BoundedTopNAccess::DatabaseFor(top_n);
  const PageNumber root_page = temporary_storage_detail::BoundedTopNAccess::RootPage(top_n);
  temporary_storage_detail::BoundedTopNAccess::SetNextSequence(
      top_n, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U);
  const auto exhausted = top_n.CheckCandidate(Key(1));
  ASSERT_FALSE(exhausted.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, exhausted.error().code());
  EXPECT_FALSE(top_n.valid());
  EXPECT_FALSE(environment.storage().failed());

  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
      relation_database, root_page, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = 1U, .all_field_count = 3U}));
  ASSERT_TRUE(TakeValue(cursor.First()));
  const ByteBuffer wrapper = TakeValue(cursor.CopyPayload());
  const RecordView wrapper_view = TakeValue(RecordView::Parse(wrapper.view()));
  EXPECT_EQ(2, TakeValue(wrapper_view.field(0U)).integer_value());
  EXPECT_FALSE(TakeValue(cursor.Next()));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(sibling.CheckCandidate(Key(3))));
}

TEST(BoundedTopN, BlockResetPreservesRootAndSequenceWhileReducingTheResidualBound) {
  const auto exercise = [](auto& environment) {
    BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 3));
    const PageNumber root = temporary_storage_detail::BoundedTopNAccess::RootPage(top_n);
    EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(3))));
    RequireStatus(top_n.Insert(Row(3, 30)));
    RequireStatus(top_n.Rewind());
    temporary_storage_detail::BoundedTopNAccess::SetNextSequence(
        top_n, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U);
    RequireStatus(top_n.ResetBlock(1));
    EXPECT_EQ(BoundedTopNState::Writing, top_n.state());
    EXPECT_EQ(1U, top_n.bound());
    EXPECT_EQ(0U, top_n.record_count());
    EXPECT_EQ(root, temporary_storage_detail::BoundedTopNAccess::RootPage(top_n));
    const auto exhausted = top_n.CheckCandidate(Key(1));
    ASSERT_FALSE(exhausted.has_value());
    EXPECT_EQ(ErrorCode::TooLarge, exhausted.error().code());
    EXPECT_FALSE(environment.storage().failed());
  };
  TopNEnvironment memory;
  exercise(memory);
  FileTopNEnvironment file;
  exercise(file);
}

TEST(BoundedTopN, BlockResetRetainsAZeroBoundAndRejectsGrowthWithoutMutation) {
  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 3));
  const PageNumber root = temporary_storage_detail::BoundedTopNAccess::RootPage(top_n);
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(top_n.Insert(Row(1, 10)));
  const auto increased = top_n.ResetBlock(4);
  ASSERT_FALSE(increased.has_value());
  EXPECT_EQ(ErrorCode::Misuse, increased.error().code());
  EXPECT_EQ(1U, top_n.record_count());
  EXPECT_EQ(3U, top_n.bound());
  RequireStatus(top_n.ResetBlock(0));
  EXPECT_EQ(root, temporary_storage_detail::BoundedTopNAccess::RootPage(top_n));
  EXPECT_EQ(0U, top_n.record_count());
  EXPECT_EQ(0U, top_n.bound());
  EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(top_n.CheckCandidate(Key(1))));
}

TEST(BoundedTopN, WholeResetStillRestartsTheStatementSequence) {
  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  temporary_storage_detail::BoundedTopNAccess::SetNextSequence(
      top_n, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U);
  RequireStatus(top_n.Reset());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(top_n.Insert(Row(1, 10)));
}

TEST(BoundedTopN, UsesMemoryBtreeWithoutOpeningAFileOrRetainingRows) {
  TopNEnvironment environment;
  EXPECT_EQ(0U, environment.storage().relation_cache_allocated_pages());

  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 2));
  EXPECT_EQ(0U, environment.vfs().pathless_open_count());
  EXPECT_GE(environment.storage().relation_cache_allocated_pages(), 2U);

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(top_n.Insert(Row(2, 20)));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(BoundedTopN, KeepsZeroBoundRootAndFileLazyInBothModes) {
  {
    TopNEnvironment environment;
    BoundedTopN zero = TakeValue(environment.storage().CreateTopN(Descriptor(), 0));
    EXPECT_EQ(0U, environment.storage().relation_cache_allocated_pages());
    EXPECT_EQ(0U, environment.vfs().pathless_open_count());
    EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(zero.CheckCandidate(Key(1))));
    RequireStatus(zero.Rewind());
    EXPECT_EQ(BoundedTopNState::Exhausted, zero.state());
  }
  {
    FileTopNEnvironment environment;
    BoundedTopN zero = TakeValue(environment.storage().CreateTopN(Descriptor(), 0));
    EXPECT_EQ(0U, environment.vfs().pathless_open_count());
    EXPECT_EQ(0U, environment.storage().live_file_count());
    EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(zero.CheckCandidate(Key(1))));
  }
}

TEST(BoundedTopN, ReservesQueueSuffixFieldsForPositiveBounds) {
  {
    TopNEnvironment accepted;
    const BoundedTopN top_n =
        TakeValue(accepted.storage().CreateTopN(WideDescriptor(kMaximumRecordFieldCount - 2U), 1));
    EXPECT_TRUE(top_n.valid());
  }
  {
    TopNEnvironment rejected;
    const auto top_n =
        rejected.storage().CreateTopN(WideDescriptor(kMaximumRecordFieldCount - 1U), 1);
    ASSERT_FALSE(top_n.has_value());
    EXPECT_EQ(ErrorCode::Misuse, top_n.error().code());
    EXPECT_EQ(0U, rejected.storage().relation_cache_allocated_pages());
  }
  {
    TopNEnvironment zero;
    const BoundedTopN top_n =
        TakeValue(zero.storage().CreateTopN(WideDescriptor(kMaximumRecordFieldCount - 1U), 0));
    EXPECT_TRUE(top_n.valid());
    EXPECT_EQ(0U, zero.storage().relation_cache_allocated_pages());
  }
}

TEST(BoundedTopN, AdmitsCompetitiveKeysAndEvictsLargestBeforePayloadInsertion) {
  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 2));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(3))));
  EXPECT_TRUE(top_n.has_pending_candidate());
  EXPECT_TRUE(top_n.Insert(Row(3, 30)).has_value());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_TRUE(top_n.Insert(Row(1, 10)).has_value());
  EXPECT_EQ(2U, top_n.record_count());

  EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(top_n.CheckCandidate(Key(4))));
  EXPECT_FALSE(top_n.has_pending_candidate());
  EXPECT_EQ(2U, top_n.record_count());

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  EXPECT_TRUE(top_n.has_pending_candidate());
  EXPECT_EQ(1U, top_n.record_count());
  EXPECT_TRUE(top_n.Insert(Row(2, 20)).has_value());
  EXPECT_EQ(2U, top_n.record_count());

  ASSERT_TRUE(top_n.Rewind().has_value());
  EXPECT_EQ(1, IntegerField(TakeValue(top_n.current_record()), 0));
  EXPECT_TRUE(TakeValue(top_n.Next()));
  EXPECT_EQ(2, IntegerField(TakeValue(top_n.current_record()), 0));
  EXPECT_FALSE(TakeValue(top_n.Next()));
}

TEST(BoundedTopN, RetainsEarlierRowsForEqualKeysAndSupportsZeroBound) {
  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 2));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_TRUE(top_n.Insert(Row(1, 10)).has_value());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_TRUE(top_n.Insert(Row(1, 11)).has_value());
  EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(top_n.CheckCandidate(Key(1))));
  ASSERT_TRUE(top_n.Rewind().has_value());
  EXPECT_EQ(10, IntegerField(TakeValue(top_n.current_record()), 1));
  EXPECT_TRUE(TakeValue(top_n.Next()));
  EXPECT_EQ(11, IntegerField(TakeValue(top_n.current_record()), 1));

  BoundedTopN zero = TakeValue(environment.storage().CreateTopN(Descriptor(), 0));
  EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(zero.CheckCandidate(Key(1))));
  EXPECT_TRUE(zero.Rewind().has_value());
  EXPECT_EQ(BoundedTopNState::Exhausted, zero.state());
}

TEST(BoundedTopN, EnforcesPendingCandidateAndLifecycleRules) {
  TopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_FALSE(top_n.Insert(Row(1, 10)).has_value());
  EXPECT_FALSE(top_n.current_record().has_value());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_FALSE(top_n.CheckCandidate(Key(2)).has_value());
  EXPECT_FALSE(top_n.Rewind().has_value());
  EXPECT_FALSE(top_n.Insert(Row(2, 20)).has_value());
  EXPECT_TRUE(top_n.Insert(Row(1, 10)).has_value());
  EXPECT_TRUE(top_n.Rewind().has_value());
  EXPECT_FALSE(top_n.CheckCandidate(Key(0)).has_value());
  EXPECT_TRUE(top_n.Reset().has_value());
  EXPECT_EQ(0U, top_n.record_count());
  EXPECT_EQ(BoundedTopNState::Writing, top_n.state());
  top_n.Close();
  EXPECT_FALSE(top_n.Reset().has_value());
}

TEST(BoundedTopN, MemoryBtreeRequiresDatabaseAndRootPages) {
  TopNEnvironment insufficient{ByteCount{test::kWritePagerPageSize}};
  const auto rejected = insufficient.storage().CreateTopN(Descriptor(), 1);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
  EXPECT_TRUE(insufficient.storage().failed());
  EXPECT_EQ(0U, insufficient.vfs().pathless_open_count());

  TopNEnvironment exact{ByteCount{2U * test::kWritePagerPageSize}};
  auto created = exact.storage().CreateTopN(Descriptor(), 1);
  ASSERT_TRUE(created.has_value()) << created.error().ToString();
  BoundedTopN top_n = std::move(*created);
  EXPECT_EQ(2U, exact.storage().relation_cache_allocated_pages());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  const Status inserted = top_n.Insert(Row(1, 10));
  ASSERT_TRUE(inserted.has_value()) << inserted.error().ToString();
}

TEST(BoundedTopN, AccountsPendingCandidatesButNotRetainedBtreeRows) {
  TopNEnvironment environment{ByteCount{2U << 10U}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));

  ByteBuffer first_key = Key(2);
  const ByteCount first_key_bytes = first_key.capacity();
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(std::move(first_key))));
  EXPECT_EQ(first_key_bytes, top_n.memory_usage());
  EXPECT_EQ(top_n.memory_usage(), environment.storage().retained_bytes());

  RequireStatus(top_n.Insert(Row(2, 20)));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());

  ByteBuffer replacement_key = Key(1);
  const ByteCount replacement_key_bytes = replacement_key.capacity();
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(std::move(replacement_key))));
  EXPECT_EQ(replacement_key_bytes, top_n.memory_usage());
  EXPECT_EQ(top_n.memory_usage(), environment.storage().retained_bytes());
  RequireStatus(top_n.Insert(Row(1, 10)));
  EXPECT_EQ(1U, top_n.record_count());
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());

  RequireStatus(top_n.Rewind());
  EXPECT_EQ(1, IntegerField(TakeValue(top_n.current_record()), 0));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());

  RequireStatus(top_n.Reset());
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(BoundedTopN, EnforcesOneStatementBudgetAcrossPendingMemoryKeys) {
  TopNEnvironment environment{ByteCount{4U << 10U}};
  BoundedTopN first = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  BoundedTopN second = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(first.CheckCandidate(TextKey(3'000U, 'a'))));
  const ByteCount first_bytes = first.memory_usage();
  EXPECT_GE(first_bytes, ByteCount{3'000U});

  const auto rejected = second.CheckCandidate(TextKey(3'000U, 'b'));
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
  EXPECT_TRUE(second.valid());
  EXPECT_TRUE(first.valid());
  EXPECT_EQ(first_bytes, environment.storage().retained_bytes());
}

TEST(BoundedTopN, FullCandidateBudgetFailurePreservesTheLargestRecord) {
  TopNEnvironment environment{ByteCount{4U << 10U}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(TextKey(16U, 'z'))));
  RequireStatus(top_n.Insert(TextRow(16U, 'z', 10)));

  const auto rejected = top_n.CheckCandidate(TextKey(5'000U, 'a'));
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
  EXPECT_TRUE(top_n.valid());
  EXPECT_EQ(1U, top_n.record_count());
  EXPECT_FALSE(top_n.has_pending_candidate());

  RequireStatus(top_n.Rewind());
  const RecordFieldView key = TakeValue(TakeValue(top_n.current_record()).field(0U));
  ASSERT_TRUE(key.text_value().has_value());
  EXPECT_EQ(std::string(16U, 'z'), key.text_value()->bytes());
}

TEST(BoundedTopN, AbandonedEvictionPoisonsSiblingsButResetRecoversTheRoot) {
  {
    TopNEnvironment environment{ByteCount{4U << 10U}};
    BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
    BoundedTopN sibling = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
    EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
    RequireStatus(top_n.Insert(Row(2, 20)));
    EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
    top_n.Close();
    EXPECT_TRUE(environment.storage().failed());
    const auto rejected = sibling.CheckCandidate(Key(3));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
    EXPECT_FALSE(sibling.valid());
  }

  TopNEnvironment environment{ByteCount{4U << 10U}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  BoundedTopN sibling = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(top_n.Insert(Row(2, 20)));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(top_n.Reset());
  EXPECT_FALSE(environment.storage().failed());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(sibling.CheckCandidate(Key(3))));
}

TEST(BoundedTopN, AccountsPendingAndOversizedFileDrainWorkingSets) {
  FileTopNEnvironment environment{ByteCount{128}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());

  ByteBuffer key = Key(1);
  const ByteCount key_bytes = key.capacity();
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(std::move(key))));
  EXPECT_EQ(key_bytes, top_n.memory_usage());
  EXPECT_EQ(top_n.memory_usage(), environment.storage().retained_bytes());

  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U, .fill = std::byte{0x11}})));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());

  RequireStatus(top_n.Rewind());
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  const RecordView current = TakeValue(top_n.current_record());
  EXPECT_EQ(1, IntegerField(current, 0));
  EXPECT_GT(top_n.memory_usage(), environment.storage().memory_budget());
  EXPECT_EQ(top_n.memory_usage(), environment.storage().retained_bytes());
  EXPECT_FALSE(TakeValue(top_n.Next()));
  EXPECT_EQ(ByteCount{0}, top_n.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(BoundedTopN, PreservesPressureSpillFailureBeforeWorkingSetFallback) {
  FileTopNEnvironment environment{ByteCount{128}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U, .fill = std::byte{0x11}})));

  FailingPressureTarget target;
  TemporaryMemoryAccount occupied = TakeValue(environment.storage().RegisterMemoryOwner(target));
  target.Attach(occupied);
  RequireStatus(occupied.Reserve(environment.storage().memory_budget()));

  RequireStatus(top_n.Rewind());
  const auto current = top_n.current_record();
  ASSERT_FALSE(current.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, current.error().code()) << current.error().ToString();
  EXPECT_EQ(1U, target.calls());
  EXPECT_TRUE(environment.storage().failed());
  EXPECT_FALSE(top_n.valid());
}

TEST(BoundedTopNApi, KeepsBorrowedStatementStateStableAcrossStorageMove) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  const Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));
  StatementTemporaryStorage storage = TakeValue(factory.CreateStatementStorage());
  BoundedTopN top_n = TakeValue(storage.CreateTopN(Descriptor(), 1));
  const StatementTemporaryStorage moved{std::move(storage)};
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(storage.valid());

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(top_n.Insert(Row(1, 10)));
  EXPECT_EQ(1U, moved.live_file_count());
  top_n.Close();
}

TEST(BoundedTopN, SharesOneEagerStatementArenaAcrossFileModeTopNs) {
  FileTopNEnvironment environment;
  BoundedTopN first = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  BoundedTopN second = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));

  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  EXPECT_EQ(1U, environment.storage().live_file_count());

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(first.CheckCandidate(Key(2))));
  RequireStatus(first.Insert(Row(2, 20)));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(second.CheckCandidate(Key(1))));
  RequireStatus(second.Insert(Row(1, 10)));
  RequireStatus(first.Rewind());
  RequireStatus(second.Rewind());
  EXPECT_EQ(2, IntegerField(TakeValue(first.current_record()), 0));
  EXPECT_EQ(1, IntegerField(TakeValue(second.current_record()), 0));

  first.Close();
  second.Close();
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(1U, environment.storage().live_file_count());
  environment.ResetStorage();
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(BoundedTopN, SharesAndReusesTheRelationArenaAcrossCapabilityTypes) {
  FileTopNEnvironment environment{ByteCount{256}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(RelationDescriptor()));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(top_n.Insert(Row(2, 20)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(relation.Insert(
                BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U, .fill = std::byte{0x11}}),
                EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(relation.file_backed());
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  EXPECT_EQ(1U, environment.storage().live_file_count());

  RequireStatus(top_n.Rewind());
  RequireStatus(relation.Rewind());
  EXPECT_EQ(2, IntegerField(TakeValue(top_n.current_record()), 0));
  EXPECT_EQ(1, IntegerField(TakeValue(relation.current_record()), 0));

  top_n.Close();
  relation.Close();
  const ByteCount overhead = environment.storage().overhead_bytes();
  BoundedTopN reused = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(reused.CheckCandidate(Key(3))));
  RequireStatus(reused.Insert(Row(3, 30)));
  RequireStatus(reused.Rewind());
  EXPECT_EQ(3, IntegerField(TakeValue(reused.current_record()), 0));
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  reused.Close();
  EXPECT_EQ(overhead, environment.storage().overhead_bytes());
}

TEST(BoundedTopN, ReusesMemoryRootsWithFreshOrderingMetadata) {
  TopNEnvironment environment{ByteCount{4U << 10U}};
  {
    BoundedTopN first = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
    EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(first.CheckCandidate(Key(1))));
    RequireStatus(first.Insert(Row(1, 10)));
  }
  const std::size_t allocated_pages = environment.storage().relation_cache_allocated_pages();

  BoundedTopN reused = TakeValue(environment.storage().CreateTopN(DescendingNoCaseDescriptor(), 2));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(reused.CheckCandidate(TextKey(5U, 'a'))));
  RequireStatus(reused.Insert(TextRow(5U, 'a', 10)));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(reused.CheckCandidate(TextKey(4U, 'B'))));
  RequireStatus(reused.Insert(TextRow(4U, 'B', 20)));
  RequireStatus(reused.Rewind());
  const RecordFieldView first = TakeValue(TakeValue(reused.current_record()).field(0U));
  ASSERT_TRUE(first.text_value().has_value());
  EXPECT_EQ("BBBB", first.text_value()->bytes());
  EXPECT_TRUE(TakeValue(reused.Next()));
  const RecordFieldView second = TakeValue(TakeValue(reused.current_record()).field(0U));
  ASSERT_TRUE(second.text_value().has_value());
  EXPECT_EQ("aaaaa", second.text_value()->bytes());
  EXPECT_EQ(allocated_pages, environment.storage().relation_cache_allocated_pages());
}

TEST(BoundedTopN, FileModeSpillsStableRowsAndClearsTheEphemeralTreeOnReset) {
  FileTopNEnvironment environment;
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 3));
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  const std::optional<FileOpenOptions> open_options =
      environment.vfs().last_pathless_open_options();
  ASSERT_TRUE(open_options.has_value());
  EXPECT_EQ((FileOpenOptions{
                .kind = FileKind::TransientDatabase,
                .access = FileAccessMode::ReadWrite,
                .create = true,
                .exclusive_create = true,
                .delete_on_close = true,
            }),
            open_options.value_or(FileOpenOptions{}));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 700U, .fill = std::byte{0x20}})));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 700U, .fill = std::byte{0x11}})));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 700U, .fill = std::byte{0x12}})));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_EQ(2U, top_n.record_count());
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 700U, .fill = std::byte{0x13}})));
  EXPECT_EQ(TopNCheckResult::Rejected, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_GT(environment.vfs().total_subjournal_writes(), 0U);

  RequireStatus(top_n.Rewind());
  for (const std::byte expected : {std::byte{0x11}, std::byte{0x12}, std::byte{0x13}}) {
    const RecordView current = TakeValue(top_n.current_record());
    EXPECT_EQ(1, IntegerField(current, 0));
    const ByteView payload = BlobField(current, 1);
    ASSERT_EQ(700U, payload.size());
    EXPECT_EQ(expected, payload.front());
    const bool advanced = TakeValue(top_n.Next());
    EXPECT_EQ(expected != std::byte{0x13}, advanced);
  }

  RequireStatus(top_n.Reset());
  EXPECT_EQ(BoundedTopNState::Writing, top_n.state());
  EXPECT_EQ(0U, top_n.record_count());
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(4))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 4, .payload_size = 900U, .fill = std::byte{0x44}})));
  RequireStatus(top_n.Rewind());
  EXPECT_EQ(4, IntegerField(TakeValue(top_n.current_record()), 0));
  RequireStatus(top_n.Reset());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(5))));
  RequireStatus(top_n.Reset());
  EXPECT_FALSE(top_n.has_pending_candidate());
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(6))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 6, .payload_size = 16U, .fill = std::byte{0x66}})));
  RequireStatus(top_n.Rewind());
  EXPECT_EQ(6, IntegerField(TakeValue(top_n.current_record()), 0));

  top_n.Close();
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  environment.ResetStorage();
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(BoundedTopN, FileModePropagatesFailuresAndDefersSharedFileCleanup) {
  FileTopNEnvironment open_failure;
  open_failure.vfs().FailNextPathlessOpen(ErrorCode::Io);
  const auto failed_open = open_failure.storage().CreateTopN(Descriptor(), 2);
  ASSERT_FALSE(failed_open.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_open.error().code());
  EXPECT_TRUE(open_failure.storage().failed());
  EXPECT_FALSE(open_failure.vfs().pathless_file_present());

  FileTopNEnvironment write_failure;
  BoundedTopN writing = TakeValue(write_failure.storage().CreateTopN(Descriptor(), 2));
  BoundedTopN sibling = TakeValue(write_failure.storage().CreateTopN(Descriptor(), 2));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(writing.CheckCandidate(Key(1))));
  write_failure.vfs().FailPathlessWriteAfter(0, ErrorCode::Io);
  const Status failed_insert =
      writing.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 700U, .fill = std::byte{0x11}}));
  ASSERT_FALSE(failed_insert.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_insert.error().code());
  EXPECT_FALSE(writing.valid());
  EXPECT_TRUE(write_failure.storage().failed());
  const auto sibling_after_failure = sibling.CheckCandidate(Key(2));
  ASSERT_FALSE(sibling_after_failure.has_value());
  EXPECT_EQ(ErrorCode::Misuse, sibling_after_failure.error().code());
  EXPECT_FALSE(sibling.valid());
  EXPECT_TRUE(write_failure.vfs().pathless_file_present());
  write_failure.ResetStorage();
  EXPECT_FALSE(write_failure.vfs().pathless_file_present());

  FileTopNEnvironment read_failure;
  BoundedTopN reading = TakeValue(read_failure.storage().CreateTopN(Descriptor(), 4));
  for (std::int64_t key = 4; key >= 1; --key) {
    EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(reading.CheckCandidate(Key(key))));
    RequireStatus(reading.Insert(
        BlobRow(BlobRowSpec{.key = key,
                            .payload_size = 900U,
                            .fill = static_cast<std::byte>(static_cast<std::uint8_t>(key))})));
  }
  read_failure.vfs().FailPathlessReadAfter(0, ErrorCode::Io);
  RequireStatus(reading.Rewind());
  const auto failed_current = reading.current_record();
  ASSERT_FALSE(failed_current.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_current.error().code());
  EXPECT_FALSE(reading.valid());
  EXPECT_TRUE(read_failure.storage().failed());
  EXPECT_TRUE(read_failure.vfs().pathless_file_present());
  read_failure.ResetStorage();
  EXPECT_FALSE(read_failure.vfs().pathless_file_present());
}

TEST(BoundedTopN, PostEvictionInsertFailurePoisonsTheSharedArena) {
  FileTopNEnvironment environment{ByteCount{128}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  BoundedTopN sibling = TakeValue(environment.storage().CreateTopN(Descriptor(), 1));
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(2))));
  RequireStatus(
      top_n.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 900U, .fill = std::byte{0x22}})));

  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidate(Key(1))));
  EXPECT_EQ(0U, top_n.record_count());
  environment.vfs().FailPathlessWriteAfter(0U, ErrorCode::Io);
  const Status failed =
      top_n.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U, .fill = std::byte{0x11}}));
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(top_n.valid());
  EXPECT_TRUE(environment.storage().failed());

  const auto sibling_result = sibling.CheckCandidate(Key(3));
  ASSERT_FALSE(sibling_result.has_value());
  EXPECT_EQ(ErrorCode::Misuse, sibling_result.error().code());
  EXPECT_FALSE(sibling.valid());

  // Also verify inline TryFastRejectFirstKey declines rejection once statement storage is poisoned.
  FileTopNEnvironment poison_env{ByteCount{4096}};
  RecordSorterDescriptor heap_desc = Descriptor();
  heap_desc.prefer_in_memory_heap = true;
  BoundedTopN heap_sibling = TakeValue(poison_env.storage().CreateTopN(heap_desc, 1));
  EXPECT_EQ(
      TopNCheckResult::Accepted,
      TakeValue(heap_sibling.CheckCandidateValues(std::array<SqlValue, 1>{SqlValue::Integer(5)})));
  RequireStatus(heap_sibling.Insert(Row(5, 1)));
  EXPECT_TRUE(heap_sibling.TryFastRejectFirstKey(SqlValue::Integer(10)));

  BoundedTopN failing = TakeValue(poison_env.storage().CreateTopN(Descriptor(), 1));
  poison_env.vfs().FailPathlessWriteAfter(0U, ErrorCode::Io);
  EXPECT_EQ(TopNCheckResult::Accepted, TakeValue(failing.CheckCandidate(Key(2))));
  const Status poisoned = failing.Insert(
      BlobRow(BlobRowSpec{.key = 2, .payload_size = 5000U, .fill = std::byte{0x33}}));
  ASSERT_FALSE(poisoned.has_value());
  EXPECT_TRUE(poison_env.storage().failed());
  EXPECT_FALSE(heap_sibling.TryFastRejectFirstKey(SqlValue::Integer(10)));
}

TEST(BoundedTopN, MultiColumnNumericFastPathRealIntTiesNullsAndInPlaceReuse) {
  TopNEnvironment environment;
  RecordSorterDescriptor desc;
  desc.field_count = 3;
  desc.key_field_count = 2;
  desc.key_columns = {
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  desc.prefer_in_memory_heap = true;

  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(desc, 4));
  const auto push = [&](const SqlValue& k0, std::int64_t k1, std::string_view tag) {
    const std::array<SqlValue, 2> key_vals = {k0.Clone(), SqlValue::Integer(k1)};
    const TopNCheckResult check = TakeValue(top_n.CheckCandidateValues(key_vals));
    if (check == TopNCheckResult::Accepted) {
      const std::array<SqlValue, 3> row_vals = {k0.Clone(), SqlValue::Integer(k1),
                                                SqlValue::Text(std::string{tag})};
      RequireStatus(top_n.Insert(TakeValue(EncodeRecord(row_vals))));
    }
  };

  // Mix integers, reals (including exact int==real ties like 5 and 5.0), NULLs, and varying sizes
  // so both in-place overwrite and resized root replacement execute cleanly.
  push(SqlValue{}, 1, "null_a");
  push(SqlValue::Integer(2), 10, "i2");
  push(SqlValue::Real(3.5), 20, "r35_small");
  push(SqlValue::Real(5.0), 30, "r50_tie30");
  push(SqlValue::Integer(5), 10, "i5_tie10_longer_payload_text");
  push(SqlValue::Real(5.5), 5, "r55");
  push(SqlValue::Integer(1), 1, "i1_rejected");
  push(SqlValue::Real(4.25), 9, "r425_rejected");
  push(SqlValue::Integer(7), 2, "i7");
  push(SqlValue::Real(5.0), 20, "r50_tie20");
  // (5, 10) beats (5.0, 20) on k1 ASC and evicts it; then a third (5, 10) ties worst and is
  // rejected so earlier sequence numbers win.
  push(SqlValue::Integer(5), 10, "i5_tie10_second");
  push(SqlValue::Integer(5), 10, "i5_tie10_third_rejected");

  ASSERT_EQ(4U, top_n.record_count());
  RequireStatus(top_n.Rewind());

  const std::array<std::string_view, 4> expected_tags = {
      "i7",
      "r55",
      "i5_tie10_longer_payload_text",
      "i5_tie10_second",
  };
  for (std::size_t idx = 0U; idx < expected_tags.size(); ++idx) {
    const RecordView rec = TakeValue(top_n.current_record());
    const auto field = rec.field(2);
    ASSERT_TRUE(field.has_value());
    ASSERT_TRUE(field->text_value().has_value());
    EXPECT_EQ(expected_tags[idx], field->text_value()->bytes()) << "idx=" << idx;
    const bool has_next = TakeValue(top_n.Next());
    EXPECT_EQ(idx + 1U < expected_tags.size(), has_next);
  }
}

TEST(BoundedTopN, InlineFastRejectThresholdTracksHeapStateMovesResetAndClose) {
  TopNEnvironment environment;
  RecordSorterDescriptor desc;
  desc.field_count = 2;
  desc.key_field_count = 1;
  desc.prefer_in_memory_heap = true;
  desc.key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                                       IndexNullPlacement::Last}};
  BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(desc, 2));

  // Not yet full -> never fast-rejects.
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Real(-1000.0)));
  EXPECT_EQ(TopNCheckResult::Accepted,
            TakeValue(top_n.CheckCandidateValues(std::array<SqlValue, 1>{SqlValue::Real(10.5)})));
  RequireStatus(
      top_n.Insert(Encode(std::array<SqlValue, 2>{SqlValue::Real(10.5), SqlValue::Integer(1)})));
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Real(1.0)));

  EXPECT_EQ(TopNCheckResult::Accepted,
            TakeValue(top_n.CheckCandidateValues(std::array<SqlValue, 1>{SqlValue::Real(20.5)})));
  RequireStatus(
      top_n.Insert(Encode(std::array<SqlValue, 2>{SqlValue::Real(20.5), SqlValue::Integer(2)})));

  // Full heap (worst = 10.5 DESC, single-key): <= 10.5 rejects; > 10.5, Integer, NaN, NULL do not.
  EXPECT_TRUE(top_n.TryFastRejectFirstKey(SqlValue::Real(10.0)));
  EXPECT_TRUE(top_n.TryFastRejectFirstKey(SqlValue::Real(10.5)));
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Real(10.6)));
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Integer(5)));
  EXPECT_FALSE(
      top_n.TryFastRejectFirstKey(SqlValue::Real(std::numeric_limits<double>::quiet_NaN())));
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue{}));

  // Move keeps threshold pointer valid on target and cleared on moved-from object.
  BoundedTopN moved{std::move(top_n)};
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Real(1.0)));
  EXPECT_TRUE(moved.TryFastRejectFirstKey(SqlValue::Real(10.0)));

  // CandidatePending clears threshold until Insert completes.
  EXPECT_EQ(TopNCheckResult::Accepted,
            TakeValue(moved.CheckCandidateValues(std::array<SqlValue, 1>{SqlValue::Real(30.5)})));
  EXPECT_FALSE(moved.TryFastRejectFirstKey(SqlValue::Real(1.0)));
  RequireStatus(
      moved.Insert(Encode(std::array<SqlValue, 2>{SqlValue::Real(30.5), SqlValue::Integer(3)})));
  EXPECT_TRUE(moved.TryFastRejectFirstKey(SqlValue::Real(20.5)));
  EXPECT_FALSE(moved.TryFastRejectFirstKey(SqlValue::Real(21.0)));

  // Rewind, Reset, and Close all clear fast threshold cleanly.
  RequireStatus(moved.Rewind());
  EXPECT_FALSE(moved.TryFastRejectFirstKey(SqlValue::Real(1.0)));
  RequireStatus(moved.Reset());
  EXPECT_FALSE(moved.TryFastRejectFirstKey(SqlValue::Real(1.0)));
  moved.Close();
  EXPECT_FALSE(moved.TryFastRejectFirstKey(SqlValue::Real(1.0)));
}

TEST(BoundedTopN, InlineFastRejectThresholdSupportsTextBinaryAndBlobAndDeclinesNoCase) {
  // 1. TEXT BINARY ASC multi-key: strict > rejects; == defers to tie-breaker key 1; < accepts.
  {
    TopNEnvironment environment;
    RecordSorterDescriptor desc;
    desc.field_count = 2;
    desc.key_field_count = 2;
    desc.prefer_in_memory_heap = true;
    desc.key_columns = {
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(desc, 2));
    for (const auto& [txt, id] : std::array<std::pair<std::string_view, std::int64_t>, 3>{
             {{"category-00000020", 20}, {"category-00000010", 10}, {"category-00000005", 5}}}) {
      const std::array<SqlValue, 2> key{SqlValue::Text(std::string{txt}), SqlValue::Integer(id)};
      if (TakeValue(top_n.CheckCandidateValues(key)) == TopNCheckResult::Accepted) {
        RequireStatus(top_n.Insert(Encode(key)));
      }
    }
    // Heap holds ("category-00000005", 5) and ("category-00000010", 10); worst is "...0010".
    EXPECT_TRUE(top_n.TryFastRejectFirstKey(SqlValue::Text("category-00000011")));
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Text("category-00000010")));  // multi-key
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Text("category-00000009")));
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Integer(1)));
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue{}));

    // Tie on key0 with smaller key1 must be accepted and evict ("...0010", 10).
    const std::array<SqlValue, 2> tie{SqlValue::Text("category-00000010"), SqlValue::Integer(3)};
    ASSERT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidateValues(tie)));
    RequireStatus(top_n.Insert(Encode(tie)));
    RequireStatus(top_n.Rewind());
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Text("zzzz")));
    EXPECT_EQ("category-00000005",
              TakeValue(TakeValue(top_n.current_record()).field(0)).text_value()->bytes());
    ASSERT_TRUE(TakeValue(top_n.Next()));
    EXPECT_EQ("category-00000010",
              TakeValue(TakeValue(top_n.current_record()).field(0)).text_value()->bytes());
    EXPECT_EQ(3, TakeValue(TakeValue(top_n.current_record()).field(1)).integer_value());
    EXPECT_FALSE(TakeValue(top_n.Next()));
  }

  // 2. Non-BINARY (NOCASE) TEXT must NOT activate Binary fast threshold.
  {
    TopNEnvironment environment;
    RecordSorterDescriptor desc;
    desc.field_count = 1;
    desc.key_field_count = 1;
    desc.prefer_in_memory_heap = true;
    desc.key_columns = {IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Ascending,
                                         IndexNullPlacement::First}};
    BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(desc, 1));
    const std::array<SqlValue, 1> k{SqlValue::Text("middle")};
    ASSERT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidateValues(k)));
    RequireStatus(top_n.Insert(Encode(k)));
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(SqlValue::Text("zzzz")));
    // Uppercase 'ALPHA' is < "middle" under NOCASE even though 'A' < 'm' in ASCII; 'BRAVO' too.
    const std::array<SqlValue, 1> k2{SqlValue::Text("BRAVO")};
    ASSERT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidateValues(k2)));
    RequireStatus(top_n.Insert(Encode(k2)));
    RequireStatus(top_n.Rewind());
    EXPECT_EQ("BRAVO", TakeValue(TakeValue(top_n.current_record()).field(0)).text_value()->bytes());
  }

  // 3. BLOB DESC single-key fast reject threshold.
  {
    TopNEnvironment environment;
    RecordSorterDescriptor desc;
    desc.field_count = 1;
    desc.key_field_count = 1;
    desc.prefer_in_memory_heap = true;
    desc.key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                                         IndexNullPlacement::Last}};
    BoundedTopN top_n = TakeValue(environment.storage().CreateTopN(desc, 1));
    const auto make_blob = [](std::uint8_t b0) {
      return SqlValue::Blob(
          ByteBuffer::CopyOf(std::array<std::byte, 2>{std::byte{b0}, std::byte{1}}));
    };
    const std::array<SqlValue, 1> k{make_blob(0x80U)};
    ASSERT_EQ(TopNCheckResult::Accepted, TakeValue(top_n.CheckCandidateValues(k)));
    RequireStatus(top_n.Insert(Encode(k)));
    EXPECT_TRUE(top_n.TryFastRejectFirstKey(make_blob(0x7FU)));
    EXPECT_TRUE(top_n.TryFastRejectFirstKey(make_blob(0x80U)));
    EXPECT_FALSE(top_n.TryFastRejectFirstKey(make_blob(0x81U)));
  }
}

}  // namespace
}  // namespace modern_sqlite
