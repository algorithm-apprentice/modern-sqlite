#ifndef MODERN_SQLITE_SYNTAX_PARSER_HPP_
#define MODERN_SQLITE_SYNTAX_PARSER_HPP_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"

namespace modern_sqlite {

enum class ParseErrorCode : std::uint8_t {
  IllegalToken,
  UnexpectedToken,
  UnsupportedSyntax,
  ResourceLimitExceeded,
  ExpressionDepthExceeded,
  ParserDepthExceeded,
  InternalInvariant,
};

enum class ParseExpectation : std::uint8_t {
  None,
  SqlStatement,
  Expression,
  Name,
  RightParenthesis,
  CommaOrRightParenthesis,
  EndOfStatement,
  ColumnDefinition,
  Constraint,
  TableOption,
};

struct ParseError {
  ParseErrorCode code = ParseErrorCode::UnexpectedToken;
  SourceSpan span{};
  TokenKind actual = TokenKind::EndOfInput;
  ParseExpectation expected = ParseExpectation::None;
  ByteOffset next_offset{};

  constexpr auto operator<=>(const ParseError&) const noexcept = default;
};

struct ParseOutput {
  std::optional<SyntaxTree> tree;
  ByteOffset next_offset;
};

using ParseResult = std::expected<ParseOutput, ParseError>;

struct ParseOptions {
  std::size_t maximum_source_bytes = 1'000'000'000;
  std::size_t maximum_columns = 2'000;
  std::size_t maximum_compound_terms = 500;
};

inline constexpr std::size_t kMaximumParserRecursionDepth = 512;

[[nodiscard]] constexpr std::string_view ParseErrorCodeName(ParseErrorCode code) noexcept {
  switch (code) {
    case ParseErrorCode::IllegalToken:
      return "illegal_token";
    case ParseErrorCode::UnexpectedToken:
      return "unexpected_token";
    case ParseErrorCode::UnsupportedSyntax:
      return "unsupported_syntax";
    case ParseErrorCode::ResourceLimitExceeded:
      return "resource_limit_exceeded";
    case ParseErrorCode::ExpressionDepthExceeded:
      return "expression_depth_exceeded";
    case ParseErrorCode::ParserDepthExceeded:
      return "parser_depth_exceeded";
    case ParseErrorCode::InternalInvariant:
      return "internal_invariant";
  }
  return "unknown";
}

[[nodiscard]] constexpr std::string_view ParseExpectationName(
    ParseExpectation expectation) noexcept {
  switch (expectation) {
    case ParseExpectation::None:
      return "none";
    case ParseExpectation::SqlStatement:
      return "statement";
    case ParseExpectation::Expression:
      return "expression";
    case ParseExpectation::Name:
      return "name";
    case ParseExpectation::RightParenthesis:
      return "right_parenthesis";
    case ParseExpectation::CommaOrRightParenthesis:
      return "comma_or_right_parenthesis";
    case ParseExpectation::EndOfStatement:
      return "end_of_statement";
    case ParseExpectation::ColumnDefinition:
      return "column_definition";
    case ParseExpectation::Constraint:
      return "constraint";
    case ParseExpectation::TableOption:
      return "table_option";
  }
  return "unknown";
}

[[nodiscard]] constexpr std::string_view ParseErrorMessage(const ParseError& error) noexcept {
  switch (error.code) {
    case ParseErrorCode::IllegalToken:
      return "unrecognized token";
    case ParseErrorCode::UnexpectedToken:
      return error.actual == TokenKind::EndOfInput ? "incomplete input" : "syntax error";
    case ParseErrorCode::UnsupportedSyntax:
      return "unsupported syntax";
    case ParseErrorCode::ResourceLimitExceeded:
      return "resource limit exceeded";
    case ParseErrorCode::ExpressionDepthExceeded:
      return "expression depth exceeded";
    case ParseErrorCode::ParserDepthExceeded:
      return "parser depth exceeded";
    case ParseErrorCode::InternalInvariant:
      return "internal parser invariant failed";
  }
  return "unknown parser error";
}

[[nodiscard]] ParseResult ParseOne(Utf8View source, ParseOptions options = {});
[[nodiscard]] ParseResult ParseOneReusing(SyntaxTree::RecycledStorage& storage, Utf8View source,
                                          ParseOptions options = {});

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SYNTAX_PARSER_HPP_
