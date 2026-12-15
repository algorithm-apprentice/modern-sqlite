#ifndef MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::syntax_detail {

enum class NameClass : std::uint8_t {
  Id,
  Ids,
  Idj,
  Nm,
};

struct ExpressionOptions {
  bool allow_wildcard = false;
};

struct InfixOperator {
  BinaryOperator op = BinaryOperator::Add;
  int binding = 0;
  std::size_t token_count = 1;
  bool adds_negation_level = false;
};

struct ParsedTableOptions {
  bool without_rowid = false;
  bool strict = false;
};

using TokenResult = std::expected<Token, ParseError>;
using NameResult = std::expected<QualifiedName, ParseError>;
using ExpressionResult = std::expected<ExpressionId, ParseError>;
using StatementResult = std::expected<Statement, ParseError>;
using SelectQueryResult = std::expected<SelectStatement, ParseError>;

struct ParsedQueryCore {
  QueryCore core;
  std::vector<OrderingTerm> order_by{};
  std::optional<LimitClause> limit{};
};

struct ParsedCompoundOperator {
  CompoundOperator operation = CompoundOperator::Union;
  SourceSpan span{};
};

struct ParsedFunctionArguments {
  std::vector<ExpressionId> values;
  bool bare_star = false;
};

struct ParsedFunctionOpening {
  bool distinct = false;
  bool quantified = false;
};

struct ParsedFunctionPrefix {
  Token token;
  ParsedFunctionOpening opening;
};

using QueryCoreResult = std::expected<ParsedQueryCore, ParseError>;
using CompoundOperatorResult = std::expected<ParsedCompoundOperator, ParseError>;

[[nodiscard]] inline SourceSpan MakeSpan(ByteOffset begin, ByteOffset end) noexcept {
  const auto span = SourceSpan::FromBounds(begin, end);
  assert(span.has_value());
  return *span;
}

[[nodiscard]] inline bool EqualsAsciiCaseInsensitive(std::string_view left,
                                                     std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

[[nodiscard]] inline bool IsFallbackToIdentifier(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::Abort:
    case TokenKind::Action:
    case TokenKind::After:
    case TokenKind::Analyze:
    case TokenKind::Asc:
    case TokenKind::Attach:
    case TokenKind::Before:
    case TokenKind::Begin:
    case TokenKind::By:
    case TokenKind::Cascade:
    case TokenKind::Cast:
    case TokenKind::ColumnKeyword:
    case TokenKind::Conflict:
    case TokenKind::Database:
    case TokenKind::Deferred:
    case TokenKind::Desc:
    case TokenKind::Detach:
    case TokenKind::Do:
    case TokenKind::Each:
    case TokenKind::End:
    case TokenKind::Exclusive:
    case TokenKind::Explain:
    case TokenKind::Fail:
    case TokenKind::For:
    case TokenKind::Ignore:
    case TokenKind::Immediate:
    case TokenKind::Initially:
    case TokenKind::Instead:
    case TokenKind::LikeKeyword:
    case TokenKind::Match:
    case TokenKind::No:
    case TokenKind::Plan:
    case TokenKind::Query:
    case TokenKind::Key:
    case TokenKind::Of:
    case TokenKind::Offset:
    case TokenKind::Pragma:
    case TokenKind::Raise:
    case TokenKind::Recursive:
    case TokenKind::Release:
    case TokenKind::Replace:
    case TokenKind::Restrict:
    case TokenKind::Row:
    case TokenKind::Rows:
    case TokenKind::Rollback:
    case TokenKind::Savepoint:
    case TokenKind::Temp:
    case TokenKind::Trigger:
    case TokenKind::Vacuum:
    case TokenKind::View:
    case TokenKind::Virtual:
    case TokenKind::With:
    case TokenKind::Without:
    case TokenKind::Nulls:
    case TokenKind::First:
    case TokenKind::Last:
    case TokenKind::Current:
    case TokenKind::Following:
    case TokenKind::Partition:
    case TokenKind::Preceding:
    case TokenKind::Range:
    case TokenKind::Unbounded:
    case TokenKind::Exclude:
    case TokenKind::Groups:
    case TokenKind::Others:
    case TokenKind::Ties:
    case TokenKind::Generated:
    case TokenKind::Always:
    case TokenKind::Materialized:
    case TokenKind::Reindex:
    case TokenKind::Rename:
    case TokenKind::CurrentTimeKeyword:
    case TokenKind::If:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool IsNameToken(TokenKind kind, NameClass name_class) noexcept {
  if (kind == TokenKind::Identifier || IsFallbackToIdentifier(kind)) {
    return true;
  }
  switch (name_class) {
    case NameClass::Id:
      return kind == TokenKind::Indexed;
    case NameClass::Ids:
      return kind == TokenKind::String;
    case NameClass::Idj:
      return kind == TokenKind::Indexed || kind == TokenKind::JoinKeyword;
    case NameClass::Nm:
      return kind == TokenKind::Indexed || kind == TokenKind::JoinKeyword ||
             kind == TokenKind::String;
  }
  return false;
}

[[nodiscard]] inline bool IsContextLookaheadIdentifier(TokenKind kind) noexcept {
  return kind == TokenKind::Identifier || kind == TokenKind::String ||
         kind == TokenKind::JoinKeyword || kind == TokenKind::Window || kind == TokenKind::Over ||
         IsFallbackToIdentifier(kind);
}

[[nodiscard]] inline Token ReadRawSignificant(Lexer& lexer) noexcept {
  return lexer.NextSignificant();
}

class Parser final {
 public:
  Parser(Utf8View source, ByteOffset base_offset, ParseOptions options,
         ExplainMode explain_mode = ExplainMode::None,
         SyntaxTree::RecycledStorage* recycled = nullptr) noexcept;
  Parser(Utf8View source, ByteOffset base_offset, ParseOptions options, ExplainMode explain_mode,
         Token first_token, ByteOffset lexer_offset,
         SyntaxTree::RecycledStorage* recycled = nullptr) noexcept;
  [[nodiscard]] ParseResult Parse();

 private:
  static constexpr int kOrBinding = 10;
  static constexpr int kAndBinding = 20;
  static constexpr int kNotPrefixBinding = 30;
  static constexpr int kComparisonBinding = 40;
  static constexpr int kRelationalBinding = 50;
  static constexpr int kBitwiseBinding = 60;
  static constexpr int kAdditiveBinding = 70;
  static constexpr int kMultiplicativeBinding = 80;
  static constexpr int kConcatenateBinding = 90;
  static constexpr int kCollateBinding = 100;
  static constexpr int kUnaryBinding = 110;
  [[nodiscard]] ByteOffset AbsoluteOffset(ByteOffset local) const noexcept;
  [[nodiscard]] SourceSpan AbsoluteSpan(SourceSpan local) const noexcept;
  [[nodiscard]] std::string_view Text(Token token) const noexcept;
  [[nodiscard]] ParseError IllegalToken(Token token) const noexcept;
  [[nodiscard]] ParseError Unexpected(Token token, ParseExpectation expected) const noexcept;
  [[nodiscard]] ParseError Unsupported(Token token) const noexcept;
  [[nodiscard]] ParseError ResourceLimit(Token token) const noexcept;
  [[nodiscard]] ParseError ExpressionDepth(Token trigger) const noexcept;
  [[nodiscard]] ParseError ParserDepth(Token token) const noexcept;
  [[nodiscard]] Token Contextualize(Token token) const noexcept;
  [[nodiscard]] Token ReadSignificant() noexcept;
  [[nodiscard]] Token FillLookahead(std::size_t index) noexcept;
  [[nodiscard]] Token Peek() noexcept {
    if (lookahead_count_ != 0U) [[likely]] {
      return lookahead_[0];
    }
    Token token = lexer_.NextSignificant();
    if (token.kind == TokenKind::Window || token.kind == TokenKind::Over ||
        token.kind == TokenKind::Filter) [[unlikely]] {
      token = Contextualize(token);
    }
    last_read_kind_ = token.kind;
    lookahead_[0] = token;
    lookahead_count_ = 1U;
    return token;
  }
  [[nodiscard]] Token Peek(std::size_t index) noexcept {
    assert(index < lookahead_.size());
    if (lookahead_count_ > index) [[likely]] {
      return lookahead_[index];
    }
    return FillLookahead(index);
  }
  [[nodiscard]] Token Consume() noexcept {
    const Token token = Peek();
    if (lookahead_count_ == 1U) [[likely]] {
      lookahead_count_ = 0U;
    } else {
      for (std::size_t index = 1U; index < lookahead_count_; ++index) {
        lookahead_[index - 1U] = lookahead_[index];
      }
      --lookahead_count_;
    }
    if (token.kind != TokenKind::EndOfInput) [[likely]] {
      const std::size_t end_val = token.span.end().value();
      if (end_val > last_consumed_end_.value()) {
        last_consumed_end_ = ByteOffset{end_val};
      }
    }
    return token;
  }
  [[nodiscard]] bool ConsumeIf(TokenKind kind) noexcept {
    if (Peek().kind != kind) {
      return false;
    }
    static_cast<void>(Consume());
    return true;
  }
  [[nodiscard]] TokenResult Expect(TokenKind kind, ParseExpectation expectation);
  [[nodiscard]] TokenResult ParseNameToken(NameClass name_class);
  [[nodiscard]] NameResult ParseQualifiedName(std::size_t maximum_parts, NameClass name_class);
  template <typename Payload>
  [[nodiscard]] ExpressionResult AppendExpression(SourceSpan span, Payload payload,
                                                  std::size_t depth, Token trigger) {
    if (depth > kMaximumExpressionConstructionDepth) {
      return std::unexpected(ExpressionDepth(trigger));
    }
    const ExpressionId id{expressions_.size()};
    expressions_.emplace_back();
    expressions_.back().span = span;
    expressions_.back().payload.template emplace<std::remove_cvref_t<Payload>>(std::move(payload));
    expression_depths_.push_back(static_cast<std::uint32_t>(
        std::min<std::size_t>(depth, std::numeric_limits<std::uint32_t>::max())));
    return id;
  }
  [[nodiscard]] std::size_t Depth(ExpressionId id) const noexcept;
  [[nodiscard]] LiteralKind QuotedNumberKind(Token token) const noexcept;
  [[nodiscard]] LiteralKind CurrentTimeKind(Token token) const noexcept;
  [[nodiscard]] std::optional<LiteralKind> LiteralKindFor(Token token) const noexcept;
  [[nodiscard]] ExpressionResult ParseLiteral();
  [[nodiscard]] ExpressionResult ParseFunctionCall(std::size_t recursion_depth);
  [[nodiscard]] std::expected<ParsedFunctionPrefix, ParseError> ParseFunctionPrefix();
  [[nodiscard]] std::expected<ParsedFunctionOpening, ParseError> ParseFunctionOpening();
  [[nodiscard]] std::expected<ParsedFunctionArguments, ParseError> ParseFunctionArguments(
      bool quantified, std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseFunctionCallTail(const Token& name_token,
                                                       std::vector<ExpressionId> arguments,
                                                       bool distinct, bool bare_star,
                                                       std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseFunctionCallSuffix(const Token& name_token,
                                                         std::vector<ExpressionId> arguments,
                                                         bool distinct,
                                                         std::vector<OrderingTerm> order_by,
                                                         std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishFunctionCall(
      const Token& name_token, std::vector<ExpressionId> arguments, bool distinct,
      std::vector<OrderingTerm> order_by, std::optional<ExpressionId> filter,
      OptionalBox<WindowSpecification> over, ByteOffset end);
  [[nodiscard]] std::expected<WindowFrameBound, ParseError> ParseWindowFrameBound(
      bool is_start, std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowFrameSpec, ParseError> ParseWindowFrameSpec(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowSpecification, ParseError> ParseWindowSpecification(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<std::vector<NamedWindowDefinition>, ParseError> ParseWindowClause();
  [[nodiscard]] ExpressionResult ParserDepthFailure(const Token& token) const;
  [[nodiscard]] static constexpr bool IsQueryStart(TokenKind kind) noexcept {
    return kind == TokenKind::Select || kind == TokenKind::Values || kind == TokenKind::With;
  }
  [[nodiscard]] ExpressionResult ParseParenthesized(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishParenthesized(const Token& left_parenthesis,
                                                     ExpressionResult inner);
  [[nodiscard]] ExpressionResult ParseQualifiedOrWildcard(ExpressionOptions options);
  [[nodiscard]] ExpressionResult ParsePrefix(ExpressionOptions options,
                                             std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseSpecialPrefix(Token token, std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseNonrecursivePrefix(Token token, ExpressionOptions options);
  [[nodiscard]] ExpressionResult ParseCaseExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseCastExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseRaiseExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseUnaryPrefix(Token token, std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishUnaryPrefix(Token token, ExpressionResult operand);
  [[nodiscard]] ExpressionResult ParseAtomicPrefix(Token token, ExpressionOptions options);
  [[nodiscard]] std::optional<InfixOperator> FindInfix() noexcept;
  [[nodiscard]] ExpressionResult ParseBetweenExpression(ExpressionId operand, bool negated,
                                                        std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseInExpression(ExpressionId operand, bool negated,
                                                   std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseExpression(int minimum_binding, ExpressionOptions options,
                                                 std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseExpressionTail(int minimum_binding, ExpressionResult left,
                                                     std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseGeneralExpression(bool allow_wildcard = false);
  [[nodiscard]] std::expected<std::optional<SourceSpan>, ParseError> ParseOptionalAlias();
  [[nodiscard]] std::expected<IndexHint, ParseError> ParseOptionalIndexHint();
  [[nodiscard]] std::expected<void, ParseError> ParseOptionalJoinConstraint(
      std::optional<ExpressionId>& on, std::optional<JoinUsingClause>& using_clause,
      ByteOffset& end);
  [[nodiscard]] std::expected<ResultColumn, ParseError> ParseResultColumn();
  [[nodiscard]] std::expected<TableSource, ParseError> ParseTableSource();
  [[nodiscard]] std::expected<void, ParseError> ParseFromJoinList(std::vector<TableSource>& out,
                                                                  std::size_t depth = 0U);
  [[nodiscard]] std::expected<LimitClause, ParseError> ParseLimitClause();
  [[nodiscard]] std::expected<NullOrder, ParseError> ParseNullOrder();
  [[nodiscard]] std::expected<OrderingTerm, ParseError> ParseOrderingTerm(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] std::expected<OrderingTerm, ParseError> FinishOrderingTerm(
      ByteOffset begin, ExpressionResult expression);
  [[nodiscard]] std::expected<std::vector<OrderingTerm>, ParseError> ParseOrderByClause(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] std::expected<std::vector<ExpressionId>, ParseError> ParseNonemptyExpressionList(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] QueryCoreResult ParseSimpleSelectCore();
  [[nodiscard]] std::expected<std::vector<ExpressionId>, ParseError> ParseValuesRow();
  [[nodiscard]] QueryCoreResult ParseValuesCore();
  [[nodiscard]] QueryCoreResult ParseQueryCore();
  [[nodiscard]] static bool IsCompoundOperator(TokenKind kind) noexcept;
  [[nodiscard]] CompoundOperatorResult ParseCompoundOperator();
  [[nodiscard]] static SourceSpan QueryCoreSpan(const QueryCore& core);
  [[nodiscard]] std::expected<WithClause, ParseError> ParseWithClause();
  [[nodiscard]] SelectQueryResult ParseWithSelectQuery();
  [[nodiscard]] SelectQueryResult FinishSelectQuery(ParsedQueryCore first);
  [[nodiscard]] SelectQueryResult ParseSelectQueryWithClause(WithClause with_clause);
  [[nodiscard]] SelectQueryResult ParseSelectQuery(bool allow_with = true);
  [[nodiscard]] StatementResult ParseSelect(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] ExpressionResult ParseSubquery(SubqueryKind kind, std::size_t recursion_depth);
  [[nodiscard]] std::size_t RemainingParserDepth() const noexcept;
  [[nodiscard]] std::expected<ConflictAction, ParseError> ParseOrConflict();
  [[nodiscard]] std::expected<std::vector<UpdateAssignment>, ParseError>
  ParseUpdateAssignmentList();
  [[nodiscard]] std::expected<std::vector<UpsertClause>, ParseError> ParseUpsertClauses();
  [[nodiscard]] std::expected<std::vector<ResultColumn>, ParseError> ParseReturningClause();
  [[nodiscard]] StatementResult ParseInsert(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseUpdate(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseDelete(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseBegin();
  [[nodiscard]] StatementResult ParseCommit();
  [[nodiscard]] StatementResult ParseRollback();
  [[nodiscard]] StatementResult ParseSavepoint();
  [[nodiscard]] StatementResult ParseRelease();
  [[nodiscard]] std::expected<bool, ParseError> ParseIfNotExists();
  [[nodiscard]] std::expected<ConflictAction, ParseError> ParseConflictClause();
  [[nodiscard]] SortOrder ParseSortOrder() noexcept;
  [[nodiscard]] bool IsTypeNumber(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<ByteOffset, ParseError> ParseSignedTypeNumber();
  [[nodiscard]] std::expected<std::optional<SourceSpan>, ParseError> ParseTypeName(
      bool stop_at_generated = false);
  [[nodiscard]] bool IsDefaultTerm(TokenKind kind) const noexcept;
  [[nodiscard]] ExpressionResult ParseDefaultValue();
  [[nodiscard]] bool IsColumnConstraintStart(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<ForeignKeyAction, ParseError> ParseForeignKeyAction();
  [[nodiscard]] std::expected<ForeignKeyDeferrable, ParseError> ParseDeferrableSubclause();
  [[nodiscard]] std::expected<ForeignKeyClause, ParseError> ParseForeignKeyClause();
  [[nodiscard]] std::expected<ColumnConstraint, ParseError> ParseColumnConstraint();
  [[nodiscard]] std::expected<ColumnDefinition, ParseError> ParseColumnDefinition();
  [[nodiscard]] std::expected<IndexedTerm, ParseError> ParseIndexedTerm();
  [[nodiscard]] std::expected<std::vector<IndexedTerm>, ParseError> ParseIndexedTerms();
  [[nodiscard]] bool IsTableConstraintStart(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<TableConstraint, ParseError> ParseTableConstraint();
  [[nodiscard]] bool IsStrictToken(Token token) const noexcept;
  [[nodiscard]] std::expected<ParsedTableOptions, ParseError> ParseTableOptions();
  [[nodiscard]] StatementResult ParseCreateTable(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateIndex(Token create_keyword, bool unique);
  [[nodiscard]] StatementResult ParseCreateView(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateTrigger(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateVirtualTable(Token create_keyword);
  [[nodiscard]] std::expected<bool, ParseError> ParseIfExists();
  [[nodiscard]] StatementResult ParseDrop();
  [[nodiscard]] StatementResult ParseReindex();
  [[nodiscard]] StatementResult ParsePragma();
  [[nodiscard]] StatementResult ParseAlter();
  [[nodiscard]] StatementResult ParseAnalyze();
  [[nodiscard]] StatementResult ParseCreate();
  [[nodiscard]] StatementResult ParseAttach();
  [[nodiscard]] StatementResult ParseDetach();
  [[nodiscard]] StatementResult ParseVacuum();
  [[nodiscard]] bool IsUnsupportedStatementStart(TokenKind kind) const noexcept;
  [[nodiscard]] StatementResult ParseStatement();
  [[nodiscard]] static SourceSpan StatementSpan(const Statement& statement);

  Utf8View source_;
  ByteOffset base_offset_;
  Lexer lexer_;
  std::array<Token, 4> lookahead_{};
  std::size_t lookahead_count_ = 0;
  std::optional<TokenKind> last_read_kind_;
  ByteOffset last_consumed_end_;
  std::vector<Expression> expressions_;
  compiler_detail::SmallBuffer<std::uint32_t, 64U> expression_depths_;
  std::vector<SelectStatement> select_queries_;
  std::size_t query_recursion_depth_ = 0;
  ParseOptions options_;
  ExplainMode explain_mode_ = ExplainMode::None;
  SyntaxTree::RecycledStorage* recycled_ = nullptr;
};

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_
