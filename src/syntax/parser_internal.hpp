#ifndef MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::syntax_detail {

enum class NameClass : std::uint8_t {
  kId,
  kIds,
  kIdj,
  kNm,
};

struct ExpressionOptions {
  bool allow_wildcard = false;
};

struct InfixOperator {
  BinaryOperator op = BinaryOperator::kAdd;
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
  CompoundOperator operation = CompoundOperator::kUnion;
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
  QualifiedName name;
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
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    const auto left_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(left[index]));
    const auto right_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(right[index]));
    if (SqliteToLower(left_byte) != SqliteToLower(right_byte)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline bool IsFallbackToIdentifier(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::kAbort:
    case TokenKind::kAction:
    case TokenKind::kAfter:
    case TokenKind::kAnalyze:
    case TokenKind::kAsc:
    case TokenKind::kAttach:
    case TokenKind::kBefore:
    case TokenKind::kBegin:
    case TokenKind::kBy:
    case TokenKind::kCascade:
    case TokenKind::kCast:
    case TokenKind::kColumnKeyword:
    case TokenKind::kConflict:
    case TokenKind::kDatabase:
    case TokenKind::kDeferred:
    case TokenKind::kDesc:
    case TokenKind::kDetach:
    case TokenKind::kDo:
    case TokenKind::kEach:
    case TokenKind::kEnd:
    case TokenKind::kExclusive:
    case TokenKind::kExplain:
    case TokenKind::kFail:
    case TokenKind::kFor:
    case TokenKind::kIgnore:
    case TokenKind::kImmediate:
    case TokenKind::kInitially:
    case TokenKind::kInstead:
    case TokenKind::kLikeKeyword:
    case TokenKind::kMatch:
    case TokenKind::kNo:
    case TokenKind::kPlan:
    case TokenKind::kQuery:
    case TokenKind::kKey:
    case TokenKind::kOf:
    case TokenKind::kOffset:
    case TokenKind::kPragma:
    case TokenKind::kRaise:
    case TokenKind::kRecursive:
    case TokenKind::kRelease:
    case TokenKind::kReplace:
    case TokenKind::kRestrict:
    case TokenKind::kRow:
    case TokenKind::kRows:
    case TokenKind::kRollback:
    case TokenKind::kSavepoint:
    case TokenKind::kTemp:
    case TokenKind::kTrigger:
    case TokenKind::kVacuum:
    case TokenKind::kView:
    case TokenKind::kVirtual:
    case TokenKind::kWith:
    case TokenKind::kWithout:
    case TokenKind::kNulls:
    case TokenKind::kFirst:
    case TokenKind::kLast:
    case TokenKind::kCurrent:
    case TokenKind::kFollowing:
    case TokenKind::kPartition:
    case TokenKind::kPreceding:
    case TokenKind::kRange:
    case TokenKind::kUnbounded:
    case TokenKind::kExclude:
    case TokenKind::kGroups:
    case TokenKind::kOthers:
    case TokenKind::kTies:
    case TokenKind::kGenerated:
    case TokenKind::kAlways:
    case TokenKind::kMaterialized:
    case TokenKind::kReindex:
    case TokenKind::kRename:
    case TokenKind::kCurrentTimeKeyword:
    case TokenKind::kIf:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] inline bool IsNameToken(TokenKind kind, NameClass name_class) noexcept {
  if (kind == TokenKind::kIdentifier || IsFallbackToIdentifier(kind)) {
    return true;
  }
  switch (name_class) {
    case NameClass::kId:
      return kind == TokenKind::kIndexed;
    case NameClass::kIds:
      return kind == TokenKind::kString;
    case NameClass::kIdj:
      return kind == TokenKind::kIndexed || kind == TokenKind::kJoinKeyword;
    case NameClass::kNm:
      return kind == TokenKind::kIndexed || kind == TokenKind::kJoinKeyword ||
             kind == TokenKind::kString;
  }
  return false;
}

[[nodiscard]] inline bool IsContextLookaheadIdentifier(TokenKind kind) noexcept {
  return kind == TokenKind::kIdentifier || kind == TokenKind::kString ||
         kind == TokenKind::kJoinKeyword || kind == TokenKind::kWindow ||
         kind == TokenKind::kOver || IsFallbackToIdentifier(kind);
}

[[nodiscard]] inline Token ReadRawSignificant(Lexer& lexer) noexcept {
  Token token = lexer.Next();
  while (IsTrivia(token.kind)) {
    token = lexer.Next();
  }
  return token;
}

class Parser final {
 public:
  Parser(Utf8View source, ByteOffset base_offset, ParseOptions options) noexcept;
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
  [[nodiscard]] Token Peek(std::size_t index = 0) noexcept;
  [[nodiscard]] Token Consume() noexcept;
  [[nodiscard]] bool ConsumeIf(TokenKind kind) noexcept;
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
    expression_depths_.push_back(depth);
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
                                                       const QualifiedName& name,
                                                       std::vector<ExpressionId> arguments,
                                                       bool distinct, bool bare_star,
                                                       std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseFunctionCallSuffix(
      const Token& name_token, const QualifiedName& name, std::vector<ExpressionId> arguments,
      bool distinct, std::vector<OrderingTerm> order_by, std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishFunctionCall(
      const Token& name_token, const QualifiedName& name, std::vector<ExpressionId> arguments,
      bool distinct, std::vector<OrderingTerm> order_by, std::optional<ExpressionId> filter,
      std::optional<WindowSpecification> over, ByteOffset end);
  [[nodiscard]] std::expected<WindowFrameBound, ParseError> ParseWindowFrameBound(
      bool is_start, std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowFrameSpec, ParseError> ParseWindowFrameSpec(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowSpecification, ParseError> ParseWindowSpecification(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<std::vector<NamedWindowDefinition>, ParseError> ParseWindowClause();
  [[nodiscard]] ExpressionResult ParserDepthFailure(const Token& token) const;
  [[nodiscard]] static constexpr bool IsQueryStart(TokenKind kind) noexcept {
    return kind == TokenKind::kSelect || kind == TokenKind::kValues || kind == TokenKind::kWith;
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
  [[nodiscard]] bool IsUnsupportedInfix(TokenKind kind) const noexcept;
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
  std::vector<std::size_t> expression_depths_;
  std::vector<SelectStatement> select_queries_;
  std::size_t query_recursion_depth_ = 0;
  ParseOptions options_;
};

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_
