#include "modern_sqlite/format/record_codec.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] constexpr std::byte Byte(std::uint8_t value) noexcept {
  return static_cast<std::byte>(value);
}

[[nodiscard]] ByteBuffer Bytes(std::initializer_list<std::uint8_t> values) {
  ByteBuffer result{ByteCount{values.size()}};
  std::size_t offset = 0;
  for (const std::uint8_t value : values) {
    result.mutable_view()[offset] = Byte(value);
    ++offset;
  }
  return result;
}

[[nodiscard]] std::vector<SqlValue> NullValues(std::size_t count) {
  std::vector<SqlValue> values;
  values.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    values.emplace_back();
  }
  return values;
}

[[nodiscard]] RecordCodecOptions LegacyOptions() noexcept {
  return RecordCodecOptions{.schema_format = RecordSchemaFormat::One};
}

void ExpectRecordError(const Result<RecordView>& result, ErrorCode code) {
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(code, result.error().code());
}

void ExpectInteger(const RecordFieldView& field, std::int64_t expected) {
  EXPECT_EQ(SqlValueType::Integer, field.type());
  ASSERT_TRUE(field.integer_value().has_value());
  EXPECT_EQ(expected, field.integer_value().value_or(0));
}

void ExpectValuePrefixComparison(std::span<const SqlValue> left, std::span<const SqlValue> right,
                                 std::span<const IndexColumnOrder> columns,
                                 std::weak_ordering expected) {
  std::vector<RecordValueComparisonKey> keys;
  for (const auto& column : columns) {
    keys.push_back(RecordValueComparisonKey{.field_index = static_cast<std::uint32_t>(keys.size()),
                                            .ordering = column});
  }
  const auto compared = CompareRecordValues(left, right, keys);
  ASSERT_TRUE(compared.has_value());
  EXPECT_EQ(expected, *compared);
}

template <typename Enum>
[[nodiscard]] constexpr Enum InvalidEnumValue(std::uint8_t value) noexcept {
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  return static_cast<Enum>(value);
}

TEST(RecordColumnField, SharesConsumedSerialClassesWithoutChangingPayloadDecoding) {
  const std::array classes{
      SqlValueType::Null,    SqlValueType::Integer, SqlValueType::Integer, SqlValueType::Integer,
      SqlValueType::Integer, SqlValueType::Integer, SqlValueType::Integer, SqlValueType::Real,
      SqlValueType::Integer, SqlValueType::Integer, SqlValueType::Null,    SqlValueType::Null,
      SqlValueType::Blob,    SqlValueType::Text,
  };
  for (std::size_t index = 0; index < classes.size(); ++index) {
    const RecordColumnField field{.serial_type = static_cast<std::uint32_t>(index),
                                  .offset = ByteOffset{},
                                  .size = ByteCount{}};
    EXPECT_EQ(classes[index], field.type());
  }
  const auto nan = Bytes({0x7f, 0xf8, 0, 0, 0, 0, 0, 0});
  const RecordColumnField real{.serial_type = 7, .offset = ByteOffset{}, .size = ByteCount{8}};
  EXPECT_EQ(SqlValueType::Real, real.type());
  const auto decoded = RecordFieldView::ParseColumn(real.serial_type, nan.view());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(SqlValueType::Null, decoded->type());
  EXPECT_FALSE(InterpretRecordSerialType(10).has_value());
  EXPECT_FALSE(InterpretRecordSerialType(11).has_value());
  EXPECT_FALSE(InterpretRecordSerialType(8, LegacyOptions()).has_value());
}

TEST(RecordColumnLayout, DefersUnrequestedHeaderAndTrailingPayloadErrors) {
  const std::array records{
      Bytes({3, 1, 0x80, 42}),
      Bytes({3, 1, 13, 42, 127}),
  };
  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(2).has_value());
  for (const ByteBuffer& record : records) {
    ASSERT_TRUE(layout.Reset(record.view(), record.size()).has_value());
    EXPECT_TRUE(layout.needs_header(0));
    const auto first = layout.field(0, record.view());
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(first->has_value());
    EXPECT_EQ(ByteOffset{3}, (*first)->offset);
    EXPECT_EQ(ByteCount{1}, (*first)->size);
    const auto value =
        RecordFieldView::ParseColumn((*first)->serial_type, record.view().subspan(3, 1));
    ASSERT_TRUE(value.has_value());
    ExpectInteger(*value, 42);
    EXPECT_FALSE(layout.needs_header(0));
    const auto cached = layout.field(0, {});
    ASSERT_TRUE(cached.has_value());
    ASSERT_TRUE(cached->has_value());
    EXPECT_EQ((*first)->offset, (*cached)->offset);
    const auto requested = layout.field(1, record.view());
    ASSERT_FALSE(requested.has_value());
    EXPECT_EQ(ErrorCode::Corruption, requested.error().code());
    ExpectRecordError(RecordView::Parse(record.view()), ErrorCode::Corruption);
  }
}

TEST(RecordColumnLayout, DistinguishesMissingFieldsFromNativeNullAndConstantCodes) {
  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(2).has_value());
  const ByteBuffer zero_header = Bytes({0});
  ASSERT_TRUE(layout.Reset(zero_header.view(), zero_header.size()).has_value());
  const auto missing = layout.field(0, {});
  ASSERT_TRUE(missing.has_value());
  EXPECT_FALSE(missing->has_value());
  ExpectRecordError(RecordView::Parse(zero_header.view()), ErrorCode::Corruption);

  constexpr std::array<std::uint8_t, 7> kCodes{0, 8, 9, 10, 11, 12, 13};
  for (const auto code : kCodes) {
    SCOPED_TRACE(code);
    const ByteBuffer record = Bytes({2, code});
    ASSERT_TRUE(layout.Reset(record.view(), record.size(), LegacyOptions()).has_value());
    const auto field = layout.field(0, record.view());
    ASSERT_TRUE(field.has_value());
    ASSERT_TRUE(field->has_value());
    const auto value = RecordFieldView::ParseColumn((*field)->serial_type, {});
    ASSERT_TRUE(value.has_value());
    if (code == 8U || code == 9U) {
      ExpectInteger(*value, static_cast<std::int64_t>(code - 8U));
    } else if (code == 12U) {
      ASSERT_EQ(SqlValueType::Blob, value->type());
      EXPECT_TRUE(value->blob_value()->empty());
    } else if (code == 13U) {
      ASSERT_EQ(SqlValueType::Text, value->type());
      EXPECT_TRUE(value->text_value()->empty());
    } else {
      EXPECT_EQ(SqlValueType::Null, value->type());
    }
    if (code >= 8U && code <= 11U) {
      ExpectRecordError(RecordView::Parse(record.view(), LegacyOptions()), ErrorCode::Corruption);
    }
  }
}

TEST(RecordColumnLayout, ChecksBoundsAndRetriesAfterIncompleteHeaderInput) {
  RecordColumnLayout layout;
  const auto unprepared = layout.field(0, {});
  ASSERT_FALSE(unprepared.has_value());
  EXPECT_EQ(ErrorCode::Misuse, unprepared.error().code());
  const auto excessive = layout.Prepare(kMaximumRecordFieldCount + 1U);
  ASSERT_FALSE(excessive.has_value());
  EXPECT_EQ(ErrorCode::Misuse, excessive.error().code());
  ASSERT_TRUE(layout.Prepare(2).has_value());
  const ByteBuffer record = Bytes({3, 1, 1, 42, 43});
  ASSERT_TRUE(layout.Reset(record.view().first(1), record.size()).has_value());
  const auto truncated = layout.field(0, record.view().first(2));
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::Corruption, truncated.error().code());
  const auto retried = layout.field(0, record.view().first(3));
  ASSERT_TRUE(retried.has_value());
  ASSERT_TRUE(retried->has_value());
  const auto next = layout.field(1, record.view().first(3));
  ASSERT_TRUE(next.has_value());
  ASSERT_TRUE(next->has_value());
  EXPECT_EQ(ByteOffset{4}, (*next)->offset);
  const auto outside = layout.field(2, record.view());
  ASSERT_FALSE(outside.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, outside.error().code());
  const ByteBuffer empty_header = Bytes({1});
  const auto invalid = layout.Reset(empty_header.view(), empty_header.size());
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ErrorCode::Corruption, invalid.error().code());
  const auto wrong_payload = RecordFieldView::ParseColumn(7, record.view().first(1));
  ASSERT_FALSE(wrong_payload.has_value());
  EXPECT_EQ(ErrorCode::Corruption, wrong_payload.error().code());
}

TEST(RecordColumnLayout, RejectsOversizedSerialVarintAndReportsInlineMissingFields) {
  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(2).has_value());

  // Varint serial type exceeding UINT32_MAX must return Corruption (no clamping).
  // Header size 7, followed by 6-byte varint 0x81 0x80 0x80 0x80 0x80 0x00 = 2^35.
  const ByteBuffer huge_serial = Bytes({7, 0x81, 0x80, 0x80, 0x80, 0x80, 0x00});
  ASSERT_TRUE(layout.Reset(huge_serial.view(), huge_serial.size()).has_value());
  const auto overflow = layout.field(0, huge_serial.view());
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(ErrorCode::Corruption, overflow.error().code());

  // TryReadInlineRecordField returns Missing when index >= field_count on a valid record.
  const ByteBuffer short_rec = Bytes({2, 8});
  EXPECT_EQ(FastRecordScalarKind::Missing, TryReadInlineRecordField(short_rec.view(), 1U).kind);
  EXPECT_EQ(FastRecordScalarKind::Missing, TryReadInlineRecordField(short_rec.view(), 5U).kind);

  // Raw serial-type 7 IEEE-754 NaN payload canonicalizes to SQL NULL in inline/local fast readers.
  const ByteBuffer nan_rec = Bytes({2, 7, 0x7F, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  EXPECT_EQ(FastRecordScalarKind::Null, TryReadInlineRecordField(nan_rec.view(), 0U).kind);
  EXPECT_EQ(FastRecordScalarKind::Null,
            layout.TryReadLocalScalar(nan_rec.view(), 0U, /*already_reset=*/false).kind);
  EXPECT_EQ(0, DecodeRecordSignedIntFast(nan_rec.view(), 10U));
}

TEST(RecordIntCodecPrimitives, RoundTripsEverySignedIntegerBoundary) {
  constexpr std::array<std::int64_t, 26> kValues{
      0,
      1,
      -1,
      -128,
      -129,
      127,
      128,
      -32768,
      -32769,
      32767,
      32768,
      -8388608,
      -8388609,
      8388607,
      8388608,
      std::numeric_limits<std::int32_t>::min(),
      static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()) - 1,
      std::numeric_limits<std::int32_t>::max(),
      static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) + 1,
      -140737488355328LL,
      -140737488355329LL,
      140737488355327LL,
      140737488355328LL,
      std::numeric_limits<std::int64_t>::min(),
      std::numeric_limits<std::int64_t>::max(),
      42,
  };
  for (const bool allow_const : {true, false}) {
    for (const std::int64_t v : kValues) {
      SCOPED_TRACE(v);
      const RecordIntSpec spec = SelectRecordIntSpec(v, allow_const);
      ASSERT_TRUE(IsRecordIntSerialType(spec.serial_type, allow_const));
      EXPECT_EQ(spec.byte_len, RecordSmallSerialTypeByteSize(spec.serial_type));
      std::array<std::byte, 16> buf{};
      EncodeRecordSignedInt(buf.data(), v, spec.byte_len);
      EXPECT_EQ(v, DecodeRecordSignedInt(buf.data(), spec.serial_type));
      EXPECT_EQ(v, DecodeRecordSignedIntFast(ByteView{buf.data(), buf.size()}, spec.serial_type));
      EXPECT_EQ(v,
                DecodeRecordSignedIntFast(ByteView{buf.data(), spec.byte_len}, spec.serial_type));
    }
  }
}

TEST(RecordFieldView, RetainsValuesInReusableCallerStorageWithoutChangingLogicalBytes) {
  const std::array values{
      SqlValue::Text(std::string(256, 'a')),
      SqlValue::Text(std::string{"b\0c", 3}),
      SqlValue::Blob(Bytes({0x00, 0xff})),
      SqlValue::Integer(-7),
      SqlValue::Real(3.25),
      SqlValue{},
      SqlValue::Text(""),
      SqlValue::Blob(ByteBuffer{}),
  };
  const auto encoded = EncodeRecord(values);
  ASSERT_TRUE(encoded.has_value());
  const auto record = RecordView::Parse(encoded->view());
  ASSERT_TRUE(record.has_value());
  ByteBuffer storage;
  const std::byte* retained_address = nullptr;
  for (std::size_t index = 0; index < values.size(); ++index) {
    SCOPED_TRACE(index);
    const auto field = record->field(index);
    ASSERT_TRUE(field.has_value());
    const auto retained = field->CopyTo(storage);
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(values[index].type(), retained->type());
    EXPECT_TRUE(CompareRecordFields(*field, *retained, BinaryCollation()) ==
                std::weak_ordering::equivalent);
    if (index == 0U) {
      retained_address = storage.view().data();
    }
    EXPECT_EQ(retained_address, storage.view().data());
    EXPECT_EQ(256U, storage.size().value());
    if (const auto text = retained->text_value(); text.has_value()) {
      ASSERT_TRUE(values[index].text_value().has_value());
      EXPECT_EQ(values[index].text_value()->bytes(), text->bytes());
      if (!text->bytes().empty()) {
        EXPECT_NE(field->text_value()->data(), text->data());
      }
    }
    if (const auto blob = retained->blob_value(); blob.has_value()) {
      ASSERT_TRUE(values[index].blob_value().has_value());
      EXPECT_TRUE(std::ranges::equal(*values[index].blob_value(), *blob));
      if (!blob->empty()) {
        EXPECT_NE(field->blob_value()->data(), blob->data());
      }
    }
  }
}

TEST(RecordFieldView, RetainedBytesOutliveTheSourceRecord) {
  ByteBuffer storage;
  RecordFieldView retained;
  {
    const std::array values{SqlValue::Text("retained")};
    const auto encoded = EncodeRecord(values);
    ASSERT_TRUE(encoded.has_value());
    const auto record = RecordView::Parse(encoded->view());
    ASSERT_TRUE(record.has_value());
    const auto field = record->field(0);
    ASSERT_TRUE(field.has_value());
    const auto copied = field->CopyTo(storage);
    ASSERT_TRUE(copied.has_value());
    retained = *copied;
  }
  ASSERT_TRUE(retained.text_value().has_value());
  EXPECT_EQ("retained", retained.text_value()->bytes());
}

TEST(RecordFieldView, ComparesBorrowedFieldsThroughCanonicalCollationAndNumericRules) {
  const std::array values{
      SqlValue::Integer(9007199254740993LL),
      SqlValue::Real(9007199254740992.0),
      SqlValue::Text("Alpha"),
      SqlValue::Text("alpha"),
      SqlValue::Text("Alpha "),
      SqlValue{},
      SqlValue::Blob(Bytes({0x41})),
  };
  const auto encoded = EncodeRecord(values);
  ASSERT_TRUE(encoded.has_value());
  const auto record = RecordView::Parse(encoded->view());
  ASSERT_TRUE(record.has_value());
  auto cursor = record->cursor();
  std::array<RecordFieldView, 7> fields;
  for (auto& field : fields) {
    const auto current = cursor.Next();
    ASSERT_TRUE(current.has_value());
    field = *current;
  }
  EXPECT_TRUE(CompareRecordFields(fields[0], fields[1], BinaryCollation()) ==
              std::weak_ordering::greater);
  EXPECT_TRUE(CompareRecordFields(fields[1], fields[0], BinaryCollation()) ==
              std::weak_ordering::less);
  EXPECT_TRUE(CompareRecordFields(fields[2], fields[3], NoCaseCollation()) ==
              std::weak_ordering::equivalent);
  EXPECT_TRUE(CompareRecordFields(fields[2], fields[3], BinaryCollation()) ==
              std::weak_ordering::less);
  EXPECT_TRUE(CompareRecordFields(fields[2], fields[4], RTrimCollation()) ==
              std::weak_ordering::equivalent);
  EXPECT_TRUE(CompareRecordFields(fields[5], fields[5], BinaryCollation()) ==
              std::weak_ordering::equivalent);
  EXPECT_TRUE(CompareRecordFields(fields[5], fields[2], BinaryCollation()) ==
              std::weak_ordering::less);
  EXPECT_TRUE(CompareRecordFields(fields[6], fields[2], BinaryCollation()) ==
              std::weak_ordering::greater);
}

TEST(RecordSerialType, SelectsSmallestSQLiteIntegerWidth) {
  struct Vector {
    std::int64_t value;
    std::uint64_t code;
    std::size_t payload_size;
  };
  constexpr std::array<Vector, 25> kVectors{{
      {.value = std::numeric_limits<std::int64_t>::min(), .code = 6, .payload_size = 8},
      {.value = -140737488355329LL, .code = 6, .payload_size = 8},
      {.value = -140737488355328LL, .code = 5, .payload_size = 6},
      {.value = -2147483649LL, .code = 5, .payload_size = 6},
      {.value = -2147483648LL, .code = 4, .payload_size = 4},
      {.value = -8388609LL, .code = 4, .payload_size = 4},
      {.value = -8388608LL, .code = 3, .payload_size = 3},
      {.value = -32769, .code = 3, .payload_size = 3},
      {.value = -32768, .code = 2, .payload_size = 2},
      {.value = -129, .code = 2, .payload_size = 2},
      {.value = -128, .code = 1, .payload_size = 1},
      {.value = -1, .code = 1, .payload_size = 1},
      {.value = 0, .code = 8, .payload_size = 0},
      {.value = 1, .code = 9, .payload_size = 0},
      {.value = 2, .code = 1, .payload_size = 1},
      {.value = 127, .code = 1, .payload_size = 1},
      {.value = 128, .code = 2, .payload_size = 2},
      {.value = 32767, .code = 2, .payload_size = 2},
      {.value = 32768, .code = 3, .payload_size = 3},
      {.value = 8388607, .code = 3, .payload_size = 3},
      {.value = 8388608, .code = 4, .payload_size = 4},
      {.value = 2147483647LL, .code = 4, .payload_size = 4},
      {.value = 2147483648LL, .code = 5, .payload_size = 6},
      {.value = 140737488355327LL, .code = 5, .payload_size = 6},
      {.value = 140737488355328LL, .code = 6, .payload_size = 8},
  }};

  for (const Vector& vector : kVectors) {
    const SqlValue value = SqlValue::Integer(vector.value);
    const auto serial_type = SelectRecordSerialType(value);

    ASSERT_TRUE(serial_type.has_value()) << vector.value;
    EXPECT_EQ(vector.code, serial_type->code());
    EXPECT_EQ(vector.payload_size, serial_type->payload_size().value());
    EXPECT_EQ(SqlValueType::Integer, serial_type->value_type());
  }
}

TEST(RecordSerialType, UsesOneByteIntegersBeforeSchemaFormatFour) {
  constexpr std::array<RecordSchemaFormat, 3> kLegacyFormats{
      RecordSchemaFormat::One,
      RecordSchemaFormat::Two,
      RecordSchemaFormat::Three,
  };
  for (const RecordSchemaFormat format : kLegacyFormats) {
    for (const std::int64_t value : {0, 1}) {
      const SqlValue integer = SqlValue::Integer(value);
      const auto serial_type =
          SelectRecordSerialType(integer, RecordCodecOptions{.schema_format = format});

      ASSERT_TRUE(serial_type.has_value());
      EXPECT_EQ(1U, serial_type->code());
      EXPECT_EQ(1U, serial_type->payload_size().value());
    }
  }
}

TEST(RecordSerialType, SelectsNullRealTextAndBlobTypes) {
  const SqlValue null;
  const SqlValue real = SqlValue::Real(3.25);
  const SqlValue text = SqlValue::Text(std::string{"a\0b", 3});
  const SqlValue blob = SqlValue::Blob(Bytes({0x00, 0xff}));
  const SqlValue empty_text = SqlValue::Text("");
  const SqlValue empty_blob = SqlValue::Blob(ByteBuffer{});

  const auto null_type = SelectRecordSerialType(null);
  const auto real_type = SelectRecordSerialType(real);
  const auto text_type = SelectRecordSerialType(text);
  const auto blob_type = SelectRecordSerialType(blob);
  const auto empty_text_type = SelectRecordSerialType(empty_text);
  const auto empty_blob_type = SelectRecordSerialType(empty_blob);

  ASSERT_TRUE(null_type.has_value());
  ASSERT_TRUE(real_type.has_value());
  ASSERT_TRUE(text_type.has_value());
  ASSERT_TRUE(blob_type.has_value());
  ASSERT_TRUE(empty_text_type.has_value());
  ASSERT_TRUE(empty_blob_type.has_value());
  EXPECT_EQ(0U, null_type->code());
  EXPECT_EQ(7U, real_type->code());
  EXPECT_EQ(19U, text_type->code());
  EXPECT_EQ(16U, blob_type->code());
  EXPECT_EQ(13U, empty_text_type->code());
  EXPECT_EQ(12U, empty_blob_type->code());
}

TEST(RecordSerialType, InterpretsEveryPersistentStorageClass) {
  struct Vector {
    std::uint64_t code;
    SqlValueType type;
    std::size_t payload_size;

    constexpr Vector(std::uint64_t vector_code, SqlValueType vector_type,
                     std::size_t vector_payload_size) noexcept
        : code(vector_code), type(vector_type), payload_size(vector_payload_size) {}
  };
  constexpr std::array<Vector, 14> kVectors{{
      {0, SqlValueType::Null, 0},
      {1, SqlValueType::Integer, 1},
      {2, SqlValueType::Integer, 2},
      {3, SqlValueType::Integer, 3},
      {4, SqlValueType::Integer, 4},
      {5, SqlValueType::Integer, 6},
      {6, SqlValueType::Integer, 8},
      {7, SqlValueType::Real, 8},
      {8, SqlValueType::Integer, 0},
      {9, SqlValueType::Integer, 0},
      {12, SqlValueType::Blob, 0},
      {13, SqlValueType::Text, 0},
      {128, SqlValueType::Blob, 58},
      {129, SqlValueType::Text, 58},
  }};

  for (const Vector& vector : kVectors) {
    const auto serial_type = InterpretRecordSerialType(vector.code);

    ASSERT_TRUE(serial_type.has_value()) << vector.code;
    EXPECT_EQ(vector.code, serial_type->code());
    EXPECT_EQ(vector.type, serial_type->value_type());
    EXPECT_EQ(vector.payload_size, serial_type->payload_size().value());
  }
}

TEST(RecordSerialType, RejectsSchemaAndReservedCodes) {
  constexpr std::array<std::uint64_t, 2> kFormatFourCodes{8, 9};
  for (const std::uint64_t code : kFormatFourCodes) {
    const auto result = InterpretRecordSerialType(code, LegacyOptions());

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Corruption, result.error().code());
  }
  constexpr std::array<std::uint64_t, 2> kReservedCodes{10, 11};
  for (const std::uint64_t code : kReservedCodes) {
    const auto result = InterpretRecordSerialType(code);

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Corruption, result.error().code());
  }
}

TEST(RecordCodec, EncodesCanonicalHeaderSizeTransitions) {
  std::vector<SqlValue> short_header = NullValues(126);
  std::vector<SqlValue> long_header = NullValues(127);

  const auto short_record = EncodeRecord(short_header);
  const auto long_record = EncodeRecord(long_header);

  ASSERT_TRUE(short_record.has_value());
  ASSERT_TRUE(long_record.has_value());
  ASSERT_EQ(127U, short_record->size().value());
  ASSERT_EQ(129U, long_record->size().value());
  EXPECT_EQ(Byte(0x7f), short_record->view()[0]);
  EXPECT_TRUE(std::ranges::all_of(short_record->view().subspan(1),
                                  [](std::byte value) { return value == Byte(0x00); }));
  EXPECT_EQ(Byte(0x81), long_record->view()[0]);
  EXPECT_EQ(Byte(0x01), long_record->view()[1]);
  EXPECT_TRUE(std::ranges::all_of(long_record->view().subspan(2),
                                  [](std::byte value) { return value == Byte(0x00); }));

  const auto short_view = RecordView::Parse(short_record->view());
  const auto long_view = RecordView::Parse(long_record->view());
  ASSERT_TRUE(short_view.has_value());
  ASSERT_TRUE(long_view.has_value());
  EXPECT_EQ(126U, short_view->field_count());
  EXPECT_EQ(127U, long_view->field_count());
}

TEST(RecordCodec, RejectsEmptyAndOversizedFieldSets) {
  const std::span<const SqlValue> no_values;
  std::vector<SqlValue> too_many_values = NullValues(65535);

  const auto empty = EncodeRecord(no_values);
  const auto too_many = EncodeRecord(too_many_values);

  ASSERT_FALSE(empty.has_value());
  ASSERT_FALSE(too_many.has_value());
  EXPECT_EQ(ErrorCode::Misuse, empty.error().code());
  EXPECT_EQ(ErrorCode::TooLarge, too_many.error().code());
}

TEST(RecordCodec, AcceptsMaximumWithoutRowidIndexFieldCount) {
  std::vector<SqlValue> values = NullValues(65534);

  const auto encoded = EncodeRecord(values);

  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(65537U, encoded->size().value());
  const auto record = RecordView::Parse(encoded->view());
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(values.size(), record->field_count());
}

TEST(RecordPrefixViewTest, BorrowsOnlyAvailableInitialFieldsFromIndependentBytes) {
  const ByteBuffer encoded = Bytes({
      0x09, 0x00, 0x08, 0x09, 0x02, 0x07, 0x17, 0x10, 0x01, 0x00, 0x80, 0x7f, 0xf8, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x6c, 0x70, 0x68, 0x61, 0x00, 0xff, 0xff,
  });
  constexpr std::array<std::size_t, 8> kPrefixSizes{9, 9, 9, 11, 19, 24, 26, 27};
  const auto header = RecordPrefixView::RequiredHeaderSize(encoded.view().first(1), encoded.size());
  ASSERT_TRUE(header.has_value());
  EXPECT_EQ(ByteCount{9}, *header);

  for (std::size_t count = 1; count <= kPrefixSizes.size(); ++count) {
    SCOPED_TRACE(count);
    const auto required = RecordPrefixView::RequiredPrefixSize(
        encoded.view().first(header->value()), encoded.size(), count);
    ASSERT_TRUE(required.has_value());
    EXPECT_EQ(ByteCount{kPrefixSizes[count - 1U]}, *required);
    const auto prefix =
        RecordPrefixView::Parse(encoded.view().first(required->value()), encoded.size(), count);
    ASSERT_TRUE(prefix.has_value());
    EXPECT_EQ(8U, prefix->complete_field_count());
    EXPECT_EQ(count, prefix->field_count());
    EXPECT_EQ(*header, prefix->header_size());
    EXPECT_EQ(encoded.view().data(), prefix->encoded().data());
    EXPECT_EQ(required->value(), prefix->encoded().size());
    RecordCursor cursor = prefix->cursor();
    for (std::size_t index = 0; index < count; ++index) {
      const auto field = cursor.Next();
      ASSERT_TRUE(field.has_value());
      switch (index) {
        case 0:
        case 4:
          EXPECT_EQ(SqlValueType::Null, field->type());
          break;
        case 1:
          ExpectInteger(*field, 0);
          break;
        case 2:
          ExpectInteger(*field, 1);
          break;
        case 3:
          ExpectInteger(*field, 128);
          break;
        case 5:
          ASSERT_TRUE(field->text_value().has_value());
          EXPECT_EQ("Alpha", field->text_value()->bytes());
          EXPECT_EQ(AsStringView(encoded.view()).data() + 19, field->text_value()->bytes().data());
          break;
        case 6:
          ASSERT_TRUE(field->blob_value().has_value());
          EXPECT_TRUE(std::ranges::equal(encoded.view().subspan(24, 2), *field->blob_value()));
          break;
        case 7:
          ExpectInteger(*field, -1);
          break;
        default:
          FAIL() << "unexpected independent record field";
      }
    }
    EXPECT_EQ(0U, cursor.remaining());
    EXPECT_FALSE(cursor.Next().has_value());
  }

  const auto supplied_complete = RecordPrefixView::Parse(encoded.view(), encoded.size(), 1);
  ASSERT_TRUE(supplied_complete.has_value());
  EXPECT_EQ(9U, supplied_complete->encoded().size());
  EXPECT_FALSE(RecordView::Parse(encoded.view().first(9)).has_value());
}

TEST(RecordPrefixViewTest, PreservesComparisonSemanticsAndStoredWidthErrors) {
  const ByteBuffer encoded = Bytes({0x04, 0x17, 0x01, 0x00, 0x41, 0x6c, 0x70, 0x68, 0x61, 0x07});
  const auto complete = RecordView::Parse(encoded.view());
  const auto prefix = RecordPrefixView::Parse(encoded.view().first(9), encoded.size(), 1);
  ASSERT_TRUE(complete.has_value());
  ASSERT_TRUE(prefix.has_value());
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation()},
  };
  const std::array<SqlValue, 1> key{SqlValue::Text("aLPHa")};
  for (const EqualPrefixResult policy :
       {EqualPrefixResult::Less, EqualPrefixResult::Equivalent, EqualPrefixResult::Greater}) {
    const auto expected = CompareIndexRecord(*complete, key, columns, policy);
    const auto actual = CompareIndexRecord(*prefix, key, columns, policy);
    ASSERT_TRUE(expected.has_value());
    ASSERT_TRUE(actual.has_value());
    EXPECT_EQ(expected->ordering, actual->ordering);
    EXPECT_EQ(expected->equivalent_prefix, actual->equivalent_prefix);
  }
  for (const std::string_view value : {"aardvark", "zebra"}) {
    const std::array<SqlValue, 1> unequal{SqlValue::Text(std::string{value})};
    const auto expected = CompareIndexRecord(*complete, unequal, columns);
    const auto actual = CompareIndexRecord(*prefix, unequal, columns);
    ASSERT_TRUE(expected.has_value());
    ASSERT_TRUE(actual.has_value());
    EXPECT_EQ(expected->ordering, actual->ordering);
    EXPECT_FALSE(actual->equivalent_prefix);
  }

  const std::array<SqlValue, 2> longer{SqlValue::Text("Alpha"), SqlValue::Integer(7)};
  const auto unavailable = CompareIndexRecord(*prefix, longer, columns);
  ASSERT_FALSE(unavailable.has_value());
  EXPECT_EQ(ErrorCode::Misuse, unavailable.error().code());
  const auto unavailable_record = CompareRecordPrefixes(*prefix, *complete, columns);
  ASSERT_FALSE(unavailable_record.has_value());
  EXPECT_EQ(ErrorCode::Misuse, unavailable_record.error().code());
  const ByteBuffer one_field = Bytes({0x02, 0x09});
  const auto shorter = RecordPrefixView::Parse(one_field.view(), one_field.size(), 2);
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(1U, shorter->complete_field_count());
  EXPECT_EQ(1U, shorter->field_count());
  const auto malformed = CompareIndexRecord(*shorter, longer, columns);
  ASSERT_FALSE(malformed.has_value());
  EXPECT_EQ(ErrorCode::Corruption, malformed.error().code());
}

TEST(RecordPrefixViewTest, RejectsMalformedUnrequestedMetadataAndMissingPrefixBytes) {
  const std::array<ByteBuffer, 8> malformed{
      Bytes({}),
      Bytes({0x80}),
      Bytes({0x03, 0x01, 0x0a, 0x07}),
      Bytes({0x03, 0x01, 0x0b, 0x07}),
      Bytes({0x03, 0x01, 0x80, 0x07}),
      Bytes({0x03, 0x01, 0x10, 0x07}),
      Bytes({0x03, 0x01, 0x00, 0x07, 0xaa}),
      Bytes({0x86, 0x80, 0x04}),
  };
  for (const ByteBuffer& encoded : malformed) {
    const auto prefix = RecordPrefixView::Parse(encoded.view(), encoded.size(), 1);
    const auto required = RecordPrefixView::RequiredPrefixSize(encoded.view(), encoded.size(), 1);
    ASSERT_FALSE(prefix.has_value());
    ASSERT_FALSE(required.has_value());
    EXPECT_EQ(ErrorCode::Corruption, prefix.error().code());
    EXPECT_EQ(ErrorCode::Corruption, required.error().code());
  }

  const ByteBuffer integer = Bytes({0x02, 0x01, 0x07});
  const auto truncated = RecordPrefixView::Parse(integer.view().first(2), integer.size(), 1);
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(ErrorCode::Corruption, truncated.error().code());
  const auto oversized_input = RecordPrefixView::Parse(integer.view(), ByteCount{2}, 1);
  ASSERT_FALSE(oversized_input.has_value());
  EXPECT_EQ(ErrorCode::Corruption, oversized_input.error().code());
  const auto invalid_width = RecordPrefixView::Parse(integer.view(), integer.size(), 0);
  ASSERT_FALSE(invalid_width.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_width.error().code());

  const ByteBuffer legacy_suffix = Bytes({0x03, 0x01, 0x08, 0x07});
  const auto legacy =
      RecordPrefixView::Parse(legacy_suffix.view(), legacy_suffix.size(), 1, LegacyOptions());
  ASSERT_FALSE(legacy.has_value());
  EXPECT_EQ(ErrorCode::Corruption, legacy.error().code());
}

TEST(RecordPrefixViewTest, SharesComparisonForAllStorageClassesAndOrderingPolicies) {
  const std::array<SqlValue, 7> values{
      SqlValue{},
      SqlValue::Integer(-1),
      SqlValue::Integer(9007199254740993LL),
      SqlValue::Real(9007199254740992.0),
      SqlValue::Real(1.25),
      SqlValue::Text("Alpha"),
      SqlValue::Blob(Bytes({0x00, 0xff})),
  };
  const auto source_bytes = EncodeRecord(values);
  ASSERT_TRUE(source_bytes.has_value());
  const auto source = RecordView::Parse(source_bytes->view());
  ASSERT_TRUE(source.has_value());
  const std::array<IndexColumnOrder, 4> policies{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
      IndexColumnOrder{RTrimCollation(), IndexSortDirection::Descending},
  };
  for (std::size_t stored = 0; stored < values.size(); ++stored) {
    SCOPED_TRACE(stored);
    const auto field = source->field(stored);
    ASSERT_TRUE(field.has_value());
    const std::array<SqlValue, 2> fields{
        field->ToOwned(),
        SqlValue::Blob(ByteBuffer{ByteCount{32}}),
    };
    const auto encoded = EncodeRecord(fields);
    ASSERT_TRUE(encoded.has_value());
    const auto complete = RecordView::Parse(encoded->view());
    const auto required = RecordPrefixView::RequiredPrefixSize(encoded->view(), encoded->size(), 1);
    ASSERT_TRUE(complete.has_value());
    ASSERT_TRUE(required.has_value());
    const auto prefix =
        RecordPrefixView::Parse(encoded->view().first(required->value()), encoded->size(), 1);
    ASSERT_TRUE(prefix.has_value());
    for (std::size_t searched = 0; searched < values.size(); ++searched) {
      SCOPED_TRACE(searched);
      const auto key = std::span{values}.subspan(searched, 1);
      for (const IndexColumnOrder& policy : policies) {
        const std::span<const IndexColumnOrder> columns{&policy, 1};
        const auto expected = CompareIndexRecord(*complete, key, columns);
        const auto actual = CompareIndexRecord(*prefix, key, columns);
        ASSERT_TRUE(expected.has_value());
        ASSERT_TRUE(actual.has_value());
        EXPECT_EQ(expected->ordering, actual->ordering);
        EXPECT_EQ(expected->equivalent_prefix, actual->equivalent_prefix);
      }
    }
  }
}

TEST(RecordPrefixViewTest, ValidatesCompleteLargeHeadersAndStructuralLimits) {
  std::vector<SqlValue> fields = NullValues(kMaximumRecordFieldCount);
  const auto encoded = EncodeRecord(fields);
  ASSERT_TRUE(encoded.has_value());
  const auto header =
      RecordPrefixView::RequiredHeaderSize(encoded->view().first(3), encoded->size());
  ASSERT_TRUE(header.has_value());
  EXPECT_EQ(encoded->size(), *header);
  const auto prefix = RecordPrefixView::Parse(encoded->view(), encoded->size(), 1);
  ASSERT_TRUE(prefix.has_value());
  EXPECT_EQ(kMaximumRecordFieldCount, prefix->complete_field_count());
  EXPECT_EQ(1U, prefix->field_count());
  RecordCursor cursor = prefix->cursor();
  ASSERT_TRUE(cursor.Next().has_value());
  EXPECT_FALSE(cursor.Next().has_value());

  ByteBuffer too_many{ByteCount{65538}};
  too_many.mutable_view()[0] = Byte(0x84);
  too_many.mutable_view()[1] = Byte(0x80);
  too_many.mutable_view()[2] = Byte(0x02);
  const auto excessive = RecordPrefixView::Parse(too_many.view(), too_many.size(), 1);
  ASSERT_FALSE(excessive.has_value());
  EXPECT_EQ(ErrorCode::Corruption, excessive.error().code());
  const auto too_large = RecordPrefixView::RequiredHeaderSize(
      encoded->view().first(3), ByteCount{std::numeric_limits<std::size_t>::max()});
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(ErrorCode::Corruption, too_large.error().code());
}

TEST(RecordCodec, ReportsTheExactEncodedSize) {
  std::vector<SqlValue> values;
  values.push_back(SqlValue::Integer(128));
  values.push_back(SqlValue::Real(3.25));
  values.push_back(SqlValue::Text(std::string(58, 'x')));
  values.push_back(SqlValue::Blob(Bytes({0x00, 0xff})));

  const auto measured = EncodedRecordSize(values);
  const auto encoded = EncodeRecord(values);

  ASSERT_TRUE(measured.has_value());
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(encoded->size(), *measured);
}

TEST(RecordCodec, EncodesIntoCallerOwnedStorage) {
  const std::array<SqlValue, 4> values{
      SqlValue::Integer(128),
      SqlValue::Real(3.25),
      SqlValue::Text(std::string(58, 'x')),
      SqlValue::Blob(Bytes({0x00, 0xff})),
  };
  const auto measured_result = EncodedRecordSize(values);
  ASSERT_TRUE(measured_result.has_value());
  const ByteCount measured = *measured_result;
  std::vector<std::byte> storage(measured.value());

  const auto written = EncodeRecordInto(values, storage);
  const auto allocated = EncodeRecord(values);

  ASSERT_TRUE(written.has_value());
  ASSERT_TRUE(allocated.has_value());
  EXPECT_EQ(measured, *written);
  EXPECT_TRUE(std::ranges::equal(storage, allocated->view()));

  const auto too_small =
      EncodeRecordInto(values, MutableByteView{storage}.first(storage.size() - 1U));
  ASSERT_FALSE(too_small.has_value());
  EXPECT_EQ(ErrorCode::Misuse, too_small.error().code());
}

TEST(RecordCodec, AcceptsSQLiteCompatibleOverlongVarints) {
  const ByteBuffer overlong_header = Bytes({0x80, 0x03, 0x00});
  const ByteBuffer overlong_serial_type = Bytes({0x03, 0x80, 0x00});

  const auto header_view = RecordView::Parse(overlong_header.view());
  const auto serial_view = RecordView::Parse(overlong_serial_type.view());

  ASSERT_TRUE(header_view.has_value());
  ASSERT_TRUE(serial_view.has_value());
  EXPECT_EQ(1U, header_view->field_count());
  EXPECT_EQ(1U, serial_view->field_count());
  ASSERT_TRUE(header_view->field(0).has_value());
  EXPECT_EQ(SqlValueType::Null, header_view->field(0)->type());
  EXPECT_EQ(SqlValueType::Null, serial_view->field(0)->type());
}

TEST(RecordCodec, RejectsMalformedRecordBoundaries) {
  const std::array<ByteBuffer, 10> malformed{
      Bytes({}),           Bytes({0x00}),       Bytes({0x01}),
      Bytes({0x80}),       Bytes({0x80, 0x01}), Bytes({0x03, 0x00}),
      Bytes({0x02, 0x80}), Bytes({0x02, 0x01}), Bytes({0x02, 0x00, 0xaa}),
      Bytes({0x02, 0x0a}),
  };

  for (const ByteBuffer& record : malformed) {
    ExpectRecordError(RecordView::Parse(record.view()), ErrorCode::Corruption);
  }
}

TEST(RecordCodec, RejectsLegacyConstantAndReservedSerialTypes) {
  const ByteBuffer constant_zero = Bytes({0x02, 0x08});
  const ByteBuffer reserved_eleven = Bytes({0x02, 0x0b});

  ExpectRecordError(RecordView::Parse(constant_zero.view(), LegacyOptions()),
                    ErrorCode::Corruption);
  ExpectRecordError(RecordView::Parse(reserved_eleven.view()), ErrorCode::Corruption);
}

TEST(RecordCodec, RejectsOversizedHeadersBeforeReadingTheirContents) {
  const ByteBuffer record = Bytes({0x86, 0x80, 0x04});

  ExpectRecordError(RecordView::Parse(record.view()), ErrorCode::Corruption);
}

TEST(RecordCodec, DecodesSignedIntegersAndRealBitPatterns) {
  const ByteBuffer encoded = Bytes({
      0x09, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x09, 0x80, 0x80, 0x00, 0x80, 0x00,
      0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  });

  const auto view = RecordView::Parse(encoded.view());

  ASSERT_TRUE(view.has_value());
  ASSERT_EQ(8U, view->field_count());
  constexpr std::array<std::int64_t, 6> kIntegers{
      -128,
      -32768,
      -8388608,
      -2147483648LL,
      -140737488355328LL,
      std::numeric_limits<std::int64_t>::min(),
  };
  for (std::size_t index = 0; index < kIntegers.size(); ++index) {
    const auto field = view->field(index);
    ASSERT_TRUE(field.has_value());
    ExpectInteger(*field, kIntegers[index]);
  }
  const auto negative_zero = view->field(6);
  const auto one = view->field(7);
  ASSERT_TRUE(negative_zero.has_value());
  ASSERT_TRUE(negative_zero->real_value().has_value());
  EXPECT_TRUE(std::signbit(negative_zero->real_value().value_or(0.0)));
  ASSERT_TRUE(one.has_value());
  ExpectInteger(*one, 1);
}

TEST(RecordCodec, ConvertsStoredNaNToNull) {
  const ByteBuffer encoded = Bytes({0x02, 0x07, 0x7f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});

  const auto view = RecordView::Parse(encoded.view());

  ASSERT_TRUE(view.has_value());
  const auto field = view->field(0);
  ASSERT_TRUE(field.has_value());
  EXPECT_EQ(SqlValueType::Null, field->type());
}

TEST(RecordCodec, CursorWalksBorrowedFieldsAndOwnedDecodeClonesBytes) {
  const std::string text_bytes{"A\0\xff", 3};
  std::vector<SqlValue> values;
  values.push_back(SqlValue::Text(text_bytes));
  values.push_back(SqlValue::Blob(Bytes({0x00, 0xfe})));
  values.push_back(SqlValue::Integer(42));
  auto encoded = EncodeRecord(values);
  ASSERT_TRUE(encoded.has_value());
  const auto view = RecordView::Parse(encoded->view());
  ASSERT_TRUE(view.has_value());

  RecordCursor cursor = view->cursor();
  const auto text = cursor.Next();
  const auto blob = cursor.Next();
  const auto integer = cursor.Next();
  const auto end = cursor.Next();

  ASSERT_TRUE(text.has_value());
  ASSERT_TRUE(blob.has_value());
  ASSERT_TRUE(integer.has_value());
  EXPECT_FALSE(end.has_value());
  ASSERT_TRUE(text->text_value().has_value());
  ASSERT_TRUE(blob->blob_value().has_value());
  EXPECT_EQ(text_bytes, text->text_value().value_or(Utf8View{}).bytes());
  EXPECT_TRUE(
      std::ranges::equal(blob->blob_value().value_or(ByteView{}), Bytes({0x00, 0xfe}).view()));
  ExpectInteger(*integer, 42);

  auto decoded = DecodeRecord(encoded->view());
  ASSERT_TRUE(decoded.has_value());
  ASSERT_EQ(3U, decoded->size());
  encoded->mutable_view().back() = Byte(0x00);
  ASSERT_TRUE((*decoded)[0].text_value().has_value());
  ASSERT_TRUE((*decoded)[1].blob_value().has_value());
  EXPECT_EQ(text_bytes, (*decoded)[0].text_value().value_or(Utf8View{}).bytes());
  EXPECT_TRUE(std::ranges::equal((*decoded)[1].blob_value().value_or(ByteView{}),
                                 Bytes({0x00, 0xfe}).view()));
  EXPECT_EQ(42, (*decoded)[2].integer_value());
}

TEST(RecordCodec, ReportsOutOfRangeFieldAccess) {
  const ByteBuffer encoded = Bytes({0x02, 0x00});
  const auto view = RecordView::Parse(encoded.view());
  ASSERT_TRUE(view.has_value());

  const auto field = view->field(1);

  ASSERT_FALSE(field.has_value());
  EXPECT_EQ(ErrorCode::OutOfRange, field.error().code());
}

TEST(RecordCodec, RejectsInvalidSchemaFormatConfiguration) {
  const RecordCodecOptions invalid{
      .schema_format = InvalidEnumValue<RecordSchemaFormat>(0),
  };
  const SqlValue integer = SqlValue::Integer(1);
  const ByteBuffer encoded = Bytes({0x02, 0x00});

  const auto selected = SelectRecordSerialType(integer, invalid);
  const auto interpreted = InterpretRecordSerialType(0, invalid);
  const auto parsed = RecordView::Parse(encoded.view(), invalid);

  ASSERT_FALSE(selected.has_value());
  ASSERT_FALSE(interpreted.has_value());
  ASSERT_FALSE(parsed.has_value());
  EXPECT_EQ(ErrorCode::Misuse, selected.error().code());
  EXPECT_EQ(ErrorCode::Misuse, interpreted.error().code());
  EXPECT_EQ(ErrorCode::Misuse, parsed.error().code());
}

[[nodiscard]] Result<RecordView> EncodeAndParse(std::span<const SqlValue> values,
                                                ByteBuffer& storage) {
  auto encoded = EncodeRecord(values);
  if (!encoded.has_value()) {
    return std::unexpected(std::move(encoded.error()));
  }
  storage = std::move(*encoded);
  return RecordView::Parse(storage.view());
}

TEST(IndexComparisonInfo, SharesImmutableOrdersAfterTheInputOwnerExpires) {
  std::optional<IndexComparisonInfo> retained;
  const IndexColumnOrder* shared_address = nullptr;
  {
    const std::array orders{
        IndexColumnOrder{},
        IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                         IndexNullPlacement::Last},
    };
    const auto created = IndexComparisonInfo::CopyOf(orders);
    ASSERT_TRUE(created.has_value());
    const auto created_columns = created->columns();
    ASSERT_EQ(2U, created_columns.size());
    ASSERT_NE(nullptr, created_columns.data());
    EXPECT_EQ(&BinaryCollation(), &created_columns[0].collation());
    EXPECT_EQ(IndexSortDirection::Ascending, created_columns[0].direction());
    EXPECT_EQ(IndexNullPlacement::First, created_columns[0].null_placement());
    shared_address = created_columns.data();
    EXPECT_NE(orders.data(), shared_address);
    auto shared = *created;
    EXPECT_EQ(shared_address, shared.columns().data());
    retained.emplace(std::move(shared));
    EXPECT_TRUE(shared.columns().empty());
  }
  ASSERT_TRUE(retained.has_value());
  const auto retained_columns = retained->columns();
  ASSERT_EQ(2U, retained_columns.size());
  ASSERT_NE(nullptr, retained_columns.data());
  EXPECT_EQ(shared_address, retained_columns.data());
  EXPECT_EQ(&NoCaseCollation(), &retained_columns[1].collation());
  EXPECT_EQ(IndexSortDirection::Descending, retained_columns[1].direction());
  EXPECT_EQ(IndexNullPlacement::Last, retained_columns[1].null_placement());
}

TEST(UnpackedIndexRecord, BorrowsOnlyTheNativeKeyPlusOneFields) {
  const std::array columns{IndexColumnOrder{NoCaseCollation()},
                           IndexColumnOrder{BinaryCollation()}};
  const auto info = IndexComparisonInfo::CopyOf(
      columns, IndexKeyShape{.key_field_count = 1U, .all_field_count = 4U});
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(1U, info->key_field_count());
  EXPECT_EQ(4U, info->all_field_count());
  EXPECT_EQ(2U, info->columns().size());
  ASSERT_EQ(4U, info->all_columns().size());
  EXPECT_EQ(&BinaryCollation(), &info->all_columns()[2].collation());
  const std::array values{SqlValue::Text("Alpha"), SqlValue::Integer(8),
                          SqlValue::Text("not part of restoration"), SqlValue::Integer(42)};
  const auto encoded = EncodeRecord(values);
  ASSERT_TRUE(encoded.has_value());
  const auto record = RecordView::Parse(encoded->view());
  ASSERT_TRUE(record.has_value());
  const auto decoded = UnpackedIndexRecord::Decode(encoded->view(), *info);
  ASSERT_TRUE(decoded.has_value());
  ASSERT_EQ(2U, decoded->fields().size());
  const auto original_field = record->field(0);
  ASSERT_TRUE(original_field.has_value());
  const auto original_text = original_field->text_value();
  const auto borrowed_text = decoded->fields()[0].text_value();
  ASSERT_TRUE(original_text.has_value());
  ASSERT_TRUE(borrowed_text.has_value());
  EXPECT_EQ(original_text->bytes().data(), borrowed_text->bytes().data());
  EXPECT_EQ("Alpha", borrowed_text->bytes());
  EXPECT_EQ(8, decoded->fields()[1].integer_value());
  const auto compared = CompareIndexRecord(*record, decoded->fields(), info->all_columns());
  ASSERT_TRUE(compared.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, compared->ordering);
}

TEST(IndexComparisonInfo, KeepsNativeShapeIndependentOfTheSuppliedOrderPrefix) {
  const std::array columns{IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                                            IndexNullPlacement::Last}};
  auto info = IndexComparisonInfo::CopyOf(
      columns, IndexKeyShape{.key_field_count = 2U, .all_field_count = 4U});
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(1U, info->columns().size());
  EXPECT_EQ(2U, info->key_field_count());
  ASSERT_EQ(4U, info->all_columns().size());
  for (const auto& column : info->all_columns().subspan(1U)) {
    EXPECT_EQ(&BinaryCollation(), &column.collation());
    EXPECT_EQ(IndexSortDirection::Ascending, column.direction());
    EXPECT_EQ(IndexNullPlacement::First, column.null_placement());
  }
  auto moved = std::move(*info);
  EXPECT_TRUE(info->columns().empty());
  EXPECT_TRUE(info->all_columns().empty());
  EXPECT_EQ(0U, info->key_field_count());
  EXPECT_EQ(0U, info->all_field_count());
  EXPECT_EQ(2U, moved.key_field_count());
  EXPECT_EQ(4U, moved.all_field_count());
  const auto missing = UnpackedIndexRecord::Decode({}, *info);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing.error().code());
}

TEST(IndexComparisonInfo, RejectsInvalidNativeFieldCounts) {
  constexpr std::size_t maximum = std::numeric_limits<std::uint16_t>::max();
  const std::array columns{IndexColumnOrder{}};
  constexpr std::array shapes{
      IndexKeyShape{.key_field_count = 0U, .all_field_count = 1U},
      IndexKeyShape{.key_field_count = 2U, .all_field_count = 1U},
      IndexKeyShape{.key_field_count = 1U, .all_field_count = 0U},
      IndexKeyShape{.key_field_count = maximum, .all_field_count = maximum},
      IndexKeyShape{.key_field_count = 1U, .all_field_count = maximum + 1U},
  };
  for (const auto shape : shapes) {
    const auto result = IndexComparisonInfo::CopyOf(columns, shape);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Misuse, result.error().code());
  }
  const auto short_all =
      IndexComparisonInfo::CopyOf(std::array{IndexColumnOrder{}, IndexColumnOrder{}},
                                  IndexKeyShape{.key_field_count = 1U, .all_field_count = 1U});
  ASSERT_FALSE(short_all.has_value());
  EXPECT_EQ(ErrorCode::Misuse, short_all.error().code());
}

TEST(UnpackedIndexRecord, RejectsMalformedAndOverwideSavedKeys) {
  const std::array columns{IndexColumnOrder{}};
  const auto info = IndexComparisonInfo::CopyOf(columns);
  ASSERT_TRUE(info.has_value());
  const std::array malformed{
      Bytes({}), Bytes({1}), Bytes({2, 10}), Bytes({3, 1}), Bytes({2, 2, 0x7f}),
  };
  for (const auto& bytes : malformed) {
    const auto result = UnpackedIndexRecord::Decode(bytes.view(), *info);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(ErrorCode::Corruption, result.error().code());
  }
  const auto overwide = EncodeRecord(std::array{SqlValue::Integer(1), SqlValue::Integer(2)});
  ASSERT_TRUE(overwide.has_value());
  const auto rejected = UnpackedIndexRecord::Decode(overwide->view(), *info);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Corruption, rejected.error().code());
  const auto legacy = UnpackedIndexRecord::Decode(Bytes({2, 8}).view(), *info, LegacyOptions());
  ASSERT_FALSE(legacy.has_value());
  EXPECT_EQ(ErrorCode::Corruption, legacy.error().code());
}

TEST(UnpackedIndexRecord, BorrowsBlobIdentityButIgnoresFieldsBeyondTheNativeUnpackLimit) {
  const std::array columns{IndexColumnOrder{}, IndexColumnOrder{NoCaseCollation()}};
  const auto info = IndexComparisonInfo::CopyOf(
      columns, IndexKeyShape{.key_field_count = 2U, .all_field_count = 4U});
  ASSERT_TRUE(info.has_value());
  std::array values{SqlValue::Integer(7), SqlValue::Text("Alpha"),
                    SqlValue::Blob(Bytes({0x01, 0x02})), SqlValue::Text("tail")};
  const auto original = EncodeRecord(values);
  ASSERT_TRUE(original.has_value());
  const auto record = RecordView::Parse(original->view());
  ASSERT_TRUE(record.has_value());
  auto decoded = UnpackedIndexRecord::Decode(original->view(), *info);
  ASSERT_TRUE(decoded.has_value());
  ASSERT_EQ(3U, decoded->fields().size());
  const auto blob = record->field(2);
  ASSERT_TRUE(blob.has_value());
  ASSERT_TRUE(blob->blob_value().has_value());
  ASSERT_TRUE(decoded->fields()[2].blob_value().has_value());
  EXPECT_EQ(blob->blob_value()->data(), decoded->fields()[2].blob_value()->data());
  values[3] = SqlValue::Text("changed tail");
  const auto changed_tail = EncodeRecord(values);
  ASSERT_TRUE(changed_tail.has_value());
  const auto tail_record = RecordView::Parse(changed_tail->view());
  ASSERT_TRUE(tail_record.has_value());
  const auto same = CompareIndexRecord(*tail_record, decoded->fields(), info->all_columns());
  ASSERT_TRUE(same.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, same->ordering);
  values[2] = SqlValue::Blob(Bytes({0x03}));
  const auto changed_identity = EncodeRecord(values);
  ASSERT_TRUE(changed_identity.has_value());
  const auto identity_record = RecordView::Parse(changed_identity->view());
  ASSERT_TRUE(identity_record.has_value());
  const auto different =
      CompareIndexRecord(*identity_record, decoded->fields(), info->all_columns());
  ASSERT_TRUE(different.has_value());
  EXPECT_NE(std::weak_ordering::equivalent, different->ordering);
  auto moved = std::move(*decoded);
  EXPECT_TRUE(decoded->fields().empty());
  ASSERT_EQ(3U, moved.fields().size());
}

TEST(IndexRecordComparison, AppliesStorageClassAndExactNumericOrdering) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Integer(9007199254740993LL));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> key;
  key.push_back(SqlValue::Real(9007199254740992.0));
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };

  const auto comparison = CompareIndexRecord(*record, key, columns);

  ASSERT_TRUE(comparison.has_value());
  EXPECT_EQ(std::weak_ordering::greater, comparison->ordering);
  EXPECT_FALSE(comparison->equivalent_prefix);
}

TEST(IndexRecordComparison, UsesCollationBeforeFollowingFields) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Text("A"));
  fields.push_back(SqlValue::Integer(2));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> key;
  key.push_back(SqlValue::Text("a"));
  key.push_back(SqlValue::Integer(1));
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{NoCaseCollation()},
      IndexColumnOrder{BinaryCollation()},
  };

  const auto comparison = CompareIndexRecord(*record, key, columns);

  ASSERT_TRUE(comparison.has_value());
  EXPECT_EQ(std::weak_ordering::greater, comparison->ordering);
  EXPECT_FALSE(comparison->equivalent_prefix);
}

TEST(IndexRecordComparison, TreatsRTrimEquivalentTextAsAFieldTie) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Text("value   "));
  fields.push_back(SqlValue::Integer(1));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> key;
  key.push_back(SqlValue::Text("value"));
  key.push_back(SqlValue::Integer(2));
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{RTrimCollation()},
      IndexColumnOrder{BinaryCollation()},
  };

  const auto comparison = CompareIndexRecord(*record, key, columns);

  ASSERT_TRUE(comparison.has_value());
  EXPECT_EQ(std::weak_ordering::less, comparison->ordering);
  EXPECT_FALSE(comparison->equivalent_prefix);
}

TEST(IndexRecordComparison, AppliesDirectionAndNullPlacementIndependently) {
  std::vector<SqlValue> null_field;
  null_field.emplace_back();
  ByteBuffer null_storage;
  const auto null_record = EncodeAndParse(null_field, null_storage);
  ASSERT_TRUE(null_record.has_value());
  std::vector<SqlValue> integer_key;
  integer_key.push_back(SqlValue::Integer(1));

  const std::array<IndexColumnOrder, 1> nulls_first{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                       IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 1> nulls_last{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
  };

  const auto first = CompareIndexRecord(*null_record, integer_key, nulls_first);
  const auto last = CompareIndexRecord(*null_record, integer_key, nulls_last);

  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(std::weak_ordering::less, first->ordering);
  EXPECT_EQ(std::weak_ordering::greater, last->ordering);

  std::vector<SqlValue> two_field;
  two_field.push_back(SqlValue::Integer(2));
  ByteBuffer two_storage;
  const auto two_record = EncodeAndParse(two_field, two_storage);
  ASSERT_TRUE(two_record.has_value());
  const std::array<IndexColumnOrder, 1> descending{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
  };
  const auto reversed = CompareIndexRecord(*two_record, integer_key, descending);
  ASSERT_TRUE(reversed.has_value());
  EXPECT_EQ(std::weak_ordering::less, reversed->ordering);
}

TEST(IndexRecordComparison, ComparesBlobBytesLexicographically) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Blob(Bytes({0x00, 0xff})));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> key;
  key.push_back(SqlValue::Blob(Bytes({0x01})));
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };

  const auto comparison = CompareIndexRecord(*record, key, columns);

  ASSERT_TRUE(comparison.has_value());
  EXPECT_EQ(std::weak_ordering::less, comparison->ordering);
}

TEST(IndexRecordComparison, PreservesEquivalentPrefixPolicyAndRowidTail) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Text("key"));
  fields.push_back(SqlValue::Integer(42));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> prefix;
  prefix.push_back(SqlValue::Text("key"));
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };

  const auto equivalent =
      CompareIndexRecord(*record, prefix, columns, EqualPrefixResult::Equivalent);
  const auto before = CompareIndexRecord(*record, prefix, columns, EqualPrefixResult::Less);
  const auto after = CompareIndexRecord(*record, prefix, columns, EqualPrefixResult::Greater);

  ASSERT_TRUE(equivalent.has_value());
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, equivalent->ordering);
  EXPECT_EQ(std::weak_ordering::less, before->ordering);
  EXPECT_EQ(std::weak_ordering::greater, after->ordering);
  EXPECT_TRUE(equivalent->equivalent_prefix);
  EXPECT_TRUE(before->equivalent_prefix);
  EXPECT_TRUE(after->equivalent_prefix);

  std::vector<SqlValue> complete_key;
  complete_key.push_back(SqlValue::Text("key"));
  complete_key.push_back(SqlValue::Integer(41));
  const auto with_rowid = CompareIndexRecord(*record, complete_key, columns);
  ASSERT_TRUE(with_rowid.has_value());
  EXPECT_EQ(std::weak_ordering::greater, with_rowid->ordering);
  EXPECT_FALSE(with_rowid->equivalent_prefix);
}

TEST(IndexRecordComparison, RejectsMissingMetadataAndShortRecords) {
  std::vector<SqlValue> one_field;
  one_field.push_back(SqlValue::Integer(1));
  ByteBuffer storage;
  const auto record = EncodeAndParse(one_field, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> two_field_key;
  two_field_key.push_back(SqlValue::Integer(1));
  two_field_key.push_back(SqlValue::Integer(2));
  const std::array<IndexColumnOrder, 1> one_column{
      IndexColumnOrder{BinaryCollation()},
  };
  const std::array<IndexColumnOrder, 2> two_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };

  const auto missing_metadata = CompareIndexRecord(*record, two_field_key, one_column);
  const auto short_record = CompareIndexRecord(*record, two_field_key, two_columns);

  ASSERT_FALSE(missing_metadata.has_value());
  ASSERT_FALSE(short_record.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_metadata.error().code());
  EXPECT_EQ(ErrorCode::Corruption, short_record.error().code());
}

TEST(IndexRecordComparison, RejectsInvalidOrderingConfiguration) {
  std::vector<SqlValue> fields;
  fields.push_back(SqlValue::Integer(1));
  ByteBuffer storage;
  const auto record = EncodeAndParse(fields, storage);
  ASSERT_TRUE(record.has_value());
  std::vector<SqlValue> key;
  key.push_back(SqlValue::Integer(1));
  const std::array<IndexColumnOrder, 1> invalid_direction{
      IndexColumnOrder{BinaryCollation(), InvalidEnumValue<IndexSortDirection>(2),
                       IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 1> invalid_null_placement{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                       InvalidEnumValue<IndexNullPlacement>(2)},
  };

  const auto direction = CompareIndexRecord(*record, key, invalid_direction);
  const auto null_placement = CompareIndexRecord(*record, key, invalid_null_placement);
  const auto prefix = CompareIndexRecord(*record, key, std::span<const IndexColumnOrder>{},
                                         InvalidEnumValue<EqualPrefixResult>(3));

  ASSERT_FALSE(direction.has_value());
  ASSERT_FALSE(null_placement.has_value());
  ASSERT_FALSE(prefix.has_value());
  EXPECT_EQ(ErrorCode::Misuse, direction.error().code());
  EXPECT_EQ(ErrorCode::Misuse, null_placement.error().code());
  EXPECT_EQ(ErrorCode::Misuse, prefix.error().code());
}

TEST(RecordValueComparison, UsesRepeatedAndPermutedFieldsWithoutReorderingKeyMetadata) {
  const std::array left{SqlValue::Integer(99), SqlValue::Integer(1)};
  const std::array right{SqlValue::Integer(0), SqlValue::Integer(2)};
  const std::array<RecordValueComparisonKey, 3> keys{
      RecordValueComparisonKey{1, IndexColumnOrder{BinaryCollation()}},
      RecordValueComparisonKey{0,
                               IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending}},
      RecordValueComparisonKey{1, IndexColumnOrder{BinaryCollation()}},
  };
  const auto comparison = CompareRecordValues(left, right, keys);
  ASSERT_TRUE(comparison.has_value());
  EXPECT_EQ(std::weak_ordering::less, *comparison);

  const std::array left_text{SqlValue::Integer(0), SqlValue::Text("A")};
  const std::array right_text{SqlValue::Integer(99), SqlValue::Text("a")};
  const std::array<RecordValueComparisonKey, 2> collations{
      RecordValueComparisonKey{1, IndexColumnOrder{NoCaseCollation()}},
      RecordValueComparisonKey{1, IndexColumnOrder{BinaryCollation()}},
  };
  const auto text_comparison = CompareRecordValues(left_text, right_text, collations);
  ASSERT_TRUE(text_comparison.has_value());
  EXPECT_EQ(std::weak_ordering::less, *text_comparison);
}

TEST(RecordValueComparison, RejectsInvalidFieldMapsBeforeComparingAnyKey) {
  const std::array left{SqlValue::Integer(99), SqlValue::Integer(1)};
  const std::array right{SqlValue::Integer(0), SqlValue::Integer(2)};
  for (const std::uint32_t field : {2U, std::numeric_limits<std::uint32_t>::max()}) {
    const std::array<RecordValueComparisonKey, 2> keys{
        RecordValueComparisonKey{0, IndexColumnOrder{BinaryCollation()}},
        RecordValueComparisonKey{field, IndexColumnOrder{BinaryCollation()}}};
    const auto rejected = CompareRecordValues(left, right, keys);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
  }
  const std::array<RecordValueComparisonKey, 2> keys{
      RecordValueComparisonKey{0, IndexColumnOrder{BinaryCollation()}},
      RecordValueComparisonKey{1, IndexColumnOrder{BinaryCollation()}}};
  const auto short_right =
      CompareRecordValues(left, std::span<const SqlValue>{right}.first(1), keys);
  ASSERT_FALSE(short_right.has_value());
  EXPECT_EQ(ErrorCode::Misuse, short_right.error().code());
  const auto empty = CompareRecordValues({}, {}, {});
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, *empty);
}

TEST(RecordPrefixComparison, ComparesBorrowedFieldsWithCollationDirectionAndNullPlacement) {
  std::vector<SqlValue> left_fields;
  left_fields.push_back(SqlValue::Text("A"));
  left_fields.push_back(SqlValue::Integer(2));
  left_fields.emplace_back();
  std::vector<SqlValue> right_fields;
  right_fields.push_back(SqlValue::Text("a"));
  right_fields.push_back(SqlValue::Integer(1));
  right_fields.push_back(SqlValue::Integer(0));
  ByteBuffer left_storage;
  ByteBuffer right_storage;
  const auto left = EncodeAndParse(left_fields, left_storage);
  const auto right = EncodeAndParse(right_fields, right_storage);
  ASSERT_TRUE(left.has_value());
  ASSERT_TRUE(right.has_value());

  const std::array<IndexColumnOrder, 2> descending_second{
      IndexColumnOrder{NoCaseCollation()},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                       IndexNullPlacement::First},
  };
  const auto descending = CompareRecordPrefixes(*left, *right, descending_second);
  ASSERT_TRUE(descending.has_value());
  EXPECT_EQ(std::weak_ordering::less, *descending);
  ExpectValuePrefixComparison(left_fields, right_fields, descending_second,
                              std::weak_ordering::less);

  std::vector<SqlValue> null_left_fields;
  null_left_fields.push_back(SqlValue::Text("A"));
  null_left_fields.push_back(SqlValue::Integer(2));
  null_left_fields.emplace_back();
  std::vector<SqlValue> null_right_fields;
  null_right_fields.push_back(SqlValue::Text("a"));
  null_right_fields.push_back(SqlValue::Integer(2));
  null_right_fields.push_back(SqlValue::Integer(0));
  ByteBuffer null_left_storage;
  ByteBuffer null_right_storage;
  const auto null_left = EncodeAndParse(null_left_fields, null_left_storage);
  const auto null_right = EncodeAndParse(null_right_fields, null_right_storage);
  ASSERT_TRUE(null_left.has_value());
  ASSERT_TRUE(null_right.has_value());
  const std::array<IndexColumnOrder, 3> nulls_first{
      IndexColumnOrder{NoCaseCollation()},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                       IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 3> nulls_last{
      IndexColumnOrder{NoCaseCollation()},
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::Last},
  };
  const auto first = CompareRecordPrefixes(*null_left, *null_right, nulls_first);
  const auto last = CompareRecordPrefixes(*null_left, *null_right, nulls_last);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(std::weak_ordering::less, *first);
  EXPECT_EQ(std::weak_ordering::greater, *last);
  ExpectValuePrefixComparison(null_left_fields, null_right_fields, nulls_first,
                              std::weak_ordering::less);
  ExpectValuePrefixComparison(null_left_fields, null_right_fields, nulls_last,
                              std::weak_ordering::greater);
}

TEST(RecordPrefixComparison, PreservesExactNumericOrderingAndIgnoresRecordTail) {
  std::vector<SqlValue> integer_fields;
  integer_fields.push_back(SqlValue::Integer(9007199254740993LL));
  integer_fields.push_back(SqlValue::Integer(1));
  std::vector<SqlValue> real_fields;
  real_fields.push_back(SqlValue::Real(9007199254740992.0));
  real_fields.push_back(SqlValue::Integer(99));
  ByteBuffer integer_storage;
  ByteBuffer real_storage;
  const auto integer_record = EncodeAndParse(integer_fields, integer_storage);
  const auto real_record = EncodeAndParse(real_fields, real_storage);
  ASSERT_TRUE(integer_record.has_value());
  ASSERT_TRUE(real_record.has_value());

  const std::array<IndexColumnOrder, 1> numeric_prefix{
      IndexColumnOrder{BinaryCollation()},
  };
  const auto numeric = CompareRecordPrefixes(*integer_record, *real_record, numeric_prefix);
  const auto reversed = CompareRecordPrefixes(*real_record, *integer_record, numeric_prefix);
  ASSERT_TRUE(numeric.has_value());
  ASSERT_TRUE(reversed.has_value());
  EXPECT_EQ(std::weak_ordering::greater, *numeric);
  EXPECT_EQ(std::weak_ordering::less, *reversed);
  ExpectValuePrefixComparison(integer_fields, real_fields, numeric_prefix,
                              std::weak_ordering::greater);
  ExpectValuePrefixComparison(real_fields, integer_fields, numeric_prefix,
                              std::weak_ordering::less);

  std::vector<SqlValue> left_text;
  left_text.push_back(SqlValue::Text("key   "));
  left_text.push_back(SqlValue::Integer(1));
  std::vector<SqlValue> right_text;
  right_text.push_back(SqlValue::Text("key"));
  right_text.push_back(SqlValue::Integer(2));
  ByteBuffer left_text_storage;
  ByteBuffer right_text_storage;
  const auto left = EncodeAndParse(left_text, left_text_storage);
  const auto right = EncodeAndParse(right_text, right_text_storage);
  ASSERT_TRUE(left.has_value());
  ASSERT_TRUE(right.has_value());
  const std::array<IndexColumnOrder, 1> text_prefix{
      IndexColumnOrder{RTrimCollation()},
  };
  const auto equivalent = CompareRecordPrefixes(*left, *right, text_prefix);
  ASSERT_TRUE(equivalent.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, *equivalent);
  ExpectValuePrefixComparison(left_text, right_text, text_prefix, std::weak_ordering::equivalent);
}

TEST(RecordPrefixComparison, ComparesStorageClassesAndBlobBytes) {
  std::vector<SqlValue> text_fields;
  text_fields.push_back(SqlValue::Text("z"));
  std::vector<SqlValue> blob_fields;
  blob_fields.push_back(SqlValue::Blob(Bytes({0x00})));
  ByteBuffer text_storage;
  ByteBuffer blob_storage;
  const auto text_record = EncodeAndParse(text_fields, text_storage);
  const auto blob_record = EncodeAndParse(blob_fields, blob_storage);
  ASSERT_TRUE(text_record.has_value());
  ASSERT_TRUE(blob_record.has_value());
  const std::array<IndexColumnOrder, 1> columns{
      IndexColumnOrder{BinaryCollation()},
  };
  const auto storage_order = CompareRecordPrefixes(*text_record, *blob_record, columns);
  ASSERT_TRUE(storage_order.has_value());
  EXPECT_EQ(std::weak_ordering::less, *storage_order);
  ExpectValuePrefixComparison(text_fields, blob_fields, columns, std::weak_ordering::less);

  std::vector<SqlValue> low_blob_fields;
  low_blob_fields.push_back(SqlValue::Blob(Bytes({0x00, 0xff})));
  std::vector<SqlValue> high_blob_fields;
  high_blob_fields.push_back(SqlValue::Blob(Bytes({0x01})));
  ByteBuffer low_blob_storage;
  ByteBuffer high_blob_storage;
  const auto low_blob = EncodeAndParse(low_blob_fields, low_blob_storage);
  const auto high_blob = EncodeAndParse(high_blob_fields, high_blob_storage);
  ASSERT_TRUE(low_blob.has_value());
  ASSERT_TRUE(high_blob.has_value());
  const auto blob_order = CompareRecordPrefixes(*low_blob, *high_blob, columns);
  ASSERT_TRUE(blob_order.has_value());
  EXPECT_EQ(std::weak_ordering::less, *blob_order);
  ExpectValuePrefixComparison(low_blob_fields, high_blob_fields, columns, std::weak_ordering::less);
  const std::array left_text{SqlValue::Text(std::string{"a\0b", 3})};
  const std::array right_text{SqlValue::Text(std::string{"a\0c", 3})};
  ExpectValuePrefixComparison(left_text, right_text, columns, std::weak_ordering::less);
}

TEST(RecordPrefixComparison, RejectsShortRecordsAndInvalidOrderingMetadata) {
  std::vector<SqlValue> one_field;
  one_field.push_back(SqlValue::Integer(1));
  std::vector<SqlValue> two_fields;
  two_fields.push_back(SqlValue::Integer(1));
  two_fields.push_back(SqlValue::Integer(2));
  ByteBuffer one_storage;
  ByteBuffer two_storage;
  const auto one = EncodeAndParse(one_field, one_storage);
  const auto two = EncodeAndParse(two_fields, two_storage);
  ASSERT_TRUE(one.has_value());
  ASSERT_TRUE(two.has_value());

  const std::array<IndexColumnOrder, 2> two_columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  const auto short_left = CompareRecordPrefixes(*one, *two, two_columns);
  const auto short_right = CompareRecordPrefixes(*two, *one, two_columns);
  ASSERT_FALSE(short_left.has_value());
  ASSERT_FALSE(short_right.has_value());
  EXPECT_EQ(ErrorCode::Corruption, short_left.error().code());
  EXPECT_EQ(ErrorCode::Corruption, short_right.error().code());
  const std::array<RecordValueComparisonKey, 2> two_keys{
      RecordValueComparisonKey{0, two_columns[0]}, RecordValueComparisonKey{1, two_columns[1]}};
  const auto short_left_values = CompareRecordValues(one_field, two_fields, two_keys);
  const auto short_right_values = CompareRecordValues(two_fields, one_field, two_keys);
  ASSERT_FALSE(short_left_values.has_value());
  ASSERT_FALSE(short_right_values.has_value());
  EXPECT_EQ(ErrorCode::Misuse, short_left_values.error().code());
  EXPECT_EQ(ErrorCode::Misuse, short_right_values.error().code());

  const std::array<IndexColumnOrder, 1> invalid_direction{
      IndexColumnOrder{BinaryCollation(), InvalidEnumValue<IndexSortDirection>(2),
                       IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 1> invalid_null_placement{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                       InvalidEnumValue<IndexNullPlacement>(2)},
  };
  const auto direction = CompareRecordPrefixes(*one, *two, invalid_direction);
  const auto null_placement = CompareRecordPrefixes(*one, *two, invalid_null_placement);
  ASSERT_FALSE(direction.has_value());
  ASSERT_FALSE(null_placement.has_value());
  EXPECT_EQ(ErrorCode::Misuse, direction.error().code());
  EXPECT_EQ(ErrorCode::Misuse, null_placement.error().code());
  const std::array<RecordValueComparisonKey, 1> invalid_direction_key{
      RecordValueComparisonKey{0, invalid_direction[0]}};
  const std::array<RecordValueComparisonKey, 1> invalid_null_key{
      RecordValueComparisonKey{0, invalid_null_placement[0]}};
  const auto value_direction = CompareRecordValues(one_field, two_fields, invalid_direction_key);
  const auto value_nulls = CompareRecordValues(one_field, two_fields, invalid_null_key);
  ASSERT_FALSE(value_direction.has_value());
  ASSERT_FALSE(value_nulls.has_value());
  EXPECT_EQ(ErrorCode::Misuse, value_direction.error().code());
  EXPECT_EQ(ErrorCode::Misuse, value_nulls.error().code());

  const auto empty = CompareRecordPrefixes(*one, *two, std::span<const IndexColumnOrder>{});
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(std::weak_ordering::equivalent, *empty);
  ExpectValuePrefixComparison(one_field, two_fields, {}, std::weak_ordering::equivalent);
}

TEST(RecordCodec, FastScalarDecodersMatchFullSignedIntegerBoundaries) {
  constexpr std::array<std::int64_t, 16> kIntValues{
      0,
      1,
      -1,
      127,
      -128,
      32767,
      -32768,
      8388607,
      -8388608,
      2147483647LL,
      -2147483648LL,
      140737488355327LL,
      -140737488355328LL,
      std::numeric_limits<std::int64_t>::max(),
      std::numeric_limits<std::int64_t>::min(),
      -42,
  };
  std::vector<SqlValue> fields;
  fields.reserve(kIntValues.size() + 4U);
  for (const std::int64_t v : kIntValues) {
    fields.push_back(SqlValue::Integer(v));
  }
  fields.push_back(SqlValue::Real(-3.5));
  fields.emplace_back();
  fields.push_back(SqlValue::Text("fast_scalar_text"));
  fields.push_back(SqlValue::Blob(Bytes({0x10, 0x20, 0x30})));

  const auto encoded = EncodeRecord(fields);
  ASSERT_TRUE(encoded.has_value());
  const ByteView bytes = encoded->view();

  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(fields.size() + 4U).has_value());
  for (std::size_t i = 0; i < kIntValues.size(); ++i) {
    const FastRecordScalar cached = layout.TryReadLocalScalar(bytes, i, i > 0U, true);
    ASSERT_EQ(FastRecordScalarKind::Integer, cached.kind) << i;
    EXPECT_EQ(kIntValues[i], cached.integer_value) << i;
    const FastRecordScalar inlined = TryReadInlineRecordField(bytes, i, true);
    ASSERT_EQ(FastRecordScalarKind::Integer, inlined.kind) << i;
    EXPECT_EQ(kIntValues[i], inlined.integer_value) << i;
  }

  const FastRecordScalar real_col = layout.TryReadLocalScalar(bytes, kIntValues.size(), true, true);
  ASSERT_EQ(FastRecordScalarKind::Real, real_col.kind);
  EXPECT_DOUBLE_EQ(-3.5, real_col.real_value);

  const FastRecordScalar null_col =
      layout.TryReadLocalScalar(bytes, kIntValues.size() + 1U, true, true);
  EXPECT_EQ(FastRecordScalarKind::Null, null_col.kind);

  const FastRecordScalar text_col =
      layout.TryReadLocalScalar(bytes, kIntValues.size() + 2U, true, true);
  ASSERT_EQ(FastRecordScalarKind::Text, text_col.kind);
  EXPECT_EQ(16U, text_col.bytes_value.size());

  const FastRecordScalar blob_col =
      layout.TryReadLocalScalar(bytes, kIntValues.size() + 3U, true, true);
  ASSERT_EQ(FastRecordScalarKind::Blob, blob_col.kind);
  EXPECT_EQ(3U, blob_col.bytes_value.size());

  const FastRecordScalar missing_col =
      layout.TryReadLocalScalar(bytes, fields.size() + 2U, true, true);
  EXPECT_EQ(FastRecordScalarKind::Missing, missing_col.kind);

  // Truncated payload must fail safely to Fallback.
  const ByteView truncated = bytes.first(bytes.size() - 2U);
  EXPECT_EQ(FastRecordScalarKind::Fallback,
            TryReadInlineRecordField(truncated, fields.size() - 1U, true).kind);
}

TEST(RecordCodec, EagerLocalScalarLayoutHandlesMultiByteTrailingColumnAndLengthMismatch) {
  const std::string long_text(90U, 'z');  // Serial type 193 (2-byte varint)
  const std::array<SqlValue, 5> fields{
      SqlValue::Integer(11),     SqlValue::Integer(22), SqlValue::Text("short"), SqlValue{},
      SqlValue::Text(long_text),
  };
  const auto encoded = EncodeRecord(fields);
  ASSERT_TRUE(encoded.has_value());
  const ByteView bytes = encoded->view();

  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(fields.size()).has_value());

  // Reading col 0 eagerly parses cols 0..3 and stops cleanly before 2-byte serial type at col 4.
  const FastRecordScalar c0 = layout.TryReadLocalScalar(bytes, 0U, false, true);
  ASSERT_EQ(FastRecordScalarKind::Integer, c0.kind);
  EXPECT_EQ(11, c0.integer_value);

  const FastRecordScalar c1 = layout.TryReadLocalScalar(bytes, 1U, true, true);
  ASSERT_EQ(FastRecordScalarKind::Integer, c1.kind);
  EXPECT_EQ(22, c1.integer_value);

  const FastRecordScalar c2 = layout.TryReadLocalScalar(bytes, 2U, true, true);
  ASSERT_EQ(FastRecordScalarKind::Text, c2.kind);
  EXPECT_EQ("short", AsStringView(c2.bytes_value));

  const FastRecordScalar c3 = layout.TryReadLocalScalar(bytes, 3U, true, true);
  EXPECT_EQ(FastRecordScalarKind::Null, c3.kind);

  // Col 4 has a 2-byte varint serial type (193) and now decodes directly on the fast path.
  const FastRecordScalar c4 = layout.TryReadLocalScalar(bytes, 4U, true, true);
  ASSERT_EQ(FastRecordScalarKind::Text, c4.kind);
  EXPECT_EQ(long_text, AsStringView(c4.bytes_value));

  // Mismatched payload size when already_reset == true must not read past buffer.
  const FastRecordScalar bad_len = layout.TryReadLocalScalar(bytes.first(4U), 0U, true, true);
  EXPECT_EQ(FastRecordScalarKind::Fallback, bad_len.kind);

  // Boundary verification: 57B (1-byte varint), 58B (min 2-byte), 8185B (max 2-byte) all decode
  // fast both inline and via RecordColumnLayout, including columns AFTER a 2-byte varint column,
  // while 8186B (3-byte varint) and non-canonical overlong 0x80 0x0A safely fall back.
  const std::string t57(57U, 'a');
  const std::string t58(58U, 'b');
  const std::string t8185(8185U, 'c');
  ByteBuffer b128{ByteCount{128U}};
  std::fill(b128.mutable_view().begin(), b128.mutable_view().end(), std::byte{0x5AU});
  const std::array<SqlValue, 6> mixed_fields{
      SqlValue::Text(t57),    SqlValue::Text(t58),
      SqlValue::Integer(999), SqlValue::Blob(std::move(b128)),
      SqlValue::Text(t8185),  SqlValue::Integer(-77),
  };
  const auto mixed_enc = EncodeRecord(mixed_fields);
  ASSERT_TRUE(mixed_enc.has_value());
  const ByteView mb = mixed_enc->view();

  RecordColumnLayout mixed_layout;
  ASSERT_TRUE(mixed_layout.Prepare(mixed_fields.size() + 2U).has_value());
  EXPECT_EQ(t57, AsStringView(TryReadInlineRecordField(mb, 0U, true).bytes_value));
  EXPECT_EQ(t58, AsStringView(TryReadInlineRecordField(mb, 1U, true).bytes_value));
  EXPECT_EQ(999, TryReadInlineRecordField(mb, 2U, true).integer_value);
  EXPECT_EQ(128U, TryReadInlineRecordField(mb, 3U, true).bytes_value.size());
  EXPECT_EQ(t8185, AsStringView(TryReadInlineRecordField(mb, 4U, true).bytes_value));
  EXPECT_EQ(-77, TryReadInlineRecordField(mb, 5U, true).integer_value);
  EXPECT_EQ(FastRecordScalarKind::Missing, TryReadInlineRecordField(mb, 6U, true).kind);
  EXPECT_EQ(FastRecordScalarKind::Missing, TryReadInlineRecordField(mb, 20U, true).kind);

  EXPECT_NE(kFastLocalFieldFallback, TryLookupInlineRecordField(mb.data(), mb.size(), 4U, true));
  EXPECT_NE(kFastLocalFieldFallback,
            mixed_layout.TryLookupLocalField(mb.data(), mb.size(), 5U, false, true));
  EXPECT_EQ(FastRecordScalarKind::Text, mixed_layout.TryReadLocalScalar(mb, 4U, true, true).kind);
  EXPECT_EQ(FastRecordScalarKind::Missing,
            mixed_layout.TryReadLocalScalar(mb, 6U, true, true).kind);

  // 3-byte varint (8186 bytes -> serial type 16385) falls back cleanly.
  const std::string t8186(8186U, 'd');
  const std::array<SqlValue, 2> big_fields{SqlValue::Integer(1), SqlValue::Text(t8186)};
  const auto big_enc = EncodeRecord(big_fields);
  ASSERT_TRUE(big_enc.has_value());
  EXPECT_EQ(FastRecordScalarKind::Fallback,
            TryReadInlineRecordField(big_enc->view(), 1U, true).kind);
  EXPECT_EQ(kFastLocalFieldFallback,
            TryLookupInlineRecordField(big_enc->view().data(), big_enc->view().size(), 1U, true));

  // Non-canonical overlong 2-byte varint (0x80 0x0A -> reserved type 10) must fall back cleanly.
  const ByteBuffer overlong = Bytes({0x03, 0x80, 0x0A});
  EXPECT_EQ(FastRecordScalarKind::Fallback,
            TryReadInlineRecordField(overlong.view(), 0U, true).kind);
  EXPECT_EQ(kFastLocalFieldFallback,
            TryLookupInlineRecordField(overlong.view().data(), overlong.view().size(), 0U, true));
}

TEST(RecordCodec, IndexComparisonInfoInlineAndHeapCopyMovePreserveMetadata) {
  // Inline storage (1..4 columns, including key_field_count < all_field_count).
  for (std::size_t count = 1U; count <= 6U; ++count) {
    std::vector<IndexColumnOrder> cols;
    cols.reserve(count);
    for (std::size_t i = 0U; i < count; ++i) {
      const Collation& coll = (i % 3U == 0U)
                                  ? BinaryCollation()
                                  : (i % 3U == 1U ? NoCaseCollation() : RTrimCollation());
      const IndexSortDirection dir =
          (i % 2U == 0U) ? IndexSortDirection::Ascending : IndexSortDirection::Descending;
      const IndexNullPlacement np =
          (i % 2U == 0U) ? IndexNullPlacement::First : IndexNullPlacement::Last;
      cols.emplace_back(coll, dir, np);
    }
    const IndexKeyShape shape{.key_field_count = std::max<std::size_t>(1U, count - 1U),
                              .all_field_count = count + 1U};
    auto original = IndexComparisonInfo::CopyOf(cols, shape);
    ASSERT_TRUE(original.has_value());
    EXPECT_EQ(count, original->columns().size());
    EXPECT_EQ(shape.key_field_count, original->key_field_count());
    EXPECT_EQ(shape.all_field_count, original->all_field_count());

    // Copy construction and move construction/assignment preserve every column, pointer identity,
    // and zero moved-from.
    const IndexColumnOrder* const stable_ptr = original->columns().data();
    IndexComparisonInfo copied(*original);
    EXPECT_EQ(stable_ptr, copied.columns().data());
    ASSERT_EQ(count, copied.columns().size());
    ASSERT_EQ(shape.all_field_count, copied.all_columns().size());
    EXPECT_EQ(&BinaryCollation(), &copied.all_columns()[count].collation());
    EXPECT_EQ(IndexSortDirection::Ascending, copied.all_columns()[count].direction());
    EXPECT_EQ(IndexNullPlacement::First, copied.all_columns()[count].null_placement());
    for (std::size_t i = 0U; i < count; ++i) {
      EXPECT_EQ(cols[i].collation().name(), copied.columns()[i].collation().name());
      EXPECT_EQ(cols[i].direction(), copied.columns()[i].direction());
      EXPECT_EQ(cols[i].null_placement(), copied.columns()[i].null_placement());
    }
    IndexComparisonInfo moved(std::move(copied));
    EXPECT_TRUE(copied.columns().empty());
    EXPECT_EQ(0U, copied.all_field_count());
    ASSERT_EQ(count, moved.columns().size());
    EXPECT_EQ(shape.all_field_count, moved.all_field_count());

    IndexComparisonInfo assigned = *original;
    assigned = std::move(moved);
    EXPECT_TRUE(moved.columns().empty());
    EXPECT_EQ(stable_ptr, assigned.columns().data());
    ASSERT_EQ(count, assigned.columns().size());
    for (std::size_t i = 0U; i < count; ++i) {
      EXPECT_EQ(cols[i].collation().name(), assigned.columns()[i].collation().name());
      EXPECT_EQ(cols[i].direction(), assigned.columns()[i].direction());
      EXPECT_EQ(cols[i].null_placement(), assigned.columns()[i].null_placement());
    }
  }

  // Static-binary (<=4 cols) <-> heap-allocated (>4 cols) move assignment transitions.
  const std::array<IndexColumnOrder, 2> bin_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 5> wide_cols{
      IndexColumnOrder{BinaryCollation()}, IndexColumnOrder{NoCaseCollation()},
      IndexColumnOrder{RTrimCollation()},  IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  auto static_info = IndexComparisonInfo::CopyOf(bin_cols);
  auto heap_info = IndexComparisonInfo::CopyOf(wide_cols);
  ASSERT_TRUE(static_info.has_value());
  ASSERT_TRUE(heap_info.has_value());
  const IndexColumnOrder* const static_ptr = static_info->columns().data();
  const IndexColumnOrder* const heap_ptr = heap_info->columns().data();

  IndexComparisonInfo target = *static_info;
  target = std::move(*heap_info);
  EXPECT_EQ(heap_ptr, target.columns().data());
  EXPECT_EQ(5U, target.columns().size());
  target = std::move(*static_info);
  EXPECT_EQ(static_ptr, target.columns().data());
  EXPECT_EQ(2U, target.columns().size());
  EXPECT_EQ(IndexSortDirection::Descending, target.columns()[0].direction());
}

TEST(RecordCodec, FastLocalFieldLookupHandlesAllStorageClassesFormatOnePartialResumeAndBoundaries) {
  const std::array<SqlValue, 6> values{
      SqlValue{},
      SqlValue::Integer(0),
      SqlValue::Integer(-500000),
      SqlValue::Real(3.25),
      SqlValue::Text("hello"),
      SqlValue::Blob(Bytes({0xde, 0xad, 0xbe, 0xef})),
  };
  const auto encoded = EncodeRecord(values);
  ASSERT_TRUE(encoded.has_value());
  const ByteView bytes = encoded->view();

  RecordColumnLayout layout;
  ASSERT_TRUE(layout.Prepare(values.size()).has_value());
  for (std::size_t i = 0U; i < values.size(); ++i) {
    const std::uint64_t packed =
        layout.TryLookupLocalField(bytes.data(), bytes.size(), i, i > 0U, true);
    ASSERT_NE(kFastLocalFieldFallback, packed) << "i=" << i;
    const std::uint64_t inl = TryLookupInlineRecordField(bytes.data(), bytes.size(), i, true);
    EXPECT_EQ(packed, inl) << "i=" << i;
  }
  // Format 1 rejects serial type 8 (integer constant 0) and falls back cleanly.
  EXPECT_EQ(kFastLocalFieldFallback,
            layout.TryLookupLocalField(bytes.data(), bytes.size(), 1U, false, false));
  EXPECT_EQ(kFastLocalFieldFallback,
            TryLookupInlineRecordField(bytes.data(), bytes.size(), 1U, false));
  // Missing / truncated / length-mismatched records return kFastLocalFieldFallback.
  EXPECT_EQ(kFastLocalFieldFallback,
            layout.TryLookupLocalField(bytes.data(), bytes.size(), 6U, false, true));
  EXPECT_EQ(kFastLocalFieldFallback,
            layout.TryLookupLocalField(bytes.data(), bytes.size() - 1U, 0U, false, true));
  EXPECT_EQ(kFastLocalFieldFallback, TryLookupInlineRecordField(bytes.data(), 1U, 0U, true));

  // Partial prefix followed by a multi-byte varint (> 57 byte TEXT) parses prefix and falls back
  // cleanly on the trailing multi-byte column.
  const std::array<SqlValue, 3> wide_text{
      SqlValue::Integer(42),
      SqlValue::Text("short"),
      SqlValue::Text(std::string(80U, 'z')),
  };
  const auto wide_enc = EncodeRecord(wide_text);
  ASSERT_TRUE(wide_enc.has_value());
  RecordColumnLayout wide_layout;
  ASSERT_TRUE(wide_layout.Prepare(3U).has_value());
  const std::uint64_t p0 =
      wide_layout.TryLookupLocalField(wide_enc->data(), wide_enc->size().value(), 0U, false, true);
  ASSERT_NE(kFastLocalFieldFallback, p0);
  const std::uint64_t p1 =
      wide_layout.TryLookupLocalField(wide_enc->data(), wide_enc->size().value(), 1U, true, true);
  ASSERT_NE(kFastLocalFieldFallback, p1);
  const std::uint64_t p2 =
      wide_layout.TryLookupLocalField(wide_enc->data(), wide_enc->size().value(), 2U, true, true);
  ASSERT_NE(kFastLocalFieldFallback, p2);
  EXPECT_EQ(173U, static_cast<std::uint32_t>(p2));
  const std::array<SqlValue, 2> huge_text{SqlValue::Integer(1),
                                          SqlValue::Text(std::string(8200U, 'q'))};
  const auto huge_enc = EncodeRecord(huge_text);
  ASSERT_TRUE(huge_enc.has_value());
  RecordColumnLayout huge_layout;
  ASSERT_TRUE(huge_layout.Prepare(2U).has_value());
  EXPECT_NE(
      kFastLocalFieldFallback,
      huge_layout.TryLookupLocalField(huge_enc->data(), huge_enc->size().value(), 0U, false, true));
  EXPECT_EQ(
      kFastLocalFieldFallback,
      huge_layout.TryLookupLocalField(huge_enc->data(), huge_enc->size().value(), 1U, true, true));

  // Overflow field capacity (> 16 columns) exercises overflow_fields_.
  std::vector<SqlValue> many(20U);
  for (std::size_t i = 0U; i < many.size(); ++i) {
    many[i] = SqlValue::Integer(static_cast<std::int64_t>(i * 13U));
  }
  const auto many_enc = EncodeRecord(many);
  ASSERT_TRUE(many_enc.has_value());
  RecordColumnLayout many_layout;
  ASSERT_TRUE(many_layout.Prepare(many.size()).has_value());
  const std::uint64_t p19 =
      many_layout.TryLookupLocalField(many_enc->data(), many_enc->size().value(), 19U, false, true);
  ASSERT_NE(kFastLocalFieldFallback, p19);
  const auto st19 = static_cast<std::uint8_t>(p19 & 0xFFU);
  const auto off19 = static_cast<std::size_t>(p19 >> 32U);
  EXPECT_EQ(19 * 13, DecodeRecordSignedIntFast(many_enc->view().subspan(off19), st19));
}

}  // namespace
}  // namespace modern_sqlite
