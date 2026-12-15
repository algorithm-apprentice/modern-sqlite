#include "modern_sqlite/runtime/sql_value.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "src/runtime/sql_value_access.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<SqlValue>);
static_assert(!std::is_copy_assignable_v<SqlValue>);
static_assert(std::is_nothrow_move_constructible_v<SqlValue>);
static_assert(std::is_nothrow_move_assignable_v<SqlValue>);
static_assert(noexcept(HashSqlValueForMembership(std::declval<const SqlValue&>())));

template <typename Source>
concept CanBorrowStable = requires(SqlValue& destination, Source&& source) {
  SqlValueAccess::BorrowStable(destination, std::forward<Source>(source));
};

static_assert(CanBorrowStable<SqlValue&>);
static_assert(CanBorrowStable<const SqlValue&>);
static_assert(!CanBorrowStable<SqlValue>);
static_assert(!CanBorrowStable<const SqlValue>);

template <typename Source>
concept CanBorrowNumeric = requires(Source&& source, std::optional<SqlValue>& scratch) {
  SqlValueAccess::NumericOperand(std::forward<Source>(source), scratch,
                                 SqlValueAccess::NumericOperandPolicy::Arithmetic);
  SqlValueAccess::NumericOperand(std::forward<Source>(source), scratch,
                                 SqlValueAccess::NumericOperandPolicy::Function);
};

static_assert(CanBorrowNumeric<SqlValue&>);
static_assert(CanBorrowNumeric<const SqlValue&>);
static_assert(!CanBorrowNumeric<SqlValue>);
static_assert(!CanBorrowNumeric<const SqlValue>);

[[nodiscard]] SqlValue TextValue(std::string_view text) {
  return SqlValue::Text(std::string{text});
}

[[nodiscard]] SqlValue BlobValue(std::string_view bytes) {
  return SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes)));
}

void ExpectNull(const SqlValue& value) { EXPECT_EQ(SqlValueType::Null, value.type()); }

TEST(SqlValue, HashesNumericMembershipWithThePinnedBinaryAlgorithm) {
  struct Case {
    SqlValue value;
    std::uint64_t expected;
  };
  const std::array cases{
      Case{SqlValue{}, 0},
      Case{SqlValue::Integer(0), 0},
      Case{SqlValue::Integer(1), 1},
      Case{SqlValue::Integer(-1), 0xffffffffffffffffULL},
      Case{SqlValue::Integer(std::numeric_limits<std::int64_t>::min()), 0x8000000000000000ULL},
      Case{SqlValue::Integer(std::numeric_limits<std::int64_t>::max()), 0x7fffffffffffffffULL},
      Case{SqlValue::Real(1.75), 1},
      Case{SqlValue::Real(-1.75), 0xffffffffffffffffULL},
      Case{SqlValue::Real(-0.0), 0},
      Case{SqlValue::Real(9223372036854774784.0), 0x7ffffffffffffc00ULL},
      Case{SqlValue::Real(-9223372036854774784.0), 0x8000000000000400ULL},
      Case{SqlValue::Real(std::numeric_limits<double>::infinity()), 0x7fffffffffffffffULL},
      Case{SqlValue::Real(-std::numeric_limits<double>::infinity()), 0x8000000000000000ULL},
      Case{SqlValue::Real(std::numeric_limits<double>::quiet_NaN()), 0},
  };
  for (const auto& test : cases) {
    const auto type = test.value.type();
    EXPECT_EQ(test.expected, HashSqlValueForMembership(test.value));
    EXPECT_EQ(type, test.value.type());
  }
}

TEST(SqlValue, HashesMembershipBytesWithNativeOrderPrefixAndTextTailSamples) {
  struct Case {
    std::string_view bytes;
    std::uint64_t little_text;
    std::uint64_t big_text;
    std::uint64_t little_blob;
    std::uint64_t big_blob;
  };
  const std::array cases{
      Case{"", 0, 0, 0, 0},
      Case{"A", 0x42, 0x4100000000000001ULL, 0x42, 0x4100000000000001ULL},
      Case{"abcdefg", 0x0067666564636268ULL, 0x6162636465666707ULL, 0x0067666564636268ULL,
           0x6162636465666707ULL},
      Case{"abcdefgh", 0xd0cecccac8c6c4caULL, 0xc2c4c6c8caccced8ULL, 0x6867666564636269ULL,
           0x6162636465666770ULL},
      Case{"abcdefghi", 0xd1cfcdcbc9c7c5ccULL, 0xc3c5c7c9cbcdcfdaULL, 0x686766656463626aULL,
           0x6162636465666771ULL},
      Case{"0123456789abcdef", 0x9d9b999795936a78ULL, 0x686a939597999badULL, 0x3736353433323140ULL,
           0x3031323334353647ULL},
      Case{std::string_view{"a\0b", 3}, 0x620064, 0x6100620000000003ULL, 0x620064,
           0x6100620000000003ULL},
      Case{"\xf0\x9f\x98\x80", 0x80989ff4, 0xf09f988000000004ULL, 0x80989ff4,
           0xf09f988000000004ULL},
  };
  static_assert(std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big);
  for (const auto& test : cases) {
    const auto text = TextValue(test.bytes);
    const auto blob = BlobValue(test.bytes);
    const auto expected_text =
        std::endian::native == std::endian::little ? test.little_text : test.big_text;
    const auto expected_blob =
        std::endian::native == std::endian::little ? test.little_blob : test.big_blob;
    EXPECT_EQ(expected_text, HashSqlValueForMembership(text));
    EXPECT_EQ(expected_blob, HashSqlValueForMembership(blob));
    EXPECT_EQ(test.bytes, text.text_value()->bytes());
    EXPECT_EQ(test.bytes, AsStringView(*blob.blob_value()));
  }
}

TEST(SqlValue, BorrowsExistingArithmeticScalarsAndUsesOnlyExplicitConversionScratch) {
  const std::array scalars{SqlValue{}, SqlValue::Integer(7), SqlValue::Real(-0.0)};
  for (const SqlValue& value : scalars) {
    std::optional<SqlValue> scratch;
    const SqlValue& numeric = SqlValueAccess::NumericOperand(
        value, scratch, SqlValueAccess::NumericOperandPolicy::Arithmetic);
    EXPECT_EQ(&value, &numeric);
    EXPECT_FALSE(scratch.has_value());
    EXPECT_EQ(value.type(), numeric.type());
  }
  for (const bool blob : {false, true}) {
    const SqlValue value = blob ? BlobValue("1.5tail") : TextValue("1.5tail");
    std::optional<SqlValue> scratch;
    const SqlValue& numeric = SqlValueAccess::NumericOperand(
        value, scratch, SqlValueAccess::NumericOperandPolicy::Arithmetic);
    ASSERT_TRUE(scratch.has_value());
    EXPECT_EQ(&*scratch, &numeric);
    ASSERT_EQ(SqlValueType::Real, numeric.type());
    EXPECT_EQ(1.5, numeric.real_value());
    EXPECT_EQ(blob ? SqlValueType::Blob : SqlValueType::Text, value.type());
    EXPECT_EQ("1.5tail", blob ? AsStringView(*value.blob_value()) : value.text_value()->bytes());
  }
}

TEST(SqlValue, BorrowsFunctionScalarsAndUnconvertedBytesWithoutReplacingScratch) {
  const std::array inputs{
      SqlValue{},
      SqlValue::Integer(7),
      SqlValue::Real(-0.0),
      TextValue("1.5tail"),
      BlobValue("7"),
      TextValue(""),
      TextValue(std::string(256U, 'x')),
  };
  for (const SqlValue& input : inputs) {
    std::optional<SqlValue> scratch{TextValue(std::string(256U, 's'))};
    const char* const scratch_data = scratch->text_value()->data();
    const SqlValue& numeric = SqlValueAccess::NumericOperand(
        input, scratch, SqlValueAccess::NumericOperandPolicy::Function);
    EXPECT_EQ(&input, &numeric);
    EXPECT_EQ(input.type(), numeric.type());
    ASSERT_EQ(SqlValueType::Text, scratch->type());
    EXPECT_EQ(scratch_data, scratch->text_value()->data());
    EXPECT_EQ(256U, scratch->text_value()->bytes().size());
  }
}

void ExpectInteger(const SqlValue& value, std::int64_t expected) {
  ASSERT_EQ(SqlValueType::Integer, value.type());
  ASSERT_TRUE(value.integer_value().has_value());
  EXPECT_EQ(expected, *value.integer_value());
}

void ExpectReal(const SqlValue& value, double expected) {
  ASSERT_EQ(SqlValueType::Real, value.type());
  ASSERT_TRUE(value.real_value().has_value());
  EXPECT_EQ(expected, *value.real_value());
}

void ExpectText(const SqlValue& value, std::string_view expected) {
  ASSERT_EQ(SqlValueType::Text, value.type());
  ASSERT_TRUE(value.text_value().has_value());
  EXPECT_EQ(expected, value.text_value()->bytes());
}

void ExpectBlob(const SqlValue& value, std::string_view expected) {
  ASSERT_EQ(SqlValueType::Blob, value.type());
  ASSERT_TRUE(value.blob_value().has_value());
  EXPECT_EQ(expected, AsStringView(*value.blob_value()));
}

TEST(SqlValue, SubtractsBorrowedOperandsBeforePublishingAliasedResults) {
  for (std::size_t output_index = 0; output_index < 3U; ++output_index) {
    std::array values{TextValue("8.0tail"), SqlValue::Integer(3), SqlValue{}};
    SqlValueAccess::Subtract(values[output_index], values[0], values[1]);
    ExpectReal(values[output_index], 5.0);
    if (output_index != 0U) {
      ExpectText(values[0], "8.0tail");
    }
    if (output_index != 1U) {
      ExpectInteger(values[1], 3);
    }
  }
  SqlValue output;
  const auto storage = SqlValueAccess::PrepareBytes(output, ByteCount{128});
  ASSERT_TRUE(storage.has_value());
  const auto* backing = storage->data();
  SqlValueAccess::CommitBytes(output, ByteCount{128}, SqlValueType::Blob);
  const auto left = SqlValue::Integer(0);
  const auto right = BlobValue("0.0");
  SqlValueAccess::Subtract(output, left, right);
  ExpectReal(output, 0.0);
  const auto real = output.real_value();
  ASSERT_TRUE(real.has_value());
  EXPECT_FALSE(std::signbit(*real));
  const auto retained = SqlValueAccess::PrepareBytes(output, ByteCount{128});
  ASSERT_TRUE(retained.has_value());
  EXPECT_EQ(backing, retained->data());
  ExpectBlob(right, "0.0");
}

TEST(SqlValue, RepresentsEveryStorageClassAndPreservesOwnedBytes) {
  const std::string text{"a\0b", 3};
  const std::string blob{"\xff\0z", 3};
  const SqlValue null_value;
  const SqlValue integer_value = SqlValue::Integer(-42);
  const SqlValue real_value = SqlValue::Real(1.25);
  const SqlValue text_value = TextValue(text);
  const SqlValue blob_value = BlobValue(blob);

  ExpectNull(null_value);
  ExpectInteger(integer_value, -42);
  ExpectReal(real_value, 1.25);
  ExpectText(text_value, text);
  ExpectBlob(blob_value, blob);
}

TEST(SqlValue, ClonesTextAndBlobOnlyWhenExplicitlyRequested) {
  const SqlValue text = TextValue("a text payload long enough to avoid small-string storage");
  const SqlValue blob = BlobValue("a blob payload long enough to require vector storage");

  const SqlValue text_clone = text.Clone();
  const SqlValue blob_clone = blob.Clone();

  const auto text_view = text.text_value();
  const auto cloned_text_view = text_clone.text_value();
  const auto blob_view = blob.blob_value();
  const auto cloned_blob_view = blob_clone.blob_value();
  ASSERT_TRUE(text_view.has_value());
  ASSERT_TRUE(cloned_text_view.has_value());
  ASSERT_TRUE(blob_view.has_value());
  ASSERT_TRUE(cloned_blob_view.has_value());
  ExpectText(text_clone, text_view->bytes());
  ExpectBlob(blob_clone, AsStringView(*blob_view));
  EXPECT_NE(text_view->data(), cloned_text_view->data());
  EXPECT_NE(blob_view->data(), cloned_blob_view->data());
}

TEST(SqlValue, ReportsRetainedDynamicStorageCapacity) {
  std::string text;
  text.reserve(1024);
  text = "payload";
  const SqlValue text_value = SqlValue::Text(std::move(text));
  const SqlValue blob_value = BlobValue("blob");

  EXPECT_GE(text_value.owned_capacity_bytes(), 1024U);
  EXPECT_GE(blob_value.owned_capacity_bytes(), 4U);
  EXPECT_EQ(SqlValue::Integer(1).owned_capacity_bytes(), 0U);
}

TEST(SqlValue, OwnedMovesRebindViewsAndLeaveNullSources) {
  for (const std::string_view bytes :
       {"inline", "a heap-owned text payload that does not use small-string storage"}) {
    SqlValue source = TextValue(bytes);
    SqlValue moved{std::move(source)};
    ExpectText(moved, bytes);
    ExpectNull(source);
    source = TextValue("reused");
    ExpectText(moved, bytes);

    SqlValue destination = BlobValue("previous");
    destination = std::move(moved);
    ExpectText(destination, bytes);
    ExpectNull(moved);
    SqlValue& alias = destination;
    destination = std::move(alias);
    ExpectText(destination, bytes);
  }

  constexpr std::string_view blob_bytes{"a\0b", 3};
  SqlValue source = BlobValue(blob_bytes);
  SqlValue moved{std::move(source)};
  ExpectBlob(moved, blob_bytes);
  ExpectNull(source);
  source = SqlValue::Integer(7);
  source = std::move(moved);
  ExpectBlob(source, blob_bytes);
  ExpectNull(moved);
}

TEST(SqlValue, ReusableBytesSurviveScalarNullAndByteTypeTransitions) {
  const std::string original(256, 'x');
  SqlValue value = TextValue("external");
  ASSERT_TRUE(SqlValueAccess::CopyText(value, Utf8View{original}).has_value());
  ExpectText(value, original);
  const auto* address = AsBytes(value.text_value()->bytes()).data();
  const std::size_t capacity = value.owned_capacity_bytes();
  EXPECT_GE(capacity, original.size() + 2U);

  SqlValueAccess::SetInteger(value, 17);
  ExpectInteger(value, 17);
  EXPECT_EQ(capacity, value.owned_capacity_bytes());
  SqlValueAccess::SetReal(value, 1.25);
  ExpectReal(value, 1.25);
  EXPECT_EQ(capacity, value.owned_capacity_bytes());
  SqlValueAccess::SetReal(value, std::numeric_limits<double>::quiet_NaN());
  ExpectNull(value);
  EXPECT_EQ(capacity, value.owned_capacity_bytes());
  SqlValueAccess::SetNull(value);
  EXPECT_EQ(capacity, value.owned_capacity_bytes());

  constexpr std::string_view blob{"b\0c", 3};
  ASSERT_TRUE(SqlValueAccess::CopyBlob(value, AsBytes(blob)).has_value());
  ExpectBlob(value, blob);
  EXPECT_EQ(address, value.blob_value()->data());
  ASSERT_TRUE(SqlValueAccess::CopyText(value, Utf8View{"short"}).has_value());
  ExpectText(value, "short");
  EXPECT_EQ(address, AsBytes(value.text_value()->bytes()).data());
  ASSERT_TRUE(SqlValueAccess::CopyText(value, Utf8View{}).has_value());
  ExpectText(value, "");
  ASSERT_TRUE(SqlValueAccess::CopyBlob(value, {}).has_value());
  ExpectBlob(value, "");
  EXPECT_EQ(capacity, value.owned_capacity_bytes());

  SqlValueAccess::Release(value);
  ExpectNull(value);
  EXPECT_EQ(0U, value.owned_capacity_bytes());
}

TEST(SqlValue, PreparesColumnStorageWithoutPublishingPartialBytes) {
  SqlValue value;
  ASSERT_TRUE(SqlValueAccess::CopyText(value, Utf8View{std::string(256, 'x')}).has_value());
  const auto* address = AsBytes(value.text_value()->bytes()).data();
  const auto capacity = value.owned_capacity_bytes();
  auto output = SqlValueAccess::PrepareBytes(value, ByteCount{64});
  ASSERT_TRUE(output.has_value());
  ExpectNull(value);
  EXPECT_EQ(address, output->data());
  std::ranges::fill(*output, std::byte{0x5a});
  SqlValueAccess::CommitBytes(value, ByteCount{64}, SqlValueType::Blob);
  ASSERT_TRUE(value.blob_value().has_value());
  EXPECT_EQ(64U, value.blob_value()->size());
  EXPECT_TRUE(std::ranges::all_of(*value.blob_value(),
                                  [](std::byte byte) { return byte == std::byte{0x5a}; }));
  EXPECT_EQ(capacity, value.owned_capacity_bytes());

  constexpr std::string_view text{"b\0c", 3};
  output = SqlValueAccess::PrepareBytes(value, ByteCount{text.size()});
  ASSERT_TRUE(output.has_value());
  ExpectNull(value);
  ASSERT_TRUE(CopyBytes(*output, AsBytes(text)).has_value());
  SqlValueAccess::CommitBytes(value, ByteCount{text.size()}, SqlValueType::Text);
  ExpectText(value, text);
  EXPECT_EQ(address, AsBytes(value.text_value()->bytes()).data());
  const auto rejected =
      SqlValueAccess::PrepareBytes(value, ByteCount{std::numeric_limits<std::size_t>::max()});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
  ExpectNull(value);
  EXPECT_EQ(capacity, value.owned_capacity_bytes());
}

TEST(SqlValue, SharedColumnOwnersRemainImmutableAndCloneIndependently) {
  constexpr std::string_view text{"shared\0column", 13};
  for (const bool blob : {false, true}) {
    ByteBuffer raw{ByteCount{text.size() + SqlValueAccess::kSharedColumnTerminatorBytes.value()}};
    ASSERT_TRUE(CopyBytes(raw.mutable_view(), AsBytes(text)).has_value());
    SharedByteBuffer storage = SharedByteBuffer::FromBuffer(std::move(raw));
    EXPECT_EQ(1U, storage.use_count());
    const auto type = blob ? SqlValueType::Blob : SqlValueType::Text;
    SqlValue first;
    SqlValue second;
    SqlValueAccess::ShareColumnBytes(first, storage, ByteCount{text.size()}, type);
    SqlValueAccess::ShareColumnBytes(second, storage, ByteCount{text.size()}, type);
    EXPECT_EQ(3U, storage.use_count());
    const ByteView original = blob ? *first.blob_value() : AsBytes(first.text_value()->bytes());
    const ByteView shared = blob ? *second.blob_value() : AsBytes(second.text_value()->bytes());
    EXPECT_EQ(original.data(), shared.data());
    EXPECT_EQ(text, AsStringView(original));
    EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(first));
    if (!blob) {
      EXPECT_EQ(AsStringView(original).data(), first.nul_terminated_text_c_str());
    }
    SqlValue clone = first.Clone();
    SqlValue copied;
    ASSERT_TRUE(SqlValueAccess::Copy(copied, first).has_value());
    const ByteView cloned = blob ? *clone.blob_value() : AsBytes(clone.text_value()->bytes());
    const ByteView copy = blob ? *copied.blob_value() : AsBytes(copied.text_value()->bytes());
    EXPECT_EQ(text, AsStringView(cloned));
    EXPECT_EQ(text, AsStringView(copy));
    EXPECT_NE(original.data(), cloned.data());
    EXPECT_NE(original.data(), copy.data());
    SqlValue moved{std::move(first)};
    ExpectNull(first);
    EXPECT_EQ(3U, storage.use_count());
    SqlValueAccess::SetInteger(moved, 7);
    EXPECT_EQ(2U, storage.use_count());
    EXPECT_EQ(text, AsStringView(shared));
    SqlValueAccess::Release(second);
    EXPECT_EQ(1U, storage.use_count());
    storage.reset();
    EXPECT_EQ(0U, storage.use_count());
    EXPECT_EQ(text, AsStringView(cloned));
    EXPECT_EQ(text, AsStringView(copy));
  }
}

TEST(SqlValue, ScalarStoresReleaseExternalOwnedBytes) {
  SqlValue value = TextValue(std::string(256, 't'));
  SqlValueAccess::SetInteger(value, 3);
  ExpectInteger(value, 3);
  EXPECT_EQ(0U, value.owned_capacity_bytes());
  value = BlobValue(std::string(256, 'b'));
  SqlValueAccess::SetNull(value);
  ExpectNull(value);
  EXPECT_EQ(0U, value.owned_capacity_bytes());
}

TEST(SqlValue, RepeatsScalarTransitionsWithoutAcquiringByteOwnership) {
  SqlValue value;
  for (const std::int64_t integer : {std::numeric_limits<std::int64_t>::min(), std::int64_t{0},
                                     std::numeric_limits<std::int64_t>::max()}) {
    SqlValueAccess::SetInteger(value, integer);
    ExpectInteger(value, integer);
    EXPECT_EQ(0U, value.owned_capacity_bytes());
    SqlValueAccess::SetReal(value, -0.0);
    ExpectReal(value, -0.0);
    ASSERT_TRUE(value.real_value().has_value());
    EXPECT_TRUE(std::signbit(*value.real_value()));
    EXPECT_EQ(0U, value.owned_capacity_bytes());
    SqlValueAccess::SetReal(value, std::numeric_limits<double>::quiet_NaN());
    ExpectNull(value);
    SqlValueAccess::SetNull(value);
    ExpectNull(value);
    EXPECT_EQ(0U, value.owned_capacity_bytes());
  }
  const SqlValue owner = TextValue("immutable borrowed bytes");
  SqlValueAccess::BorrowStable(value, owner);
  SqlValueAccess::SetNull(value);
  ExpectNull(value);
  EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(value));
  EXPECT_EQ(0U, value.owned_capacity_bytes());
  ExpectText(owner, "immutable borrowed bytes");
}

TEST(SqlValue, PrivateCopiesPreserveAliasedExternalAndInternalBytes) {
  for (const std::string_view bytes :
       {"inline", "heap-owned bytes long enough not to use small-string storage"}) {
    SqlValue value = TextValue(bytes);
    ASSERT_TRUE(SqlValueAccess::CopyText(value, *value.text_value()).has_value());
    ExpectText(value, bytes);
    const ByteView suffix = AsBytes(value.text_value()->bytes()).subspan(1);
    ASSERT_TRUE(SqlValueAccess::CopyBlob(value, suffix).has_value());
    ExpectBlob(value, bytes.substr(1));
  }
}

TEST(SqlValue, ReusableStorageMovesAndPublicClonesOwnIndependentLogicalBytes) {
  constexpr std::string_view bytes{"reusable\0payload_exceeding_sso", 30};
  SqlValue source;
  ASSERT_TRUE(SqlValueAccess::CopyText(source, Utf8View{bytes}).has_value());
  const auto* address = source.text_value()->data();
  const std::size_t capacity = source.owned_capacity_bytes();
  EXPECT_GE(capacity, bytes.size() + 2U);
  SqlValue clone = source.Clone();
  EXPECT_NE(address, clone.text_value()->data());

  SqlValue moved{std::move(source)};
  ExpectNull(source);
  EXPECT_EQ(0U, source.owned_capacity_bytes());
  ExpectText(moved, bytes);
  EXPECT_EQ(address, moved.text_value()->data());
  EXPECT_EQ(capacity, moved.owned_capacity_bytes());
  SqlValueAccess::SetNull(moved);
  EXPECT_EQ(capacity, moved.owned_capacity_bytes());
  ExpectText(clone, bytes);
}

TEST(SqlValue, CompactInlineSmallStorageHandlesBoundariesMovesAndNulTermination) {
  static_assert(sizeof(SqlValue) == 24U);
  constexpr std::string_view max_inline{"1234567\0abcdefg", 15};
  constexpr std::string_view min_heap{"1234567890123456", 16};

  SqlValue inline_text;
  ASSERT_TRUE(SqlValueAccess::CopyText(inline_text, Utf8View{max_inline}).has_value());
  EXPECT_EQ(0U, inline_text.owned_capacity_bytes());
  ExpectText(inline_text, max_inline);
  ASSERT_NE(nullptr, inline_text.nul_terminated_text_c_str());
  EXPECT_EQ('\0', inline_text.nul_terminated_text_c_str()[15]);

  SqlValue moved_text{std::move(inline_text)};
  ExpectNull(inline_text);
  ExpectText(moved_text, max_inline);
  EXPECT_EQ(0U, moved_text.owned_capacity_bytes());

  SqlValue inline_blob;
  ASSERT_TRUE(SqlValueAccess::CopyBlob(inline_blob, AsBytes(max_inline)).has_value());
  EXPECT_EQ(0U, inline_blob.owned_capacity_bytes());
  ExpectBlob(inline_blob, max_inline);
  SqlValue cloned_blob = inline_blob.Clone();
  EXPECT_EQ(0U, cloned_blob.owned_capacity_bytes());
  ExpectBlob(cloned_blob, max_inline);
  EXPECT_NE(inline_blob.blob_value()->data(), cloned_blob.blob_value()->data());

  SqlValue heap_text;
  ASSERT_TRUE(SqlValueAccess::CopyText(heap_text, Utf8View{min_heap}).has_value());
  EXPECT_GE(heap_text.owned_capacity_bytes(), min_heap.size() + 2U);
  ExpectText(heap_text, min_heap);
  ASSERT_NE(nullptr, heap_text.nul_terminated_text_c_str());
  EXPECT_EQ('\0', heap_text.nul_terminated_text_c_str()[16]);

  // Direct SqlValue::Text(Utf8View) factory at 0B, 15B (inline), and 16B (heap).
  const SqlValue view_empty = SqlValue::Text(Utf8View{});
  ExpectText(view_empty, "");
  EXPECT_EQ(0U, view_empty.owned_capacity_bytes());
  ASSERT_NE(nullptr, view_empty.nul_terminated_text_c_str());
  EXPECT_EQ('\0', view_empty.nul_terminated_text_c_str()[0]);

  const SqlValue view_inline = SqlValue::Text(Utf8View{max_inline});
  ExpectText(view_inline, max_inline);
  EXPECT_EQ(0U, view_inline.owned_capacity_bytes());
  ASSERT_NE(nullptr, view_inline.nul_terminated_text_c_str());
  EXPECT_EQ('\0', view_inline.nul_terminated_text_c_str()[15]);

  const SqlValue view_heap = SqlValue::Text(Utf8View{min_heap});
  ExpectText(view_heap, min_heap);
  EXPECT_GE(view_heap.owned_capacity_bytes(), min_heap.size() + 1U);
  ASSERT_NE(nullptr, view_heap.nul_terminated_text_c_str());
  EXPECT_EQ('\0', view_heap.nul_terminated_text_c_str()[16]);
}

TEST(SqlValue, CoversFullMoveMatrixAliasedShrinkClearForReuseAndEphemeralSelfCopy) {
  int live_pointers = 0;
  auto make_state = [&](int kind) -> SqlValue {
    switch (kind) {
      case 0:  // None (Integer)
        return SqlValue::Integer(42);
      case 1:  // Inline
        return SqlValue::Text(Utf8View{"inline_text"});
      case 2: {  // Retained
        SqlValue v;
        EXPECT_TRUE(SqlValueAccess::CopyText(v, Utf8View{std::string(40, 'r')}).has_value());
        return v;
      }
      case 3:  // ByteBuffer
        return SqlValue::Text(Utf8View{std::string(40, 'b')});
      case 4: {  // Shared
        const std::string payload(40, 's');
        ByteBuffer raw{
            ByteCount{payload.size() + SqlValueAccess::kSharedColumnTerminatorBytes.value()}};
        EXPECT_TRUE(CopyBytes(raw.mutable_view(), AsBytes(payload)).has_value());
        SqlValue v;
        SqlValueAccess::ShareColumnBytes(v, SharedByteBuffer::FromBuffer(std::move(raw)),
                                         ByteCount{payload.size()}, SqlValueType::Text);
        return v;
      }
      case 5: {  // Pointer
        ++live_pointers;
        return SqlValue::Pointer(&live_pointers, "cnt", [](void* p) { --(*static_cast<int*>(p)); });
      }
      default:
        return SqlValue{};
    }
  };
  auto check_state = [](const SqlValue& v, int kind) {
    switch (kind) {
      case 0:
        ExpectInteger(v, 42);
        break;
      case 1:
        ExpectText(v, "inline_text");
        break;
      case 2:
        ExpectText(v, std::string(40, 'r'));
        break;
      case 3:
        ExpectText(v, std::string(40, 'b'));
        break;
      case 4:
        ExpectText(v, std::string(40, 's'));
        break;
      case 5:
        EXPECT_TRUE(v.has_pointer());
        EXPECT_NE(nullptr, v.pointer_value("cnt"));
        break;
      default:
        break;
    }
  };

  // Full 6x6 move-assignment transition matrix + self-move on every StorageKind.
  for (int dst_kind = 0; dst_kind < 6; ++dst_kind) {
    {
      SqlValue self = make_state(dst_kind);
      SqlValue& alias = self;
      self = std::move(alias);
      check_state(self, dst_kind);
    }
    for (int src_kind = 0; src_kind < 6; ++src_kind) {
      SqlValue dst = make_state(dst_kind);
      SqlValue src = make_state(src_kind);
      dst = std::move(src);
      ExpectNull(src);
      EXPECT_FALSE(src.has_pointer());
      EXPECT_EQ(0U, src.owned_capacity_bytes());
      check_state(dst, src_kind);
    }
  }
  EXPECT_EQ(0, live_pointers);

  // Aliased shrink from heap ByteBuffer & Shared down to Inline (<= 15B) exercises stack staging.
  {
    SqlValue heap_v = SqlValue::Text(Utf8View{"0123456789abcdef_tail"});
    ASSERT_GT(heap_v.owned_capacity_bytes(), 0U);
    const Utf8View short_slice{heap_v.text_value()->bytes().substr(10, 8)};  // "abcdef_t"
    ASSERT_TRUE(SqlValueAccess::CopyText(heap_v, short_slice).has_value());
    ExpectText(heap_v, "abcdef_t");
    EXPECT_EQ(0U, heap_v.owned_capacity_bytes());
  }
  {
    const std::string payload = "shared_payload_0123456789";
    ByteBuffer raw{
        ByteCount{payload.size() + SqlValueAccess::kSharedColumnTerminatorBytes.value()}};
    ASSERT_TRUE(CopyBytes(raw.mutable_view(), AsBytes(payload)).has_value());
    SharedByteBuffer shared = SharedByteBuffer::FromBuffer(std::move(raw));
    SqlValue shared_v;
    SqlValueAccess::ShareColumnBytes(shared_v, shared, ByteCount{payload.size()},
                                     SqlValueType::Text);
    EXPECT_EQ(2U, shared.use_count());
    const ByteView short_blob = AsBytes(shared_v.text_value()->bytes().substr(7, 7));  // "payload"
    ASSERT_TRUE(SqlValueAccess::CopyBlob(shared_v, short_blob).has_value());
    ExpectBlob(shared_v, "payload");
    EXPECT_EQ(1U, shared.use_count());
    EXPECT_EQ(0U, shared_v.owned_capacity_bytes());
  }

  // ClearForReuse across every StorageKind (retains small Retained <= 256B, releases all others).
  {
    SqlValue small_ret;
    ASSERT_TRUE(SqlValueAccess::CopyText(small_ret, Utf8View{std::string(64, 'a')}).has_value());
    const std::size_t cap = small_ret.owned_capacity_bytes();
    ASSERT_GT(cap, 0U);
    SqlValueAccess::ClearForReuse(small_ret, 256U);
    ExpectNull(small_ret);
    EXPECT_EQ(cap, small_ret.owned_capacity_bytes());

    SqlValue big_ret;
    ASSERT_TRUE(SqlValueAccess::CopyText(big_ret, Utf8View{std::string(512, 'a')}).has_value());
    SqlValueAccess::ClearForReuse(big_ret, 256U);
    ExpectNull(big_ret);
    EXPECT_EQ(0U, big_ret.owned_capacity_bytes());

    for (const int kind : {0, 1, 3, 4, 5}) {
      SqlValue v = make_state(kind);
      SqlValueAccess::ClearForReuse(v, 256U);
      ExpectNull(v);
      EXPECT_FALSE(v.has_pointer());
      EXPECT_EQ(0U, v.owned_capacity_bytes());
    }
    EXPECT_EQ(0, live_pointers);
  }

  // Ephemeral self-copy on StorageKind::None (both <= 15B inline and > 15B heap).
  {
    const std::string backing = "0123456789abcdefghijklmnopqrstuvwxyz";
    SqlValue short_eph;
    SqlValueAccess::BorrowEphemeralText(short_eph, std::string_view{backing}.substr(0, 10));
    ASSERT_TRUE(SqlValueAccess::Copy(short_eph, short_eph).has_value());
    EXPECT_FALSE(SqlValueAccess::IsEphemeralBorrow(short_eph));
    ExpectText(short_eph, "0123456789");
    EXPECT_EQ(0U, short_eph.owned_capacity_bytes());

    SqlValue long_eph;
    SqlValueAccess::BorrowEphemeralText(long_eph, backing);
    ASSERT_TRUE(SqlValueAccess::Copy(long_eph, long_eph).has_value());
    EXPECT_FALSE(SqlValueAccess::IsEphemeralBorrow(long_eph));
    ExpectText(long_eph, backing);
    EXPECT_GT(long_eph.owned_capacity_bytes(), backing.size());
  }
}

TEST(SqlValue, CanonicalRetentionCopiesBeforeAliasedGrowAndKeepsLogicalLength) {
  ByteBuffer storage = ByteBuffer::CopyOf(AsBytes("abcd"));
  const auto grown = SqlValueAccess::RetainBytes(storage, storage.view(), ByteCount{2});
  ASSERT_TRUE(grown.has_value());
  EXPECT_EQ("abcd", AsStringView(*grown));
  ASSERT_EQ(6U, storage.size().value());
  EXPECT_EQ(std::byte{}, storage.view()[4]);
  EXPECT_EQ(std::byte{}, storage.view()[5]);

  const auto* address = storage.view().data();
  const auto overlapped =
      SqlValueAccess::RetainBytes(storage, storage.view().subspan(1, 2), ByteCount{2});
  ASSERT_TRUE(overlapped.has_value());
  EXPECT_EQ("bc", AsStringView(*overlapped));
  EXPECT_EQ(address, storage.view().data());
  EXPECT_EQ(6U, storage.size().value());
  const auto empty = SqlValueAccess::RetainBytes(storage, {});
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->empty());
  EXPECT_EQ(address, storage.view().data());
  EXPECT_EQ(6U, storage.size().value());
}

TEST(SqlValue, CanonicalRetentionRejectsReserveOverflowWithoutChangingStorage) {
  ByteBuffer storage = ByteBuffer::CopyOf(AsBytes("original"));
  const auto* address = storage.view().data();
  const auto rejected = SqlValueAccess::RetainBytes(
      storage, storage.view(), ByteCount{std::numeric_limits<std::size_t>::max()});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, rejected.error().code());
  EXPECT_EQ(address, storage.view().data());
  EXPECT_EQ("original", AsStringView(storage.view()));
}

TEST(SqlValue, StableTextBorrowsCopyAndMoveWithoutExportingBorrowedClones) {
  for (const std::string_view bytes :
       {"inline", "a stable owner long enough not to use small-string storage"}) {
    const SqlValue owner = TextValue(bytes);
    SqlValue borrowed = TextValue("previous");
    SqlValueAccess::BorrowStable(borrowed, owner);
    ExpectText(borrowed, bytes);
    EXPECT_TRUE(SqlValueAccess::IsStaticBorrow(borrowed));
    EXPECT_EQ(owner.text_value()->data(), borrowed.text_value()->data());
    EXPECT_EQ(0U, borrowed.owned_capacity_bytes());

    SqlValue copied;
    ASSERT_TRUE(SqlValueAccess::Copy(copied, borrowed).has_value());
    EXPECT_TRUE(SqlValueAccess::IsStaticBorrow(copied));
    EXPECT_EQ(owner.text_value()->data(), copied.text_value()->data());
    SqlValue moved{std::move(borrowed)};
    ExpectNull(borrowed);
    ExpectText(moved, bytes);
    EXPECT_EQ(owner.text_value()->data(), moved.text_value()->data());
    SqlValue clone = moved.Clone();
    EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(clone));
    EXPECT_NE(owner.text_value()->data(), clone.text_value()->data());
    SqlValueAccess::Release(copied);
    SqlValueAccess::Release(moved);
    ExpectText(clone, bytes);
  }
}

TEST(SqlValue, StableBlobBorrowsPreserveLogicalBytesAndUnusedInternalStorage) {
  constexpr std::string_view bytes{"\xff\0b", 3};
  const SqlValue owner = BlobValue(bytes);
  SqlValue destination;
  ASSERT_TRUE(SqlValueAccess::CopyText(destination, Utf8View{std::string(256, 'x')}).has_value());
  const auto* retained = AsBytes(destination.text_value()->bytes()).data();
  const std::size_t capacity = destination.owned_capacity_bytes();
  SqlValueAccess::BorrowStable(destination, owner);
  ExpectBlob(destination, bytes);
  EXPECT_EQ(owner.blob_value()->data(), destination.blob_value()->data());
  EXPECT_EQ(capacity, destination.owned_capacity_bytes());
  EXPECT_TRUE(SqlValueAccess::IsStaticBorrow(destination));
  SqlValue clone = destination.Clone();
  EXPECT_NE(owner.blob_value()->data(), clone.blob_value()->data());
  SqlValueAccess::SetNull(destination);
  EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(destination));
  EXPECT_EQ(capacity, destination.owned_capacity_bytes());
  ASSERT_TRUE(SqlValueAccess::CopyBlob(destination, AsBytes("after")).has_value());
  EXPECT_EQ(retained, destination.blob_value()->data());
  ExpectBlob(clone, bytes);
}

TEST(SqlValue, EphemeralBorrowsDeepCopyRejectNulCstrAndReleasePriorStorage) {
  const std::string backing = "ephemeral_slice_payload_longer_than_sso";
  const std::string_view slice(backing.data() + 10U, 5U);  // "slice" (not NUL-terminated!)

  // 1. Over prior Retained storage: preserves retained capacity, clears subtype, rejects c_str().
  SqlValue reg;
  ASSERT_TRUE(SqlValueAccess::CopyText(reg, Utf8View{std::string(128, 'r')}).has_value());
  reg.set_subtype(77U);
  const std::size_t retained_cap = reg.owned_capacity_bytes();
  SqlValueAccess::BorrowEphemeralText(reg, slice);
  EXPECT_TRUE(SqlValueAccess::IsEphemeralBorrow(reg));
  EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(reg));
  EXPECT_EQ(0U, reg.subtype());
  EXPECT_EQ(nullptr, reg.nul_terminated_text_c_str());
  EXPECT_EQ(slice.data(), reg.text_value()->data());
  EXPECT_EQ(retained_cap, reg.owned_capacity_bytes());

  // 2. Copy() to distinct destination ALWAYS deep-copies ephemeral text.
  SqlValue copied;
  ASSERT_TRUE(SqlValueAccess::Copy(copied, reg).has_value());
  EXPECT_FALSE(SqlValueAccess::IsEphemeralBorrow(copied));
  EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(copied));
  EXPECT_NE(slice.data(), copied.text_value()->data());
  ExpectText(copied, "slice");
  EXPECT_NE(nullptr, copied.nul_terminated_text_c_str());

  // 3. Self-Copy(reg, reg) materializes ephemeral borrow into owned storage cleanly.
  ASSERT_TRUE(SqlValueAccess::Copy(reg, reg).has_value());
  EXPECT_FALSE(SqlValueAccess::IsEphemeralBorrow(reg));
  EXPECT_NE(slice.data(), reg.text_value()->data());
  ExpectText(reg, "slice");

  // 4. Over prior String, ByteBuffer, and Pointer storage: releases cleanly without leaks.
  bool pointer_destroyed = false;
  SqlValue from_string = TextValue(std::string(128, 's'));
  SqlValueAccess::BorrowEphemeralText(from_string, slice);
  EXPECT_EQ(0U, from_string.owned_capacity_bytes());
  EXPECT_EQ(nullptr, from_string.nul_terminated_text_c_str());

  SqlValue from_blob = BlobValue(std::string(128, 'b'));
  SqlValueAccess::BorrowEphemeralBlob(from_blob, AsBytes(slice));
  EXPECT_TRUE(SqlValueAccess::IsEphemeralBorrow(from_blob));
  EXPECT_EQ(0U, from_blob.owned_capacity_bytes());
  EXPECT_EQ(AsBytes(slice).data(), from_blob.blob_value()->data());
  SqlValue copied_blob;
  ASSERT_TRUE(SqlValueAccess::Copy(copied_blob, from_blob).has_value());
  EXPECT_FALSE(SqlValueAccess::IsEphemeralBorrow(copied_blob));
  EXPECT_NE(AsBytes(slice).data(), copied_blob.blob_value()->data());
  ExpectBlob(copied_blob, "slice");

  SqlValue from_ptr =
      SqlValue::Pointer(&pointer_destroyed, "flag", [](void* p) { *static_cast<bool*>(p) = true; });
  SqlValueAccess::BorrowEphemeralText(from_ptr, slice);
  EXPECT_TRUE(pointer_destroyed);
  EXPECT_FALSE(from_ptr.has_pointer());
  ExpectText(from_ptr, "slice");
}

TEST(SqlValue, NonstaticCopiesOwnBytesAndSelfCopiesPreserveStorage) {
  for (const bool blob : {false, true}) {
    const std::string bytes(256, 'x');
    SqlValue source = blob ? BlobValue(bytes) : TextValue(bytes);
    SqlValue destination;
    ASSERT_TRUE(SqlValueAccess::Copy(destination, source).has_value());
    EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(destination));
    EXPECT_EQ(std::strong_ordering::equal, CompareSqlValues(source, destination));
    const ByteView original = blob ? *source.blob_value() : AsBytes(source.text_value()->bytes());
    const ByteView copy =
        blob ? *destination.blob_value() : AsBytes(destination.text_value()->bytes());
    EXPECT_NE(original.data(), copy.data());
    const std::size_t capacity = destination.owned_capacity_bytes();
    ASSERT_TRUE(SqlValueAccess::Copy(destination, destination).has_value());
    SqlValueAccess::BorrowStable(destination, destination);
    EXPECT_FALSE(SqlValueAccess::IsStaticBorrow(destination));
    EXPECT_EQ(capacity, destination.owned_capacity_bytes());
    SqlValueAccess::SetNull(source);
    EXPECT_EQ(bytes,
              blob ? AsStringView(*destination.blob_value()) : destination.text_value()->bytes());
  }
}

TEST(SqlValue, ScalarAndEmptyStableCopiesPreserveTheirStorageClasses) {
  const std::array values{SqlValue{}, SqlValue::Integer(7), SqlValue::Real(-0.0), TextValue(""),
                          BlobValue("")};
  for (const SqlValue& owner : values) {
    SqlValue borrowed;
    SqlValueAccess::BorrowStable(borrowed, owner);
    EXPECT_EQ(owner.type(), borrowed.type());
    EXPECT_EQ(std::strong_ordering::equal, CompareSqlValues(owner, borrowed));
    SqlValue copied;
    ASSERT_TRUE(SqlValueAccess::Copy(copied, borrowed).has_value());
    EXPECT_EQ(owner.type(), copied.type());
    EXPECT_EQ(std::strong_ordering::equal, CompareSqlValues(owner, copied));
    if (const auto real = copied.real_value(); real.has_value()) {
      EXPECT_TRUE(std::signbit(*real));
    }
  }
}

TEST(SqlValue, NormalizesNaNToNullAndPreservesInfinityAndSignedZero) {
  const SqlValue nan = SqlValue::Real(std::numeric_limits<double>::quiet_NaN());
  const SqlValue positive_infinity = SqlValue::Real(std::numeric_limits<double>::infinity());
  const SqlValue negative_infinity = SqlValue::Real(-std::numeric_limits<double>::infinity());
  const SqlValue negative_zero = SqlValue::Real(-0.0);

  ExpectNull(nan);
  ASSERT_TRUE(positive_infinity.real_value().has_value());
  EXPECT_TRUE(std::isinf(*positive_infinity.real_value()));
  EXPECT_FALSE(std::signbit(*positive_infinity.real_value()));
  ASSERT_TRUE(negative_infinity.real_value().has_value());
  EXPECT_TRUE(std::isinf(*negative_infinity.real_value()));
  EXPECT_TRUE(std::signbit(*negative_infinity.real_value()));
  ASSERT_TRUE(negative_zero.real_value().has_value());
  EXPECT_TRUE(std::signbit(*negative_zero.real_value()));
}

TEST(SqlAffinity, NoneAndBlobAffinityAreNoOps) {
  const SqlValue text = ApplyAffinity(TextValue("01"), TypeAffinity::None);
  const SqlValue blob = ApplyAffinity(BlobValue("123"), TypeAffinity::Blob);
  const SqlValue integer = ApplyAffinity(SqlValue::Integer(7), TypeAffinity::Blob);

  ExpectText(text, "01");
  ExpectBlob(blob, "123");
  ExpectInteger(integer, 7);
}

TEST(SqlAffinity, TextAffinityUsesSQLiteNumericRendering) {
  std::array cases{
      std::pair{SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                std::string_view{"-9223372036854775808"}},
      std::pair{SqlValue::Real(1.0), std::string_view{"1.0"}},
      std::pair{SqlValue::Real(-0.0), std::string_view{"0.0"}},
      std::pair{SqlValue::Real(1.0e20), std::string_view{"1.0e+20"}},
      std::pair{SqlValue::Real(1.0e-7), std::string_view{"1.0e-07"}},
      std::pair{SqlValue::Real(std::numeric_limits<double>::infinity()), std::string_view{"Inf"}},
      std::pair{SqlValue::Real(-std::numeric_limits<double>::infinity()), std::string_view{"-Inf"}},
  };

  for (auto& [input, expected] : cases) {
    ExpectText(ApplyAffinity(std::move(input), TypeAffinity::Text), expected);
  }
}

TEST(SqlAffinity, TextAffinityMatchesSQLiteSeventeenDigitRealRendering) {
  struct Case {
    std::uint64_t bits;
    std::string_view expected;
  };
  const std::array cases{
      Case{
          .bits = UINT64_C(0xbf40557610d02cbc),
          .expected = "-0.0004984690182267197",
      },
      Case{
          .bits = UINT64_C(0xf546144501033e6f),
          .expected = "-8.2879899888294192e+256",
      },
      Case{
          .bits = UINT64_C(0x433b08f5a323d719),
          .expected = "7609675468232473.0",
      },
      Case{
          .bits = UINT64_C(0x0000000000000001),
          .expected = "4.9406564584124654e-324",
      },
      Case{
          .bits = UINT64_C(0x7fefffffffffffff),
          .expected = "1.7976931348623157e+308",
      },
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.expected);
    ExpectText(
        ApplyAffinity(SqlValue::Real(std::bit_cast<double>(test_case.bits)), TypeAffinity::Text),
        test_case.expected);
  }
}

TEST(SqlAffinity, SQLiteRealRenderingRoundTripsFiniteBinary64Values) {
  std::uint64_t state = UINT64_C(0x9e3779b97f4a7c15);
  for (int iteration = 0; iteration < 4096; ++iteration) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    const std::uint64_t exponent = (state >> 52U) & UINT64_C(0x7ff);
    if (exponent == UINT64_C(0x7ff) || (state << 1U) == 0) {
      continue;
    }

    const SqlValue text = CastValue(SqlValue::Real(std::bit_cast<double>(state)), CastTarget::Text);
    const auto text_view = text.text_value();
    ASSERT_TRUE(text_view.has_value());
    const SqlValue parsed = CastValue(TextValue(text_view->bytes()), CastTarget::Real);

    ASSERT_TRUE(parsed.real_value().has_value());
    EXPECT_EQ(state, std::bit_cast<std::uint64_t>(*parsed.real_value()))
        << "iteration " << iteration;
  }
}

TEST(SqlAffinity, NumericAndIntegerAffinityConvertCompleteDecimalSpellings) {
  struct Case {
    std::string_view input;
    SqlValueType type;
    std::int64_t integer;
    double real;
  };
  const std::array cases{
      Case{.input = "01", .type = SqlValueType::Integer, .integer = 1, .real = 0.0},
      Case{.input = "1.0", .type = SqlValueType::Integer, .integer = 1, .real = 0.0},
      Case{.input = "1e0", .type = SqlValueType::Integer, .integer = 1, .real = 0.0},
      Case{.input = " 1 ", .type = SqlValueType::Integer, .integer = 1, .real = 0.0},
      Case{
          .input = "9223372036854775807",
          .type = SqlValueType::Integer,
          .integer = std::numeric_limits<std::int64_t>::max(),
          .real = 0.0,
      },
      Case{
          .input = "-9223372036854775808",
          .type = SqlValueType::Integer,
          .integer = std::numeric_limits<std::int64_t>::min(),
          .real = 0.0,
      },
      Case{
          .input = "9223372036854775808",
          .type = SqlValueType::Real,
          .integer = 0,
          .real = 9223372036854775808.0,
      },
      Case{
          .input = "-9223372036854775809",
          .type = SqlValueType::Real,
          .integer = 0,
          .real = -9223372036854775808.0,
      },
      Case{
          .input = "9000000000000000001.",
          .type = SqlValueType::Integer,
          .integer = 9000000000000000000,
          .real = 0.0,
      },
      Case{
          .input = "1e309",
          .type = SqlValueType::Real,
          .integer = 0,
          .real = std::numeric_limits<double>::infinity(),
      },
      Case{.input = "1e-400", .type = SqlValueType::Integer, .integer = 0, .real = 0.0},
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.input);
    const SqlValue numeric = ApplyAffinity(TextValue(test_case.input), TypeAffinity::Numeric);
    const SqlValue integer = ApplyAffinity(TextValue(test_case.input), TypeAffinity::Integer);
    for (const SqlValue* result : {&numeric, &integer}) {
      if (test_case.type == SqlValueType::Integer) {
        ExpectInteger(*result, test_case.integer);
      } else {
        ExpectReal(*result, test_case.real);
      }
    }
  }
}

TEST(SqlAffinity, NumericAffinityLeavesIncompleteAndNonDecimalTextUnchanged) {
  for (const std::string_view input : {"1x", "", " ", "0x10", "+", "."}) {
    SCOPED_TRACE(input);
    ExpectText(ApplyAffinity(TextValue(input), TypeAffinity::Numeric), input);
  }
  ExpectBlob(ApplyAffinity(BlobValue("123"), TypeAffinity::Numeric), "123");
}

TEST(SqlAffinity, NumericAffinityRetainsNonNumericTextStorage) {
  SqlValue input = TextValue(std::string(1024, 'x'));
  const auto input_view = input.text_value();
  ASSERT_TRUE(input_view.has_value());
  const char* const original_data = input_view->data();

  const SqlValue result = ApplyAffinity(std::move(input), TypeAffinity::Numeric);

  const auto result_view = result.text_value();
  ASSERT_TRUE(result_view.has_value());
  EXPECT_EQ(original_data, result_view->data());
}

TEST(SqlAffinity, RealAffinityMaterializesRealValuesOnlyForNumericInputs) {
  ExpectReal(ApplyAffinity(SqlValue::Integer(7), TypeAffinity::Real), 7.0);
  ExpectReal(ApplyAffinity(TextValue("1"), TypeAffinity::Real), 1.0);
  ExpectReal(ApplyAffinity(TextValue("1.25"), TypeAffinity::Real), 1.25);
  const SqlValue negative_zero = ApplyAffinity(TextValue("-0.0"), TypeAffinity::Real);
  ASSERT_TRUE(negative_zero.real_value().has_value());
  EXPECT_FALSE(std::signbit(*negative_zero.real_value()));
  ExpectText(ApplyAffinity(TextValue("1x"), TypeAffinity::Real), "1x");
  ExpectBlob(ApplyAffinity(BlobValue("1"), TypeAffinity::Real), "1");
  ExpectNull(ApplyAffinity(SqlValue{}, TypeAffinity::Real));
}

TEST(SqlNumericType, PreservesRealSyntaxAndUsesOriginalLengthIntegerFallback) {
  struct Case {
    std::string_view bytes;
    SqlValueType type = SqlValueType::Integer;
    std::int64_t integer = 0;
    double real = 0.0;
  };
  const std::array cases{
      Case{.bytes = std::string_view{"1\0e2", 4}, .integer = 1},
      Case{.bytes = std::string_view{"1 \0e2", 5}, .integer = 1},
      Case{.bytes = std::string_view{"9007199254740992\0x", 18},
           .type = SqlValueType::Real,
           .real = 9007199254740992.0},
      Case{.bytes = "9007199254740993", .integer = INT64_C(9007199254740993)},
      Case{.bytes = std::string_view{"2251799813685247\0x", 18},
           .integer = INT64_C(2251799813685247)},
      Case{.bytes = std::string_view{"2251799813685248\0x", 18},
           .type = SqlValueType::Real,
           .real = 2251799813685248.0},
      Case{.bytes = std::string_view{"-2251799813685248\0x", 19},
           .integer = -INT64_C(2251799813685248)},
      Case{.bytes = std::string_view{"-2251799813685249\0x", 19},
           .type = SqlValueType::Real,
           .real = -2251799813685249.0},
      Case{.bytes = "9223372036854775807", .integer = std::numeric_limits<std::int64_t>::max()},
      Case{.bytes = "-9223372036854775808", .integer = std::numeric_limits<std::int64_t>::min()},
      Case{.bytes = std::string_view{"9223372036854775807\0x", 21},
           .type = SqlValueType::Real,
           .real = 9223372036854775808.0},
      Case{.bytes = std::string_view{"-9223372036854775808\0x", 22},
           .type = SqlValueType::Real,
           .real = -9223372036854775808.0},
      Case{.bytes = std::string_view{"1.0\0x", 5}, .type = SqlValueType::Real, .real = 1.0},
      Case{.bytes = std::string_view{"1e0\0x", 5}, .type = SqlValueType::Real, .real = 1.0},
      Case{.bytes = "1e-400", .type = SqlValueType::Real},
      Case{.bytes = "1e309",
           .type = SqlValueType::Real,
           .real = std::numeric_limits<double>::infinity()},
      Case{.bytes = "-0.0", .type = SqlValueType::Real, .real = -0.0},
      Case{.bytes = std::string_view{"-0\0e2", 5}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.bytes);
    const SqlValue value = ApplyNumericType(TextValue(test.bytes));
    const SqlValue input = TextValue(test.bytes);
    const char* const input_data = input.text_value()->data();
    std::optional<SqlValue> scratch;
    const SqlValue& borrowed = SqlValueAccess::NumericOperand(
        input, scratch, SqlValueAccess::NumericOperandPolicy::Function);
    ASSERT_TRUE(scratch.has_value());
    EXPECT_EQ(&*scratch, &borrowed);
    EXPECT_EQ(input_data, input.text_value()->data());
    EXPECT_EQ(test.bytes, input.text_value()->bytes());
    for (const SqlValue* observed : {&value, &borrowed}) {
      if (test.type == SqlValueType::Integer) {
        ExpectInteger(*observed, test.integer);
      } else {
        ExpectReal(*observed, test.real);
        if (observed->real_value().has_value()) {
          EXPECT_EQ(std::bit_cast<std::uint64_t>(test.real),
                    std::bit_cast<std::uint64_t>(*observed->real_value()));
        }
      }
    }
  }
}

TEST(SqlNumericType, RetainsUnconvertedOwnershipAndDistinctConversionPolicies) {
  for (const std::string_view bytes : {"", "1x", "1e", "0x10", "+", "."}) {
    ExpectText(ApplyNumericType(TextValue(bytes)), bytes);
  }
  const std::string incomplete{"1e\0x", 4};
  ExpectText(ApplyNumericType(TextValue(incomplete)), incomplete);
  const std::string malformed{"\xff\0x", 3};
  ExpectText(ApplyNumericType(TextValue(malformed)), malformed);

  const std::string payload(256, 'x');
  SqlValue text = TextValue(payload);
  ASSERT_TRUE(text.text_value().has_value());
  const char* const text_data = text.text_value()->data();
  const SqlValue retained_text = ApplyNumericType(std::move(text));
  ExpectText(retained_text, payload);
  ASSERT_TRUE(retained_text.text_value().has_value());
  EXPECT_EQ(text_data, retained_text.text_value()->data());

  const std::string bytes{"1\0e2", 4};
  SqlValue blob = BlobValue(bytes);
  ASSERT_TRUE(blob.blob_value().has_value());
  const std::byte* const blob_data = blob.blob_value()->data();
  const SqlValue retained_blob = ApplyNumericType(std::move(blob));
  ExpectBlob(retained_blob, bytes);
  ASSERT_TRUE(retained_blob.blob_value().has_value());
  EXPECT_EQ(blob_data, retained_blob.blob_value()->data());

  ExpectInteger(ApplyNumericType(SqlValue::Integer(1)), 1);
  ExpectReal(ApplyNumericType(SqlValue::Real(1.0)), 1.0);
  ExpectNull(ApplyNumericType(SqlValue{}));
  const SqlValue zero = ApplyNumericType(SqlValue::Real(-0.0));
  ASSERT_TRUE(zero.real_value().has_value());
  EXPECT_TRUE(std::signbit(*zero.real_value()));
  ExpectReal(ApplyNumericType(SqlValue::Real(std::numeric_limits<double>::infinity())),
             std::numeric_limits<double>::infinity());

  ExpectReal(ApplyNumericType(TextValue("1.0")), 1.0);
  ExpectInteger(ApplyAffinity(TextValue("1.0"), TypeAffinity::Numeric), 1);
  ExpectInteger(CastValue(TextValue("1.0"), CastTarget::Numeric), 1);
  ExpectReal(CoerceNumericForArithmetic(TextValue("1.0")), 1.0);
}

TEST(SqlCast, IntegerConsumesPrefixesTruncatesAndSaturates) {
  struct Case {
    std::string_view input;
    std::int64_t expected;
  };
  const std::array cases{
      Case{.input = "123abc", .expected = 123},
      Case{.input = "-2.12e-01ABC", .expected = -2},
      Case{.input = "abc", .expected = 0},
      Case{.input = "", .expected = 0},
      Case{.input = "0x1234", .expected = 0},
      Case{
          .input = "9223372036854775808",
          .expected = std::numeric_limits<std::int64_t>::max(),
      },
      Case{
          .input = "-9223372036854775809",
          .expected = std::numeric_limits<std::int64_t>::min(),
      },
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.input);
    ExpectInteger(CastValue(TextValue(test_case.input), CastTarget::Integer), test_case.expected);
  }

  ExpectInteger(CastValue(SqlValue::Real(3.9), CastTarget::Integer), 3);
  ExpectInteger(CastValue(SqlValue::Real(-3.9), CastTarget::Integer), -3);
  ExpectInteger(
      CastValue(SqlValue::Real(std::numeric_limits<double>::infinity()), CastTarget::Integer),
      std::numeric_limits<std::int64_t>::max());
  ExpectInteger(CastValue(BlobValue("42x"), CastTarget::Integer), 42);
  ExpectNull(CastValue(SqlValue{}, CastTarget::Integer));
}

TEST(SqlCast, RealConsumesDecimalPrefixesAndDefaultsToZero) {
  ExpectReal(CastValue(TextValue("123.5abc"), CastTarget::Real), 123.5);
  ExpectReal(CastValue(TextValue("abc"), CastTarget::Real), 0.0);
  ExpectReal(CastValue(TextValue("1e309"), CastTarget::Real),
             std::numeric_limits<double>::infinity());
  ExpectReal(CastValue(SqlValue::Integer(42), CastTarget::Real), 42.0);
  ExpectReal(CastValue(BlobValue("-2.5x"), CastTarget::Real), -2.5);
  ExpectNull(CastValue(SqlValue{}, CastTarget::Real));
}

TEST(SqlCast, RealUsesSQLiteDecimalToBinaryRounding) {
  struct Case {
    std::string_view input;
    std::uint64_t expected_bits;
  };
  const std::array cases{
      Case{
          .input = "803531074237660579555.423766057955561667934E105",
          .expected_bits = UINT64_C(0x5a12fe1b2d33a348),
      },
      Case{
          .input = "4.9406564584124654e-324",
          .expected_bits = UINT64_C(0x0000000000000001),
      },
      Case{.input = "2e-324", .expected_bits = UINT64_C(0x0000000000000000)},
      Case{.input = "3e-324", .expected_bits = UINT64_C(0x0000000000000001)},
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.input);
    const SqlValue result = CastValue(TextValue(test_case.input), CastTarget::Real);
    ASSERT_TRUE(result.real_value().has_value());
    EXPECT_EQ(test_case.expected_bits, std::bit_cast<std::uint64_t>(*result.real_value()));
  }
}

TEST(SqlCast, NumericUsesPrefixParsingAndSQLiteExactIntegerRange) {
  ExpectInteger(CastValue(TextValue("123abc"), CastTarget::Numeric), 123);
  ExpectInteger(CastValue(TextValue("1.0"), CastTarget::Numeric), 1);
  ExpectInteger(CastValue(TextValue("9.223372036e14"), CastTarget::Numeric), 922337203600000);
  ExpectReal(CastValue(TextValue("9.223372036e15"), CastTarget::Numeric), 9223372036000000.0);
  ExpectInteger(CastValue(TextValue("2251799813685247.0"), CastTarget::Numeric), 2251799813685247);
  ExpectReal(CastValue(TextValue("2251799813685248.0"), CastTarget::Numeric), 2251799813685248.0);
  ExpectInteger(CastValue(TextValue("-2251799813685248.0"), CastTarget::Numeric),
                -2251799813685248);
  ExpectInteger(CastValue(TextValue("abc"), CastTarget::Numeric), 0);

  const SqlValue existing_real = CastValue(SqlValue::Real(13.0), CastTarget::Numeric);
  ExpectReal(existing_real, 13.0);
}

TEST(SqlCast, TextAndBlobCastsUseCanonicalTextBytes) {
  ExpectText(CastValue(SqlValue::Integer(123), CastTarget::Text), "123");
  ExpectText(CastValue(SqlValue::Real(1.0), CastTarget::Text), "1.0");
  ExpectText(CastValue(SqlValue::Real(-0.0), CastTarget::Text), "0.0");
  ExpectText(CastValue(BlobValue(std::string{"a\0b", 3}), CastTarget::Text),
             std::string{"a\0b", 3});
  ExpectBlob(CastValue(TextValue(std::string{"a\0b", 3}), CastTarget::Blob),
             std::string{"a\0b", 3});
  ExpectBlob(CastValue(SqlValue::Real(1.0), CastTarget::Blob), "1.0");
  ExpectNull(CastValue(SqlValue{}, CastTarget::Text));
  ExpectNull(CastValue(SqlValue{}, CastTarget::Blob));
}

TEST(SqlNumericCoercion, ObservesRealNumbersWithoutChangingArgumentStorage) {
  const std::array inputs{
      SqlValue{},
      SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
      SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
      SqlValue::Real(-0.0),
      SqlValue::Real(std::numeric_limits<double>::infinity()),
      TextValue("1.5tail"),
      BlobValue("-0.0"),
      TextValue(std::string_view{"1\0e2", 4}),
      TextValue("not numeric"),
  };
  const std::array expected{
      0.0,
      static_cast<double>(std::numeric_limits<std::int64_t>::min()),
      static_cast<double>(std::numeric_limits<std::int64_t>::max()),
      -0.0,
      std::numeric_limits<double>::infinity(),
      1.5,
      -0.0,
      1.0,
      0.0,
  };
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    const SqlValueType type = inputs[index].type();
    EXPECT_EQ(std::bit_cast<std::uint64_t>(expected[index]),
              std::bit_cast<std::uint64_t>(SqlValueAccess::RealNumber(inputs[index])));
    EXPECT_EQ(type, inputs[index].type());
  }
  EXPECT_EQ("1.5tail", inputs[5].text_value()->bytes());
  EXPECT_EQ("-0.0", AsStringView(*inputs[6].blob_value()));
  EXPECT_EQ((std::string_view{"1\0e2", 4}), inputs[7].text_value()->bytes());
}

TEST(SqlNumericCoercion, BitwiseIntegerConversionDoesNotRequireOwnedCopies) {
  EXPECT_EQ(CoerceIntegerForBitwise(SqlValue::Integer(7)), 7);
  EXPECT_EQ(CoerceIntegerForBitwise(SqlValue::Real(7.9)), 7);
  EXPECT_EQ(CoerceIntegerForBitwise(TextValue("-12.5x")), -12);
  EXPECT_EQ(CoerceIntegerForBitwise(BlobValue("42x")), 42);
  EXPECT_EQ(CoerceIntegerForBitwise(SqlValue{}), 0);
}

TEST(SqlNumericCoercion, TruthConversionMatchesSQLiteNumericPrefixes) {
  EXPECT_EQ(EvaluateSqlTruth(SqlValue{}), SqlTruthValue::Null);
  EXPECT_EQ(EvaluateSqlTruth(SqlValue::Integer(0)), SqlTruthValue::False);
  EXPECT_EQ(EvaluateSqlTruth(SqlValue::Real(-0.0)), SqlTruthValue::False);
  EXPECT_EQ(EvaluateSqlTruth(TextValue("2x")), SqlTruthValue::True);
  EXPECT_EQ(EvaluateSqlTruth(TextValue("abc")), SqlTruthValue::False);
  EXPECT_EQ(EvaluateSqlTruth(BlobValue("-3.5tail")), SqlTruthValue::True);
}

TEST(SqlValueComparison, OrdersSQLiteStorageClassesAndBinaryPayloads) {
  const SqlValue null_value;
  const SqlValue number = SqlValue::Integer(1);
  const SqlValue text = TextValue("1");
  const SqlValue blob = BlobValue("1");

  EXPECT_EQ(std::strong_ordering::less, CompareSqlValues(null_value, number));
  EXPECT_EQ(std::strong_ordering::less, CompareSqlValues(number, text));
  EXPECT_EQ(std::strong_ordering::less, CompareSqlValues(text, blob));
  EXPECT_EQ(std::strong_ordering::greater, CompareSqlValues(blob, null_value));

  EXPECT_EQ(std::strong_ordering::less, CompareSqlValues(TextValue("a"), TextValue("aa")));
  EXPECT_EQ(std::strong_ordering::less,
            CompareSqlValues(TextValue(std::string{"a\0", 2}), TextValue(std::string{"a\1", 2})));
  EXPECT_EQ(std::strong_ordering::greater,
            CompareSqlValues(BlobValue(std::string{"\xff", 1}), BlobValue(std::string{"\x7f", 1})));
}

TEST(SqlValueComparison, ComparesIntegerAndRealWithoutLosingIntegerPrecision) {
  EXPECT_EQ(std::strong_ordering::greater, CompareSqlValues(SqlValue::Integer(9007199254740993LL),
                                                            SqlValue::Real(9007199254740992.0)));
  EXPECT_EQ(std::strong_ordering::less,
            CompareSqlValues(SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
                             SqlValue::Real(9223372036854775808.0)));
  EXPECT_EQ(std::strong_ordering::equal,
            CompareSqlValues(SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                             SqlValue::Real(-9223372036854775808.0)));
  EXPECT_EQ(std::strong_ordering::equal,
            CompareSqlValues(SqlValue::Integer(0), SqlValue::Real(-0.0)));
  EXPECT_EQ(std::strong_ordering::less,
            CompareSqlValues(SqlValue::Integer(0),
                             SqlValue::Real(std::numeric_limits<double>::infinity())));
  EXPECT_EQ(std::strong_ordering::greater,
            CompareSqlValues(SqlValue::Integer(0),
                             SqlValue::Real(-std::numeric_limits<double>::infinity())));
}

TEST(SqlValueComparison, ExposesExactPrimitiveNumericOrdering) {
  EXPECT_EQ(std::strong_ordering::less, CompareSqlIntegers(1, 2));
  EXPECT_EQ(std::strong_ordering::greater, CompareSqlReals(2.0, 1.0));
  EXPECT_EQ(std::strong_ordering::greater,
            CompareSqlIntegerAndReal(9007199254740993LL, 9007199254740992.0));
  EXPECT_EQ(std::strong_ordering::less,
            CompareSqlRealAndInteger(9007199254740992.0, 9007199254740993LL));
  EXPECT_EQ(std::strong_ordering::equal, CompareSqlRealAndInteger(-0.0, 0));
}

TEST(SqlComparison, PropagatesNullForOrdinaryOperators) {
  for (const SqlComparison comparison :
       {SqlComparison::Equal, SqlComparison::NotEqual, SqlComparison::Less,
        SqlComparison::LessEqual, SqlComparison::Greater, SqlComparison::GreaterEqual}) {
    EXPECT_EQ(SqlTruthValue::Null,
              EvaluateSqlComparison(SqlValue{}, SqlValue::Integer(1), comparison));
    EXPECT_EQ(SqlTruthValue::Null,
              EvaluateSqlComparison(SqlValue::Integer(1), SqlValue{}, comparison));
  }
  EXPECT_EQ(SqlTruthValue::True,
            EvaluateSqlComparison(SqlValue::Integer(1), SqlValue::Real(1.0), SqlComparison::Equal));
  EXPECT_EQ(SqlTruthValue::False,
            EvaluateSqlComparison(SqlValue::Integer(1), TextValue("1"), SqlComparison::Equal));
}

TEST(SqlComparison, IsAndIsNotCompareNullAsAValue) {
  EXPECT_EQ(SqlTruthValue::True, EvaluateSqlComparison(SqlValue{}, SqlValue{}, SqlComparison::Is));
  EXPECT_EQ(SqlTruthValue::False,
            EvaluateSqlComparison(SqlValue{}, SqlValue{}, SqlComparison::IsNot));
  EXPECT_EQ(SqlTruthValue::False,
            EvaluateSqlComparison(SqlValue::Integer(1), SqlValue{}, SqlComparison::Is));
  EXPECT_EQ(SqlTruthValue::True,
            EvaluateSqlComparison(SqlValue::Integer(1), SqlValue{}, SqlComparison::IsNot));
  EXPECT_EQ(SqlTruthValue::True,
            EvaluateSqlComparison(SqlValue::Integer(1), SqlValue::Real(1.0), SqlComparison::Is));
  EXPECT_EQ(SqlTruthValue::False,
            EvaluateSqlComparison(SqlValue::Integer(1), TextValue("1"), SqlComparison::Is));
}

TEST(SqlValue, CopyInlineSmallBytesCoversAllLengthsAndOverlappingSelfCopies) {
  const std::string alphabet = "0123456789abcdefghij";
  SqlValue reused_text;
  SqlValue reused_blob;
  for (std::size_t len = 0U; len <= 20U; ++len) {
    const std::string_view slice(alphabet.data(), len);
    SqlValue fresh_text;
    ASSERT_TRUE(SqlValueAccess::CopyText(fresh_text, Utf8View{slice}).has_value());
    ExpectText(fresh_text, slice);
    ASSERT_NE(nullptr, fresh_text.nul_terminated_text_c_str());
    EXPECT_EQ('\0', fresh_text.nul_terminated_text_c_str()[len]);

    ASSERT_TRUE(SqlValueAccess::CopyText(reused_text, Utf8View{slice}).has_value());
    ExpectText(reused_text, slice);

    SqlValue fresh_blob;
    ASSERT_TRUE(SqlValueAccess::CopyBlob(fresh_blob, AsBytes(slice)).has_value());
    ExpectBlob(fresh_blob, slice);

    ASSERT_TRUE(SqlValueAccess::CopyBlob(reused_blob, AsBytes(slice)).has_value());
    ExpectBlob(reused_blob, slice);
  }

  // Overlapping self-copies inside Inline storage (len 1..15).
  for (std::size_t shift = 1U; shift <= 7U; ++shift) {
    SqlValue v = TextValue("0123456789abcde");
    const std::string_view tail = v.text_value()->bytes().substr(shift);
    ASSERT_TRUE(SqlValueAccess::CopyText(v, Utf8View{tail}).has_value());
    ExpectText(v, std::string_view("0123456789abcde").substr(shift));
  }
  for (std::size_t shift = 1U; shift <= 7U; ++shift) {
    SqlValue b = BlobValue("0123456789abcde");
    const ByteView tail = b.blob_value()->subspan(shift);
    ASSERT_TRUE(SqlValueAccess::CopyBlob(b, tail).has_value());
    ExpectBlob(b, std::string_view("0123456789abcde").substr(shift));
  }
}

}  // namespace
}  // namespace modern_sqlite
