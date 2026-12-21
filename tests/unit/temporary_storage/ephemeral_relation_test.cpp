#include <gtest/gtest.h>

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "src/runtime/sql_value_access.hpp"
#include "src/storage/btree/writer_internal.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<EphemeralRelation>);
static_assert(std::is_nothrow_move_constructible_v<EphemeralRelation>);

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

class RelationEnvironment final {
 public:
  explicit RelationEnvironment(TemporaryStoreMode mode,
                               std::optional<ByteCount> memory_threshold = std::nullopt)
      : pager_(TakeValue(
            Pager::Open(vfs_, test::kWritePagerInputPath,
                        PagerOptions{
                            .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                            .cache_capacity_pages = 1,
                        }))),
        factory_(TakeValue(
            TemporaryStorageFactory::Create(vfs_, *pager_,
                                            TemporaryStorageOptions{
                                                .mode = mode,
                                                .sorter_memory_threshold = memory_threshold,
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

[[nodiscard]] EphemeralRelationDescriptor Descriptor() {
  return EphemeralRelationDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation()},
          },
  };
}

[[nodiscard]] EphemeralRelationDescriptor LookupDescriptor() {
  EphemeralRelationDescriptor descriptor = Descriptor();
  descriptor.key_field_count = descriptor.field_count;
  descriptor.key_columns.emplace_back(BinaryCollation());
  descriptor.purpose = EphemeralRelationPurpose::Lookup;
  return descriptor;
}

[[nodiscard]] EphemeralRelationDescriptor ReusableDescriptor(bool track_nulls = true) {
  return EphemeralRelationDescriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation()}},
      .purpose = EphemeralRelationPurpose::ReusableMembership,
      .track_nulls = track_nulls,
  };
}

[[nodiscard]] ByteBuffer Encode(std::span<const SqlValue> values) {
  return TakeValue(EncodeRecord(values));
}

[[nodiscard]] ByteBuffer IntegerKey(std::int64_t key) {
  const std::array<SqlValue, 1> values{SqlValue::Integer(key)};
  return Encode(values);
}

[[nodiscard]] ByteBuffer RealKey(double key) {
  const std::array<SqlValue, 1> values{SqlValue::Real(key)};
  return Encode(values);
}

[[nodiscard]] ByteBuffer IntegerRow(std::int64_t key, std::int64_t payload) {
  const std::array<SqlValue, 2> values{
      SqlValue::Integer(key),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer RealRow(double key, std::int64_t payload) {
  const std::array<SqlValue, 2> values{
      SqlValue::Real(key),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer ValueKey(SqlValue key) {
  std::array<SqlValue, 1> values{std::move(key)};
  return Encode(values);
}

[[nodiscard]] ByteBuffer ValueRow(SqlValue key, std::int64_t payload) {
  std::array<SqlValue, 2> values{
      std::move(key),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

struct BlobRowSpec {
  std::int64_t key;
  std::size_t payload_size;
};

[[nodiscard]] ByteBuffer BlobRow(BlobRowSpec spec) {
  ByteBuffer payload{ByteCount{spec.payload_size}};
  std::ranges::fill(payload.mutable_view(),
                    static_cast<std::byte>(static_cast<std::uint8_t>(spec.key)));
  std::array<SqlValue, 2> values{
      SqlValue::Integer(spec.key),
      SqlValue::Blob(std::move(payload)),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer TextBlobRow(std::string key, std::size_t payload_size) {
  ByteBuffer payload{ByteCount{payload_size}};
  std::ranges::fill(payload.mutable_view(), std::byte{0x5a});
  std::array<SqlValue, 2> values{
      SqlValue::Text(std::move(key)),
      SqlValue::Blob(std::move(payload)),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer MultiKey(std::optional<std::string_view> text, std::int64_t number) {
  const std::array<SqlValue, 2> values{
      text.has_value() ? SqlValue::Text(std::string{*text}) : SqlValue{},
      SqlValue::Integer(number),
  };
  return Encode(values);
}

[[nodiscard]] ByteBuffer MultiRow(std::optional<std::string_view> text, std::int64_t number,
                                  std::int64_t payload) {
  const std::array<SqlValue, 3> values{
      text.has_value() ? SqlValue::Text(std::string{*text}) : SqlValue{},
      SqlValue::Integer(number),
      SqlValue::Integer(payload),
  };
  return Encode(values);
}

[[nodiscard]] SqlValue Field(const RecordView& record, std::size_t index) {
  return TakeValue(record.field(index)).ToOwned();
}

TEST(EphemeralRelationApi, PublishesMoveOnlyLifecycleAndInsertResults) {
  EXPECT_EQ("writing", EphemeralRelationStateName(EphemeralRelationState::Writing));
  EXPECT_EQ("positioned", EphemeralRelationStateName(EphemeralRelationState::Positioned));
  EXPECT_EQ("exhausted", EphemeralRelationStateName(EphemeralRelationState::Exhausted));
  EXPECT_EQ("closed", EphemeralRelationStateName(EphemeralRelationState::Closed));
  EXPECT_EQ("unknown",
            EphemeralRelationStateName(static_cast<EphemeralRelationState>(255)));  // NOLINT

  RelationEnvironment environment{TemporaryStoreMode::Memory};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_TRUE(relation.valid());
  EXPECT_EQ(EphemeralRelationState::Writing, relation.state());
  EXPECT_EQ(0U, relation.record_count());
  EXPECT_FALSE(relation.file_backed());

  EphemeralRelation moved = std::move(relation);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(relation.valid());
  EXPECT_EQ(EphemeralRelationState::Closed, relation.state());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  moved.Close();
  EXPECT_FALSE(moved.valid());
}

TEST(EphemeralRelationApi, SealsAReusableMembershipSetWithoutDrainingIt) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    RelationEnvironment environment{mode};
    auto relation = environment.storage().CreateEphemeralRelation(ReusableDescriptor());
    ASSERT_TRUE(relation.has_value()) << relation.error().ToString();
    ASSERT_TRUE(relation->Insert(IntegerKey(3), EphemeralInsertMode::KeepExisting).has_value());
    ASSERT_TRUE(relation->SealForLookup().has_value());
    EXPECT_EQ(EphemeralRelationState::LookupReady, relation->state());
    EXPECT_EQ(1U, relation->record_count());
    EXPECT_FALSE(relation->current_record().has_value());
    EXPECT_FALSE(relation->Insert(IntegerKey(4), EphemeralInsertMode::KeepExisting).has_value());
    EXPECT_FALSE(relation->Rewind().has_value());
    EXPECT_FALSE(relation->Reset().has_value());
    EXPECT_FALSE(relation->SealForLookup().has_value());
  }
}

TEST(EphemeralRelationApi, ProbesSealedMembershipWithBorrowedKeysAndCachedNullPresence) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    RelationEnvironment environment{mode};
    auto relation = TakeValue(environment.storage().CreateEphemeralRelation(ReusableDescriptor()));
    const std::array<SqlValue, 1> found{SqlValue::Real(3.0)};
    const std::array<SqlValue, 1> absent{SqlValue::Integer(2)};
    const std::array<SqlValue, 1> null_key{SqlValue{}};
    EXPECT_FALSE(relation.Contains(found).has_value());
    EXPECT_FALSE(relation.HasNullKey().has_value());
    EXPECT_FALSE(relation.Rewind().has_value());
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(IntegerKey(3), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(relation.Insert(RealKey(3.0), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(Encode(null_key), EphemeralInsertMode::KeepExisting)));
    RequireStatus(relation.SealForLookup());
    ASSERT_TRUE(TakeValue(relation.HasNullKey()));
    for (std::size_t repetition = 0; repetition < 8U; ++repetition) {
      EXPECT_TRUE(TakeValue(relation.Contains(found)));
      EXPECT_FALSE(TakeValue(relation.Contains(absent)));
      EXPECT_TRUE(TakeValue(relation.Contains(null_key)));
    }
    EXPECT_EQ(2U, relation.record_count());
    EXPECT_EQ(EphemeralRelationState::LookupReady, relation.state());
    EXPECT_FALSE(relation.Contains(std::span<const SqlValue>{}).has_value());
    EXPECT_FALSE(relation.SeekPrefix(found).has_value());
    EXPECT_FALSE(relation.current_record().has_value());
    EXPECT_FALSE(relation.Erase(IntegerKey(3).view()).has_value());
    relation.Close();
    EXPECT_FALSE(relation.HasNullKey().has_value());
  }
}

TEST(EphemeralRelationApi, KeepsEmptyReusableMembershipPhysicallyLazy) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    RelationEnvironment environment{mode};
    auto relation = TakeValue(environment.storage().CreateEphemeralRelation(ReusableDescriptor()));
    RequireStatus(relation.SealForLookup());
    const std::array<SqlValue, 1> key{SqlValue::Integer(3)};
    EXPECT_FALSE(TakeValue(relation.Contains(key)));
    EXPECT_FALSE(TakeValue(relation.HasNullKey()));
    EXPECT_EQ(0U, environment.storage().relation_cache_page_count());
    EXPECT_EQ(0U, environment.storage().live_file_count());
    EXPECT_FALSE(environment.vfs().pathless_file_present());
  }
}

TEST(EphemeralRelationApi, OmitsNullTrackingWhenTheConsumerDoesNotDistinguishUnknown) {
  RelationEnvironment environment{TemporaryStoreMode::Memory};
  auto relation =
      TakeValue(environment.storage().CreateEphemeralRelation(ReusableDescriptor(false)));
  RequireStatus(relation.SealForLookup());
  EXPECT_FALSE(relation.HasNullKey().has_value());
  const std::array<SqlValue, 1> key{SqlValue{}};
  EXPECT_FALSE(TakeValue(relation.Contains(key)));
}

TEST(EphemeralRelationApi, ReusesCanonicalCollationAndOverflowKeysForSealedMembership) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    RelationEnvironment environment{mode};
    auto descriptor = ReusableDescriptor();
    descriptor.key_columns = {IndexColumnOrder{NoCaseCollation()}};
    auto relation = TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
    const std::string large_key(4096U, 'A');
    ASSERT_TRUE(
        relation.Insert(ValueKey(SqlValue::Text(large_key)), EphemeralInsertMode::KeepExisting)
            .has_value());
    RequireStatus(relation.SealForLookup());
    EXPECT_FALSE(TakeValue(relation.HasNullKey()));
    const std::array<SqlValue, 1> key{SqlValue::Text(std::string(large_key.size(), 'a'))};
    EXPECT_TRUE(TakeValue(relation.Contains(key)));
    EXPECT_EQ(ByteCount{0}, relation.memory_usage());
    EXPECT_FALSE(relation.current_record().has_value());
  }
}

TEST(EphemeralRelationApi, RejectsInvalidReusableMembershipAndNullTrackingDescriptors) {
  RelationEnvironment environment{TemporaryStoreMode::Memory};
  auto descriptor = Descriptor();
  descriptor.track_nulls = true;
  EXPECT_FALSE(environment.storage().CreateEphemeralRelation(descriptor).has_value());
  descriptor = ReusableDescriptor();
  descriptor.field_count = 2;
  EXPECT_FALSE(environment.storage().CreateEphemeralRelation(descriptor).has_value());
  descriptor = ReusableDescriptor();
  descriptor.key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending}};
  EXPECT_FALSE(environment.storage().CreateEphemeralRelation(descriptor).has_value());
  descriptor = ReusableDescriptor();
  descriptor.key_columns = {
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last}};
  EXPECT_FALSE(environment.storage().CreateEphemeralRelation(descriptor).has_value());
}

TEST(EphemeralRelationApi, PoisonsSharedStorageOnReusableSealingOrBorrowedProbeIoFailure) {
  constexpr std::size_t kKeyBytes = 900;
  constexpr std::size_t kKeyCount = 24;
  for (const bool after_seal : {false, true}) {
    SCOPED_TRACE(after_seal);
    RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1024}};
    auto relation = TakeValue(environment.storage().CreateEphemeralRelation(ReusableDescriptor()));
    auto sibling = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
    for (std::size_t index = 0; index < kKeyCount; ++index) {
      const auto inserted = relation.Insert(
          ValueKey(SqlValue::Text(std::string(kKeyBytes, 'x') + std::to_string(index))),
          EphemeralInsertMode::KeepExisting);
      ASSERT_TRUE(inserted.has_value()) << inserted.error().ToString();
    }
    if (after_seal) {
      RequireStatus(relation.SealForLookup());
    }
    environment.vfs().FailPathlessReadAfter(0, ErrorCode::Io);
    if (after_seal) {
      const std::array<SqlValue, 1> key{
          SqlValue::Text(std::string(kKeyBytes, 'x') + std::to_string(kKeyCount - 1U))};
      const auto failed = relation.Contains(key);
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Io, failed.error().code());
    } else {
      const auto failed = relation.SealForLookup();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(ErrorCode::Io, failed.error().code());
    }
    EXPECT_FALSE(relation.valid());
    EXPECT_TRUE(environment.storage().failed());
    EXPECT_FALSE(sibling.Contains(IntegerKey(1).view()).has_value());
    EXPECT_FALSE(sibling.valid());
    environment.ResetStorage();
    EXPECT_FALSE(environment.vfs().pathless_file_present());
  }
}

TEST(EphemeralRelationApi, KeepsBorrowedStatementStateStableAcrossStorageMove) {
  test::WritePagerFixedVfs vfs;
  const std::unique_ptr<Pager> pager =
      TakeValue(Pager::Open(vfs, test::kWritePagerInputPath,
                            PagerOptions{
                                .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                                .cache_capacity_pages = 1,
                            }));
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{128},
                                                }));
  StatementTemporaryStorage storage = TakeValue(factory.CreateStatementStorage());
  EphemeralRelation relation = TakeValue(storage.CreateEphemeralRelation(Descriptor()));
  const StatementTemporaryStorage moved{std::move(storage)};
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(storage.valid());

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(relation.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}),
                                      EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(relation.file_backed());
  EXPECT_EQ(1U, moved.live_file_count());
  relation.Close();
}

TEST(EphemeralRelation, UsesThresholdBoundedMemoryBtreeWithoutOpeningAFile) {
  RelationEnvironment environment{TemporaryStoreMode::Memory, ByteCount{4096}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EphemeralRelation second = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(IntegerRow(2, 20), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(IntegerRow(1, 10), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(IntegerRow(3, 30), EphemeralInsertMode::KeepExisting)));

  EXPECT_FALSE(first.file_backed());
  EXPECT_FALSE(second.file_backed());
  EXPECT_EQ(0U, environment.vfs().pathless_open_count());
  EXPECT_EQ(0U, environment.storage().live_file_count());
  EXPECT_EQ(8U, environment.storage().relation_cache_capacity_pages());
  EXPECT_GE(environment.storage().relation_cache_page_count(), 3U);
  EXPECT_GE(environment.storage().relation_cache_allocated_pages(), 3U);

  RequireStatus(first.Rewind());
  EXPECT_EQ(1, Field(TakeValue(first.current_record()), 0).integer_value());
  EXPECT_TRUE(TakeValue(first.Next()));
  EXPECT_EQ(2, Field(TakeValue(first.current_record()), 0).integer_value());
  EXPECT_FALSE(TakeValue(first.Next()));
  EXPECT_TRUE(TakeValue(second.Contains(IntegerKey(3).view())));
}

TEST(EphemeralRelation, MemoryBtreeRequiresDatabaseAndRootPages) {
  RelationEnvironment below{TemporaryStoreMode::Memory, ByteCount{test::kWritePagerPageSize}};
  EphemeralRelation rejected = TakeValue(below.storage().CreateEphemeralRelation(Descriptor()));
  const auto failed = rejected.Insert(IntegerRow(1, 10), EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());
  EXPECT_FALSE(rejected.valid());
  EXPECT_TRUE(below.storage().failed());
  EXPECT_EQ(1U, below.storage().relation_cache_capacity_pages());
  EXPECT_EQ(0U, below.vfs().pathless_open_count());

  RelationEnvironment exact{TemporaryStoreMode::Memory, ByteCount{2U * test::kWritePagerPageSize}};
  EphemeralRelation accepted = TakeValue(exact.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(accepted.Insert(IntegerRow(1, 10), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(2U, exact.storage().relation_cache_capacity_pages());
  EXPECT_EQ(2U, exact.storage().relation_cache_page_count());
  EXPECT_EQ(0U, exact.vfs().pathless_open_count());
}

TEST(EphemeralRelation, UsesOneComparisonSearchForEncodedUpsertInBothBackends) {
  class CountingNoCase final : public Collation {
   public:
    [[nodiscard]] std::string_view name() const noexcept override { return "counting-nocase"; }
    [[nodiscard]] std::weak_ordering Compare(Utf8View left,
                                             Utf8View right) const noexcept override {
      ++comparisons;
      return NoCaseCollation().Compare(left, right);
    }
    mutable std::size_t comparisons = 0;
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    CountingNoCase collation;
    RelationEnvironment environment{mode};
    EphemeralRelationDescriptor descriptor = Descriptor();
    descriptor.key_columns = {IndexColumnOrder{collation}};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("Alpha"), 1),
                                        EphemeralInsertMode::KeepExisting)));

    collation.comparisons = 0;
    EXPECT_EQ(EphemeralInsertResult::Replaced,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("ALPHA"), 2),
                                        EphemeralInsertMode::ReplaceExisting)));
    EXPECT_EQ(1U, collation.comparisons);
    EXPECT_EQ(1U, relation.record_count());

    collation.comparisons = 0;
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("beta"), 3),
                                        EphemeralInsertMode::ReplaceExisting)));
    EXPECT_EQ(1U, collation.comparisons);
    EXPECT_EQ(2U, relation.record_count());

    RequireStatus(relation.Rewind());
    const RecordView current = TakeValue(relation.current_record());
    const SqlValue key = Field(current, 0);
    const std::optional<Utf8View> text = key.text_value();
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ("ALPHA", text->bytes());
    EXPECT_EQ(2, Field(current, 1).integer_value());
    EXPECT_TRUE(TakeValue(relation.Next()));
    EXPECT_EQ(3, Field(TakeValue(relation.current_record()), 1).integer_value());
    EXPECT_FALSE(TakeValue(relation.Next()));

    EphemeralRelation kept = TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(kept.Insert(ValueRow(SqlValue::Text("Alpha"), 1),
                                    EphemeralInsertMode::KeepExisting)));
    collation.comparisons = 0;
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(kept.Insert(ValueRow(SqlValue::Text("ALPHA"), 2),
                                    EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(1U, collation.comparisons);
    EXPECT_EQ(1U, kept.record_count());
    collation.comparisons = 0;
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(kept.Insert(ValueRow(SqlValue::Text("beta"), 3),
                                    EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(1U, collation.comparisons);
    EXPECT_EQ(2U, kept.record_count());
    RequireStatus(kept.Rewind());
    const RecordView first_kept = TakeValue(kept.current_record());
    const SqlValue kept_key = Field(first_kept, 0);
    const std::optional<Utf8View> kept_text = kept_key.text_value();
    ASSERT_TRUE(kept_text.has_value());
    EXPECT_EQ("Alpha", kept_text->bytes());
    EXPECT_EQ(1, Field(first_kept, 1).integer_value());
    EXPECT_TRUE(TakeValue(kept.Next()));
    EXPECT_EQ(3, Field(TakeValue(kept.current_record()), 1).integer_value());
    EXPECT_FALSE(TakeValue(kept.Next()));
  }
}

TEST(EphemeralRelation, KeepsReplacesFindsErasesAndIteratesInBothBackends) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{
        mode, mode == TemporaryStoreMode::File ? std::optional{ByteCount{64}} : std::nullopt};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
    EXPECT_FALSE(relation.file_backed());
    EXPECT_FALSE(environment.vfs().pathless_file_present());

    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(IntegerRow(2, 20), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(relation.Insert(RealRow(2.0, 21), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Replaced,
              TakeValue(relation.Insert(RealRow(2.0, 22), EphemeralInsertMode::ReplaceExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(IntegerRow(1, 10), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(IntegerRow(3, 30), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(mode == TemporaryStoreMode::File, relation.file_backed());
    EXPECT_EQ(mode == TemporaryStoreMode::File, environment.vfs().pathless_file_present());
    EXPECT_EQ(3U, relation.record_count());

    EXPECT_TRUE(TakeValue(relation.Contains(IntegerKey(1).view())));
    EXPECT_TRUE(TakeValue(relation.Contains(RealKey(2.0).view())));
    EXPECT_FALSE(TakeValue(relation.Contains(IntegerKey(4).view())));
    EXPECT_TRUE(TakeValue(relation.Erase(IntegerKey(1).view())));
    EXPECT_FALSE(TakeValue(relation.Erase(IntegerKey(1).view())));
    EXPECT_EQ(2U, relation.record_count());

    RequireStatus(relation.Rewind());
    ASSERT_EQ(EphemeralRelationState::Positioned, relation.state());
    RecordView current = TakeValue(relation.current_record());
    EXPECT_EQ(SqlValueType::Real, Field(current, 0).type());
    EXPECT_EQ(2.0, Field(current, 0).real_value());
    EXPECT_EQ(22, Field(current, 1).integer_value());
    EXPECT_TRUE(TakeValue(relation.Next()));
    current = TakeValue(relation.current_record());
    EXPECT_EQ(3, Field(current, 0).integer_value());
    EXPECT_EQ(30, Field(current, 1).integer_value());
    EXPECT_FALSE(TakeValue(relation.Next()));
    EXPECT_EQ(EphemeralRelationState::Exhausted, relation.state());

    EXPECT_FALSE(relation.Insert(IntegerRow(4, 40), EphemeralInsertMode::KeepExisting).has_value());
    EXPECT_FALSE(relation.Contains(IntegerKey(2).view()).has_value());
    EXPECT_FALSE(relation.Erase(IntegerKey(2).view()).has_value());
    EXPECT_TRUE(relation.valid());
    RequireStatus(relation.Reset());
    EXPECT_EQ(EphemeralRelationState::Writing, relation.state());
    EXPECT_EQ(0U, relation.record_count());
    EXPECT_EQ(mode == TemporaryStoreMode::File, environment.vfs().pathless_file_present());
    RequireStatus(relation.Rewind());
    EXPECT_EQ(EphemeralRelationState::Exhausted, relation.state());

    relation.Close();
    EXPECT_EQ(mode == TemporaryStoreMode::File, environment.vfs().pathless_file_present());
    environment.ResetStorage();
    EXPECT_FALSE(environment.vfs().pathless_file_present());
  }
}

TEST(EphemeralRelation, PreservesPositionedRowsWhileAnotherSharedRootIsBuilt) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EphemeralRelation second = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  ASSERT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(IntegerRow(1, 10), EphemeralInsertMode::KeepExisting)));
  RequireStatus(first.Rewind());
  const RecordView current = TakeValue(first.current_record());
  ASSERT_EQ(10, Field(current, 1).integer_value());
  ASSERT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(IntegerRow(2, 20), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(10, Field(current, 1).integer_value());
  EXPECT_EQ(10, Field(TakeValue(first.current_record()), 1).integer_value());
  EXPECT_FALSE(TakeValue(first.Next()));
  EXPECT_EQ(1U, environment.storage().live_file_count());
}

TEST(EphemeralRelation, ReprobesTheFirstEquivalentPrefixInBothBackends) {
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{mode, ByteCount{4096}};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(LookupDescriptor()));
    const std::array<SqlValue, 1> first_key{SqlValue::Integer(1)};
    EXPECT_FALSE(relation.SeekPrefix(first_key).has_value());
    RequireStatus(relation.ClearPosition());
    EXPECT_EQ(EphemeralRelationState::Writing, relation.state());
    for (const auto& [key, payload] :
         {std::pair{1, 20}, std::pair{2, 30}, std::pair{1, 10}, std::pair{1, 15}}) {
      EXPECT_EQ(
          EphemeralInsertResult::Inserted,
          TakeValue(relation.Insert(IntegerRow(key, payload), EphemeralInsertMode::KeepExisting)));
    }
    EXPECT_EQ(mode == TemporaryStoreMode::File, relation.file_backed());
    EXPECT_FALSE(relation.Rewind().has_value());
    RequireStatus(relation.SealForLookup());
    EXPECT_EQ(EphemeralRelationState::LookupReady, relation.state());
    EXPECT_FALSE(relation.current_record().has_value());
    EXPECT_FALSE(relation.Contains(IntegerKey(1).view()).has_value());
    EXPECT_FALSE(relation.Insert(IntegerRow(3, 40), EphemeralInsertMode::KeepExisting).has_value());
    ASSERT_TRUE(TakeValue(relation.SeekPrefix(first_key)));
    EXPECT_EQ(EphemeralRelationState::LookupPositioned, relation.state());
    EXPECT_EQ(10, Field(TakeValue(relation.current_record()), 1).integer_value());
    ASSERT_TRUE(TakeValue(relation.NextPrefix(first_key)));
    EXPECT_EQ(15, Field(TakeValue(relation.current_record()), 1).integer_value());
    ASSERT_TRUE(TakeValue(relation.NextPrefix(first_key)));
    EXPECT_EQ(20, Field(TakeValue(relation.current_record()), 1).integer_value());
    EXPECT_FALSE(TakeValue(relation.NextPrefix(first_key)));
    EXPECT_EQ(EphemeralRelationState::LookupReady, relation.state());
    EXPECT_FALSE(relation.current_record().has_value());
    const std::array<SqlValue, 1> missing{SqlValue::Integer(0)};
    EXPECT_FALSE(TakeValue(relation.SeekPrefix(missing)));
    const std::array<SqlValue, 2> complete{SqlValue::Integer(1), SqlValue::Integer(20)};
    ASSERT_TRUE(TakeValue(relation.SeekPrefix(complete)));
    EXPECT_EQ(20, Field(TakeValue(relation.current_record()), 1).integer_value());
    EXPECT_FALSE(TakeValue(relation.NextPrefix(complete)));
    ASSERT_TRUE(TakeValue(relation.SeekPrefix(first_key)));
    RequireStatus(relation.ClearPosition());
    EXPECT_EQ(EphemeralRelationState::LookupReady, relation.state());
    RequireStatus(relation.Reset());
    EXPECT_EQ(EphemeralRelationState::Writing, relation.state());
    EXPECT_EQ(0U, relation.record_count());
    RequireStatus(relation.SealForLookup());
    EXPECT_FALSE(TakeValue(relation.SeekPrefix(first_key)));
  }
}

TEST(EphemeralRelation, BuildsLookupRecordsDirectlyInTheSharedFileArena) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{4096}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(LookupDescriptor()));
  EXPECT_FALSE(relation.file_backed());
  EXPECT_EQ(0U, environment.storage().live_file_count());
  for (std::int64_t key = 32; key != 0; --key) {
    ASSERT_EQ(
        EphemeralInsertResult::Inserted,
        TakeValue(relation.Insert(IntegerRow(key, key * 10), EphemeralInsertMode::KeepExisting)));
    EXPECT_TRUE(relation.file_backed());
    EXPECT_EQ(ByteCount{0}, relation.memory_usage());
  }
  EXPECT_EQ(ByteCount{0}, environment.storage().peak_retained_bytes());
  EXPECT_EQ(1U, environment.storage().live_file_count());
  RequireStatus(relation.SealForLookup());
  const std::array<SqlValue, 1> key{SqlValue::Integer(17)};
  ASSERT_TRUE(TakeValue(relation.SeekPrefix(key)));
  EXPECT_EQ(170, Field(TakeValue(relation.current_record()), 1).integer_value());
}

TEST(EphemeralRelation, KeepsEmptyLookupLazyAndRejectsInvalidPrefixLifecycles) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(LookupDescriptor()));
  const std::array<SqlValue, 1> key{SqlValue::Integer(1)};
  EXPECT_FALSE(relation.NextPrefix(key).has_value());
  RequireStatus(relation.SealForLookup());
  EXPECT_FALSE(TakeValue(relation.SeekPrefix(key)));
  EXPECT_FALSE(relation.SeekPrefix({}).has_value());
  const std::array<SqlValue, 3> too_wide{SqlValue::Integer(1), SqlValue::Integer(2),
                                         SqlValue::Integer(3)};
  EXPECT_FALSE(relation.SeekPrefix(too_wide).has_value());
  EXPECT_EQ(EphemeralRelationState::LookupReady, relation.state());
  EXPECT_FALSE(relation.SealForLookup().has_value());
  EXPECT_FALSE(relation.Rewind().has_value());
  EXPECT_EQ(0U, environment.storage().live_file_count());
  relation.Close();
  EXPECT_FALSE(relation.ClearPosition().has_value());
  EXPECT_FALSE(relation.SeekPrefix(key).has_value());
  EphemeralRelation member = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_FALSE(member.SealForLookup().has_value());
  RequireStatus(member.ClearPosition());
  EXPECT_EQ(EphemeralRelationState::Writing, member.state());
}

TEST(EphemeralRelation, HonorsMultiColumnDirectionNullAndRtrimMetadata) {
  const EphemeralRelationDescriptor descriptor{
      .field_count = 3,
      .key_field_count = 2,
      .key_columns =
          {
              IndexColumnOrder{RTrimCollation(), IndexSortDirection::Ascending,
                               IndexNullPlacement::Last},
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                               IndexNullPlacement::First},
          },
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{mode};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(MultiRow("x ", 1, 10), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(relation.Insert(MultiRow("x", 1, 11), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(
        EphemeralInsertResult::Replaced,
        TakeValue(relation.Insert(MultiRow("x", 1, 12), EphemeralInsertMode::ReplaceExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(MultiRow("x", 2, 20), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(MultiRow(std::nullopt, 0, 30),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_TRUE(TakeValue(relation.Contains(MultiKey("x   ", 1).view())));

    RequireStatus(relation.Rewind());
    const std::array<std::int64_t, 3> expected_payloads{20, 12, 30};
    for (std::size_t index = 0; index < expected_payloads.size(); ++index) {
      const RecordView current = TakeValue(relation.current_record());
      EXPECT_EQ(expected_payloads[index], Field(current, 2).integer_value());
      EXPECT_EQ(index + 1U != expected_payloads.size(), TakeValue(relation.Next()));
    }
  }
}

TEST(EphemeralRelation, MatchesSqliteKeyEqualityAndRepresentativeRules) {
  EphemeralRelationDescriptor descriptor = Descriptor();
  descriptor.key_columns[0] = IndexColumnOrder{NoCaseCollation()};

  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{mode};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(descriptor));

    EXPECT_EQ(
        EphemeralInsertResult::Inserted,
        TakeValue(relation.Insert(ValueRow(SqlValue{}, 1), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(
        EphemeralInsertResult::Duplicate,
        TakeValue(relation.Insert(ValueRow(SqlValue{}, 2), EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(
        EphemeralInsertResult::Replaced,
        TakeValue(relation.Insert(ValueRow(SqlValue{}, 3), EphemeralInsertMode::ReplaceExisting)));

    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Integer(1), 10),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(relation.Insert(ValueRow(SqlValue::Real(1.0), 11),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Replaced,
              TakeValue(relation.Insert(ValueRow(SqlValue::Real(1.0), 12),
                                        EphemeralInsertMode::ReplaceExisting)));

    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("A"), 20),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("a"), 21),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Replaced,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("a"), 22),
                                        EphemeralInsertMode::ReplaceExisting)));

    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Text("1"), 30),
                                        EphemeralInsertMode::KeepExisting)));
    ByteBuffer blob{ByteCount{1}};
    blob.mutable_view()[0] = std::byte{0x41};
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(ValueRow(SqlValue::Blob(std::move(blob)), 40),
                                        EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(5U, relation.record_count());

    EXPECT_TRUE(TakeValue(relation.Contains(ValueKey(SqlValue{}).view())));
    EXPECT_TRUE(TakeValue(relation.Contains(ValueKey(SqlValue::Integer(1)).view())));
    EXPECT_TRUE(TakeValue(relation.Contains(ValueKey(SqlValue::Text("A")).view())));

    RequireStatus(relation.Rewind());
    const std::array expected_types{
        SqlValueType::Null, SqlValueType::Real, SqlValueType::Text,
        SqlValueType::Text, SqlValueType::Blob,
    };
    const std::array<std::int64_t, 5> expected_payloads{3, 12, 30, 22, 40};
    for (std::size_t index = 0; index < expected_types.size(); ++index) {
      const RecordView current = TakeValue(relation.current_record());
      EXPECT_EQ(expected_types[index], Field(current, 0).type());
      EXPECT_EQ(expected_payloads[index], Field(current, 1).integer_value());
      EXPECT_EQ(index + 1U != expected_types.size(), TakeValue(relation.Next()));
    }
  }
}

TEST(EphemeralRelation, FileBackendSplitsRebalancesClearsAndRemovesItsFile) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1024}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  for (std::int64_t key = 127; key >= 0; --key) {
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(BlobRow(BlobRowSpec{
                                            .key = key,
                                            .payload_size = key % 17 == 0 ? 900U : 80U,
                                        }),
                                        EphemeralInsertMode::KeepExisting)));
  }
  for (std::int64_t key = 0; key < 128; key += 2) {
    EXPECT_TRUE(TakeValue(relation.Erase(IntegerKey(key).view())));
  }
  EXPECT_EQ(64U, relation.record_count());
  EXPECT_GT(environment.vfs().total_subjournal_writes(), 0U);

  RequireStatus(relation.Rewind());
  for (std::int64_t expected = 1; expected < 128; expected += 2) {
    const RecordView current = TakeValue(relation.current_record());
    EXPECT_EQ(expected, Field(current, 0).integer_value());
    const SqlValue payload_value = Field(current, 1);
    const std::optional<ByteView> payload = payload_value.blob_value();
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(expected % 17 == 0 ? 900U : 80U, payload->size());
    EXPECT_EQ(expected + 2 < 128, TakeValue(relation.Next()));
  }

  RequireStatus(relation.Reset());
  EXPECT_EQ(0U, relation.record_count());
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(relation.Insert(IntegerRow(9, 90), EphemeralInsertMode::KeepExisting)));
  RequireStatus(relation.Rewind());
  EXPECT_EQ(9, Field(TakeValue(relation.current_record()), 0).integer_value());
  relation.Close();
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  environment.ResetStorage();
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(EphemeralRelation, SharesOneLazyStatementArenaAcrossFileModeRelations) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1024}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EphemeralRelation second = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));

  EXPECT_FALSE(first.file_backed());
  EXPECT_FALSE(second.file_backed());
  EXPECT_FALSE(environment.vfs().pathless_file_present());
  EXPECT_EQ(0U, environment.storage().live_file_count());

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}),
                                   EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(first.file_backed());
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  EXPECT_EQ(1U, environment.storage().live_file_count());
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(BlobRow(BlobRowSpec{.key = 3, .payload_size = 900U}),
                                   EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(first.file_backed());

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 900U}),
                                    EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(second.file_backed());
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(BlobRow(BlobRowSpec{.key = 4, .payload_size = 900U}),
                                    EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(second.file_backed());
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  EXPECT_EQ(1U, environment.storage().live_file_count());
  EXPECT_TRUE(TakeValue(first.Contains(IntegerKey(1).view())));
  EXPECT_TRUE(TakeValue(second.Contains(IntegerKey(2).view())));

  RequireStatus(first.Rewind());
  const RecordView borrowed = TakeValue(first.current_record());
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(BlobRow(BlobRowSpec{.key = 6, .payload_size = 900U}),
                                    EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(1, Field(borrowed, 0).integer_value());

  first.Close();
  second.Close();
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EXPECT_EQ(1U, environment.storage().live_file_count());

  const ByteCount peak_overhead = environment.storage().overhead_bytes();
  EphemeralRelationDescriptor reused_descriptor = Descriptor();
  reused_descriptor.key_columns[0] = IndexColumnOrder{NoCaseCollation()};
  EphemeralRelation reused =
      TakeValue(environment.storage().CreateEphemeralRelation(reused_descriptor));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(reused.Insert(TextBlobRow("A", 900U), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(reused.Insert(TextBlobRow("B", 900U), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Duplicate,
            TakeValue(reused.Insert(TextBlobRow("a", 900U), EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(reused.file_backed());
  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  reused.Close();
  EXPECT_EQ(peak_overhead, environment.storage().overhead_bytes());
  environment.ResetStorage();
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(EphemeralRelation, ReusesMemoryRootsWithFreshComparisonMetadata) {
  RelationEnvironment environment{TemporaryStoreMode::Memory, ByteCount{2048}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(TextBlobRow("A", 16U), EphemeralInsertMode::KeepExisting)));
  const std::size_t allocated_pages = environment.storage().relation_cache_allocated_pages();
  const std::size_t peak_pages = environment.storage().relation_cache_peak_allocated_pages();
  first.Close();

  EphemeralRelationDescriptor descriptor = Descriptor();
  descriptor.key_columns[0] = IndexColumnOrder{NoCaseCollation()};
  EphemeralRelation reused = TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(reused.Insert(TextBlobRow("A", 16U), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Duplicate,
            TakeValue(reused.Insert(TextBlobRow("a", 16U), EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(allocated_pages, environment.storage().relation_cache_allocated_pages());
  EXPECT_EQ(peak_pages, environment.storage().relation_cache_peak_allocated_pages());
  EXPECT_EQ(0U, environment.vfs().pathless_open_count());
}

TEST(EphemeralRelation, BoundsOneSharedCacheAcrossManyPositionedRoots) {
  constexpr std::size_t kRelationCount = 32;
  constexpr std::size_t kCompletedOperationOverflowPages = 1;
  constexpr std::size_t kSingleLevelRootPinnedPages = 1;
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{16}};
  std::vector<EphemeralRelation> relations;
  relations.reserve(kRelationCount);
  EXPECT_EQ(0U, environment.storage().relation_cache_capacity_pages());
  EXPECT_EQ(0U, environment.storage().relation_cache_peak_allocated_pages());

  for (std::size_t index = 0; index < kRelationCount; ++index) {
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
    const auto key = static_cast<std::int64_t>(index + 1U);
    EXPECT_EQ(
        EphemeralInsertResult::Inserted,
        TakeValue(relation.Insert(IntegerRow(key, key * 10), EphemeralInsertMode::KeepExisting)));
    RequireStatus(relation.Rewind());
    ASSERT_TRUE(relation.current_record().has_value());
    relations.push_back(std::move(relation));
  }

  EXPECT_EQ(1U, environment.vfs().pathless_open_count());
  EXPECT_EQ(1U, environment.storage().live_file_count());
  EXPECT_EQ(1U, environment.storage().relation_cache_capacity_pages());
  EXPECT_EQ(kRelationCount * kSingleLevelRootPinnedPages,
            environment.storage().relation_cache_pin_count());
  EXPECT_EQ(kRelationCount, environment.storage().relation_cache_page_count());
  EXPECT_EQ(kRelationCount, environment.storage().relation_cache_allocated_pages());
  EXPECT_EQ(kRelationCount + kCompletedOperationOverflowPages,
            environment.storage().relation_cache_peak_allocated_pages());
  EXPECT_LE(environment.storage().relation_cache_pin_count(), kRelationCount * kMaximumBtreeDepth);
  EXPECT_LE(environment.storage().relation_cache_page_count(),
            environment.storage().relation_cache_allocated_pages());
  EXPECT_LE(environment.storage().relation_cache_allocated_pages(),
            environment.storage().relation_cache_capacity_pages() +
                kRelationCount * kMaximumBtreeDepth + kCompletedOperationOverflowPages);
  EXPECT_LE(environment.storage().relation_cache_allocated_pages(),
            environment.storage().relation_cache_peak_allocated_pages());
  EXPECT_LE(environment.storage().relation_cache_peak_allocated_pages(),
            environment.storage().relation_cache_capacity_pages() +
                kRelationCount * kMaximumBtreeDepth + btree_internal::kMaximumMutationPages +
                kCompletedOperationOverflowPages);

  for (EphemeralRelation& relation : relations) {
    relation.Close();
  }
  EXPECT_EQ(0U, environment.storage().relation_cache_pin_count());
}

TEST(EphemeralRelation, FileModeMembershipUsesBtreeWithoutRetainedRecordOwners) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{512}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EphemeralRelation second = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 200U}),
                                   EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 16U}),
                                    EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(first.file_backed());
  EXPECT_TRUE(second.file_backed());
  EXPECT_EQ(ByteCount{0}, first.memory_usage());
  EXPECT_EQ(ByteCount{0}, second.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(second.Insert(BlobRow(BlobRowSpec{.key = 3, .payload_size = 250U}),
                                    EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(first.file_backed());
  EXPECT_TRUE(second.file_backed());
  EXPECT_EQ(ByteCount{0}, first.memory_usage());
  EXPECT_EQ(ByteCount{0}, second.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
  EXPECT_EQ(1U, environment.storage().live_file_count());

  first.Close();
  second.Close();
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(EphemeralRelation, AccountsCopiedOverflowRecordsOnlyWhilePositioned) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{8192}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  for (std::int64_t key = 1; key <= 2; ++key) {
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(relation.Insert(BlobRow(BlobRowSpec{.key = key, .payload_size = 5000U}),
                                        EphemeralInsertMode::KeepExisting)));
  }
  EXPECT_TRUE(relation.file_backed());
  EXPECT_EQ(ByteCount{0}, relation.memory_usage());

  RequireStatus(relation.Rewind());
  EXPECT_GT(relation.memory_usage(), ByteCount{0});
  EXPECT_EQ(relation.memory_usage(), environment.storage().retained_bytes());
  EXPECT_TRUE(TakeValue(relation.Next()));
  EXPECT_GT(relation.memory_usage(), ByteCount{0});
  EXPECT_FALSE(TakeValue(relation.Next()));
  EXPECT_EQ(ByteCount{0}, relation.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(EphemeralRelation, TracksAnOversizedPositionedRecordAsAFileWorkingSet) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{128}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(relation.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}),
                                      EphemeralInsertMode::KeepExisting)));
  RequireStatus(relation.Rewind());
  EXPECT_GT(relation.memory_usage(), environment.storage().memory_budget());
  EXPECT_EQ(relation.memory_usage(), environment.storage().retained_bytes());
  EXPECT_FALSE(TakeValue(relation.Next()));
  EXPECT_EQ(ByteCount{0}, relation.memory_usage());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
}

TEST(EphemeralRelation, MemoryModePageLimitPoisonsStatementWithoutOpeningAFile) {
  RelationEnvironment environment{TemporaryStoreMode::Memory, ByteCount{1024}};
  EphemeralRelation relation =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EphemeralRelation sibling =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(relation.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 16U}),
                                      EphemeralInsertMode::KeepExisting)));

  const auto too_large = relation.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 900U}),
                                         EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, too_large.error().code());
  EXPECT_FALSE(relation.valid());
  EXPECT_TRUE(environment.storage().failed());
  const auto sibling_after_failure = sibling.Contains(IntegerKey(1).view());
  ASSERT_FALSE(sibling_after_failure.has_value());
  EXPECT_EQ(ErrorCode::Misuse, sibling_after_failure.error().code());
  EXPECT_FALSE(sibling.valid());
  EXPECT_EQ(ByteCount{0}, environment.storage().retained_bytes());
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(EphemeralRelation, DefersRetiredRootClearingAndPoisonsSharedArenaOnFailure) {
  RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{128}};
  EphemeralRelation first = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(first.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}),
                                   EphemeralInsertMode::KeepExisting)));
  first.Close();
  EXPECT_FALSE(environment.storage().failed());
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  EphemeralRelation sibling =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));

  environment.vfs().FailPathlessWriteAfter(0, ErrorCode::Io);
  EphemeralRelation reused = TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  const auto failed = reused.Insert(BlobRow(BlobRowSpec{.key = 2, .payload_size = 900U}),
                                    EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(reused.valid());
  EXPECT_TRUE(environment.storage().failed());
  EXPECT_TRUE(environment.vfs().pathless_file_present());
  const auto sibling_after_failure = sibling.Contains(IntegerKey(1).view());
  ASSERT_FALSE(sibling_after_failure.has_value());
  EXPECT_EQ(ErrorCode::Misuse, sibling_after_failure.error().code());
  EXPECT_FALSE(sibling.valid());

  const auto after_failure = environment.storage().CreateEphemeralRelation(Descriptor());
  ASSERT_FALSE(after_failure.has_value());
  EXPECT_EQ(ErrorCode::Misuse, after_failure.error().code());
  environment.ResetStorage();
  EXPECT_FALSE(environment.vfs().pathless_file_present());
}

TEST(EphemeralRelation, RejectsInvalidShapesAndClosesOnMalformedRecords) {
  RelationEnvironment environment{TemporaryStoreMode::Memory};
  const auto zero_fields =
      environment.storage().CreateEphemeralRelation(EphemeralRelationDescriptor{
          .field_count = 0,
          .key_field_count = 1,
          .key_columns = {IndexColumnOrder{BinaryCollation()}},
      });
  const auto mismatched_key =
      environment.storage().CreateEphemeralRelation(EphemeralRelationDescriptor{
          .field_count = 2,
          .key_field_count = 1,
      });
  ASSERT_FALSE(zero_fields.has_value());
  ASSERT_FALSE(mismatched_key.has_value());
  EXPECT_EQ(ErrorCode::Misuse, zero_fields.error().code());
  EXPECT_EQ(ErrorCode::Misuse, mismatched_key.error().code());

  EphemeralRelation malformed =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  ByteBuffer invalid_record{ByteCount{1}};
  invalid_record.mutable_view()[0] = std::byte{0xff};
  const auto inserted =
      malformed.Insert(std::move(invalid_record), EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(inserted.has_value());
  EXPECT_FALSE(malformed.valid());

  EphemeralRelation wrong_key =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  const auto contained = wrong_key.Contains(IntegerRow(1, 10).view());
  ASSERT_FALSE(contained.has_value());
  EXPECT_EQ(ErrorCode::Misuse, contained.error().code());
  EXPECT_FALSE(wrong_key.valid());

  EphemeralRelation lifecycle =
      TakeValue(environment.storage().CreateEphemeralRelation(Descriptor()));
  EXPECT_FALSE(lifecycle.current_record().has_value());
  EXPECT_FALSE(lifecycle.Next().has_value());
  const auto invalid_mode =
      lifecycle.Insert(IntegerRow(1, 10), static_cast<EphemeralInsertMode>(255));  // NOLINT
  ASSERT_FALSE(invalid_mode.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_mode.error().code());
  EXPECT_TRUE(lifecycle.valid());
  lifecycle.Close();
  EXPECT_FALSE(lifecycle.Reset().has_value());
}

TEST(EphemeralRelation, FileBackendPropagatesIoFailuresAndCleansUp) {
  RelationEnvironment open_failure{TemporaryStoreMode::File, ByteCount{128}};
  open_failure.vfs().FailNextPathlessOpen(ErrorCode::Io);
  EphemeralRelation failed_open =
      TakeValue(open_failure.storage().CreateEphemeralRelation(Descriptor()));
  const auto failed_open_insert = failed_open.Insert(
      BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}), EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(failed_open_insert.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_open_insert.error().code());
  EXPECT_FALSE(open_failure.vfs().pathless_file_present());

  RelationEnvironment write_failure{TemporaryStoreMode::File, ByteCount{128}};
  EphemeralRelation writing =
      TakeValue(write_failure.storage().CreateEphemeralRelation(Descriptor()));
  write_failure.vfs().FailPathlessWriteAfter(0, ErrorCode::Io);
  const auto failed_insert = writing.Insert(BlobRow(BlobRowSpec{.key = 1, .payload_size = 900U}),
                                            EphemeralInsertMode::KeepExisting);
  ASSERT_FALSE(failed_insert.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_insert.error().code());
  EXPECT_FALSE(writing.valid());
  EXPECT_TRUE(write_failure.storage().failed());
  EXPECT_TRUE(write_failure.vfs().pathless_file_present());
  write_failure.ResetStorage();
  EXPECT_FALSE(write_failure.vfs().pathless_file_present());

  RelationEnvironment read_failure{TemporaryStoreMode::File, ByteCount{1024}};
  EphemeralRelation reading =
      TakeValue(read_failure.storage().CreateEphemeralRelation(Descriptor()));
  for (std::int64_t key = 1; key <= 4; ++key) {
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(reading.Insert(BlobRow(BlobRowSpec{.key = key, .payload_size = 900U}),
                                       EphemeralInsertMode::KeepExisting)));
  }
  read_failure.vfs().FailPathlessReadAfter(0, ErrorCode::Io);
  const Status failed_rewind = reading.Rewind();
  ASSERT_FALSE(failed_rewind.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_rewind.error().code());
  EXPECT_FALSE(reading.valid());
  EXPECT_TRUE(read_failure.storage().failed());
  EXPECT_TRUE(read_failure.vfs().pathless_file_present());
  read_failure.ResetStorage();
  EXPECT_FALSE(read_failure.vfs().pathless_file_present());

  RelationEnvironment late_read_failure{TemporaryStoreMode::File, ByteCount{1024}};
  EphemeralRelation draining =
      TakeValue(late_read_failure.storage().CreateEphemeralRelation(Descriptor()));
  constexpr std::int64_t kDrainRows = 24;
  for (std::int64_t key = 0; key < kDrainRows; ++key) {
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(draining.Insert(BlobRow(BlobRowSpec{.key = key, .payload_size = 900U}),
                                        EphemeralInsertMode::KeepExisting)));
  }
  RequireStatus(draining.Rewind());
  late_read_failure.vfs().FailPathlessReadAfter(0, ErrorCode::Io);
  std::size_t rows_seen = 1;
  Result<bool> advanced = true;
  while (advanced.has_value() && *advanced) {
    advanced = draining.Next();
    if (advanced.has_value() && *advanced) {
      ++rows_seen;
    }
  }
  ASSERT_FALSE(advanced.has_value());
  EXPECT_EQ(ErrorCode::Io, advanced.error().code());
  EXPECT_GT(rows_seen, 0U);
  EXPECT_LT(rows_seen, static_cast<std::size_t>(kDrainRows));
  EXPECT_FALSE(draining.valid());
  EXPECT_TRUE(late_read_failure.storage().failed());
  EXPECT_TRUE(late_read_failure.vfs().pathless_file_present());
  late_read_failure.ResetStorage();
  EXPECT_FALSE(late_read_failure.vfs().pathless_file_present());

  RelationEnvironment reset_failure{TemporaryStoreMode::File, ByteCount{1024}};
  EphemeralRelation resetting =
      TakeValue(reset_failure.storage().CreateEphemeralRelation(Descriptor()));
  for (std::int64_t key = 0; key < 8; ++key) {
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(resetting.Insert(BlobRow(BlobRowSpec{.key = key, .payload_size = 900U}),
                                         EphemeralInsertMode::KeepExisting)));
  }
  reset_failure.vfs().FailPathlessWriteAfter(0, ErrorCode::Io);
  const Status failed_reset = resetting.Reset();
  ASSERT_FALSE(failed_reset.has_value());
  EXPECT_EQ(ErrorCode::Io, failed_reset.error().code());
  EXPECT_FALSE(resetting.valid());
  EXPECT_TRUE(reset_failure.storage().failed());
  EXPECT_TRUE(reset_failure.vfs().pathless_file_present());
  reset_failure.ResetStorage();
  EXPECT_FALSE(reset_failure.vfs().pathless_file_present());
}

TEST(EphemeralRelation, MaterializedPreservesOrderDuplicatesOverflowAndRepeatedScans) {
  const EphemeralRelationDescriptor descriptor{
      .field_count = 3,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation()}},
      .purpose = EphemeralRelationPurpose::Materialized,
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{mode};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(descriptor));

    const std::string large_text(5000, 'Z');
    const std::array<SqlValue, 2> row1{SqlValue::Integer(20), SqlValue::Text("first")};
    const std::array<SqlValue, 2> row2{SqlValue::Integer(20), SqlValue::Text("first")};
    const std::array<SqlValue, 2> row3{SqlValue::Integer(10), SqlValue::Text(large_text)};
    RequireStatus(relation.AppendRow(row1));
    RequireStatus(relation.AppendRow(row2));
    RequireStatus(relation.AppendRow(row3));
    EXPECT_EQ(3U, relation.record_count());
    EXPECT_FALSE(relation.First().has_value());

    RequireStatus(relation.SealForLookup());
    for (int pass = 0; pass < 2; ++pass) {
      ASSERT_TRUE(TakeValue(relation.First()));
      EXPECT_EQ(1, Field(TakeValue(relation.current_record()), 0).integer_value());
      EXPECT_EQ(20, Field(TakeValue(relation.current_record()), 1).integer_value());
      EXPECT_EQ(Utf8View{"first"}, Field(TakeValue(relation.current_record()), 2).text_value());

      ASSERT_TRUE(TakeValue(relation.Advance()));
      EXPECT_EQ(2, Field(TakeValue(relation.current_record()), 0).integer_value());
      EXPECT_EQ(20, Field(TakeValue(relation.current_record()), 1).integer_value());

      ASSERT_TRUE(TakeValue(relation.Advance()));
      EXPECT_EQ(3, Field(TakeValue(relation.current_record()), 0).integer_value());
      EXPECT_EQ(10, Field(TakeValue(relation.current_record()), 1).integer_value());
      EXPECT_EQ(Utf8View{large_text}, Field(TakeValue(relation.current_record()), 2).text_value());

      EXPECT_FALSE(TakeValue(relation.Advance()));
    }

    ASSERT_TRUE(TakeValue(relation.Last()));
    EXPECT_EQ(3, Field(TakeValue(relation.current_record()), 0).integer_value());
    ASSERT_TRUE(TakeValue(relation.Previous()));
    EXPECT_EQ(2, Field(TakeValue(relation.current_record()), 0).integer_value());
    ASSERT_TRUE(TakeValue(relation.Previous()));
    EXPECT_EQ(1, Field(TakeValue(relation.current_record()), 0).integer_value());
    EXPECT_FALSE(TakeValue(relation.Previous()));

    RequireStatus(relation.Reset());
    EXPECT_EQ(0U, relation.record_count());
    RequireStatus(relation.SealForLookup());
    EXPECT_FALSE(TakeValue(relation.First()));
    EXPECT_FALSE(TakeValue(relation.Last()));
    const std::array<SqlValue, 1> lookup_key{SqlValue::Integer(1)};
    EXPECT_FALSE(relation.NextPrefix(lookup_key).has_value());
  }

  // Purpose guards and failure-path safety during AppendRow (must not touch freed Impl).
  {
    RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1024}};
    EphemeralRelation relation =
        TakeValue(environment.storage().CreateEphemeralRelation(descriptor));
    EXPECT_FALSE(relation.Insert(IntegerKey(1), EphemeralInsertMode::KeepExisting).has_value());
    EXPECT_FALSE(relation.Contains(IntegerKey(1).view()).has_value());
    EXPECT_FALSE(relation.Erase(IntegerKey(1).view()).has_value());

    environment.vfs().FailPathlessWriteAfter(0, ErrorCode::Io);
    const std::string payload(1500, 'A');
    const std::array<SqlValue, 2> row{SqlValue::Integer(1), SqlValue::Text(payload)};
    const Status failed = relation.AppendRow(row);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_FALSE(relation.valid());
  }
}

TEST(EphemeralRelation, QueueSupportsFifoAndPriorityOrderingWithPurposeGuards) {
  // 1. FIFO queue (key_field_count == 1 -> trailing sequence key only, 2 payload columns).
  const EphemeralRelationDescriptor fifo_desc{
      .field_count = 3,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation()}},
      .purpose = EphemeralRelationPurpose::Queue,
  };
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(mode == TemporaryStoreMode::Memory ? "memory" : "file");
    RelationEnvironment environment{mode};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(fifo_desc));

    const std::array<SqlValue, 2> r1{SqlValue::Integer(10), SqlValue::Text("a")};
    const std::array<SqlValue, 2> r2{SqlValue::Integer(20), SqlValue::Text("b")};
    const std::array<SqlValue, 2> r3{SqlValue::Integer(10), SqlValue::Text("a")};
    RequireStatus(queue.EnqueueRow(r1));
    RequireStatus(queue.EnqueueRow(r2));
    RequireStatus(queue.EnqueueRow(r3));
    EXPECT_EQ(3U, queue.record_count());

    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(10, out[0].integer_value());
    EXPECT_EQ(Utf8View{"a"}, out[1].text_value());

    // Interleaved enqueue while draining preserves FIFO order.
    const std::array<SqlValue, 2> r4{SqlValue::Integer(30), SqlValue::Text("c")};
    RequireStatus(queue.EnqueueRow(r4));

    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(20, out[0].integer_value());
    EXPECT_EQ(Utf8View{"b"}, out[1].text_value());

    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(10, out[0].integer_value());
    EXPECT_EQ(Utf8View{"a"}, out[1].text_value());

    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(30, out[0].integer_value());
    EXPECT_EQ(Utf8View{"c"}, out[1].text_value());

    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(0U, queue.record_count());
  }

  // 2. Priority queue (1 DESC order key + trailing seq ASC, 2 payload columns).
  const EphemeralRelationDescriptor prio_desc{
      .field_count = 4,
      .key_field_count = 2,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                               IndexNullPlacement::Last},
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                               IndexNullPlacement::First},
          },
      .purpose = EphemeralRelationPurpose::Queue,
  };
  {
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(prio_desc));
    const std::array<SqlValue, 3> a{SqlValue::Integer(1), SqlValue::Integer(100),
                                    SqlValue::Integer(1)};
    const std::array<SqlValue, 3> b{SqlValue::Integer(5), SqlValue::Integer(500),
                                    SqlValue::Integer(5)};
    const std::array<SqlValue, 3> c{SqlValue::Integer(5), SqlValue::Integer(501),
                                    SqlValue::Integer(5)};
    const std::array<SqlValue, 3> d{SqlValue{}, SqlValue::Integer(0), SqlValue{}};
    RequireStatus(queue.EnqueueRow(a));
    RequireStatus(queue.EnqueueRow(d));
    RequireStatus(queue.EnqueueRow(b));
    RequireStatus(queue.EnqueueRow(c));

    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(500, out[0].integer_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(501, out[0].integer_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(100, out[0].integer_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(0, out[0].integer_value());
    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
  }

  // 3. Priority-ordered kQueue with overflow payloads and file-backed spill.
  {
    const EphemeralRelationDescriptor overflow_prio{
        .field_count = 4,
        .key_field_count = 2,
        .key_columns =
            {
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                                 IndexNullPlacement::Last},
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                 IndexNullPlacement::First},
            },
        .purpose = EphemeralRelationPurpose::Queue,
    };
    RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{1024}};
    EphemeralRelation queue =
        TakeValue(environment.storage().CreateEphemeralRelation(overflow_prio));
    const std::string big_a(2000, 'A');
    const std::string big_b(2000, 'B');
    const std::string big_c(2000, 'C');
    const std::array<SqlValue, 3> r1{SqlValue::Integer(1), SqlValue::Integer(1),
                                     SqlValue::Text(big_a)};
    const std::array<SqlValue, 3> r2{SqlValue::Integer(3), SqlValue::Integer(3),
                                     SqlValue::Text(big_c)};
    const std::array<SqlValue, 3> r3{SqlValue::Integer(2), SqlValue::Integer(2),
                                     SqlValue::Text(big_b)};
    RequireStatus(queue.EnqueueRow(r1));
    RequireStatus(queue.EnqueueRow(r2));
    RequireStatus(queue.EnqueueRow(r3));
    EXPECT_TRUE(queue.file_backed());

    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(3, out[0].integer_value());
    EXPECT_EQ(Utf8View{big_c}, out[1].text_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(2, out[0].integer_value());
    EXPECT_EQ(Utf8View{big_b}, out[1].text_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(1, out[0].integer_value());
    EXPECT_EQ(Utf8View{big_a}, out[1].text_value());
    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(ByteCount{0}, queue.memory_usage());
  }

  // 4. Purpose guards and descriptor validation.
  {
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(fifo_desc));
    EXPECT_FALSE(queue.Insert(IntegerKey(1), EphemeralInsertMode::KeepExisting).has_value());
    EXPECT_FALSE(queue.Contains(IntegerKey(1).view()).has_value());
    EXPECT_FALSE(queue.Erase(IntegerKey(1).view()).has_value());
    EXPECT_FALSE(queue.SealForLookup().has_value());
  }
}

TEST(EphemeralRelation, LookupHashPreservesCollationOrderingAndSpillsUnderBudget) {
  EphemeralRelationDescriptor desc{
      .field_count = 3,
      .key_field_count = 3,
      .key_columns =
          {
              IndexColumnOrder{NoCaseCollation()},
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending},
              IndexColumnOrder{BinaryCollation()},
          },
      .purpose = EphemeralRelationPurpose::Lookup,
      .prefer_in_memory_hash = true,
  };

  auto make_row = [](SqlValue k0, std::int64_t k1, std::int64_t k2) {
    return TakeValue(EncodeRecord(
        std::array<SqlValue, 3>{std::move(k0), SqlValue::Integer(k1), SqlValue::Integer(k2)}));
  };

  // 1. In-memory hash lookup preserves exact multi-column sorted order within duplicate buckets
  // and handles NOCASE, NULL probes, missing keys, and repeated re-probes.
  {
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation rel = TakeValue(environment.storage().CreateEphemeralRelation(desc));
    // Insert out of sorted order for NOCASE key "a"/"A" and DESC tie-breaker k1.
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(rel.Insert(make_row(SqlValue::Text("a"), 10, 1),
                                   EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(rel.Insert(make_row(SqlValue::Text("A"), 30, 2),
                                   EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(rel.Insert(make_row(SqlValue::Text("a"), 20, 3),
                                   EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(rel.Insert(make_row(SqlValue::Text("b"), 5, 4),
                                   EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(
        EphemeralInsertResult::Inserted,
        TakeValue(rel.Insert(make_row(SqlValue{}, 99, 5), EphemeralInsertMode::KeepExisting)));
    RequireStatus(rel.SealForLookup());

    for (int round = 0; round < 2; ++round) {
      std::vector<std::int64_t> seen_k1;
      const std::array probe_a{SqlValue::Text("A")};
      ASSERT_TRUE(TakeValue(rel.SeekPrefix(probe_a)));
      do {
        const auto view = TakeValue(rel.current_record());
        const auto f1 = view.field(1);
        ASSERT_TRUE(f1.has_value() && f1->integer_value().has_value());
        seen_k1.push_back(*f1->integer_value());
      } while (TakeValue(rel.NextPrefix(probe_a)));
      EXPECT_EQ((std::vector<std::int64_t>{30, 20, 10}), seen_k1);

      const std::array probe_missing{SqlValue::Text("zzz")};
      EXPECT_FALSE(TakeValue(rel.SeekPrefix(probe_missing)));

      const std::array probe_null{SqlValue{}};
      ASSERT_TRUE(TakeValue(rel.SeekPrefix(probe_null)));
      const auto null_view = TakeValue(rel.current_record());
      EXPECT_EQ(99, null_view.field(1)->integer_value());
      EXPECT_FALSE(TakeValue(rel.NextPrefix(probe_null)));
    }
  }

  // 2. Under tight file-mode memory budget, spilling to B-tree yields identical results.
  {
    RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{4096U}};
    EphemeralRelation rel = TakeValue(environment.storage().CreateEphemeralRelation(desc));
    for (std::int64_t i = 0; i < 60; ++i) {
      const std::string key = (i % 3 == 0) ? "dup" : ("k" + std::to_string(i));
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.Insert(make_row(SqlValue::Text(key), i, i * 2),
                                     EphemeralInsertMode::KeepExisting)));
    }
    RequireStatus(rel.SealForLookup());
    std::vector<std::int64_t> seen;
    const std::array probe_dup{SqlValue::Text("DUP")};
    ASSERT_TRUE(TakeValue(rel.SeekPrefix(probe_dup)));
    do {
      seen.push_back(*TakeValue(rel.current_record()).field(1)->integer_value());
    } while (TakeValue(rel.NextPrefix(probe_dup)));
    ASSERT_EQ(20U, seen.size());
    EXPECT_EQ(57, seen.front());
    EXPECT_EQ(0, seen.back());
  }
}

TEST(EphemeralRelation, QueueInMemoryFifoRecyclesSlabsSpillsAndResetsCleanly) {
  const EphemeralRelationDescriptor fifo_desc{
      .field_count = 3,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                       IndexNullPlacement::First}},
      .purpose = EphemeralRelationPurpose::Queue,
      .prefer_in_memory_hash = true,
  };

  // 1. In-memory enqueue/pop, empty-queue slab recycling, and Reset() reuse.
  {
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(fifo_desc));
    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};

    for (int round = 0; round < 3; ++round) {
      for (std::int64_t i = 0; i < 40; ++i) {
        const std::array<SqlValue, 2> row{SqlValue::Integer(round * 100 + i),
                                          SqlValue::Text("node_" + std::to_string(i))};
        RequireStatus(queue.EnqueueRow(row));
      }
      EXPECT_FALSE(queue.file_backed());
      for (std::int64_t i = 0; i < 40; ++i) {
        ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
        EXPECT_EQ(round * 100 + i, out[0].integer_value());
        EXPECT_EQ("node_" + std::to_string(i), out[1].text_value()->bytes());
      }
      EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
      EXPECT_EQ(0U, queue.record_count());
    }

    const std::array<SqlValue, 2> before_reset{SqlValue::Integer(7), SqlValue::Text("tmp")};
    RequireStatus(queue.EnqueueRow(before_reset));
    RequireStatus(queue.Reset());
    EXPECT_EQ(0U, queue.record_count());
    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));

    const std::array<SqlValue, 2> after_reset{SqlValue::Integer(99), SqlValue::Real(3.5)};
    RequireStatus(queue.EnqueueRow(after_reset));
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(99, out[0].integer_value());
    EXPECT_DOUBLE_EQ(3.5, *out[1].real_value());
  }

  // 1b. In-memory FIFO fast decoder round-trips every SQLite integer serial-type width,
  // including 6-byte (st=5) and 8-byte (st=6) signed integers plus NULL.
  {
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(fifo_desc));
    const std::array<std::int64_t, 12> kTestInts = {
        0,
        1,
        -1,
        127,
        -32768,
        8388607,
        -2147483648LL,
        std::int64_t{1} << 40,
        -(std::int64_t{1} << 40),
        std::int64_t{0x7FFFFFFFFFFFLL},
        std::numeric_limits<std::int64_t>::max(),
        std::numeric_limits<std::int64_t>::min(),
    };
    for (std::size_t idx = 0U; idx < kTestInts.size(); ++idx) {
      const std::int64_t v = kTestInts[idx];
      const std::int64_t second = v == std::numeric_limits<std::int64_t>::min()
                                      ? std::numeric_limits<std::int64_t>::max()
                                      : -v;
      const std::array<SqlValue, 2> row{
          SqlValue::Integer(v),
          idx % 2U == 0U ? SqlValue::Integer(second) : SqlValue{},
      };
      RequireStatus(queue.EnqueueRow(row));
    }
    EXPECT_FALSE(queue.file_backed());
    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    for (std::size_t idx = 0U; idx < kTestInts.size(); ++idx) {
      const std::int64_t v = kTestInts[idx];
      const std::int64_t second = v == std::numeric_limits<std::int64_t>::min()
                                      ? std::numeric_limits<std::int64_t>::max()
                                      : -v;
      ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
      ASSERT_TRUE(out[0].integer_value().has_value());
      EXPECT_EQ(v, *out[0].integer_value());
      if (idx % 2U == 0U) {
        ASSERT_TRUE(out[1].integer_value().has_value());
        EXPECT_EQ(second, *out[1].integer_value());
      } else {
        EXPECT_EQ(SqlValueType::Null, out[1].type());
      }
    }
    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
  }

  // 2. Mid-stream spill from in-memory FIFO queue to B-tree preserves strict FIFO order.
  {
    RelationEnvironment environment{TemporaryStoreMode::File, ByteCount{2048U}};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(fifo_desc));
    for (std::int64_t i = 0; i < 5; ++i) {
      const std::array<SqlValue, 2> row{SqlValue::Integer(i), SqlValue::Text("small")};
      RequireStatus(queue.EnqueueRow(row));
    }
    EXPECT_FALSE(queue.file_backed());

    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    // Pop two entries while still in memory, leaving live entries 2, 3, 4.
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(0, out[0].integer_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(1, out[0].integer_value());

    // Enqueue larger rows to force SpillMemoryToBtree().
    for (std::int64_t i = 5; i < 30; ++i) {
      const std::array<SqlValue, 2> row{SqlValue::Integer(i),
                                        SqlValue::Text(std::string(200U, 'a'))};
      RequireStatus(queue.EnqueueRow(row));
    }
    EXPECT_TRUE(queue.file_backed());
    for (std::int64_t expected = 2; expected < 30; ++expected) {
      ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
      EXPECT_EQ(expected, out[0].integer_value());
    }
    EXPECT_FALSE(TakeValue(queue.PopFirst(out)));
  }

  // 3. Priority queue (key_field_count == 2 with DESC priority + trailing ASC sequence) stays on
  // B-tree rather than using the ascending FIFO memory backend.
  {
    const EphemeralRelationDescriptor prio_queue{
        .field_count = 4,
        .key_field_count = 2,
        .key_columns =
            {
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                                 IndexNullPlacement::Last},
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                 IndexNullPlacement::First},
            },
        .purpose = EphemeralRelationPurpose::Queue,
        .prefer_in_memory_hash = true,
    };
    RelationEnvironment environment{TemporaryStoreMode::Memory};
    EphemeralRelation queue = TakeValue(environment.storage().CreateEphemeralRelation(prio_queue));
    const std::array<SqlValue, 3> r1{SqlValue::Integer(1), SqlValue::Integer(10),
                                     SqlValue::Text("first")};
    const std::array<SqlValue, 3> r2{SqlValue::Integer(5), SqlValue::Integer(20),
                                     SqlValue::Text("second")};
    RequireStatus(queue.EnqueueRow(r1));
    RequireStatus(queue.EnqueueRow(r2));
    std::array<SqlValue, 2> out{SqlValue{}, SqlValue{}};
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(20, out[0].integer_value());
    ASSERT_TRUE(TakeValue(queue.PopFirst(out)));
    EXPECT_EQ(10, out[0].integer_value());
  }
}

TEST(EphemeralRelation, MultiColumnBinaryInsertAndContainsValuesHandlesNumericEquivalenceAndTypes) {
  const EphemeralRelationDescriptor desc{
      .field_count = 3,
      .key_field_count = 2,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation()},
              IndexColumnOrder{BinaryCollation()},
          },
      .purpose = EphemeralRelationPurpose::Membership,
      .prefer_in_memory_hash = true,
  };

  RelationEnvironment environment{TemporaryStoreMode::Memory};
  EphemeralRelation rel = TakeValue(environment.storage().CreateEphemeralRelation(desc));

  const std::array<SqlValue, 3> row_int{SqlValue::Integer(1), SqlValue::Text("ok"),
                                        SqlValue::Integer(100)};
  const std::array<SqlValue, 3> row_real_equiv{SqlValue::Real(1.0), SqlValue::Text("ok"),
                                               SqlValue::Integer(200)};
  const std::array<SqlValue, 3> row_case_diff{SqlValue::Integer(1), SqlValue::Text("OK"),
                                              SqlValue::Integer(300)};
  const std::array<SqlValue, 3> row_null{SqlValue{}, SqlValue::Text(""), SqlValue::Integer(400)};
  const std::array<SqlValue, 3> row_blob{
      SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("ab"))),
      SqlValue::Integer(-42),
      SqlValue::Integer(500),
  };

  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(rel.InsertValues(row_int, EphemeralInsertMode::KeepExisting)));
  // Real 1.0 must match existing Integer 1 under SQLite numeric equivalence.
  EXPECT_EQ(EphemeralInsertResult::Duplicate,
            TakeValue(rel.InsertValues(row_real_equiv, EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Replaced,
            TakeValue(rel.InsertValues(row_real_equiv, EphemeralInsertMode::ReplaceExisting)));
  // BINARY collation keeps "OK" distinct from "ok".
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(rel.InsertValues(row_case_diff, EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(rel.InsertValues(row_null, EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Duplicate,
            TakeValue(rel.InsertValues(row_null, EphemeralInsertMode::KeepExisting)));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(rel.InsertValues(row_blob, EphemeralInsertMode::KeepExisting)));

  const std::array<SqlValue, 2> k_int{SqlValue::Integer(1), SqlValue::Text("ok")};
  const std::array<SqlValue, 2> k_real{SqlValue::Real(1.0), SqlValue::Text("ok")};
  const std::array<SqlValue, 2> k_miss{SqlValue::Integer(1), SqlValue::Text("missing")};
  const std::array<SqlValue, 2> k_null{SqlValue{}, SqlValue::Text("")};
  const std::array<SqlValue, 2> k_blob{SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("ab"))),
                                       SqlValue::Integer(-42)};
  EXPECT_TRUE(TakeValue(rel.ContainsValues(k_int)));
  EXPECT_TRUE(TakeValue(rel.ContainsValues(k_real)));
  EXPECT_FALSE(TakeValue(rel.ContainsValues(k_miss)));
  EXPECT_TRUE(TakeValue(rel.ContainsValues(k_null)));
  EXPECT_TRUE(TakeValue(rel.ContainsValues(k_blob)));

  // Raw serial type 7 NaN encoded via InsertEncoded decodes as NULL and must match SqlValue::Null.
  const std::array<std::byte, 14> nan_record{
      std::byte{0x04}, std::byte{0x07}, std::byte{0x0d}, std::byte{0x09},  // hdr=4: Real, "", 1
      std::byte{0x7f}, std::byte{0xf8}, std::byte{0x00}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},  // quiet NaN
      std::byte{0x00}, std::byte{0x00},
  };
  const ByteView nan_bytes = ByteView{nan_record}.first(12U);
  RelationEnvironment nan_env{TemporaryStoreMode::Memory};
  EphemeralRelation nan_rel = TakeValue(nan_env.storage().CreateEphemeralRelation(desc));
  EXPECT_EQ(EphemeralInsertResult::Inserted,
            TakeValue(nan_rel.InsertEncoded(nan_bytes, EphemeralInsertMode::KeepExisting)));
  EXPECT_TRUE(TakeValue(nan_rel.ContainsValues(k_null)));
  EXPECT_EQ(EphemeralInsertResult::Duplicate,
            TakeValue(nan_rel.InsertValues(row_null, EphemeralInsertMode::KeepExisting)));
}

TEST(EphemeralRelation, OrderedLookupEraseValuesAndInMemoryScanPreserveSpillParity) {
  // 1. EraseValues on in-memory Membership relation (hit, miss, duplicate delete, Rewind order).
  {
    RelationEnvironment env{TemporaryStoreMode::Memory};
    const EphemeralRelationDescriptor desc{
        .field_count = 1,
        .key_field_count = 1,
        .key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending}},
        .purpose = EphemeralRelationPurpose::Membership,
        .prefer_in_memory_hash = true,
    };
    EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
    for (std::int64_t v : {30, 10, 20, 40}) {
      const std::array<SqlValue, 1> row{SqlValue::Integer(v)};
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
    }
    const std::array<SqlValue, 1> del20{SqlValue::Integer(20)};
    const std::array<SqlValue, 1> del99{SqlValue::Integer(99)};
    EXPECT_TRUE(TakeValue(rel.EraseValues(del20)));
    EXPECT_FALSE(TakeValue(rel.EraseValues(del20)));
    EXPECT_FALSE(TakeValue(rel.EraseValues(del99)));
    EXPECT_EQ(3U, rel.record_count());
    RequireStatus(rel.Rewind());
    std::vector<std::int64_t> surviving;
    do {
      const RecordView rec = TakeValue(rel.current_record());
      surviving.push_back(TakeValue(rec.field(0U)).integer_value().value());
    } while (TakeValue(rel.Next()));
    EXPECT_EQ((std::vector<std::int64_t>{10, 30, 40}), surviving);
  }

  // 2. OrderedLookup int64 fast binary search + lazy current_record() + TryAdvanceOrderedInMemory
  //    + contract enforcement (no Contains/Erase/ReplaceExisting/multi-column SeekOrdered).
  {
    RelationEnvironment env{TemporaryStoreMode::Memory};
    const EphemeralRelationDescriptor desc{
        .field_count = 2,
        .key_field_count = 2,
        .key_columns =
            {
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending},
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending},
            },
        .purpose = EphemeralRelationPurpose::OrderedLookup,
        .prefer_in_memory_hash = true,
    };
    EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
    std::int64_t rowid = 1;
    for (std::int64_t k : {50, 10, 30, 30, 20, 40}) {
      const std::array<SqlValue, 2> row{SqlValue::Integer(k), SqlValue::Integer(rowid++)};
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
    }
    // Exact duplicate full key deduplicates identically to B-tree spill.
    const std::array<SqlValue, 2> dup_row{SqlValue::Integer(30), SqlValue::Integer(3)};
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(rel.InsertValues(dup_row, EphemeralInsertMode::KeepExisting)));
    EXPECT_FALSE(rel.InsertValues(dup_row, EphemeralInsertMode::ReplaceExisting).has_value());
    EXPECT_FALSE(rel.ContainsValues(dup_row).has_value());
    EXPECT_FALSE(rel.EraseValues(dup_row).has_value());
    RequireStatus(rel.SealForLookup());
    bool found = false;
    ByteView borrowed{};
    ASSERT_TRUE(rel.TrySeekOrderedInt64InMemory(25, false, found, borrowed));
    ASSERT_TRUE(found);
    EXPECT_EQ(30, TakeValue(TakeValue(rel.current_record()).field(0U)).integer_value().value());
    const std::array<SqlValue, 1> hi{SqlValue::Integer(40)};
    EXPECT_EQ(std::weak_ordering::less, TakeValue(rel.CompareCurrentOrdered(hi)));
    // Multi-column SeekOrdered / CompareCurrentOrdered must be rejected.
    EXPECT_FALSE(rel.SeekOrdered(dup_row, BtreeSeekMode::GreaterOrEqual).has_value());
    EXPECT_FALSE(rel.CompareCurrentOrdered(dup_row).has_value());
    ASSERT_TRUE(rel.TryAdvanceOrderedInMemory(found, borrowed));
    ASSERT_TRUE(found);
    EXPECT_EQ(30, TakeValue(TakeValue(rel.current_record()).field(0U)).integer_value().value());
    ASSERT_TRUE(rel.TrySeekOrderedInt64InMemory(30, true, found, borrowed));
    ASSERT_TRUE(found);
    EXPECT_EQ(40, TakeValue(TakeValue(rel.current_record()).field(0U)).integer_value().value());
    // Non-integer probe (REAL 20.5) via SeekOrdered falls back cleanly.
    const std::array<SqlValue, 1> real_key{SqlValue::Real(20.5)};
    ASSERT_TRUE(TakeValue(rel.SeekOrdered(real_key, BtreeSeekMode::GreaterOrEqual)));
    EXPECT_EQ(30, TakeValue(TakeValue(rel.current_record()).field(0U)).integer_value().value());
  }

  // 3. OrderedLookup mixed-type sorted_order fallback + B-tree spill parity under tight budget.
  {
    RelationEnvironment env{TemporaryStoreMode::File, ByteCount{1024}};
    const EphemeralRelationDescriptor desc{
        .field_count = 2,
        .key_field_count = 1,
        .key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending}},
        .purpose = EphemeralRelationPurpose::OrderedLookup,
        .prefer_in_memory_hash = true,
    };
    EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
    for (std::int64_t i = 0; i < 80; ++i) {
      const std::array<SqlValue, 2> row{
          SqlValue::Text("k_" + std::to_string(100 + (i * 17) % 80)),
          SqlValue::Integer(i),
      };
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
    }
    RequireStatus(rel.SealForLookup());
    const std::array<SqlValue, 1> lo{SqlValue::Text("k_120")};
    const std::array<SqlValue, 1> hi{SqlValue::Text("k_125")};
    ASSERT_TRUE(TakeValue(rel.SeekOrdered(lo, BtreeSeekMode::GreaterOrEqual)));
    std::size_t hits = 0U;
    while (TakeValue(rel.CompareCurrentOrdered(hi)) == std::weak_ordering::less) {
      ++hits;
      if (!TakeValue(rel.AdvanceOrdered())) {
        break;
      }
    }
    EXPECT_EQ(5U, hits);
  }
}

TEST(EphemeralRelation, BinaryHashAndShortByteCompareCoverAllBoundaryLengths) {
  RelationEnvironment env{TemporaryStoreMode::Memory};
  const EphemeralRelationDescriptor desc{
      .field_count = 2,
      .key_field_count = 2,
      .key_columns =
          {
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending},
              IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending},
          },
      .purpose = EphemeralRelationPurpose::Membership,
      .prefer_in_memory_hash = true,
  };
  EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
  constexpr std::array<std::size_t, 13> kLengths{0U, 1U, 2U,  3U,  4U,  5U, 7U,
                                                 8U, 9U, 15U, 16U, 17U, 32U};
  for (const std::size_t len : kLengths) {
    const std::string base(len, 'a');
    const std::array<SqlValue, 2> row{SqlValue::Text(base), SqlValue::Text("tag_" + base)};
    EXPECT_EQ(EphemeralInsertResult::Inserted,
              TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
    EXPECT_EQ(EphemeralInsertResult::Duplicate,
              TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
    if (len > 0U) {
      std::string diff_first = base;
      diff_first.front() = 'b';
      const std::array<SqlValue, 2> r_first{SqlValue::Text(diff_first),
                                            SqlValue::Text("tag_" + base)};
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.InsertValues(r_first, EphemeralInsertMode::KeepExisting)));
      EXPECT_TRUE(TakeValue(rel.EraseValues(r_first)));
      EXPECT_FALSE(TakeValue(rel.EraseValues(r_first)));

      std::string diff_last = base;
      diff_last.back() = 'z';
      const std::array<SqlValue, 2> r_last{SqlValue::Text(diff_last),
                                           SqlValue::Text("tag_" + base)};
      EXPECT_EQ(EphemeralInsertResult::Inserted,
                TakeValue(rel.InsertValues(r_last, EphemeralInsertMode::KeepExisting)));
      EXPECT_TRUE(TakeValue(rel.EraseValues(r_last)));
    }
  }
  EXPECT_EQ(kLengths.size(), rel.record_count());
}

TEST(EphemeralRelation, TypedFlatRowsSupportRoundTripStripSubtypesPointersResetAndSpill) {
  RelationEnvironment env{TemporaryStoreMode::Memory};
  const EphemeralRelationDescriptor desc{
      .field_count = 6,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending}},
      .purpose = EphemeralRelationPurpose::Materialized,
      .prefer_in_memory_hash = true,
      .prefer_typed_rows = true,
  };
  EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
  EXPECT_TRUE(rel.uses_typed_rows());

  int dummy = 7;
  SqlValue tagged_text = SqlValue::Text(std::string(40U, 'z'));
  tagged_text.set_subtype(static_cast<std::uint8_t>('J'));
  ByteBuffer big_blob_buf(ByteCount{32U});
  for (std::size_t i = 0U; i < 32U; ++i) {
    big_blob_buf.mutable_view()[i] = static_cast<std::byte>(i);
  }
  const std::array<SqlValue, 5> row0{
      SqlValue::Integer(-42),
      SqlValue::Real(3.5),
      std::move(tagged_text),
      SqlValue::Blob(std::move(big_blob_buf)),
      SqlValue::Pointer(&dummy, "test_ptr", nullptr),
  };
  const std::array<SqlValue, 5> row1{
      SqlValue::Integer(99),        SqlValue{},           SqlValue::Text("tiny"),
      SqlValue::Blob(ByteBuffer{}), SqlValue::Integer(0),
  };
  RequireStatus(rel.AppendRow(row0));
  RequireStatus(rel.AppendRow(row1));
  RequireStatus(rel.SealForLookup());

  // Record-byte fast helpers must decline flat-row mode cleanly.
  bool dummy_has = false;
  ByteView dummy_bytes{};
  EXPECT_FALSE(rel.TryFirstMaterializedInMemory(dummy_has, dummy_bytes));
  EXPECT_FALSE(rel.TryBorrowCurrentBytes(dummy_bytes));

  // Direct flat-row cursor scan must match all 5 columns and strip subtype & pointer.
  bool has_row = false;
  const SqlValue* flat = nullptr;
  std::size_t cols = 0U;
  ASSERT_TRUE(rel.TryFirstMaterializedFlatRow(has_row, flat, cols));
  ASSERT_TRUE(has_row);
  ASSERT_EQ(5U, cols);
  EXPECT_EQ(-42, flat[0].integer_value());
  EXPECT_EQ(3.5, flat[1].real_value());
  EXPECT_EQ(std::string(40U, 'z'), flat[2].text_value()->bytes());
  EXPECT_EQ(0U, flat[2].subtype());
  EXPECT_EQ(32U, flat[3].blob_value()->size());
  EXPECT_EQ(SqlValueType::Null, flat[4].type());
  EXPECT_FALSE(flat[4].has_pointer());

  const SqlValue* borrowed = nullptr;
  std::size_t borrowed_cols = 0U;
  ASSERT_TRUE(rel.TryBorrowCurrentFlatRow(borrowed, borrowed_cols));
  EXPECT_EQ(flat, borrowed);
  EXPECT_EQ(5U, borrowed_cols);

  // Repeated current_record() after TryFirstMaterializedFlatRow must return a stable cached view
  // without reallocating/invalidating prior RecordView pointers (regression for P0-1 UAF).
  const RecordView cached_r1 = TakeValue(rel.current_record());
  const RecordView cached_r2 = TakeValue(rel.current_record());
  EXPECT_EQ(cached_r1.encoded().data(), cached_r2.encoded().data());
  EXPECT_EQ(cached_r1.encoded().size(), cached_r2.encoded().size());
  EXPECT_EQ(-42, cached_r1.field(1U)->integer_value());
  EXPECT_EQ(std::string(40U, 'z'), cached_r1.field(3U)->text_value()->bytes());

  ASSERT_TRUE(rel.TryAdvanceMaterializedFlatRow(has_row, flat, cols));
  ASSERT_TRUE(has_row);
  EXPECT_EQ(99, flat[0].integer_value());
  EXPECT_EQ(SqlValueType::Null, flat[1].type());
  EXPECT_EQ("tiny", flat[2].text_value()->bytes());
  const RecordView cached_r3 = TakeValue(rel.current_record());
  const RecordView cached_r4 = TakeValue(rel.current_record());
  EXPECT_EQ(cached_r3.encoded().data(), cached_r4.encoded().data());
  EXPECT_EQ(99, cached_r3.field(1U)->integer_value());
  ASSERT_TRUE(rel.TryAdvanceMaterializedFlatRow(has_row, flat, cols));
  EXPECT_FALSE(has_row);

  // Fallback RecordView path (First/Last/Previous/current_record) must also round-trip cleanly.
  ASSERT_TRUE(TakeValue(rel.Last()));
  EXPECT_EQ(2, TakeValue(rel.current_record()).field(0U)->integer_value());
  EXPECT_EQ(99, TakeValue(rel.current_record()).field(1U)->integer_value());
  ASSERT_TRUE(TakeValue(rel.Previous()));
  EXPECT_EQ(1, TakeValue(rel.current_record()).field(0U)->integer_value());
  EXPECT_EQ(-42, TakeValue(rel.current_record()).field(1U)->integer_value());

  // TryTakeMaterializedFlatRows moves out all rows and closes the relation.
  std::vector<SqlValue> taken;
  std::size_t taken_rows = 0U;
  ASSERT_TRUE(rel.TryTakeMaterializedFlatRows(taken, taken_rows));
  EXPECT_EQ(2U, taken_rows);
  ASSERT_EQ(10U, taken.size());
  EXPECT_EQ(-42, taken[0].integer_value());
  EXPECT_EQ(99, taken[5].integer_value());

  // Repeated Reset() + TryAssignMaterializedFlatRows() must not leak memory budget.
  RelationEnvironment tight_env{TemporaryStoreMode::File, ByteCount{16384U}};
  EphemeralRelation assign_rel = TakeValue(tight_env.storage().CreateEphemeralRelation(desc));
  for (int iter = 0; iter < 40; ++iter) {
    std::vector<SqlValue> batch;
    batch.reserve(10U);
    for (int r = 0; r < 2; ++r) {
      SqlValue s = SqlValue::Text("row_" + std::to_string(iter));
      s.set_subtype(static_cast<std::uint8_t>('J'));
      batch.push_back(SqlValue::Integer(iter * 10 + r));
      batch.push_back(SqlValue::Real(1.25));
      batch.push_back(std::move(s));
      batch.push_back(SqlValue{});
      batch.push_back(SqlValue::Pointer(&dummy, "test_ptr", nullptr));
    }
    ASSERT_TRUE(TakeValue(assign_rel.TryAssignMaterializedFlatRows(batch, 2U)));
    RequireStatus(assign_rel.SealForLookup());
    ASSERT_TRUE(assign_rel.TryFirstMaterializedFlatRow(has_row, flat, cols));
    ASSERT_TRUE(has_row);
    EXPECT_EQ(iter * 10, flat[0].integer_value());
    EXPECT_EQ(0U, flat[2].subtype());
    EXPECT_FALSE(flat[4].has_pointer());
    RequireStatus(assign_rel.Reset());
  }

  // Tight memory budget forces mid-stream spill from flat_rows to B-tree with full data fidelity.
  RelationEnvironment spill_env{TemporaryStoreMode::File, ByteCount{4096U}};
  EphemeralRelation spill_rel = TakeValue(spill_env.storage().CreateEphemeralRelation(desc));
  for (int i = 0; i < 120; ++i) {
    const std::array<SqlValue, 5> r{
        SqlValue::Integer(i),
        SqlValue::Real(static_cast<double>(i) * 0.5),
        SqlValue::Text("payload_" + std::string(24U, static_cast<char>('a' + (i % 26)))),
        SqlValue{},
        SqlValue::Integer(-i),
    };
    RequireStatus(spill_rel.AppendRow(r));
  }
  RequireStatus(spill_rel.SealForLookup());
  EXPECT_FALSE(spill_rel.uses_typed_rows());
  ASSERT_TRUE(TakeValue(spill_rel.First()));
  int seen = 0;
  do {
    const RecordView rec = TakeValue(spill_rel.current_record());
    EXPECT_EQ(seen + 1, rec.field(0U)->integer_value());
    EXPECT_EQ(seen, rec.field(1U)->integer_value());
    EXPECT_EQ(-seen, rec.field(5U)->integer_value());
    ++seen;
  } while (TakeValue(spill_rel.Advance()));
  EXPECT_EQ(120, seen);

  // Borrowed text/blob values passed into TryAssignMaterializedFlatRows must be deep-copied so
  // mutating the source buffer afterward does not corrupt stored flat rows.
  {
    std::string mutable_src(40U, 'm');
    std::vector<std::byte> mutable_blob(40U, std::byte{0x5a});
    std::vector<SqlValue> borrowed_batch(5U);
    borrowed_batch[0] = SqlValue::Integer(7);
    borrowed_batch[1] = SqlValue::Real(2.0);
    SqlValueAccess::BorrowEphemeralText(borrowed_batch[2], mutable_src);
    SqlValueAccess::BorrowEphemeralBlob(borrowed_batch[3], ByteView{mutable_blob});
    borrowed_batch[4] = SqlValue{};
    EphemeralRelation borrow_rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
    ASSERT_TRUE(TakeValue(borrow_rel.TryAssignMaterializedFlatRows(borrowed_batch, 1U)));
    std::ranges::fill(mutable_src, 'X');
    std::ranges::fill(mutable_blob, std::byte{0x00});
    RequireStatus(borrow_rel.SealForLookup());
    ASSERT_TRUE(borrow_rel.TryFirstMaterializedFlatRow(has_row, flat, cols));
    ASSERT_TRUE(has_row);
    EXPECT_EQ(std::string(40U, 'm'), flat[2].text_value()->bytes());
    EXPECT_EQ(std::byte{0x5a}, (*flat[3].blob_value())[0]);
  }

  // Sibling memory pressure must cleanly spill an active flat-row relation via SpillForPressure().
  {
    RelationEnvironment press_env{TemporaryStoreMode::File, ByteCount{8192U}};
    EphemeralRelation victim = TakeValue(press_env.storage().CreateEphemeralRelation(desc));
    for (int i = 0; i < 16; ++i) {
      const std::array<SqlValue, 5> r{SqlValue::Integer(i), SqlValue::Real(0.0),
                                      SqlValue::Text(std::string(48U, 'v')), SqlValue{},
                                      SqlValue::Integer(i * 2)};
      RequireStatus(victim.AppendRow(r));
    }
    EXPECT_TRUE(victim.uses_typed_rows());
    EphemeralRelation sibling = TakeValue(press_env.storage().CreateEphemeralRelation(desc));
    for (int i = 0; i < 80; ++i) {
      const std::array<SqlValue, 5> r{SqlValue::Integer(i), SqlValue::Real(0.0),
                                      SqlValue::Text(std::string(64U, 's')), SqlValue{},
                                      SqlValue::Integer(i)};
      RequireStatus(sibling.AppendRow(r));
    }
    RequireStatus(victim.SealForLookup());
    ASSERT_TRUE(TakeValue(victim.First()));
    int count = 0;
    do {
      const RecordView rec = TakeValue(victim.current_record());
      EXPECT_EQ(count, rec.field(1U)->integer_value());
      EXPECT_EQ(count * 2, rec.field(5U)->integer_value());
      ++count;
    } while (TakeValue(victim.Advance()));
    EXPECT_EQ(16, count);
  }
}

TEST(EphemeralRelation, LegacySchemaFormatOneBtreeInsertValuesAvoidsFormatFourSerialTypes) {
  RelationEnvironment env{TemporaryStoreMode::File, ByteCount{128}};
  const EphemeralRelationDescriptor desc{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending}},
      .record_options = RecordCodecOptions{.schema_format = DatabaseSchemaFormat::One},
      .purpose = EphemeralRelationPurpose::Membership,
      .prefer_in_memory_hash = false,
  };
  EphemeralRelation rel = TakeValue(env.storage().CreateEphemeralRelation(desc));
  for (std::int64_t v : {0, 1, 2, 0, 1}) {
    const std::array<SqlValue, 1> row{SqlValue::Integer(v)};
    const auto expected = (v == 0 || v == 1) && rel.record_count() >= 3U
                              ? EphemeralInsertResult::Duplicate
                              : EphemeralInsertResult::Inserted;
    EXPECT_EQ(expected, TakeValue(rel.InsertValues(row, EphemeralInsertMode::KeepExisting)));
  }
  RequireStatus(rel.Rewind());
  std::vector<std::int64_t> out;
  do {
    const RecordView rec = TakeValue(rel.current_record());
    out.push_back(TakeValue(rec.field(0U)).integer_value().value());
  } while (TakeValue(rel.Next()));
  EXPECT_EQ((std::vector<std::int64_t>{0, 1, 2}), out);
}

}  // namespace
}  // namespace modern_sqlite
