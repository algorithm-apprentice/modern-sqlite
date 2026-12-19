#include "modern_sqlite/syntax/lexer.hpp"

#include <gtest/gtest.h>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {
namespace {

static_assert(std::is_trivially_copyable_v<Token>);
static_assert(std::is_trivially_copyable_v<Lexer>);

struct ExpectedToken {
  std::string name;
  std::size_t offset = 0;
  std::size_t length = 0;
};

struct LexerVector {
  std::string name;
  std::string source;
  std::vector<ExpectedToken> tokens;
};

[[nodiscard]] constexpr std::uint8_t HexDigit(char value) noexcept {
  if (value >= '0' && value <= '9') {
    return static_cast<std::uint8_t>(value - '0');
  }
  if (value >= 'a' && value <= 'f') {
    return static_cast<std::uint8_t>(value - 'a' + 10);
  }
  return static_cast<std::uint8_t>(value - 'A' + 10);
}

[[nodiscard]] std::string DecodeHex(std::string_view value) {
  if (value == "-") {
    return {};
  }
  if ((value.size() % 2U) != 0U) {
    throw std::runtime_error{"odd lexer fixture hex length"};
  }

  std::string bytes;
  bytes.reserve(value.size() / 2U);
  for (std::size_t index = 0; index < value.size(); index += 2U) {
    const auto high = static_cast<std::uint32_t>(HexDigit(value[index]));
    const auto low = static_cast<std::uint32_t>(HexDigit(value[index + 1U]));
    bytes.push_back(static_cast<char>((high << 4U) | low));
  }
  return bytes;
}

[[nodiscard]] std::size_t ParseSize(std::string_view value) {
  std::size_t result = 0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
    throw std::runtime_error{"invalid lexer fixture size"};
  }
  return result;
}

[[nodiscard]] std::vector<ExpectedToken> ParseExpectedTokens(std::string_view value) {
  std::vector<ExpectedToken> tokens;
  std::size_t offset = 0;
  while (offset < value.size()) {
    const std::size_t comma = value.find(',', offset);
    const std::size_t end = comma == std::string_view::npos ? value.size() : comma;
    const std::string_view encoded = value.substr(offset, end - offset);
    const std::size_t at = encoded.find('@');
    const std::size_t colon = encoded.find(':', at + 1U);
    if (at == std::string_view::npos || colon == std::string_view::npos) {
      throw std::runtime_error{"invalid lexer fixture token"};
    }
    tokens.push_back(ExpectedToken{
        .name = std::string{encoded.substr(0, at)},
        .offset = ParseSize(encoded.substr(at + 1U, colon - at - 1U)),
        .length = ParseSize(encoded.substr(colon + 1U)),
    });
    offset = end + static_cast<std::size_t>(comma != std::string_view::npos);
  }
  return tokens;
}

[[nodiscard]] std::filesystem::path FixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "lexer" / "sqlite-3.54.0-tokenizer.tsv";
}

[[nodiscard]] std::vector<LexerVector> ReadVectors() {
  std::ifstream input{FixturePath()};
  if (!input) {
    throw std::runtime_error{"unable to open lexer fixture"};
  }

  std::vector<LexerVector> vectors;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty() || line.front() == '#') {
      continue;
    }
    const std::size_t first_tab = line.find('\t');
    const std::size_t second_tab = line.find('\t', first_tab + 1U);
    if (first_tab == std::string::npos || second_tab == std::string::npos) {
      throw std::runtime_error{"invalid lexer fixture row"};
    }
    vectors.push_back(LexerVector{
        .name = line.substr(0, first_tab),
        .source =
            DecodeHex(std::string_view{line}.substr(first_tab + 1U, second_tab - first_tab - 1U)),
        .tokens = ParseExpectedTokens(std::string_view{line}.substr(second_tab + 1U)),
    });
  }
  return vectors;
}

TEST(Lexer, MatchesPinnedSqliteRawTokenVectors) {
  const std::vector<LexerVector> vectors = ReadVectors();
  ASSERT_EQ(348U, vectors.size());

  for (const LexerVector& vector : vectors) {
    SCOPED_TRACE(vector.name);
    Lexer lexer{Utf8View{vector.source}};
    std::size_t previous_end = 0;

    for (const ExpectedToken& expected : vector.tokens) {
      const Token actual = lexer.Next();
      EXPECT_EQ(expected.name, TokenKindName(actual.kind));
      EXPECT_EQ(expected.offset, actual.span.begin().value());
      EXPECT_EQ(expected.length, actual.span.length().value());
      EXPECT_EQ(expected.offset + expected.length, actual.span.end().value());
      EXPECT_EQ(expected.offset, previous_end);
      EXPECT_EQ(actual.span.end(), lexer.position());

      if (actual.kind == TokenKind::EndOfInput) {
        EXPECT_TRUE(actual.span.empty());
        EXPECT_TRUE(lexer.finished());
        EXPECT_EQ(actual, lexer.Next());
      } else {
        EXPECT_FALSE(actual.span.empty());
      }
      previous_end = actual.span.end().value();
    }
  }
}

TEST(Lexer, ReportsPositionAndFinishedStateAtPhysicalAndNullEnds) {
  Lexer empty{Utf8View{}};
  EXPECT_EQ(0U, empty.position().value());
  EXPECT_TRUE(empty.finished());
  EXPECT_EQ(TokenKind::EndOfInput, empty.Next().kind);

  Lexer physical_end{Utf8View{"abc"}};
  EXPECT_FALSE(physical_end.finished());
  const Token identifier = physical_end.Next();
  EXPECT_EQ(TokenKind::Identifier, identifier.kind);
  EXPECT_EQ(3U, physical_end.position().value());
  EXPECT_TRUE(physical_end.finished());
  EXPECT_EQ(TokenKind::EndOfInput, physical_end.Next().kind);

  const std::string with_null{"a\0tail", 6};
  Lexer logical_end{Utf8View{with_null}};
  EXPECT_EQ(TokenKind::Identifier, logical_end.Next().kind);
  EXPECT_EQ(1U, logical_end.position().value());
  EXPECT_TRUE(logical_end.finished());
  const Token end = logical_end.Next();
  EXPECT_EQ(TokenKind::EndOfInput, end.kind);
  EXPECT_EQ(1U, end.span.begin().value());
  EXPECT_EQ(1U, end.span.end().value());
}

TEST(Lexer, ExposesRawTriviaAndKeywordClassification) {
  Lexer lexer{Utf8View{" \t/*x*/ SELECT WINDOW OVER FILTER true WITHIN"}};
  const std::vector<TokenKind> expected{
      TokenKind::Whitespace, TokenKind::Comment,    TokenKind::Whitespace, TokenKind::Select,
      TokenKind::Whitespace, TokenKind::Window,     TokenKind::Whitespace, TokenKind::Over,
      TokenKind::Whitespace, TokenKind::Filter,     TokenKind::Whitespace, TokenKind::Identifier,
      TokenKind::Whitespace, TokenKind::Identifier, TokenKind::EndOfInput,
  };

  for (const TokenKind kind : expected) {
    const Token token = lexer.Next();
    ASSERT_EQ(kind, token.kind);
    EXPECT_EQ(kind == TokenKind::Whitespace || kind == TokenKind::Comment, IsTrivia(kind));
  }

  EXPECT_TRUE(IsKeyword(TokenKind::Select));
  EXPECT_TRUE(IsKeyword(TokenKind::Window));
  EXPECT_TRUE(IsKeyword(TokenKind::Over));
  EXPECT_TRUE(IsKeyword(TokenKind::Filter));
  EXPECT_FALSE(IsKeyword(TokenKind::Identifier));
  EXPECT_FALSE(IsKeyword(TokenKind::String));
  EXPECT_FALSE(IsKeyword(TokenKind::EndOfInput));
}

TEST(Lexer, ReturnsStableNamesForEveryUnderlyingValue) {
  for (std::uint16_t value = 0; value <= std::numeric_limits<std::uint8_t>::max(); ++value) {
    const auto kind = static_cast<TokenKind>(value);
    EXPECT_FALSE(TokenKindName(kind).empty());
  }
  EXPECT_EQ("unknown", TokenKindName(static_cast<TokenKind>(255)));
}

TEST(Lexer, SupportsStartOffsetAndFastPathTokenClasses) {
  const std::string_view sql =
      "SELECT * FROM t WHERE a >= 0 AND b <> 123 AND c << 1 < 0x10 AND d >> 1 <= 0.5 + ? + ?1;";
  Lexer full{Utf8View{sql}};
  std::vector<Token> full_tokens;
  while (true) {
    const Token tok = full.NextSignificant();
    full_tokens.push_back(tok);
    if (tok.kind == TokenKind::EndOfInput) {
      break;
    }
  }
  ASSERT_GT(full_tokens.size(), 4U);

  // Start after the first token and verify every subsequent token and span matches identically.
  Lexer resumed{Utf8View{sql}, full_tokens[0].span.end()};
  for (std::size_t i = 1U; i < full_tokens.size(); ++i) {
    EXPECT_EQ(full_tokens[i], resumed.NextSignificant());
  }

  // Out-of-range offset clamps safely to EndOfInput.
  Lexer past_end{Utf8View{sql}, ByteOffset{sql.size() + 100U}};
  EXPECT_TRUE(past_end.finished());
  EXPECT_EQ(TokenKind::EndOfInput, past_end.NextSignificant().kind);

  // Mixed-case keywords, non-ASCII leading identifier bytes, and leading-zero number edge cases.
  Lexer keywords{
      Utf8View{"sElEcT wItHoUt SELECT_ \xC3\xA9"
               "col 0_1 0 99"}};
  EXPECT_EQ(TokenKind::Select, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::Without, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::Identifier, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::Identifier, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::QuotedNumber, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::Integer, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::Integer, keywords.NextSignificant().kind);
  EXPECT_EQ(TokenKind::EndOfInput, keywords.NextSignificant().kind);

  // Underscore keywords must not match 0x7F (DEL) via ASCII case-masking.
  EXPECT_TRUE(IsSqliteKeyword("current_date"));
  EXPECT_TRUE(IsSqliteKeyword("current_time"));
  EXPECT_TRUE(IsSqliteKeyword("current_timestamp"));
  EXPECT_FALSE(
      IsSqliteKeyword("CURRENT\x7F"
                      "DATE"));
  EXPECT_FALSE(
      IsSqliteKeyword("CURRENT\x7F"
                      "TIME"));
  EXPECT_FALSE(
      IsSqliteKeyword("CURRENT\x7F"
                      "TIMESTAMP"));

  // Whitespace preceding an embedded NUL byte must advance position_ to the NUL offset.
  const std::string embedded_nul("   \0SELECT 1", 12U);
  Lexer nul_lexer{Utf8View{embedded_nul}};
  const Token eof = nul_lexer.NextSignificant();
  EXPECT_EQ(TokenKind::EndOfInput, eof.kind);
  EXPECT_EQ(ByteOffset{3U}, eof.span.begin());
  EXPECT_EQ(ByteOffset{3U}, eof.span.end());
  EXPECT_EQ(ByteOffset{3U}, nul_lexer.position());
  EXPECT_TRUE(nul_lexer.finished());
  EXPECT_EQ(TokenKind::EndOfInput, nul_lexer.Next().kind);
}

TEST(LexerTest, NextSignificantBatchMatchesSingleTokenAcrossChunkBoundariesAndEmbeddedNul) {
  std::string sql = "SELECT /* lead */ ";
  for (int i = 0; i < 80; ++i) {
    if (i > 0) {
      sql += ", ";
    }
    sql += "c" + std::to_string(i) + " + " + std::to_string(i);
  }
  sql += " -- line comment\n FROM t WHERE x = 'hello''world' AND y = X'0a0b'; SELECT 2;";

  Lexer ref{Utf8View{sql}};
  std::vector<Token> expected;
  while (true) {
    const Token tok = ref.NextSignificant();
    expected.push_back(tok);
    if (tok.kind == TokenKind::EndOfInput) {
      break;
    }
  }
  ASSERT_GT(expected.size(), 200U);

  for (const std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{64}}) {
    Lexer batched{Utf8View{sql}};
    std::vector<Token> actual;
    std::vector<Token> buf(chunk);
    while (true) {
      const Lexer::SignificantBatchResult res = batched.NextSignificantBatch(buf, false);
      ASSERT_GT(res.count, 0U);
      ASSERT_LE(res.count, chunk);
      for (std::size_t i = 0U; i < res.count; ++i) {
        actual.push_back(buf[i]);
      }
      if (res.hit_eof) {
        break;
      }
    }
    EXPECT_EQ(expected, actual);
    EXPECT_TRUE(batched.finished());
  }

  // stop_at_semicolon=true halts right at ';' so multi-statement parsing preserves exact position.
  Lexer semi{Utf8View{"SELECT 1; SELECT 2;"}};
  std::array<Token, 16> semi_out{};
  const Lexer::SignificantBatchResult s1 = semi.NextSignificantBatch(semi_out, true);
  ASSERT_EQ(3U, s1.count);
  EXPECT_FALSE(s1.hit_eof);
  EXPECT_EQ(TokenKind::Select, semi_out[0].kind);
  EXPECT_EQ(TokenKind::Integer, semi_out[1].kind);
  EXPECT_EQ(TokenKind::Semicolon, semi_out[2].kind);

  // Embedded NUL mid-batch stops cleanly at EndOfInput with exact position.
  const std::string with_nul("SELECT a, b   \0FROM t", 21U);
  Lexer nul_batch{Utf8View{with_nul}};
  std::array<Token, 16> out{};
  const Lexer::SignificantBatchResult nul_res = nul_batch.NextSignificantBatch(out, false);
  ASSERT_EQ(5U, nul_res.count);
  EXPECT_TRUE(nul_res.hit_eof);
  EXPECT_EQ(TokenKind::Select, out[0].kind);
  EXPECT_EQ(TokenKind::Identifier, out[1].kind);
  EXPECT_EQ(TokenKind::Comma, out[2].kind);
  EXPECT_EQ(TokenKind::Identifier, out[3].kind);
  EXPECT_EQ(TokenKind::EndOfInput, out[4].kind);
  EXPECT_EQ(ByteOffset{14U}, out[4].span.begin());
  EXPECT_EQ(ByteOffset{14U}, nul_batch.position());
  EXPECT_TRUE(nul_batch.finished());
}

TEST(LexerTest, PackedKeywordHashAndLongKeywordEdges) {
  // Exercise 2..8-byte packed hash keywords, >=9-byte LookupLongKeyword entries (including '_'),
  // mixed casing, end-of-buffer slices (no trailing byte), and near-miss identifiers.
  struct Case {
    std::string_view input;
    TokenKind expected;
  };
  constexpr std::array<Case, 26> kCases = {{
      {"aS", TokenKind::As},
      {"By", TokenKind::By},
      {"oR", TokenKind::Or},
      {"AnD", TokenKind::And},
      {"nOt", TokenKind::Not},
      {"fRoM", TokenKind::From},
      {"jOiN", TokenKind::Join},
      {"wHeRe", TokenKind::Where},
      {"sElEcT", TokenKind::Select},
      {"bEtWeEn", TokenKind::Between},
      {"dIsTiNcT", TokenKind::Distinct},
      {"cOnFlIcT", TokenKind::Conflict},
      {"aUtOiNcReMeNt", TokenKind::Autoincrement},
      {"cUrReNt_tImEsTaMp", TokenKind::CurrentTimeKeyword},
      {"cUrReNt_dAtE", TokenKind::CurrentTimeKeyword},
      {"tRaNsAcTiOn", TokenKind::Transaction},
      {"mAtErIaLiZeD", TokenKind::Materialized},
      {"uNbOuNdEd", TokenKind::Unbounded},
      {"a", TokenKind::Identifier},
      {"as_", TokenKind::Identifier},
      {"selects", TokenKind::Identifier},
      {"distinctx", TokenKind::Identifier},
      {"current_timex", TokenKind::Identifier},
      {"materialized_extra", TokenKind::Identifier},
      {"\xC1S", TokenKind::Identifier},
      {"\xE1S", TokenKind::Identifier},
  }};
  for (const Case& tc : kCases) {
    Lexer lex{Utf8View{tc.input}};
    const Token tok = lex.NextSignificant();
    EXPECT_EQ(tc.expected, tok.kind) << "input=" << tc.input;
    EXPECT_EQ(tc.input.size(), tok.span.end().value() - tok.span.begin().value())
        << "input=" << tc.input;
    EXPECT_EQ(TokenKind::EndOfInput, lex.NextSignificant().kind) << "input=" << tc.input;
  }

  // Exercise NextSignificantBatch single-space fast path interleaved with tabs, newlines,
  // comments, and end-of-buffer keyword.
  constexpr std::string_view kSql = "SELECT a, b FROM t\tWHERE\n-- cmt\nid = 1 ORDER BY id DESC";
  Lexer batch_lex{Utf8View{kSql}};
  std::array<Token, 32> batch{};
  const auto res = batch_lex.NextSignificantBatch(batch, false);
  ASSERT_EQ(15U, res.count);
  EXPECT_TRUE(res.hit_eof);
  EXPECT_EQ(TokenKind::Select, batch[0].kind);
  EXPECT_EQ(TokenKind::Identifier, batch[1].kind);
  EXPECT_EQ(TokenKind::Comma, batch[2].kind);
  EXPECT_EQ(TokenKind::Identifier, batch[3].kind);
  EXPECT_EQ(TokenKind::From, batch[4].kind);
  EXPECT_EQ(TokenKind::Identifier, batch[5].kind);
  EXPECT_EQ(TokenKind::Where, batch[6].kind);
  EXPECT_EQ(TokenKind::Identifier, batch[7].kind);
  EXPECT_EQ(TokenKind::Equality, batch[8].kind);
  EXPECT_EQ(TokenKind::Integer, batch[9].kind);
  EXPECT_EQ(TokenKind::Order, batch[10].kind);
  EXPECT_EQ(TokenKind::By, batch[11].kind);
  EXPECT_EQ(TokenKind::Identifier, batch[12].kind);
  EXPECT_EQ(TokenKind::Desc, batch[13].kind);
  EXPECT_EQ(TokenKind::EndOfInput, batch[14].kind);
}

TEST(LexerTest, IsSqliteKeywordRejectsTrailingSpacesAndEmbeddedNuls) {
  EXPECT_TRUE(IsSqliteKeyword("AS"));
  EXPECT_TRUE(IsSqliteKeyword("as"));
  EXPECT_TRUE(IsSqliteKeyword("IF"));
  EXPECT_TRUE(IsSqliteKeyword("SELECT"));
  EXPECT_TRUE(IsSqliteKeyword("CURRENT_TIMESTAMP"));
  EXPECT_FALSE(IsSqliteKeyword("AS "));
  EXPECT_FALSE(IsSqliteKeyword(" AS"));
  EXPECT_FALSE(IsSqliteKeyword("A S"));
  EXPECT_FALSE(IsSqliteKeyword("SELECT  "));
  EXPECT_FALSE(IsSqliteKeyword("IF      "));
  EXPECT_FALSE(IsSqliteKeyword(std::string_view{"IF\0", 3}));
  EXPECT_FALSE(IsSqliteKeyword(std::string_view{"AS\0 ", 4}));
  EXPECT_FALSE(IsSqliteKeyword(std::string_view{"SELECT\0\0", 8}));
  EXPECT_FALSE(IsSqliteKeyword(std::string_view{"\0SELECT", 7}));
}

}  // namespace
}  // namespace modern_sqlite
