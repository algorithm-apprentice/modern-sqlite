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

#include "lexer_internal.hpp"
#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/syntax/parser.hpp"

namespace modern_sqlite::syntax_detail {

enum class NameClass : std::uint8_t {
  Id = 1U << 0U,
  Ids = 1U << 1U,
  Idj = 1U << 2U,
  Nm = 1U << 3U,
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

struct ParseFailure {};
static_assert(sizeof(ParseFailure) == 1U);
static_assert(std::is_trivially_copyable_v<ParseFailure>);
static_assert(std::is_trivially_destructible_v<ParseFailure>);

template <typename T>
using ParseExpected = std::expected<T, ParseFailure>;

using TokenResult = ParseExpected<Token>;
using NameResult = ParseExpected<QualifiedName>;
using ExpressionResult = ParseExpected<ExpressionId>;
using StatementResult = ParseExpected<Statement>;
using SelectQueryResult = ParseExpected<SelectStatement>;

struct ParsedQueryCore {
  QueryCore core;
  std::vector<OrderingTerm> order_by{};
  std::optional<LimitClause> limit{};
};

struct ParsedCompoundOperator {
  CompoundOperator operation = CompoundOperator::Union;
  SourceSpan span{};
};

using QueryCoreResult = ParseExpected<ParsedQueryCore>;
using CompoundOperatorResult = ParseExpected<ParsedCompoundOperator>;

[[nodiscard]] inline SourceSpan MakeSpan(ByteOffset begin, ByteOffset end) noexcept {
  const auto span = SourceSpan::FromBounds(begin, end);
  assert(span.has_value());
  return *span;
}

[[nodiscard]] inline Token ToToken(const RawToken& raw) noexcept {
  return Token{
      .kind = raw.kind,
      .span = MakeSpan(ByteOffset{raw.begin}, ByteOffset{raw.end}),
  };
}

[[nodiscard]] inline bool EqualsAsciiCaseInsensitive(std::string_view left,
                                                     std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

inline constexpr std::uint8_t kFallbackToIdentifierFlag = 1U << 4U;
inline constexpr std::uint8_t kContextLookaheadIdFlag = 1U << 5U;
inline constexpr std::uint8_t kMayContinueExprFlag = 1U << 6U;

[[nodiscard]] consteval std::array<std::uint8_t, 256U> BuildTokenFlags() noexcept {
  std::array<std::uint8_t, 256U> flags{};
  const auto add = [&](TokenKind kind, std::uint8_t bits) noexcept {
    flags[static_cast<std::uint8_t>(kind)] |= bits;
  };
  constexpr std::uint8_t kAllNames =
      static_cast<std::uint8_t>(NameClass::Id) | static_cast<std::uint8_t>(NameClass::Ids) |
      static_cast<std::uint8_t>(NameClass::Idj) | static_cast<std::uint8_t>(NameClass::Nm);
  add(TokenKind::Identifier, static_cast<std::uint8_t>(kAllNames | kContextLookaheadIdFlag));
  constexpr std::array<TokenKind, 73U> kFallbackTokens{
      TokenKind::Abort,     TokenKind::Action,      TokenKind::After,
      TokenKind::Analyze,   TokenKind::Asc,         TokenKind::Attach,
      TokenKind::Before,    TokenKind::Begin,       TokenKind::By,
      TokenKind::Cascade,   TokenKind::Cast,        TokenKind::ColumnKeyword,
      TokenKind::Conflict,  TokenKind::Database,    TokenKind::Deferred,
      TokenKind::Desc,      TokenKind::Detach,      TokenKind::Do,
      TokenKind::Each,      TokenKind::End,         TokenKind::Exclusive,
      TokenKind::Explain,   TokenKind::Fail,        TokenKind::For,
      TokenKind::Ignore,    TokenKind::Immediate,   TokenKind::Initially,
      TokenKind::Instead,   TokenKind::LikeKeyword, TokenKind::Match,
      TokenKind::No,        TokenKind::Plan,        TokenKind::Query,
      TokenKind::Key,       TokenKind::Of,          TokenKind::Offset,
      TokenKind::Pragma,    TokenKind::Raise,       TokenKind::Recursive,
      TokenKind::Release,   TokenKind::Replace,     TokenKind::Restrict,
      TokenKind::Row,       TokenKind::Rows,        TokenKind::Rollback,
      TokenKind::Savepoint, TokenKind::Temp,        TokenKind::Trigger,
      TokenKind::Vacuum,    TokenKind::View,        TokenKind::Virtual,
      TokenKind::With,      TokenKind::Without,     TokenKind::Nulls,
      TokenKind::First,     TokenKind::Last,        TokenKind::Current,
      TokenKind::Following, TokenKind::Partition,   TokenKind::Preceding,
      TokenKind::Range,     TokenKind::Unbounded,   TokenKind::Exclude,
      TokenKind::Groups,    TokenKind::Others,      TokenKind::Ties,
      TokenKind::Generated, TokenKind::Always,      TokenKind::Materialized,
      TokenKind::Reindex,   TokenKind::Rename,      TokenKind::CurrentTimeKeyword,
      TokenKind::If,
  };
  for (const TokenKind kind : kFallbackTokens) {
    add(kind,
        static_cast<std::uint8_t>(kAllNames | kFallbackToIdentifierFlag | kContextLookaheadIdFlag));
  }
  add(TokenKind::Indexed, static_cast<std::uint8_t>(static_cast<std::uint8_t>(NameClass::Id) |
                                                    static_cast<std::uint8_t>(NameClass::Idj) |
                                                    static_cast<std::uint8_t>(NameClass::Nm)));
  add(TokenKind::String, static_cast<std::uint8_t>(static_cast<std::uint8_t>(NameClass::Ids) |
                                                   static_cast<std::uint8_t>(NameClass::Nm) |
                                                   kContextLookaheadIdFlag));
  add(TokenKind::JoinKeyword, static_cast<std::uint8_t>(static_cast<std::uint8_t>(NameClass::Idj) |
                                                        static_cast<std::uint8_t>(NameClass::Nm) |
                                                        kContextLookaheadIdFlag));
  add(TokenKind::Window, kContextLookaheadIdFlag);
  add(TokenKind::Over, kContextLookaheadIdFlag);

  constexpr std::array<TokenKind, 29U> kExprTailTokens{
      TokenKind::Illegal,     TokenKind::Collate,
      TokenKind::Is,          TokenKind::In,
      TokenKind::IsNull,      TokenKind::NotNull,
      TokenKind::Between,     TokenKind::Not,
      TokenKind::Or,          TokenKind::And,
      TokenKind::Equality,    TokenKind::NotEqual,
      TokenKind::LessThan,    TokenKind::LessThanOrEqual,
      TokenKind::GreaterThan, TokenKind::GreaterThanOrEqual,
      TokenKind::BitwiseAnd,  TokenKind::BitwiseOr,
      TokenKind::LeftShift,   TokenKind::RightShift,
      TokenKind::Plus,        TokenKind::Minus,
      TokenKind::Asterisk,    TokenKind::Slash,
      TokenKind::Remainder,   TokenKind::Concatenate,
      TokenKind::Pointer,     TokenKind::Match,
      TokenKind::LikeKeyword,
  };
  for (const TokenKind kind : kExprTailTokens) {
    add(kind, kMayContinueExprFlag);
  }
  return flags;
}

inline constexpr auto kTokenFlags = BuildTokenFlags();

[[nodiscard]] inline bool IsFallbackToIdentifier(TokenKind kind) noexcept {
  return (kTokenFlags[static_cast<std::uint8_t>(kind)] & kFallbackToIdentifierFlag) != 0U;
}

[[nodiscard]] inline bool IsNameToken(TokenKind kind, NameClass name_class) noexcept {
  return (kTokenFlags[static_cast<std::uint8_t>(kind)] & static_cast<std::uint8_t>(name_class)) !=
         0U;
}

[[nodiscard]] inline bool IsContextLookaheadIdentifier(TokenKind kind) noexcept {
  return (kTokenFlags[static_cast<std::uint8_t>(kind)] & kContextLookaheadIdFlag) != 0U;
}

[[nodiscard]] inline bool MayContinueExpression(TokenKind kind) noexcept {
  return (kTokenFlags[static_cast<std::uint8_t>(kind)] & kMayContinueExprFlag) != 0U;
}

class Parser final {
 public:
  Parser(Utf8View source, ParseOptions options,
         SyntaxTree::RecycledStorage* recycled = nullptr) noexcept;
  [[nodiscard]] ParseResult ParseOne();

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
  [[nodiscard]] ParseFailure IllegalToken(Token token) const noexcept;
  [[nodiscard]] ParseFailure Unexpected(Token token, ParseExpectation expected) const noexcept;
  [[nodiscard]] ParseFailure Unsupported(Token token) const noexcept;
  [[nodiscard]] ParseFailure ResourceLimit(Token token) const noexcept;
  [[nodiscard]] ParseFailure ExpressionDepth(Token trigger) const noexcept;
  [[nodiscard]] ParseFailure ParserDepth(Token token) const noexcept;
  [[nodiscard]] ParseError TakeFailure() const noexcept;
  static constexpr std::size_t kTokenBatchLimit = 64U;
  static constexpr std::size_t kTokenBufferSlots = kTokenBatchLimit + 4U;

  void FinalizeReadyTokens() noexcept;
  [[nodiscard]] Token RefillTokens(std::size_t index) noexcept;
  [[nodiscard]] TokenKind PeekKind() noexcept {
    if (token_pos_ < token_count_) [[likely]] {
      return tokens_[token_pos_].kind;
    }
    return RefillTokens(0U).kind;
  }
  [[nodiscard]] TokenKind PeekKind(std::size_t index) noexcept {
    assert(index < 4U);
    if (token_pos_ + index < token_count_) [[likely]] {
      return tokens_[token_pos_ + index].kind;
    }
    return RefillTokens(index).kind;
  }
  [[nodiscard]] Token Peek() noexcept {
    if (token_pos_ < token_count_) [[likely]] {
      return ToToken(tokens_[token_pos_]);
    }
    return RefillTokens(0U);
  }
  [[nodiscard]] Token Peek(std::size_t index) noexcept {
    assert(index < 4U);
    if (token_pos_ + index < token_count_) [[likely]] {
      return ToToken(tokens_[token_pos_ + index]);
    }
    return RefillTokens(index);
  }
  [[nodiscard]] Token Consume() noexcept {
    const Token token = Peek();
    if (token.kind != TokenKind::EndOfInput) [[likely]] {
      ++token_pos_;
      const std::size_t end_val = token.span.end().value();
      if (end_val > last_consumed_end_.value()) {
        last_consumed_end_ = ByteOffset{end_val};
      }
    }
    return token;
  }
  void AdvanceLookahead(std::size_t count, ByteOffset end_offset) noexcept {
    assert(token_pos_ + count <= token_count_);
    token_pos_ += count;
    if (end_offset.value() > last_consumed_end_.value()) {
      last_consumed_end_ = end_offset;
    }
  }
  [[nodiscard]] bool ConsumeIf(TokenKind kind) noexcept {
    if (PeekKind() != kind) [[likely]] {
      return false;
    }
    if (kind != TokenKind::EndOfInput) [[likely]] {
      const std::size_t end_val = tokens_[token_pos_].end;
      ++token_pos_;
      if (end_val > last_consumed_end_.value()) {
        last_consumed_end_ = ByteOffset{end_val};
      }
    }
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
    using Decayed = std::remove_cvref_t<Payload>;
    if constexpr (std::is_same_v<Decayed, VariableExpression>) {
      expression_flags_ |= SyntaxTree::kExprFlagHasVariable;
    } else if constexpr (std::is_same_v<Decayed, LiteralExpression>) {
      if (payload.kind == LiteralKind::False) {
        has_potential_false_constant_ = true;
      } else if (payload.kind == LiteralKind::Integer) {
        const std::size_t begin = payload.token.begin().value();
        const std::size_t len = payload.token.length().value();
        const char ch = (len != 0U && begin < source_.size_bytes()) ? source_.data()[begin] : '\0';
        if (ch < '1' || ch > '9') {
          has_potential_false_constant_ = true;
        }
      }
    } else if constexpr (std::is_same_v<Decayed, IdentifierExpression>) {
      if (payload.name.parts.size() == 1U && payload.name.parts.front().length().value() == 5U) {
        const std::size_t begin = payload.name.parts.front().begin().value();
        if (begin < source_.size_bytes()) {
          const char ch = source_.data()[begin];
          if (ch == 'f' || ch == 'F') {
            has_potential_false_constant_ = true;
          }
        }
      }
    } else if constexpr (std::is_same_v<Decayed, SubqueryExpression>) {
      expression_flags_ |= SyntaxTree::kExprFlagHasSubquery;
      expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
      has_potential_false_constant_ = true;
    } else if constexpr (std::is_same_v<Decayed, FunctionCallExpression>) {
      expression_flags_ |= SyntaxTree::kExprFlagHasFunctionCall;
      if (payload.arguments.size() > 8U || payload.filter.has_value() ||
          !payload.order_by.empty() || payload.over.has_value()) {
        expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
      }
    } else if constexpr (std::is_same_v<Decayed, InExpression>) {
      expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
      has_potential_false_constant_ = true;
    } else if constexpr (std::is_same_v<Decayed, CollateExpression>) {
      expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
    } else if constexpr (std::is_same_v<Decayed, BinaryExpression>) {
      if (payload.op == BinaryOperator::Is || payload.op == BinaryOperator::IsNot) {
        expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
        has_potential_false_constant_ = true;
      } else if (payload.op == BinaryOperator::And && has_potential_false_constant_) {
        expression_flags_ |= SyntaxTree::kExprFlagNeedsNormalization;
      }
    }
    const ExpressionId id{expressions_.size()};
    Expression& slot = expressions_.emplace_back();
    slot.span = span;
    slot.payload.template emplace<Decayed>(std::move(payload));
    expression_depths_.push_back(static_cast<std::uint32_t>(
        std::min<std::size_t>(depth, std::numeric_limits<std::uint32_t>::max())));
    return id;
  }
  [[nodiscard]] std::size_t Depth(ExpressionId id) const noexcept;
  [[nodiscard]] LiteralKind QuotedNumberKind(Token token) const noexcept;
  [[nodiscard]] LiteralKind CurrentTimeKind(Token token) const noexcept;
  [[nodiscard]] std::optional<LiteralKind> LiteralKindFor(Token token) const noexcept;
  [[nodiscard]] ExpressionResult ParseLiteral();
  [[nodiscard]] ExpressionResult ParseVariablePrefix();
  [[nodiscard]] ExpressionResult FinishSimpleFunctionCall(const Token& name_token,
                                                          std::vector<ExpressionId> arguments,
                                                          bool distinct, ByteOffset end);
  [[nodiscard]] ExpressionResult ParseFunctionCall(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseFunctionCallAfterRightParen(
      const Token& name_token, std::vector<ExpressionId> arguments, bool distinct,
      std::vector<OrderingTerm> order_by, const Token& right_parenthesis,
      std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishFunctionCall(
      const Token& name_token, std::vector<ExpressionId> arguments, bool distinct,
      std::vector<OrderingTerm> order_by, std::optional<ExpressionId> filter,
      OptionalBox<WindowSpecification> over, ByteOffset end);
  [[nodiscard]] std::expected<WindowFrameBound, ParseFailure> ParseWindowFrameBound(
      bool is_start, std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowFrameSpec, ParseFailure> ParseWindowFrameSpec(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<WindowSpecification, ParseFailure> ParseWindowSpecification(
      std::size_t recursion_depth);
  [[nodiscard]] std::expected<std::vector<NamedWindowDefinition>, ParseFailure> ParseWindowClause();
  [[nodiscard]] ExpressionResult ParserDepthFailure(const Token& token) const;
  [[nodiscard]] static constexpr bool IsQueryStart(TokenKind kind) noexcept {
    return kind == TokenKind::Select || kind == TokenKind::Values || kind == TokenKind::With;
  }
  [[nodiscard]] ExpressionResult ParseParenthesized(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult FinishParenthesized(const Token& left_parenthesis,
                                                     ExpressionResult inner);
  [[nodiscard]] ExpressionResult ParseQualifiedOrWildcard(ExpressionOptions options);
  [[nodiscard]] ExpressionResult ParseIdentifierPrefix(TokenKind next_kind,
                                                       ExpressionOptions options);
  [[nodiscard]] ExpressionResult ParsePrefix(ExpressionOptions options,
                                             std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseSpecialPrefix(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseNonrecursivePrefix(ExpressionOptions options);
  [[nodiscard]] ExpressionResult ParseCaseExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseCastExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseRaiseExpression(std::size_t recursion_depth);
  [[nodiscard]] ExpressionResult ParseUnaryPrefix(std::size_t recursion_depth);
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
  [[nodiscard]] std::expected<std::optional<SourceSpan>, ParseFailure> ParseOptionalAlias();
  [[nodiscard]] std::expected<IndexHint, ParseFailure> ParseOptionalIndexHint();
  [[nodiscard]] std::expected<void, ParseFailure> ParseOptionalJoinConstraint(
      std::optional<ExpressionId>& on, std::optional<JoinUsingClause>& using_clause,
      ByteOffset& end);
  [[nodiscard]] std::expected<ResultColumn, ParseFailure> ParseResultColumn();
  [[nodiscard]] std::expected<void, ParseFailure> ParseTableSourceInto(TableSource& out);
  [[nodiscard]] std::expected<void, ParseFailure> ParseFromJoinList(std::vector<TableSource>& out,
                                                                    std::size_t depth = 0U);
  [[nodiscard]] std::expected<LimitClause, ParseFailure> ParseLimitClause();
  [[nodiscard]] std::expected<NullOrder, ParseFailure> ParseNullOrder();
  [[nodiscard]] std::expected<OrderingTerm, ParseFailure> ParseOrderingTerm(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] std::expected<OrderingTerm, ParseFailure> FinishOrderingTerm(
      ByteOffset begin, ExpressionResult expression);
  [[nodiscard]] std::expected<std::vector<OrderingTerm>, ParseFailure> ParseOrderByClause(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] std::expected<std::vector<ExpressionId>, ParseFailure> ParseNonemptyExpressionList(
      std::size_t recursion_depth = 1U);
  [[nodiscard]] std::expected<void, ParseFailure> ParseSimpleSelectCoreInto(
      SelectCore& out, std::vector<OrderingTerm>& order_by, std::optional<LimitClause>& limit);
  [[nodiscard]] std::expected<std::vector<ExpressionId>, ParseFailure> ParseValuesRow();
  [[nodiscard]] QueryCoreResult ParseValuesCore();
  [[nodiscard]] std::expected<void, ParseFailure> ParseQueryCoreInto(
      QueryCore& out, std::vector<OrderingTerm>& order_by, std::optional<LimitClause>& limit);
  [[nodiscard]] static bool IsCompoundOperator(TokenKind kind) noexcept;
  [[nodiscard]] CompoundOperatorResult ParseCompoundOperator();
  [[nodiscard]] static SourceSpan QueryCoreSpan(const QueryCore& core);
  [[nodiscard]] std::expected<WithClause, ParseFailure> ParseWithClause();
  [[nodiscard]] std::expected<void, ParseFailure> FinishSelectQueryInto(SelectStatement& out);
  [[nodiscard]] SelectQueryResult FinishSelectQuery(ParsedQueryCore first);
  [[nodiscard]] SelectQueryResult ParseSelectQueryWithClause(WithClause with_clause);
  [[nodiscard]] std::expected<void, ParseFailure> ParseSelectQueryInto(SelectStatement& out,
                                                                       bool allow_with = true);
  [[nodiscard]] SelectQueryResult ParseSelectQuery(bool allow_with = true);
  [[nodiscard]] ExpressionResult ParseSubquery(SubqueryKind kind, std::size_t recursion_depth);
  [[nodiscard]] std::size_t RemainingParserDepth() const noexcept;
  [[nodiscard]] std::expected<ConflictAction, ParseFailure> ParseOrConflict();
  [[nodiscard]] std::expected<std::vector<UpdateAssignment>, ParseFailure>
  ParseUpdateAssignmentList();
  [[nodiscard]] std::expected<std::vector<UpsertClause>, ParseFailure> ParseUpsertClauses();
  [[nodiscard]] std::expected<std::vector<ResultColumn>, ParseFailure> ParseReturningClause();
  [[nodiscard]] StatementResult ParseInsert(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseUpdate(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseDelete(std::optional<WithClause> with_clause = std::nullopt);
  [[nodiscard]] StatementResult ParseBegin();
  [[nodiscard]] StatementResult ParseCommit();
  [[nodiscard]] StatementResult ParseRollback();
  [[nodiscard]] StatementResult ParseSavepoint();
  [[nodiscard]] StatementResult ParseRelease();
  [[nodiscard]] std::expected<bool, ParseFailure> ParseIfNotExists();
  [[nodiscard]] std::expected<ConflictAction, ParseFailure> ParseConflictClause();
  [[nodiscard]] SortOrder ParseSortOrder() noexcept;
  [[nodiscard]] bool IsTypeNumber(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<ByteOffset, ParseFailure> ParseSignedTypeNumber();
  [[nodiscard]] std::expected<std::optional<SourceSpan>, ParseFailure> ParseTypeName(
      bool stop_at_generated = false);
  [[nodiscard]] bool IsDefaultTerm(TokenKind kind) const noexcept;
  [[nodiscard]] ExpressionResult ParseDefaultValue();
  [[nodiscard]] bool IsColumnConstraintStart(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<ForeignKeyAction, ParseFailure> ParseForeignKeyAction();
  [[nodiscard]] std::expected<ForeignKeyDeferrable, ParseFailure> ParseDeferrableSubclause();
  [[nodiscard]] std::expected<ForeignKeyClause, ParseFailure> ParseForeignKeyClause();
  [[nodiscard]] std::expected<ColumnConstraint, ParseFailure> ParseColumnConstraint();
  [[nodiscard]] std::expected<ColumnDefinition, ParseFailure> ParseColumnDefinition();
  [[nodiscard]] std::expected<IndexedTerm, ParseFailure> ParseIndexedTerm();
  [[nodiscard]] std::expected<std::vector<IndexedTerm>, ParseFailure> ParseIndexedTerms();
  [[nodiscard]] bool IsTableConstraintStart(TokenKind kind) const noexcept;
  [[nodiscard]] std::expected<TableConstraint, ParseFailure> ParseTableConstraint();
  [[nodiscard]] bool IsStrictToken(Token token) const noexcept;
  [[nodiscard]] std::expected<ParsedTableOptions, ParseFailure> ParseTableOptions();
  [[nodiscard]] StatementResult ParseCreateTable(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateIndex(Token create_keyword, bool unique);
  [[nodiscard]] StatementResult ParseCreateView(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateTrigger(Token create_keyword, bool temporary);
  [[nodiscard]] StatementResult ParseCreateVirtualTable(Token create_keyword);
  [[nodiscard]] std::expected<bool, ParseFailure> ParseIfExists();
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
  [[nodiscard]] std::expected<void, ParseFailure> ParseStatementInto(Statement& out);
  [[nodiscard]] static SourceSpan StatementSpan(const Statement& statement);

  Utf8View source_;
  ByteOffset base_offset_;
  ByteOffset lexer_pos_;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  std::array<RawToken, kTokenBufferSlots> tokens_;
  std::size_t token_pos_ = 0U;
  std::size_t token_count_ = 0U;
  std::size_t raw_count_ = 0U;
  std::optional<TokenKind> last_ctx_kind_;
  bool eof_reached_ = false;
  bool unctx_has_contextual_ = false;
  bool saw_create_ = false;
  ByteOffset last_consumed_end_;
  std::vector<Expression> expressions_;
  compiler_detail::SmallBuffer<std::uint32_t, 64U> expression_depths_;
  std::vector<SelectStatement> select_queries_;
  std::size_t query_recursion_depth_ = 0;
  ParseOptions options_;
  ExplainMode explain_mode_ = ExplainMode::None;
  std::uint8_t expression_flags_ = 0U;
  bool has_potential_false_constant_ = false;
  SyntaxTree::RecycledStorage* recycled_ = nullptr;
  mutable std::optional<ParseError> error_slot_{};
};

}  // namespace modern_sqlite::syntax_detail

#endif  // MODERN_SQLITE_SRC_SYNTAX_PARSER_INTERNAL_HPP_
