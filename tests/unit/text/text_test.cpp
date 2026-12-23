#include "modern_sqlite/text/text.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace modern_sqlite {
namespace {

static_assert(std::is_trivially_copyable_v<Utf8View>);
static_assert(std::is_trivially_copyable_v<SourceSpan>);
static_assert(sizeof(Utf8View) == sizeof(std::string_view));
static_assert(sizeof(SourceSpan) == 2 * sizeof(std::size_t));

[[nodiscard]] std::string ByteString(std::initializer_list<std::uint8_t> bytes) {
  std::string result;
  result.reserve(bytes.size());
  for (const std::uint8_t byte : bytes) {
    result.push_back(std::bit_cast<char>(byte));
  }
  return result;
}

void ExpectDecoded(std::initializer_list<std::uint8_t> bytes, char32_t expected_code_point) {
  const std::string text = ByteString(bytes);

  const auto decoded = DecodeUtf8(Utf8View{text}, ByteOffset{0});

  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(expected_code_point, decoded->code_point);
  EXPECT_EQ(text.size(), decoded->byte_count.value());
}

[[nodiscard]] constexpr Utf8Error ExpectedUtf8Error(Utf8ErrorKind kind,
                                                    std::size_t offset) noexcept {
  return Utf8Error{.kind = kind, .offset = ByteOffset{offset}};
}

TEST(Utf8View, BorrowsAndPreservesEmbeddedNullAndMalformedBytes) {
  const std::string text = ByteString({'a', 0x00, 0x80, 'z'});
  const Utf8View view{text};

  EXPECT_EQ(text.data(), view.data());
  EXPECT_EQ(text.size(), view.size_bytes());
  EXPECT_EQ(std::string_view{text}, view.bytes());
}

TEST(SourceSpan, CreatesAndSlicesHalfOpenByteRangesWithoutCopying) {
  const std::string text = "hello";
  const Utf8View view{text};
  const auto span = SourceSpan::FromBounds(ByteOffset{1}, ByteOffset{4});

  ASSERT_TRUE(span.has_value());
  EXPECT_EQ(1U, span->begin().value());
  EXPECT_EQ(4U, span->end().value());
  EXPECT_EQ(3U, span->length().value());
  EXPECT_FALSE(span->empty());

  const auto subview = Slice(view, *span);
  ASSERT_TRUE(subview.has_value());
  EXPECT_EQ("ell", subview->bytes());
  EXPECT_EQ(text.data() + 1, subview->data());
}

TEST(SourceSpan, CreatesOffsetLengthAndEmptySuffixRanges) {
  const auto suffix = SourceSpan::FromOffsetAndLength(ByteOffset{2}, ByteCount{3});
  const auto empty = SourceSpan::FromOffsetAndLength(ByteOffset{5}, ByteCount{0});

  ASSERT_TRUE(suffix.has_value());
  EXPECT_EQ(2U, suffix->begin().value());
  EXPECT_EQ(5U, suffix->end().value());
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->empty());

  const auto suffix_view = Slice(Utf8View{"hello"}, *suffix);
  const auto empty_view = Slice(Utf8View{"hello"}, *empty);
  ASSERT_TRUE(suffix_view.has_value());
  EXPECT_EQ("llo", suffix_view->bytes());
  ASSERT_TRUE(empty_view.has_value());
  EXPECT_TRUE(empty_view->empty());
}

TEST(SourceSpan, RejectsReversedOverflowingAndOutOfRangeSpans) {
  const auto reversed = SourceSpan::FromBounds(ByteOffset{4}, ByteOffset{3});
  const auto overflowing = SourceSpan::FromOffsetAndLength(
      ByteOffset{std::numeric_limits<std::size_t>::max()}, ByteCount{1});
  const auto long_span = SourceSpan::FromBounds(ByteOffset{1}, ByteOffset{6});

  ASSERT_FALSE(reversed.has_value());
  EXPECT_EQ(SourceSpanError::ReversedBounds, reversed.error());
  ASSERT_FALSE(overflowing.has_value());
  EXPECT_EQ(SourceSpanError::OffsetOverflow, overflowing.error());
  ASSERT_TRUE(long_span.has_value());

  const auto out_of_range = Slice(Utf8View{"hello"}, *long_span);
  ASSERT_FALSE(out_of_range.has_value());
  EXPECT_EQ(SourceSpanError::OutOfRange, out_of_range.error());
}

TEST(Utf8Decode, AcceptsEveryUnicodeEncodingBoundary) {
  ExpectDecoded({0x00}, U'\0');
  ExpectDecoded({0x7f}, U'\x7f');
  ExpectDecoded({0xc2, 0x80}, U'\u0080');
  ExpectDecoded({0xdf, 0xbf}, U'\u07ff');
  ExpectDecoded({0xe0, 0xa0, 0x80}, U'\u0800');
  ExpectDecoded({0xed, 0x9f, 0xbf}, U'\ud7ff');
  ExpectDecoded({0xee, 0x80, 0x80}, U'\ue000');
  ExpectDecoded({0xef, 0xbf, 0xbf}, U'\uffff');
  ExpectDecoded({0xf0, 0x90, 0x80, 0x80}, U'\U00010000');
  ExpectDecoded({0xf4, 0x8f, 0xbf, 0xbf}, U'\U0010ffff');
}

TEST(Utf8Decode, DecodesAtByteOffsetsAndCountsCodePoints) {
  const std::string text = ByteString({'A', 0xe2, 0x82, 0xac, 0xf0, 0x9f, 0x98, 0x80});
  const Utf8View view{text};

  const auto euro = DecodeUtf8(view, ByteOffset{1});
  const auto face = DecodeUtf8(view, ByteOffset{4});
  const auto count = CountUtf8CodePoints(view);

  ASSERT_TRUE(euro.has_value());
  EXPECT_EQ(U'\u20ac', euro->code_point);
  EXPECT_EQ(3U, euro->byte_count.value());
  ASSERT_TRUE(face.has_value());
  EXPECT_EQ(U'\U0001f600', face->code_point);
  EXPECT_EQ(4U, face->byte_count.value());
  ASSERT_TRUE(count.has_value());
  EXPECT_EQ(3U, *count);
  EXPECT_TRUE(ValidateUtf8(view).has_value());
}

TEST(Utf8Decode, UsesExplicitViewLengthIncludingNullBytes) {
  const std::string text = ByteString({'a', 0x00, 'b'});
  const Utf8View view{text};

  const auto null_code_point = DecodeUtf8(view, ByteOffset{1});
  const auto count = CountUtf8CodePoints(view);
  const auto empty_count = CountUtf8CodePoints(Utf8View{});

  ASSERT_TRUE(null_code_point.has_value());
  EXPECT_EQ(U'\0', null_code_point->code_point);
  ASSERT_TRUE(count.has_value());
  EXPECT_EQ(3U, *count);
  ASSERT_TRUE(empty_count.has_value());
  EXPECT_EQ(0U, *empty_count);
}

TEST(Utf8Decode, ReportsEndAndOutOfRangeOffsets) {
  const auto at_end = DecodeUtf8(Utf8View{"a"}, ByteOffset{1});
  const auto past_end = DecodeUtf8(Utf8View{"a"}, ByteOffset{2});

  ASSERT_FALSE(at_end.has_value());
  EXPECT_EQ(ExpectedUtf8Error(Utf8ErrorKind::EndOfInput, 1), at_end.error());
  ASSERT_FALSE(past_end.has_value());
  EXPECT_EQ(ExpectedUtf8Error(Utf8ErrorKind::OffsetOutOfRange, 2), past_end.error());
}

TEST(Utf8Decode, RejectsMalformedSequencesAtTheFirstFailingByte) {
  struct Case {
    std::string text;
    Utf8Error expected;
  };
  const std::array cases{
      Case{
          .text = ByteString({0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::UnexpectedContinuationByte, 0),
      },
      Case{
          .text = ByteString({0xc0, 0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::OverlongEncoding, 0),
      },
      Case{
          .text = ByteString({0xe0, 0x80, 0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::OverlongEncoding, 0),
      },
      Case{
          .text = ByteString({0xe2, 0x28, 0xa1}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::InvalidContinuationByte, 1),
      },
      Case{
          .text = ByteString({0xe2, 0x82}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::TruncatedSequence, 2),
      },
      Case{
          .text = ByteString({0xed, 0xa0, 0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::SurrogateCodePoint, 0),
      },
      Case{
          .text = ByteString({0xf4, 0x90, 0x80, 0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::CodePointOutOfRange, 0),
      },
      Case{
          .text = ByteString({0xf5, 0x80, 0x80, 0x80}),
          .expected = ExpectedUtf8Error(Utf8ErrorKind::CodePointOutOfRange, 0),
      },
  };

  for (const auto& test_case : cases) {
    SCOPED_TRACE(testing::PrintToString(test_case.text));
    const auto decoded = DecodeUtf8(Utf8View{test_case.text}, ByteOffset{0});
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(test_case.expected, decoded.error());
  }
}

TEST(Utf8Decode, ValidationReportsErrorsWithoutChangingRawBytes) {
  const std::string text = ByteString({'a', 0xe2, 0x28, 0xa1, 'z'});
  const Utf8View view{text};

  const auto validation = ValidateUtf8(view);
  const auto count = CountUtf8CodePoints(view);

  ASSERT_FALSE(validation.has_value());
  EXPECT_EQ(ExpectedUtf8Error(Utf8ErrorKind::InvalidContinuationByte, 2), validation.error());
  ASSERT_FALSE(count.has_value());
  EXPECT_EQ(validation.error(), count.error());
  EXPECT_EQ(std::string_view{text}, view.bytes());
}

TEST(Utf8Decode, ValidateAndCountHandleSwarAsciiBoundariesAndOffsets) {
  for (const std::size_t length : {0U, 1U, 7U, 8U, 9U, 15U, 16U, 17U, 24U, 31U, 32U, 33U, 65U}) {
    const std::string ascii(length, 'a');
    EXPECT_TRUE(ValidateUtf8(Utf8View{ascii}).has_value());
    const auto count = CountUtf8CodePoints(Utf8View{ascii});
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(length, *count);
  }

  // Mixed ASCII chunks and multi-byte UTF-8 sequences crossing 8-byte boundaries.
  const std::string mixed = std::string(9, 'x') + ByteString({0xc3, 0xa9}) + std::string(7, 'y') +
                            ByteString({0xe2, 0x82, 0xac}) + std::string(16, 'z') +
                            ByteString({0xf0, 0x9f, 0x98, 0x80}) + std::string(3, 'w');
  EXPECT_TRUE(ValidateUtf8(Utf8View{mixed}).has_value());
  const auto mixed_count = CountUtf8CodePoints(Utf8View{mixed});
  ASSERT_TRUE(mixed_count.has_value());
  EXPECT_EQ(38U, *mixed_count);

  // Place an unexpected continuation byte at every offset 0..17 within a 24-byte ASCII buffer.
  for (std::size_t bad_offset = 0U; bad_offset < 18U; ++bad_offset) {
    std::string text(24, 'k');
    text[bad_offset] = static_cast<char>(0x80U);
    const auto validation = ValidateUtf8(Utf8View{text});
    ASSERT_FALSE(validation.has_value());
    EXPECT_EQ(ExpectedUtf8Error(Utf8ErrorKind::UnexpectedContinuationByte, bad_offset),
              validation.error());
    const auto count = CountUtf8CodePoints(Utf8View{text});
    ASSERT_FALSE(count.has_value());
    EXPECT_EQ(validation.error(), count.error());
  }
}

TEST(SqliteCharacterClasses, MatchPinnedSqliteTableForEveryByte) {
  constexpr std::array<std::uint8_t, 256> kSqliteCharacterClasses{
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x01, 0x00, 0x80, 0x00, 0x40, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x02, 0x02, 0x02, 0x02,
      0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
      0x02, 0x80, 0x00, 0x00, 0x00, 0x40, 0x80, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x22, 0x22,
      0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22,
      0x22, 0x22, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
      0x40,
  };

  for (std::size_t value = 0; value < kSqliteCharacterClasses.size(); ++value) {
    SCOPED_TRACE(value);
    const auto byte = static_cast<std::uint8_t>(value);
    const std::uint8_t flags = kSqliteCharacterClasses[value];

    EXPECT_EQ((flags & 0x01U) != 0U, IsSqliteSpace(byte));
    EXPECT_EQ((flags & 0x02U) != 0U, IsSqliteAlpha(byte));
    EXPECT_EQ((flags & 0x04U) != 0U, IsSqliteDigit(byte));
    EXPECT_EQ((flags & 0x06U) != 0U, IsSqliteAlnum(byte));
    EXPECT_EQ((flags & 0x08U) != 0U, IsSqliteHexDigit(byte));
    EXPECT_EQ((flags & 0x46U) != 0U, IsSqliteIdentifierByte(byte));
    EXPECT_EQ((flags & 0x80U) != 0U, IsSqliteQuote(byte));
  }
}

TEST(SqliteCase, MatchesPinnedAsciiMapsForEveryByte) {
  for (std::size_t value = 0; value <= std::numeric_limits<std::uint8_t>::max(); ++value) {
    SCOPED_TRACE(value);
    const auto byte = static_cast<std::uint8_t>(value);
    const auto expected_lower = static_cast<std::uint8_t>(
        byte >= static_cast<std::uint8_t>('A') && byte <= static_cast<std::uint8_t>('Z')
            ? byte + static_cast<std::uint8_t>('a' - 'A')
            : byte);
    const auto expected_upper = static_cast<std::uint8_t>(
        byte >= static_cast<std::uint8_t>('a') && byte <= static_cast<std::uint8_t>('z')
            ? byte - static_cast<std::uint8_t>('a' - 'A')
            : byte);

    EXPECT_EQ(expected_lower, SqliteToLower(byte));
    EXPECT_EQ(expected_upper, SqliteToUpper(byte));
  }
}

TEST(AsciiUtilities, ClassifyFoldCompareAndTrimCorrectly) {
  EXPECT_TRUE(IsAsciiSpace(' '));
  EXPECT_TRUE(IsAsciiSpace('\t'));
  EXPECT_TRUE(IsAsciiSpace('\n'));
  EXPECT_TRUE(IsAsciiSpace('\v'));
  EXPECT_TRUE(IsAsciiSpace('\f'));
  EXPECT_TRUE(IsAsciiSpace('\r'));
  EXPECT_FALSE(IsAsciiSpace('a'));

  EXPECT_TRUE(IsAsciiAlpha('A'));
  EXPECT_TRUE(IsAsciiAlpha('z'));
  EXPECT_FALSE(IsAsciiAlpha('_'));
  EXPECT_TRUE(IsAsciiDigit('0'));
  EXPECT_TRUE(IsAsciiDigit('9'));
  EXPECT_FALSE(IsAsciiDigit('a'));
  EXPECT_TRUE(IsAsciiAlnum('7'));
  EXPECT_TRUE(IsAsciiAlnum('Z'));
  EXPECT_FALSE(IsAsciiAlnum('-'));
  EXPECT_TRUE(IsAsciiHexDigit('f'));
  EXPECT_TRUE(IsAsciiHexDigit('A'));
  EXPECT_FALSE(IsAsciiHexDigit('g'));

  EXPECT_EQ('a', ToLowerAscii('A'));
  EXPECT_EQ('z', ToLowerAscii('z'));
  EXPECT_EQ('A', ToUpperAscii('a'));
  EXPECT_EQ('Z', ToUpperAscii('Z'));

  EXPECT_TRUE(EqualAsciiCaseInsensitive("Binary", "BINARY"));
  EXPECT_TRUE(EqualAsciiCaseInsensitive("", ""));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("abc", "abcd"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("abc", "abd"));

  EXPECT_EQ("hello world", TrimAsciiSpace(" \t\r\nhello world\v\f "));
  EXPECT_EQ("", TrimAsciiSpace("   \t\n  "));
  EXPECT_EQ("", TrimAsciiSpace(""));

  const char high_a = static_cast<char>(0x80U);
  const char high_b = static_cast<char>(0xffU);
  EXPECT_FALSE(IsAsciiSpace(high_a));
  EXPECT_FALSE(IsAsciiSpace(high_b));
  EXPECT_FALSE(IsAsciiAlpha(high_a));
  EXPECT_FALSE(IsAsciiDigit(high_a));
  EXPECT_FALSE(IsAsciiAlnum(high_b));
  EXPECT_FALSE(IsAsciiHexDigit(high_b));
  EXPECT_EQ(high_a, ToLowerAscii(high_a));
  EXPECT_EQ(high_b, ToUpperAscii(high_b));

  const std::string utf8_upper = ByteString({'A', 0xc3, 0x84, 'z'});
  const std::string utf8_lower = ByteString({'a', 0xc3, 0x84, 'Z'});
  const std::string utf8_diff = ByteString({'a', 0xc3, 0xa4, 'z'});
  EXPECT_TRUE(EqualAsciiCaseInsensitive(utf8_upper, utf8_lower));
  EXPECT_FALSE(EqualAsciiCaseInsensitive(utf8_upper, utf8_diff));
  const std::string padded_utf8 = ByteString({' ', 0xc3, 0xa4, '\t'});
  EXPECT_EQ(ByteString({0xc3, 0xa4}), TrimAsciiSpace(padded_utf8));
}

TEST(Utf16Conversion, RoundTripsAsciiBmpSurrogatesBomOddLengthsAndMalformedInput) {
  // ASCII + BMP CJK (U+4E2D) + supplementary Emoji (U+1F600 -> 0xD83D 0xDE00) + embedded NUL.
  const std::string sample =
      std::string{"Hi"} + "\xE4\xB8\xAD" + "\xF0\x9F\x98\x80" + std::string{"\0Z", 2U};

  for (const Utf16ByteOrder order :
       {Utf16ByteOrder::Native, Utf16ByteOrder::LittleEndian, Utf16ByteOrder::BigEndian}) {
    const std::u16string encoded = Utf8ToUtf16(sample, order);
    EXPECT_EQ(7U, encoded.size());  // H, i, 中, high, low, NUL, Z
    EXPECT_EQ(u'\0', encoded[encoded.size()]);
    const auto raw = std::span<const std::byte>{reinterpret_cast<const std::byte*>(encoded.data()),
                                                encoded.size() * 2U};
    std::size_t bom_bytes = 99U;
    const std::string decoded = Utf16ToUtf8(raw, order, &bom_bytes);
    EXPECT_EQ(0U, bom_bytes);
    EXPECT_EQ(sample, decoded);
  }

  // Verify explicit LE and BE byte layouts for U+4E2D ('中') + U+1F600 ('😀').
  const std::string cjk_emoji = std::string{"\xE4\xB8\xAD\xF0\x9F\x98\x80"};
  const std::u16string le = Utf8ToUtf16(cjk_emoji, Utf16ByteOrder::LittleEndian);
  const std::u16string be = Utf8ToUtf16(cjk_emoji, Utf16ByteOrder::BigEndian);
  ASSERT_EQ(3U, le.size());
  ASSERT_EQ(3U, be.size());
  const auto* le_b = reinterpret_cast<const std::uint8_t*>(le.data());
  const auto* be_b = reinterpret_cast<const std::uint8_t*>(be.data());
  EXPECT_EQ((std::array<std::uint8_t, 6>{0x2D, 0x4E, 0x3D, 0xD8, 0x00, 0xDE}),
            (std::array<std::uint8_t, 6>{le_b[0], le_b[1], le_b[2], le_b[3], le_b[4], le_b[5]}));
  EXPECT_EQ((std::array<std::uint8_t, 6>{0x4E, 0x2D, 0xD8, 0x3D, 0xDE, 0x00}),
            (std::array<std::uint8_t, 6>{be_b[0], be_b[1], be_b[2], be_b[3], be_b[4], be_b[5]}));

  // BOM detection & endianness swap + odd trailing byte truncation.
  const std::array<std::byte, 7> bom_be_odd{
      std::byte{0xFE}, std::byte{0xFF}, std::byte{0x00}, std::byte{0x41},
      std::byte{0x00}, std::byte{0x42}, std::byte{0x99},
  };
  std::size_t bom_len = 0U;
  EXPECT_EQ("AB", Utf16ToUtf8(bom_be_odd, Utf16ByteOrder::LittleEndian, &bom_len));
  EXPECT_EQ(2U, bom_len);

  const std::array<std::byte, 6> bom_le{
      std::byte{0xFF}, std::byte{0xFE}, std::byte{0x41},
      std::byte{0x00}, std::byte{0x42}, std::byte{0x00},
  };
  bom_len = 0U;
  EXPECT_EQ("AB", Utf16ToUtf8(bom_le, Utf16ByteOrder::BigEndian, &bom_len));
  EXPECT_EQ(2U, bom_len);

  // Unpaired low surrogate (0xDC00) followed by unpaired high surrogate (0xD800) -> U+FFFD each.
  const std::array<std::byte, 4> bad_surrogates{
      std::byte{0x00},
      std::byte{0xDC},
      std::byte{0x00},
      std::byte{0xD8},
  };
  EXPECT_EQ("\xEF\xBF\xBD\xEF\xBF\xBD", Utf16ToUtf8(bad_surrogates, Utf16ByteOrder::LittleEndian));

  // Malformed UTF-8 byte maps to U+FFFD in UTF-16.
  const std::string bad_utf8 = ByteString({'A', 0xFF, 'B'});
  const std::u16string bad_u16 = Utf8ToUtf16(bad_utf8, Utf16ByteOrder::Native);
  ASSERT_EQ(3U, bad_u16.size());
  EXPECT_EQ(u'A', bad_u16[0]);
  EXPECT_EQ(char16_t{0xFFFDU}, bad_u16[1]);
  EXPECT_EQ(u'B', bad_u16[2]);

  // Prefix byte mapping for multi-statement prepare16 pzTail.
  const std::string multi = std::string{"SELECT '"} + "\xF0\x9F\x98\x80" + "'; SELECT 2;";
  EXPECT_EQ(
      24U, Utf16BytesForUtf8Prefix(multi, 14U));  // 8 ASCII + 1 emoji(2 units) + 2 ASCII = 12 units
}

TEST(TextTest, EqualAsciiCaseInsensitiveAndSqliteToLowerBoundaries) {
  EXPECT_TRUE(EqualAsciiCaseInsensitive("", ""));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("a", "ab"));
  EXPECT_TRUE(
      EqualAsciiCaseInsensitive("AbCdEfGhIjKlMnOpQrStUvWxYz_09", "abcdefghijklmnopqrstuvwxyz_09"));
  // Adjacent ASCII symbols differing only by bit 0x20 must NOT fold.
  EXPECT_FALSE(EqualAsciiCaseInsensitive("@", "`"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("[", "{"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("\\", "|"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("]", "}"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("^", "~"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("_", "\x7F"));
  EXPECT_FALSE(EqualAsciiCaseInsensitive("0", " "));
  // Non-ASCII bytes differing by bit 0x20 must NOT fold.
  EXPECT_FALSE(EqualAsciiCaseInsensitive(ByteString({0xC1}), ByteString({0xE1})));
  EXPECT_TRUE(EqualAsciiCaseInsensitive(ByteString({0xC1, 'Z'}), ByteString({0xC1, 'z'})));

  // Verify SqliteToLower across all 256 byte values.
  for (std::size_t v = 0U; v < 256U; ++v) {
    const auto b = static_cast<std::uint8_t>(v);
    const std::uint8_t expected =
        (b >= static_cast<std::uint8_t>('A') && b <= static_cast<std::uint8_t>('Z'))
            ? static_cast<std::uint8_t>(b + 32U)
            : b;
    EXPECT_EQ(expected, SqliteToLower(b));
  }
}

TEST(TextTest, CanonicalHexDigitValueAndAppendUtf8CodePoint) {
  EXPECT_EQ(0U, AsciiHexDigitValue('0'));
  EXPECT_EQ(9U, AsciiHexDigitValue('9'));
  EXPECT_EQ(10U, AsciiHexDigitValue('a'));
  EXPECT_EQ(15U, AsciiHexDigitValue('f'));
  EXPECT_EQ(10U, AsciiHexDigitValue('A'));
  EXPECT_EQ(15U, AsciiHexDigitValue('F'));
  EXPECT_EQ(0U, AsciiHexDigitValue('g'));

  std::string out;
  AppendUtf8CodePoint(out, 0x41U);
  AppendUtf8CodePoint(out, 0x00E9U);
  AppendUtf8CodePoint(out, 0x20ACU);
  AppendUtf8CodePoint(out, 0x1F600U);
  AppendUtf8CodePoint(out, 0x110000U);  // Out-of-range -> U+FFFD
  EXPECT_EQ(std::string("A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\xEF\xBF\xBD"), out);
}

}  // namespace
}  // namespace modern_sqlite
