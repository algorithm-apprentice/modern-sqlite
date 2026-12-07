#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

Parser::Parser(Utf8View source, ByteOffset base_offset, ParseOptions options) noexcept
    : source_(source), base_offset_(base_offset), lexer_(source), options_(options) {}
ParseResult Parser::Parse() {
  StatementResult statement = ParseStatement();
  if (!statement.has_value()) {
    return std::unexpected(statement.error());
  }

  const Token terminator = Peek();
  std::size_t source_end = 0;
  ByteOffset next_offset;
  Token invariant_token = terminator;
  if (terminator.kind == TokenKind::kSemicolon) {
    const Token semicolon = Consume();
    source_end = semicolon.span.end().value();
    next_offset = AbsoluteOffset(semicolon.span.end());
    invariant_token = semicolon;
  } else if (terminator.kind == TokenKind::kEndOfInput) {
    source_end = StatementSpan(*statement).end().value();
    next_offset = AbsoluteOffset(terminator.span.begin());
  } else if (terminator.kind == TokenKind::kIllegal) {
    return std::unexpected(IllegalToken(terminator));
  } else {
    return std::unexpected(Unexpected(terminator, ParseExpectation::kEndOfStatement));
  }

  std::string owned_source{
      source_.bytes().substr(0, source_end),
  };
  auto tree = SyntaxTree::Create(std::move(owned_source), std::move(expressions_),
                                 std::move(*statement), std::move(select_queries_));
  if (!tree.has_value()) {
    return std::unexpected(ParseError{
        .code = ParseErrorCode::kInternalInvariant,
        .span = AbsoluteSpan(invariant_token.span),
        .actual = invariant_token.kind,
        .expected = ParseExpectation::kNone,
        .next_offset = next_offset,
    });
  }
  return ParseOutput{
      .tree = std::move(*tree),
      .next_offset = next_offset,
  };
}
ByteOffset Parser::AbsoluteOffset(ByteOffset local) const noexcept {
  return ByteOffset{base_offset_.value() + local.value()};
}
SourceSpan Parser::AbsoluteSpan(SourceSpan local) const noexcept {
  return MakeSpan(AbsoluteOffset(local.begin()), AbsoluteOffset(local.end()));
}
std::string_view Parser::Text(Token token) const noexcept {
  assert(token.span.end().value() <= source_.size_bytes());
  return std::string_view{source_.data() + token.span.begin().value(), token.span.length().value()};
}
ParseError Parser::IllegalToken(Token token) const noexcept {
  return ParseError{
      .code = ParseErrorCode::kIllegalToken,
      .span = AbsoluteSpan(token.span),
      .actual = TokenKind::kIllegal,
      .expected = ParseExpectation::kNone,
      .next_offset = AbsoluteOffset(token.span.begin()),
  };
}
ParseError Parser::Unexpected(Token token, ParseExpectation expected) const noexcept {
  if (token.kind == TokenKind::kIllegal) {
    return IllegalToken(token);
  }
  const ByteOffset next =
      token.kind == TokenKind::kEndOfInput ? token.span.begin() : token.span.end();
  return ParseError{
      .code = ParseErrorCode::kUnexpectedToken,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = expected,
      .next_offset = AbsoluteOffset(next),
  };
}
ParseError Parser::Unsupported(Token token) const noexcept {
  if (token.kind == TokenKind::kIllegal) {
    return IllegalToken(token);
  }
  const ByteOffset next =
      token.kind == TokenKind::kEndOfInput ? token.span.begin() : token.span.end();
  return ParseError{
      .code = ParseErrorCode::kUnsupportedSyntax,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::kNone,
      .next_offset = AbsoluteOffset(next),
  };
}
ParseError Parser::ResourceLimit(Token token) const noexcept {
  const ByteOffset next =
      token.kind == TokenKind::kEndOfInput ? token.span.begin() : token.span.end();
  return ParseError{
      .code = ParseErrorCode::kResourceLimitExceeded,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::kNone,
      .next_offset = AbsoluteOffset(next),
  };
}
ParseError Parser::ExpressionDepth(Token trigger) const noexcept {
  const std::size_t consumed_end = std::max(last_consumed_end_.value(), trigger.span.end().value());
  return ParseError{
      .code = ParseErrorCode::kExpressionDepthExceeded,
      .span = AbsoluteSpan(trigger.span),
      .actual = trigger.kind,
      .expected = ParseExpectation::kNone,
      .next_offset = AbsoluteOffset(ByteOffset{consumed_end}),
  };
}
ParseError Parser::ParserDepth(Token token) const noexcept {
  if (token.kind == TokenKind::kIllegal) {
    return IllegalToken(token);
  }
  return ParseError{
      .code = ParseErrorCode::kParserDepthExceeded,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::kExpression,
      .next_offset = AbsoluteOffset(token.span.begin()),
  };
}
Token Parser::Contextualize(Token token) const noexcept {
  if (token.kind == TokenKind::kWindow) {
    Lexer probe = lexer_;
    const Token name = ReadRawSignificant(probe);
    if (!IsContextLookaheadIdentifier(name.kind)) {
      token.kind = TokenKind::kIdentifier;
      return token;
    }
    if (ReadRawSignificant(probe).kind != TokenKind::kAs) {
      token.kind = TokenKind::kIdentifier;
    }
    return token;
  }
  if (token.kind == TokenKind::kOver) {
    Lexer probe = lexer_;
    const Token next = ReadRawSignificant(probe);
    if (!last_read_kind_.has_value() || *last_read_kind_ != TokenKind::kRightParenthesis ||
        (next.kind != TokenKind::kLeftParenthesis && !IsContextLookaheadIdentifier(next.kind))) {
      token.kind = TokenKind::kIdentifier;
    }
    return token;
  }
  if (token.kind == TokenKind::kFilter) {
    Lexer probe = lexer_;
    const Token next = ReadRawSignificant(probe);
    if (!last_read_kind_.has_value() || *last_read_kind_ != TokenKind::kRightParenthesis ||
        next.kind != TokenKind::kLeftParenthesis) {
      token.kind = TokenKind::kIdentifier;
    }
  }
  return token;
}
Token Parser::ReadSignificant() noexcept {
  Token token = ReadRawSignificant(lexer_);
  token = Contextualize(token);
  last_read_kind_ = token.kind;
  return token;
}
Token Parser::Peek(std::size_t index) noexcept {
  assert(index < lookahead_.size());
  while (lookahead_count_ <= index) {
    lookahead_[lookahead_count_] = ReadSignificant();
    ++lookahead_count_;
  }
  return lookahead_[index];
}
Token Parser::Consume() noexcept {
  const Token token = Peek();
  for (std::size_t index = 1; index < lookahead_count_; ++index) {
    lookahead_[index - 1U] = lookahead_[index];
  }
  --lookahead_count_;
  if (token.kind != TokenKind::kEndOfInput) {
    last_consumed_end_ = ByteOffset{std::max(last_consumed_end_.value(), token.span.end().value())};
  }
  return token;
}
bool Parser::ConsumeIf(TokenKind kind) noexcept {
  if (Peek().kind != kind) {
    return false;
  }
  static_cast<void>(Consume());
  return true;
}
TokenResult Parser::Expect(TokenKind kind, ParseExpectation expectation) {
  const Token token = Peek();
  if (token.kind != kind) {
    return std::unexpected(Unexpected(token, expectation));
  }
  return Consume();
}
TokenResult Parser::ParseNameToken(NameClass name_class) {
  const Token token = Peek();
  if (!IsNameToken(token.kind, name_class)) {
    return std::unexpected(Unexpected(token, ParseExpectation::kName));
  }
  return Consume();
}
NameResult Parser::ParseQualifiedName(std::size_t maximum_parts, NameClass name_class) {
  TokenResult first = ParseNameToken(name_class);
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  std::vector<SourceSpan> parts;
  parts.push_back(first->span);
  ByteOffset end = first->span.end();
  while (parts.size() < maximum_parts && Peek().kind == TokenKind::kDot) {
    static_cast<void>(Consume());
    TokenResult part = ParseNameToken(name_class);
    if (!part.has_value()) {
      return std::unexpected(part.error());
    }
    end = part->span.end();
    parts.push_back(part->span);
  }
  return QualifiedName{
      .span = MakeSpan(first->span.begin(), end),
      .parts = std::move(parts),
  };
}
std::size_t Parser::Depth(ExpressionId id) const noexcept {
  assert(id.value < expression_depths_.size());
  return expression_depths_[id.value];
}
LiteralKind Parser::QuotedNumberKind(Token token) const noexcept {
  const std::string_view text = Text(token);
  if (text.size() >= 2U && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    return LiteralKind::kInteger;
  }
  for (const char value : text) {
    if (value == '.' || value == 'e' || value == 'E') {
      return LiteralKind::kReal;
    }
  }
  return LiteralKind::kInteger;
}
LiteralKind Parser::CurrentTimeKind(Token token) const noexcept {
  if (EqualsAsciiCaseInsensitive(Text(token), "current_date")) {
    return LiteralKind::kCurrentDate;
  }
  if (EqualsAsciiCaseInsensitive(Text(token), "current_time")) {
    return LiteralKind::kCurrentTime;
  }
  return LiteralKind::kCurrentTimestamp;
}
std::optional<LiteralKind> Parser::LiteralKindFor(Token token) const noexcept {
  switch (token.kind) {
    case TokenKind::kNull:
      return LiteralKind::kNull;
    case TokenKind::kInteger:
      return LiteralKind::kInteger;
    case TokenKind::kFloat:
      return LiteralKind::kReal;
    case TokenKind::kString:
      return LiteralKind::kString;
    case TokenKind::kBlob:
      return LiteralKind::kBlob;
    case TokenKind::kQuotedNumber:
      return QuotedNumberKind(token);
    case TokenKind::kCurrentTimeKeyword:
      return CurrentTimeKind(token);
    default:
      return std::nullopt;
  }
}
ExpressionResult Parser::ParseLiteral() {
  const Token token = Peek();
  const std::optional<LiteralKind> kind = LiteralKindFor(token);
  if (!kind.has_value()) {
    return std::unexpected(Unexpected(token, ParseExpectation::kExpression));
  }
  static_cast<void>(Consume());
  return AppendExpression(token.span,
                          LiteralExpression{
                              .kind = *kind,
                              .token = token.span,
                          },
                          1U, token);
}
ExpressionResult Parser::ParseFunctionCall(std::size_t recursion_depth) {
  auto prefix = ParseFunctionPrefix();
  if (!prefix.has_value()) {
    return std::unexpected(prefix.error());
  }
  auto arguments = ParseFunctionArguments(prefix->opening.quantified, recursion_depth);
  if (!arguments.has_value()) {
    return std::unexpected(arguments.error());
  }
  return ParseFunctionCallTail(prefix->token, prefix->name, std::move(arguments->values),
                               prefix->opening.distinct, arguments->bare_star, recursion_depth);
}
std::expected<ParsedFunctionPrefix, ParseError> Parser::ParseFunctionPrefix() {
  const Token name_token = Consume();
  QualifiedName name{
      .span = name_token.span,
      .parts = {name_token.span},
  };
  auto opening = ParseFunctionOpening();
  if (!opening.has_value()) {
    return std::unexpected(opening.error());
  }
  return ParsedFunctionPrefix{
      .token = name_token,
      .name = std::move(name),
      .opening = *opening,
  };
}
std::expected<ParsedFunctionOpening, ParseError> Parser::ParseFunctionOpening() {
  TokenResult left_parenthesis = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
  if (!left_parenthesis.has_value()) {
    return std::unexpected(left_parenthesis.error());
  }
  ParsedFunctionOpening opening;
  if (ConsumeIf(TokenKind::kDistinct)) {
    opening.distinct = true;
    opening.quantified = true;
  } else if (ConsumeIf(TokenKind::kAll)) {
    opening.quantified = true;
  }
  return opening;
}
std::expected<ParsedFunctionArguments, ParseError> Parser::ParseFunctionArguments(
    bool quantified, std::size_t recursion_depth) {
  ParsedFunctionArguments parsed;
  if (Peek().kind == TokenKind::kAsterisk && !quantified) {
    ExpressionResult wildcard =
        ParseAtomicPrefix(Peek(), ExpressionOptions{.allow_wildcard = true});
    if (!wildcard.has_value()) {
      return std::unexpected(wildcard.error());
    }
    parsed.values.push_back(*wildcard);
    parsed.bare_star = true;
  } else if (Peek().kind != TokenKind::kRightParenthesis &&
             !(Peek().kind == TokenKind::kOrder && Peek(1).kind == TokenKind::kBy)) {
    while (true) {
      ExpressionResult argument = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
      if (!argument.has_value()) {
        return std::unexpected(argument.error());
      }
      parsed.values.push_back(*argument);
      if (!ConsumeIf(TokenKind::kComma)) {
        break;
      }
      if (Peek().kind == TokenKind::kRightParenthesis) {
        return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
      }
    }
  }
  return parsed;
}
ExpressionResult Parser::ParseFunctionCallTail(const Token& name_token, const QualifiedName& name,
                                               std::vector<ExpressionId> arguments, bool distinct,
                                               bool bare_star, std::size_t recursion_depth) {
  std::vector<OrderingTerm> order_by;
  if (!bare_star && Peek().kind == TokenKind::kOrder && Peek(1).kind == TokenKind::kBy) {
    auto parsed_order_by = ParseOrderByClause(recursion_depth + 1U);
    if (!parsed_order_by.has_value()) {
      return std::unexpected(parsed_order_by.error());
    }
    order_by = std::move(*parsed_order_by);
  }
  return ParseFunctionCallSuffix(name_token, name, std::move(arguments), distinct,
                                 std::move(order_by), recursion_depth);
}
ExpressionResult Parser::ParseFunctionCallSuffix(const Token& name_token, const QualifiedName& name,
                                                 std::vector<ExpressionId> arguments, bool distinct,
                                                 std::vector<OrderingTerm> order_by,
                                                 std::size_t recursion_depth) {
  TokenResult right_parenthesis =
      Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }

  std::optional<ExpressionId> filter;
  ByteOffset end = right_parenthesis->span.end();
  if (ConsumeIf(TokenKind::kFilter)) {
    TokenResult filter_left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!filter_left.has_value()) {
      return std::unexpected(filter_left.error());
    }
    TokenResult where = Expect(TokenKind::kWhere, ParseExpectation::kExpression);
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    ExpressionResult predicate = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!predicate.has_value()) {
      return std::unexpected(predicate.error());
    }
    TokenResult filter_right =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!filter_right.has_value()) {
      return std::unexpected(filter_right.error());
    }
    filter = *predicate;
    end = filter_right->span.end();
  }
  std::optional<WindowSpecification> over;
  if (ConsumeIf(TokenKind::kOver)) {
    if (Peek().kind == TokenKind::kLeftParenthesis) {
      if (recursion_depth >= RemainingParserDepth()) {
        return ParserDepthFailure(Peek());
      }
      auto spec = ParseWindowSpecification(recursion_depth + 1U);
      if (!spec.has_value()) {
        return std::unexpected(spec.error());
      }
      end = spec->span.end();
      over = std::move(*spec);
    } else {
      TokenResult window_name = ParseNameToken(NameClass::kNm);
      if (!window_name.has_value()) {
        return std::unexpected(window_name.error());
      }
      end = window_name->span.end();
      over = WindowSpecification{
          .span = window_name->span,
          .bare_name = true,
          .base_name = window_name->span,
      };
    }
  }
  return FinishFunctionCall(name_token, name, std::move(arguments), distinct, std::move(order_by),
                            filter, std::move(over), end);
}
std::expected<WindowFrameBound, ParseError> Parser::ParseWindowFrameBound(
    bool is_start, std::size_t recursion_depth) {
  if (Peek().kind == TokenKind::kUnbounded) {
    const Token unbounded = Consume();
    if (is_start) {
      TokenResult preceding = Expect(TokenKind::kPreceding, ParseExpectation::kExpression);
      if (!preceding.has_value()) {
        return std::unexpected(preceding.error());
      }
      return WindowFrameBound{
          .span = MakeSpan(unbounded.span.begin(), preceding->span.end()),
          .kind = WindowFrameBoundKind::kUnboundedPreceding,
      };
    }
    TokenResult following = Expect(TokenKind::kFollowing, ParseExpectation::kExpression);
    if (!following.has_value()) {
      return std::unexpected(following.error());
    }
    return WindowFrameBound{
        .span = MakeSpan(unbounded.span.begin(), following->span.end()),
        .kind = WindowFrameBoundKind::kUnboundedFollowing,
    };
  }
  if (Peek().kind == TokenKind::kCurrent && Peek(1).kind == TokenKind::kRow) {
    const Token current = Consume();
    const Token row = Consume();
    return WindowFrameBound{
        .span = MakeSpan(current.span.begin(), row.span.end()),
        .kind = WindowFrameBoundKind::kCurrentRow,
    };
  }
  ExpressionResult offset = ParseExpression(0, ExpressionOptions{}, recursion_depth);
  if (!offset.has_value()) {
    return std::unexpected(offset.error());
  }
  const ByteOffset begin = expressions_[offset->value].span.begin();
  if (Peek().kind == TokenKind::kPreceding) {
    const Token keyword = Consume();
    return WindowFrameBound{
        .span = MakeSpan(begin, keyword.span.end()),
        .kind = WindowFrameBoundKind::kPreceding,
        .offset = *offset,
    };
  }
  if (Peek().kind == TokenKind::kFollowing) {
    const Token keyword = Consume();
    return WindowFrameBound{
        .span = MakeSpan(begin, keyword.span.end()),
        .kind = WindowFrameBoundKind::kFollowing,
        .offset = *offset,
    };
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
}
std::expected<WindowFrameSpec, ParseError> Parser::ParseWindowFrameSpec(
    std::size_t recursion_depth) {
  const Token units_token = Consume();
  const WindowFrameUnits units = units_token.kind == TokenKind::kRows ? WindowFrameUnits::kRows
                                 : units_token.kind == TokenKind::kGroups
                                     ? WindowFrameUnits::kGroups
                                     : WindowFrameUnits::kRange;
  WindowFrameBound start;
  WindowFrameBound end;
  if (ConsumeIf(TokenKind::kBetween)) {
    auto parsed_start = ParseWindowFrameBound(true, recursion_depth);
    if (!parsed_start.has_value()) {
      return std::unexpected(parsed_start.error());
    }
    TokenResult and_token = Expect(TokenKind::kAnd, ParseExpectation::kExpression);
    if (!and_token.has_value()) {
      return std::unexpected(and_token.error());
    }
    auto parsed_end = ParseWindowFrameBound(false, recursion_depth);
    if (!parsed_end.has_value()) {
      return std::unexpected(parsed_end.error());
    }
    start = *parsed_start;
    end = *parsed_end;
  } else {
    auto parsed_start = ParseWindowFrameBound(true, recursion_depth);
    if (!parsed_start.has_value()) {
      return std::unexpected(parsed_start.error());
    }
    start = *parsed_start;
    end = WindowFrameBound{
        .span = start.span,
        .kind = WindowFrameBoundKind::kCurrentRow,
    };
  }
  WindowFrameExclude exclude = WindowFrameExclude::kNoOthers;
  if (ConsumeIf(TokenKind::kExclude)) {
    if (ConsumeIf(TokenKind::kNo)) {
      TokenResult others = Expect(TokenKind::kOthers, ParseExpectation::kExpression);
      if (!others.has_value()) {
        return std::unexpected(others.error());
      }
      exclude = WindowFrameExclude::kNoOthers;
    } else if (ConsumeIf(TokenKind::kCurrent)) {
      TokenResult row = Expect(TokenKind::kRow, ParseExpectation::kExpression);
      if (!row.has_value()) {
        return std::unexpected(row.error());
      }
      exclude = WindowFrameExclude::kCurrentRow;
    } else if (ConsumeIf(TokenKind::kGroup)) {
      exclude = WindowFrameExclude::kGroup;
    } else if (ConsumeIf(TokenKind::kTies)) {
      exclude = WindowFrameExclude::kTies;
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
    }
  }
  return WindowFrameSpec{
      .span = MakeSpan(units_token.span.begin(), last_consumed_end_),
      .units = units,
      .start = start,
      .end = end,
      .exclude = exclude,
  };
}
std::expected<WindowSpecification, ParseError> Parser::ParseWindowSpecification(
    std::size_t recursion_depth) {
  TokenResult left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  std::optional<SourceSpan> base_name;
  std::vector<ExpressionId> partition_by;
  std::vector<OrderingTerm> order_by;
  std::optional<WindowFrameSpec> frame;

  const auto is_frame_unit = [](TokenKind kind) noexcept {
    return kind == TokenKind::kRange || kind == TokenKind::kRows || kind == TokenKind::kGroups;
  };
  const auto starts_frame = [&](Token first, Token second, Token third) noexcept {
    if (!is_frame_unit(first.kind)) {
      return false;
    }
    if (second.kind == TokenKind::kRightParenthesis) {
      return false;
    }
    if (second.kind == TokenKind::kPartition && third.kind == TokenKind::kBy) {
      return false;
    }
    if (second.kind == TokenKind::kOrder && third.kind == TokenKind::kBy) {
      return false;
    }
    if (is_frame_unit(second.kind) && third.kind != TokenKind::kPreceding &&
        third.kind != TokenKind::kFollowing) {
      return false;
    }
    return true;
  };

  if (Peek().kind != TokenKind::kRightParenthesis) {
    const bool starts_partition =
        Peek().kind == TokenKind::kPartition && Peek(1).kind == TokenKind::kBy;
    const bool starts_order = Peek().kind == TokenKind::kOrder && Peek(1).kind == TokenKind::kBy;
    if (!starts_partition && !starts_order && !starts_frame(Peek(), Peek(1), Peek(2)) &&
        IsNameToken(Peek().kind, NameClass::kNm)) {
      TokenResult base = ParseNameToken(NameClass::kNm);
      if (!base.has_value()) {
        return std::unexpected(base.error());
      }
      base_name = base->span;
    }
    if (ConsumeIf(TokenKind::kPartition)) {
      TokenResult by = Expect(TokenKind::kBy, ParseExpectation::kExpression);
      if (!by.has_value()) {
        return std::unexpected(by.error());
      }
      auto partitions = ParseNonemptyExpressionList(recursion_depth);
      if (!partitions.has_value()) {
        return std::unexpected(partitions.error());
      }
      partition_by = std::move(*partitions);
    }
    if (Peek().kind == TokenKind::kOrder) {
      auto parsed_order = ParseOrderByClause(recursion_depth);
      if (!parsed_order.has_value()) {
        return std::unexpected(parsed_order.error());
      }
      order_by = std::move(*parsed_order);
    }
    if (is_frame_unit(Peek().kind)) {
      auto parsed_frame = ParseWindowFrameSpec(recursion_depth);
      if (!parsed_frame.has_value()) {
        return std::unexpected(parsed_frame.error());
      }
      frame = *parsed_frame;
    }
  }
  TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  return WindowSpecification{
      .span = MakeSpan(left->span.begin(), right->span.end()),
      .bare_name = false,
      .base_name = base_name,
      .partition_by = std::move(partition_by),
      .order_by = std::move(order_by),
      .frame = frame,
  };
}
ExpressionResult Parser::FinishFunctionCall(const Token& name_token, const QualifiedName& name,
                                            std::vector<ExpressionId> arguments, bool distinct,
                                            std::vector<OrderingTerm> order_by,
                                            std::optional<ExpressionId> filter,
                                            std::optional<WindowSpecification> over,
                                            ByteOffset end) {
  std::size_t depth = 1U;
  for (const ExpressionId argument : arguments) {
    depth = std::max(depth, Depth(argument) + 1U);
  }
  for (const OrderingTerm& term : order_by) {
    depth = std::max(depth, Depth(term.expression) + 1U);
  }
  if (filter.has_value()) {
    depth = std::max(depth, Depth(*filter) + 1U);
  }
  if (over.has_value()) {
    for (const ExpressionId partition : over->partition_by) {
      depth = std::max(depth, Depth(partition) + 1U);
    }
    for (const OrderingTerm& term : over->order_by) {
      depth = std::max(depth, Depth(term.expression) + 1U);
    }
    if (over->frame.has_value()) {
      if (over->frame->start.offset.has_value()) {
        depth = std::max(depth, Depth(*over->frame->start.offset) + 1U);
      }
      if (over->frame->end.offset.has_value()) {
        depth = std::max(depth, Depth(*over->frame->end.offset) + 1U);
      }
    }
  }
  return AppendExpression(MakeSpan(name_token.span.begin(), end),
                          FunctionCallExpression{
                              .name = name,
                              .arguments = std::move(arguments),
                              .distinct = distinct,
                              .order_by = std::move(order_by),
                              .filter = filter,
                              .over = std::move(over),
                          },
                          depth, name_token);
}
ExpressionResult Parser::ParserDepthFailure(const Token& token) const {
  return std::unexpected(ParserDepth(token));
}
ExpressionResult Parser::ParseParenthesized(std::size_t recursion_depth) {
  const Token left_parenthesis = Peek();
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(left_parenthesis);
  }
  if (IsQueryStart(Peek(1).kind)) {
    return ParseSubquery(SubqueryKind::kScalar, recursion_depth);
  }
  static_cast<void>(Consume());
  return FinishParenthesized(left_parenthesis,
                             ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U));
}
ExpressionResult Parser::FinishParenthesized(const Token& left_parenthesis,
                                             ExpressionResult inner) {
  if (!inner.has_value()) {
    return std::unexpected(inner.error());
  }
  if (Peek().kind == TokenKind::kComma) {
    return std::unexpected(Unsupported(Peek()));
  }
  TokenResult right_parenthesis =
      Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  return AppendExpression(MakeSpan(left_parenthesis.span.begin(), right_parenthesis->span.end()),
                          ParenthesizedExpression{.inner = *inner}, Depth(*inner),
                          left_parenthesis);
}
ExpressionResult Parser::ParseQualifiedOrWildcard(ExpressionOptions options) {
  const Token first = Peek();
  if (options.allow_wildcard && Peek(1).kind == TokenKind::kDot &&
      Peek(2).kind == TokenKind::kAsterisk) {
    static_cast<void>(Consume());
    static_cast<void>(Consume());
    const Token asterisk = Consume();
    const QualifiedName qualifier{
        .span = first.span,
        .parts = {first.span},
    };
    return AppendExpression(MakeSpan(first.span.begin(), asterisk.span.end()),
                            WildcardExpression{
                                .asterisk = asterisk.span,
                                .qualifier = qualifier,
                            },
                            2U, first);
  }

  NameResult name = ParseQualifiedName(3U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const Token trigger{
      .kind = first.kind,
      .span = first.span,
  };
  const std::size_t depth = name->parts.size();
  const SourceSpan span = name->span;
  return AppendExpression(span,
                          IdentifierExpression{
                              .name = std::move(*name),
                          },
                          depth, trigger);
}
ExpressionResult Parser::ParsePrefix(ExpressionOptions options, std::size_t recursion_depth) {
  if (recursion_depth > RemainingParserDepth()) {
    return ParserDepthFailure(Peek());
  }
  const Token token = Peek();
  if (token.kind == TokenKind::kLeftParenthesis) {
    return ParseParenthesized(recursion_depth);
  }
  if (token.kind == TokenKind::kPlus || token.kind == TokenKind::kMinus ||
      token.kind == TokenKind::kBitwiseNot || token.kind == TokenKind::kNot) {
    return ParseUnaryPrefix(token, recursion_depth);
  }
  if (token.kind == TokenKind::kExists) {
    return ParseSubquery(SubqueryKind::kExists, recursion_depth);
  }
  if (token.kind == TokenKind::kCast || token.kind == TokenKind::kCase ||
      token.kind == TokenKind::kRaise) {
    return ParseSpecialPrefix(token, recursion_depth);
  }
  const bool reserved = token.kind == TokenKind::kIllegal ||
                        token.kind == TokenKind::kCurrentTimeKeyword ||
                        token.kind == TokenKind::kSelect || token.kind == TokenKind::kValues;
  if (!reserved && IsNameToken(token.kind, NameClass::kIdj) &&
      Peek(1).kind == TokenKind::kLeftParenthesis) {
    return ParseFunctionCall(recursion_depth);
  }
  return ParseNonrecursivePrefix(token, options);
}
ExpressionResult Parser::ParseSpecialPrefix(Token token, std::size_t recursion_depth) {
  if (token.kind == TokenKind::kCase) {
    return ParseCaseExpression(recursion_depth);
  }
  if (token.kind == TokenKind::kCast && Peek(1).kind == TokenKind::kLeftParenthesis) {
    return ParseCastExpression(recursion_depth);
  }
  if (token.kind == TokenKind::kRaise && Peek(1).kind == TokenKind::kLeftParenthesis) {
    return ParseRaiseExpression(recursion_depth);
  }
  static_cast<void>(Consume());
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
}
ExpressionResult Parser::ParseNonrecursivePrefix(Token token, ExpressionOptions options) {
  if (token.kind == TokenKind::kIllegal) {
    return std::unexpected(IllegalToken(token));
  }

  if (token.kind == TokenKind::kCurrentTimeKeyword) {
    return ParseLiteral();
  }
  if (token.kind == TokenKind::kSelect || token.kind == TokenKind::kValues) {
    return std::unexpected(Unsupported(token));
  }
  if (IsNameToken(token.kind, NameClass::kNm) && Peek(1).kind == TokenKind::kDot) {
    return ParseQualifiedOrWildcard(options);
  }

  return ParseAtomicPrefix(token, options);
}
ExpressionResult Parser::ParseCaseExpression(std::size_t recursion_depth) {
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(Peek());
  }
  const Token case_keyword = Consume();
  std::optional<ExpressionId> base;
  std::size_t max_depth = 0;
  if (Peek().kind != TokenKind::kWhen) {
    ExpressionResult parsed_base = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!parsed_base.has_value()) {
      return std::unexpected(parsed_base.error());
    }
    max_depth = std::max(max_depth, Depth(*parsed_base));
    base = *parsed_base;
  }
  std::vector<CaseWhenClause> branches;
  while (ConsumeIf(TokenKind::kWhen)) {
    ExpressionResult when_expr = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!when_expr.has_value()) {
      return std::unexpected(when_expr.error());
    }
    TokenResult then_keyword = Expect(TokenKind::kThen, ParseExpectation::kExpression);
    if (!then_keyword.has_value()) {
      return std::unexpected(then_keyword.error());
    }
    ExpressionResult then_expr = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!then_expr.has_value()) {
      return std::unexpected(then_expr.error());
    }
    max_depth = std::max({max_depth, Depth(*when_expr), Depth(*then_expr)});
    branches.push_back(CaseWhenClause{.when = *when_expr, .then = *then_expr});
  }
  if (branches.empty()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
  }
  std::optional<ExpressionId> else_expr;
  if (ConsumeIf(TokenKind::kElse)) {
    ExpressionResult parsed_else = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!parsed_else.has_value()) {
      return std::unexpected(parsed_else.error());
    }
    max_depth = std::max(max_depth, Depth(*parsed_else));
    else_expr = *parsed_else;
  }
  TokenResult end_keyword = Expect(TokenKind::kEnd, ParseExpectation::kExpression);
  if (!end_keyword.has_value()) {
    return std::unexpected(end_keyword.error());
  }
  return AppendExpression(MakeSpan(case_keyword.span.begin(), end_keyword->span.end()),
                          CaseExpression{
                              .base = base,
                              .branches = std::move(branches),
                              .else_expression = else_expr,
                          },
                          max_depth + 1U, case_keyword);
}
ExpressionResult Parser::ParseCastExpression(std::size_t recursion_depth) {
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(Peek());
  }
  const Token cast_keyword = Consume();
  TokenResult left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  ExpressionResult operand = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  TokenResult as_keyword = Expect(TokenKind::kAs, ParseExpectation::kExpression);
  if (!as_keyword.has_value()) {
    return std::unexpected(as_keyword.error());
  }
  auto type_name = ParseTypeName();
  if (!type_name.has_value()) {
    return std::unexpected(type_name.error());
  }
  if (!type_name->has_value()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
  }
  TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  return AppendExpression(MakeSpan(cast_keyword.span.begin(), right->span.end()),
                          CastExpression{
                              .operand = *operand,
                              .as_keyword = as_keyword->span,
                              .type_name = **type_name,
                          },
                          Depth(*operand) + 1U, cast_keyword);
}
ExpressionResult Parser::ParseRaiseExpression(std::size_t recursion_depth) {
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(Peek());
  }
  const Token raise_keyword = Consume();
  TokenResult left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  const Token action_token = Peek();
  RaiseAction action = RaiseAction::kIgnore;
  if (action_token.kind == TokenKind::kIgnore) {
    static_cast<void>(Consume());
    action = RaiseAction::kIgnore;
  } else if (action_token.kind == TokenKind::kRollback) {
    static_cast<void>(Consume());
    action = RaiseAction::kRollback;
  } else if (action_token.kind == TokenKind::kAbort) {
    static_cast<void>(Consume());
    action = RaiseAction::kAbort;
  } else if (action_token.kind == TokenKind::kFail) {
    static_cast<void>(Consume());
    action = RaiseAction::kFail;
  } else {
    return std::unexpected(Unexpected(action_token, ParseExpectation::kExpression));
  }
  std::optional<ExpressionId> message;
  std::size_t depth = 1U;
  if (action != RaiseAction::kIgnore) {
    TokenResult comma = Expect(TokenKind::kComma, ParseExpectation::kExpression);
    if (!comma.has_value()) {
      return std::unexpected(comma.error());
    }
    ExpressionResult parsed_message = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!parsed_message.has_value()) {
      return std::unexpected(parsed_message.error());
    }
    depth = Depth(*parsed_message) + 1U;
    message = *parsed_message;
  }
  TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  return AppendExpression(MakeSpan(raise_keyword.span.begin(), right->span.end()),
                          RaiseExpression{.action = action, .message = message}, depth,
                          raise_keyword);
}
ExpressionResult Parser::ParseUnaryPrefix(Token token, std::size_t recursion_depth) {
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(token);
  }
  static_cast<void>(Consume());
  const int binding = token.kind == TokenKind::kNot ? kNotPrefixBinding : kUnaryBinding;
  return FinishUnaryPrefix(token,
                           ParseExpression(binding, ExpressionOptions{}, recursion_depth + 1U));
}
ExpressionResult Parser::FinishUnaryPrefix(Token token, ExpressionResult operand) {
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  UnaryOperator operation = UnaryOperator::kNot;
  if (token.kind == TokenKind::kPlus) {
    operation = UnaryOperator::kPositive;
  } else if (token.kind == TokenKind::kMinus) {
    operation = UnaryOperator::kNegative;
  } else if (token.kind == TokenKind::kBitwiseNot) {
    operation = UnaryOperator::kBitwiseNot;
  }
  const SourceSpan span = MakeSpan(token.span.begin(), expressions_[operand->value].span.end());
  return AppendExpression(span,
                          UnaryExpression{
                              .op = operation,
                              .operator_span = token.span,
                              .operand = *operand,
                          },
                          Depth(*operand) + 1U, token);
}
ExpressionResult Parser::ParseAtomicPrefix(Token token, ExpressionOptions options) {
  if (LiteralKindFor(token).has_value()) {
    return ParseLiteral();
  }
  if (token.kind == TokenKind::kVariable) {
    static_cast<void>(Consume());
    return AppendExpression(token.span, VariableExpression{.token = token.span}, 1U, token);
  }
  if (token.kind == TokenKind::kAsterisk && options.allow_wildcard) {
    static_cast<void>(Consume());
    return AppendExpression(token.span,
                            WildcardExpression{
                                .asterisk = token.span,
                            },
                            1U, token);
  }
  if (IsNameToken(token.kind, NameClass::kIdj)) {
    static_cast<void>(Consume());
    const QualifiedName name{
        .span = token.span,
        .parts = {token.span},
    };
    return AppendExpression(token.span,
                            IdentifierExpression{
                                .name = name,
                            },
                            1U, token);
  }
  return std::unexpected(Unexpected(token, ParseExpectation::kExpression));
}
std::optional<InfixOperator> Parser::FindInfix() noexcept {
  const Token token = Peek();
  switch (token.kind) {
    case TokenKind::kOr:
      return InfixOperator{
          .op = BinaryOperator::kOr,
          .binding = kOrBinding,
      };
    case TokenKind::kAnd:
      return InfixOperator{
          .op = BinaryOperator::kAnd,
          .binding = kAndBinding,
      };
    case TokenKind::kEquality:
      return InfixOperator{
          .op = BinaryOperator::kEqual,
          .binding = kComparisonBinding,
      };
    case TokenKind::kNotEqual:
      return InfixOperator{
          .op = BinaryOperator::kNotEqual,
          .binding = kComparisonBinding,
      };
    case TokenKind::kIs:
      return InfixOperator{
          .op = Peek(1).kind == TokenKind::kNot ? BinaryOperator::kIsNot : BinaryOperator::kIs,
          .binding = kComparisonBinding,
          .token_count = Peek(1).kind == TokenKind::kNot ? 2U : 1U,
      };
    case TokenKind::kLessThan:
      return InfixOperator{
          .op = BinaryOperator::kLess,
          .binding = kRelationalBinding,
      };
    case TokenKind::kLessThanOrEqual:
      return InfixOperator{
          .op = BinaryOperator::kLessOrEqual,
          .binding = kRelationalBinding,
      };
    case TokenKind::kGreaterThan:
      return InfixOperator{
          .op = BinaryOperator::kGreater,
          .binding = kRelationalBinding,
      };
    case TokenKind::kGreaterThanOrEqual:
      return InfixOperator{
          .op = BinaryOperator::kGreaterOrEqual,
          .binding = kRelationalBinding,
      };
    case TokenKind::kBitwiseAnd:
      return InfixOperator{
          .op = BinaryOperator::kBitwiseAnd,
          .binding = kBitwiseBinding,
      };
    case TokenKind::kBitwiseOr:
      return InfixOperator{
          .op = BinaryOperator::kBitwiseOr,
          .binding = kBitwiseBinding,
      };
    case TokenKind::kLeftShift:
      return InfixOperator{
          .op = BinaryOperator::kLeftShift,
          .binding = kBitwiseBinding,
      };
    case TokenKind::kRightShift:
      return InfixOperator{
          .op = BinaryOperator::kRightShift,
          .binding = kBitwiseBinding,
      };
    case TokenKind::kPlus:
      return InfixOperator{
          .op = BinaryOperator::kAdd,
          .binding = kAdditiveBinding,
      };
    case TokenKind::kMinus:
      return InfixOperator{
          .op = BinaryOperator::kSubtract,
          .binding = kAdditiveBinding,
      };
    case TokenKind::kAsterisk:
      return InfixOperator{
          .op = BinaryOperator::kMultiply,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::kSlash:
      return InfixOperator{
          .op = BinaryOperator::kDivide,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::kRemainder:
      return InfixOperator{
          .op = BinaryOperator::kRemainder,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::kConcatenate:
      return InfixOperator{
          .op = BinaryOperator::kConcatenate,
          .binding = kConcatenateBinding,
      };
    case TokenKind::kPointer:
      return InfixOperator{
          .op = token.span.length().value() == 3U ? BinaryOperator::kJsonExtractText
                                                  : BinaryOperator::kJsonExtract,
          .binding = kConcatenateBinding,
      };
    case TokenKind::kMatch:
      return InfixOperator{
          .op = BinaryOperator::kMatch,
          .binding = kComparisonBinding,
      };
    case TokenKind::kLikeKeyword:
      if (EqualsAsciiCaseInsensitive(Text(token), "glob")) {
        return InfixOperator{
            .op = BinaryOperator::kGlob,
            .binding = kComparisonBinding,
        };
      }
      if (EqualsAsciiCaseInsensitive(Text(token), "regexp")) {
        return InfixOperator{
            .op = BinaryOperator::kRegexp,
            .binding = kComparisonBinding,
        };
      }
      return InfixOperator{
          .op = BinaryOperator::kLike,
          .binding = kComparisonBinding,
      };
    case TokenKind::kNot:
      if (Peek(1).kind == TokenKind::kMatch) {
        return InfixOperator{
            .op = BinaryOperator::kNotMatch,
            .binding = kComparisonBinding,
            .token_count = 2U,
            .adds_negation_level = true,
        };
      }
      if (Peek(1).kind == TokenKind::kLikeKeyword) {
        BinaryOperator operation = BinaryOperator::kNotLike;
        if (EqualsAsciiCaseInsensitive(Text(Peek(1)), "glob")) {
          operation = BinaryOperator::kNotGlob;
        } else if (EqualsAsciiCaseInsensitive(Text(Peek(1)), "regexp")) {
          operation = BinaryOperator::kNotRegexp;
        }
        return InfixOperator{
            .op = operation,
            .binding = kComparisonBinding,
            .token_count = 2U,
            .adds_negation_level = true,
        };
      }
      return std::nullopt;
    default:
      return std::nullopt;
  }
}
bool Parser::IsUnsupportedInfix(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::kEscape:
      return true;
    default:
      return false;
  }
}
ExpressionResult Parser::ParseBetweenExpression(ExpressionId operand, bool negated,
                                                std::size_t recursion_depth) {
  const Token first = Consume();
  Token last_operator = first;
  if (negated) {
    last_operator = Consume();
  }
  ExpressionResult low =
      ParseExpression(kAndBinding + 1, ExpressionOptions{}, recursion_depth + 1U);
  if (!low.has_value()) {
    return std::unexpected(low.error());
  }
  TokenResult and_keyword = Expect(TokenKind::kAnd, ParseExpectation::kExpression);
  if (!and_keyword.has_value()) {
    return std::unexpected(and_keyword.error());
  }
  ExpressionResult high =
      ParseExpression(kComparisonBinding + 1, ExpressionOptions{}, recursion_depth + 1U);
  if (!high.has_value()) {
    return std::unexpected(high.error());
  }
  const std::size_t depth =
      std::max({Depth(operand), Depth(*low), Depth(*high)}) + (negated ? 2U : 1U);
  return AppendExpression(
      MakeSpan(expressions_[operand.value].span.begin(), expressions_[high->value].span.end()),
      BetweenExpression{
          .operand = operand,
          .low = *low,
          .high = *high,
          .operator_span = MakeSpan(first.span.begin(), last_operator.span.end()),
          .and_span = and_keyword->span,
          .negated = negated,
      },
      depth, first);
}
ExpressionResult Parser::ParseInExpression(ExpressionId operand, bool negated,
                                           std::size_t recursion_depth) {
  const Token first = Consume();
  Token last = first;
  if (negated) {
    last = Consume();
  }
  if (std::holds_alternative<WildcardExpression>(expressions_[operand.value].payload)) {
    return std::unexpected(Unsupported(first));
  }
  if (Peek().kind != TokenKind::kLeftParenthesis) {
    NameResult table_name = ParseQualifiedName(2U, NameClass::kNm);
    if (!table_name.has_value()) {
      return std::unexpected(table_name.error());
    }
    bool is_table_function = false;
    std::optional<SourceSpan> function_span;
    std::vector<ExpressionId> function_arguments;
    SourceSpan target_span = table_name->span;
    if (ConsumeIf(TokenKind::kLeftParenthesis)) {
      is_table_function = true;
      if (Peek().kind != TokenKind::kRightParenthesis) {
        while (true) {
          if (function_arguments.size() >= options_.maximum_columns) {
            return std::unexpected(ResourceLimit(Peek()));
          }
          auto arg = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
          if (!arg.has_value()) {
            return std::unexpected(arg.error());
          }
          function_arguments.push_back(*arg);
          if (!ConsumeIf(TokenKind::kComma)) {
            break;
          }
        }
      }
      auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      function_span = MakeSpan(table_name->span.begin(), right->span.end());
      target_span = *function_span;
    }
    auto wildcard =
        AppendExpression(target_span, WildcardExpression{.asterisk = target_span}, 1U, first);
    if (!wildcard.has_value()) {
      return std::unexpected(wildcard.error());
    }
    SelectStatement query{
        .span = target_span,
        .first =
            SelectCore{
                .span = target_span,
                .quantifier = SelectQuantifier::kDefault,
                .result_columns =
                    {
                        ResultColumn{
                            .span = target_span,
                            .expression = *wildcard,
                        },
                    },
                .from =
                    {
                        TableSource{
                            .span = target_span,
                            .name = std::move(*table_name),
                            .is_table_function = is_table_function,
                            .function_span = function_span,
                            .function_arguments = std::move(function_arguments),
                        },
                    },
            },
    };
    const std::size_t query_depth =
        SelectExpressionHeight(query, [this](ExpressionId id) { return Depth(id); }) + 1U;
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(query));
    auto subquery_expr = AppendExpression(
        target_span, SubqueryExpression{.query = id, .kind = SubqueryKind::kMembership},
        query_depth, first);
    if (!subquery_expr.has_value()) {
      return std::unexpected(subquery_expr.error());
    }
    std::vector<ExpressionId> values;
    values.push_back(*subquery_expr);
    const std::size_t depth = std::max(Depth(operand), Depth(*subquery_expr)) + (negated ? 2U : 1U);
    const bool has_function = ExpressionHasLocalFunction(expressions_, operand);
    return AppendExpression(MakeSpan(expressions_[operand.value].span.begin(), target_span.end()),
                            InExpression{
                                .operand = operand,
                                .values = std::move(values),
                                .operator_span = MakeSpan(first.span.begin(), last.span.end()),
                                .list_span = target_span,
                                .negated = negated,
                                .has_local_function = has_function,
                            },
                            depth, first);
  }
  const Token left = Consume();
  std::vector<ExpressionId> values;
  std::size_t depth = Depth(operand);
  if (IsQueryStart(Peek().kind)) {
    const Token query_start = Peek();
    query_recursion_depth_ += recursion_depth;
    auto query = ParseSelectQuery();
    query_recursion_depth_ -= recursion_depth;
    if (!query.has_value()) {
      return std::unexpected(query.error());
    }
    auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SourceSpan query_span = query->span;
    const std::size_t query_depth =
        SelectExpressionHeight(*query, [this](ExpressionId id) { return Depth(id); }) + 1U;
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    auto subquery_expr = AppendExpression(
        query_span, SubqueryExpression{.query = id, .kind = SubqueryKind::kMembership}, query_depth,
        query_start);
    if (!subquery_expr.has_value()) {
      return std::unexpected(subquery_expr.error());
    }
    values.push_back(*subquery_expr);
    depth = std::max(depth, Depth(*subquery_expr)) + (negated ? 2U : 1U);
    const bool has_function = ExpressionHasLocalFunction(expressions_, operand);
    return AppendExpression(MakeSpan(expressions_[operand.value].span.begin(), right->span.end()),
                            InExpression{
                                .operand = operand,
                                .values = std::move(values),
                                .operator_span = MakeSpan(first.span.begin(), last.span.end()),
                                .list_span = MakeSpan(left.span.begin(), right->span.end()),
                                .negated = negated,
                                .has_local_function = has_function,
                            },
                            depth, first);
  }
  if (Peek().kind != TokenKind::kRightParenthesis) {
    while (true) {
      auto value = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
      if (!value.has_value()) {
        return std::unexpected(value.error());
      }
      depth = std::max(depth, Depth(*value));
      values.push_back(*value);
      if (Peek().kind != TokenKind::kComma) {
        break;
      }
      static_cast<void>(Consume());
    }
  }
  auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  if (values.size() == 1U) {
    ExpressionId rhs = values.front();
    while (const auto* parenthesized =
               std::get_if<ParenthesizedExpression>(&expressions_[rhs.value].payload)) {
      rhs = parenthesized->inner;
    }
    if (auto* subquery = std::get_if<SubqueryExpression>(&expressions_[rhs.value].payload);
        subquery != nullptr && subquery->kind == SubqueryKind::kScalar) {
      subquery->kind = SubqueryKind::kMembership;
    }
  }
  const bool has_function = ExpressionHasLocalFunction(expressions_, operand) ||
                            std::ranges::any_of(values, [this](ExpressionId value) {
                              return ExpressionHasLocalFunction(expressions_, value);
                            });
  if (values.empty()) {
    depth = has_function ? Depth(operand) + 1U : 1U;
  } else {
    depth += negated ? 2U : 1U;
  }
  return AppendExpression(MakeSpan(expressions_[operand.value].span.begin(), right->span.end()),
                          InExpression{
                              .operand = operand,
                              .values = std::move(values),
                              .operator_span = MakeSpan(first.span.begin(), last.span.end()),
                              .list_span = MakeSpan(left.span.begin(), right->span.end()),
                              .negated = negated,
                              .has_local_function = has_function,
                          },
                          depth, first);
}
ExpressionResult Parser::ParseExpression(int minimum_binding, ExpressionOptions options,
                                         std::size_t recursion_depth) {
  if (recursion_depth > RemainingParserDepth()) {
    return ParserDepthFailure(Peek());
  }
  return ParseExpressionTail(minimum_binding, ParsePrefix(options, recursion_depth),
                             recursion_depth);
}
ExpressionResult Parser::ParseExpressionTail(int minimum_binding, ExpressionResult left,
                                             std::size_t recursion_depth) {
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  while (true) {
    const Token token = Peek();
    if (token.kind == TokenKind::kIllegal) {
      return std::unexpected(IllegalToken(token));
    }
    if (token.kind == TokenKind::kCollate) {
      if (kCollateBinding < minimum_binding) {
        break;
      }
      const Token keyword = Consume();
      TokenResult collation = ParseNameToken(NameClass::kIds);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      const SourceSpan span =
          MakeSpan(expressions_[left->value].span.begin(), collation->span.end());
      ExpressionResult collated = AppendExpression(span,
                                                   CollateExpression{
                                                       .operand = *left,
                                                       .keyword = keyword.span,
                                                       .collation = collation->span,
                                                   },
                                                   Depth(*left) + 1U, keyword);
      if (!collated.has_value()) {
        return std::unexpected(collated.error());
      }
      left = *collated;
      continue;
    }
    if (token.kind == TokenKind::kIs &&
        (Peek(1).kind == TokenKind::kDistinct ||
         (Peek(1).kind == TokenKind::kNot && Peek(2).kind == TokenKind::kDistinct))) {
      const Token distinct = Peek(1).kind == TokenKind::kDistinct ? Peek(1) : Peek(2);
      return std::unexpected(Unsupported(distinct));
    }
    if (token.kind == TokenKind::kIn ||
        (token.kind == TokenKind::kNot && Peek(1).kind == TokenKind::kIn)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      if (recursion_depth >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(token));
      }
      left = ParseInExpression(*left, token.kind == TokenKind::kNot, recursion_depth);
      if (!left.has_value()) {
        return std::unexpected(left.error());
      }
      continue;
    }
    if (token.kind == TokenKind::kIsNull || token.kind == TokenKind::kNotNull ||
        (token.kind == TokenKind::kNot && Peek(1).kind == TokenKind::kNull)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      const Token first = Consume();
      Token last = first;
      const bool negated = first.kind != TokenKind::kIsNull;
      if (first.kind == TokenKind::kNot) {
        last = Consume();
      }
      const SourceSpan span = MakeSpan(expressions_[left->value].span.begin(), last.span.end());
      ExpressionResult null_test =
          AppendExpression(span,
                           NullTestExpression{
                               .operand = *left,
                               .operator_span = MakeSpan(first.span.begin(), last.span.end()),
                               .negated = negated,
                           },
                           Depth(*left) + 1U, first);
      if (!null_test.has_value()) {
        return std::unexpected(null_test.error());
      }
      left = *null_test;
      continue;
    }
    if (token.kind == TokenKind::kBetween ||
        (token.kind == TokenKind::kNot && Peek(1).kind == TokenKind::kBetween)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      if (recursion_depth >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(token));
      }
      left = ParseBetweenExpression(*left, token.kind == TokenKind::kNot, recursion_depth);
      if (!left.has_value()) {
        return std::unexpected(left.error());
      }
      continue;
    }
    if (IsUnsupportedInfix(token.kind)) {
      return std::unexpected(Unsupported(token));
    }

    const std::optional<InfixOperator> operation = FindInfix();
    if (!operation.has_value() || operation->binding < minimum_binding) {
      break;
    }
    if (recursion_depth >= RemainingParserDepth()) {
      return std::unexpected(ParserDepth(token));
    }

    const Token first_operator = Consume();
    Token last_operator = first_operator;
    for (std::size_t index = 1; index < operation->token_count; ++index) {
      last_operator = Consume();
    }
    ExpressionResult right =
        ParseExpression(operation->binding + 1, ExpressionOptions{}, recursion_depth + 1U);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SourceSpan expression_span =
        MakeSpan(expressions_[left->value].span.begin(), expressions_[right->value].span.end());
    const SourceSpan operator_span =
        MakeSpan(first_operator.span.begin(), last_operator.span.end());
    const std::size_t added_depth = operation->adds_negation_level ? 2U : 1U;
    ExpressionResult combined =
        AppendExpression(expression_span,
                         BinaryExpression{
                             .op = operation->op,
                             .operator_span = operator_span,
                             .left = *left,
                             .right = *right,
                         },
                         std::max(Depth(*left), Depth(*right)) + added_depth, first_operator);
    if (!combined.has_value()) {
      return std::unexpected(combined.error());
    }
    left = *combined;
  }
  return *left;
}
ExpressionResult Parser::ParseGeneralExpression(bool allow_wildcard) {
  return ParseExpression(0,
                         ExpressionOptions{
                             .allow_wildcard = allow_wildcard,
                         },
                         1U);
}
std::expected<std::optional<SourceSpan>, ParseError> Parser::ParseOptionalAlias() {
  if (ConsumeIf(TokenKind::kAs)) {
    TokenResult alias = ParseNameToken(NameClass::kNm);
    if (!alias.has_value()) {
      return std::unexpected(alias.error());
    }
    return std::optional<SourceSpan>{alias->span};
  }
  if (IsNameToken(Peek().kind, NameClass::kIds)) {
    return std::optional<SourceSpan>{Consume().span};
  }
  return std::optional<SourceSpan>{};
}
bool Parser::IsUnsupportedStatementStart(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::kInsert:
    case TokenKind::kUpdate:
    case TokenKind::kDelete:
    case TokenKind::kReplace:
    case TokenKind::kBegin:
    case TokenKind::kCommit:
    case TokenKind::kRollback:
    case TokenKind::kSavepoint:
    case TokenKind::kRelease:
    case TokenKind::kPragma:
    case TokenKind::kDrop:
      return true;
    default:
      return false;
  }
}
StatementResult Parser::ParseStatement() {
  const Token token = Peek();
  if (token.kind == TokenKind::kIllegal) {
    return std::unexpected(IllegalToken(token));
  }
  if (token.kind == TokenKind::kWith) {
    auto with_clause = ParseWithClause();
    if (!with_clause.has_value()) {
      return std::unexpected(with_clause.error());
    }
    const Token next = Peek();
    if (next.kind == TokenKind::kSelect || next.kind == TokenKind::kValues) {
      return ParseSelect(std::move(*with_clause));
    }
    if (next.kind == TokenKind::kInsert || next.kind == TokenKind::kReplace) {
      return ParseInsert(std::move(*with_clause));
    }
    if (next.kind == TokenKind::kUpdate) {
      return ParseUpdate(std::move(*with_clause));
    }
    if (next.kind == TokenKind::kDelete) {
      return ParseDelete(std::move(*with_clause));
    }
    return std::unexpected(Unexpected(next, ParseExpectation::kStatement));
  }
  if (token.kind == TokenKind::kSelect || token.kind == TokenKind::kValues) {
    return ParseSelect();
  }
  if (token.kind == TokenKind::kAnalyze) {
    return ParseAnalyze();
  }
  if (token.kind == TokenKind::kCreate) {
    return ParseCreate();
  }
  if (token.kind == TokenKind::kDrop) {
    return ParseDrop();
  }
  if (token.kind == TokenKind::kReindex) {
    return ParseReindex();
  }
  if (token.kind == TokenKind::kPragma) {
    return ParsePragma();
  }
  if (token.kind == TokenKind::kAlter) {
    return ParseAlter();
  }
  if (token.kind == TokenKind::kInsert || token.kind == TokenKind::kReplace) {
    return ParseInsert();
  }
  if (token.kind == TokenKind::kUpdate) {
    return ParseUpdate();
  }
  if (token.kind == TokenKind::kDelete) {
    return ParseDelete();
  }
  if (token.kind == TokenKind::kBegin) {
    return ParseBegin();
  }
  if (token.kind == TokenKind::kCommit || token.kind == TokenKind::kEnd) {
    return ParseCommit();
  }
  if (token.kind == TokenKind::kRollback) {
    return ParseRollback();
  }
  if (token.kind == TokenKind::kSavepoint) {
    return ParseSavepoint();
  }
  if (token.kind == TokenKind::kRelease) {
    return ParseRelease();
  }
  if (token.kind == TokenKind::kAttach) {
    return ParseAttach();
  }
  if (token.kind == TokenKind::kDetach) {
    return ParseDetach();
  }
  if (token.kind == TokenKind::kVacuum) {
    return ParseVacuum();
  }
  if (IsUnsupportedStatementStart(token.kind)) {
    return std::unexpected(Unsupported(token));
  }
  return std::unexpected(Unexpected(token, ParseExpectation::kStatement));
}
SourceSpan Parser::StatementSpan(const Statement& statement) {
  return std::visit([](const auto& value) { return value.span; }, statement);
}

}  // namespace modern_sqlite::syntax_detail

namespace modern_sqlite {
namespace {

[[nodiscard]] ParseError PrefixIllegal(Token token) noexcept {
  return ParseError{
      .code = ParseErrorCode::kIllegalToken,
      .span = token.span,
      .actual = TokenKind::kIllegal,
      .expected = ParseExpectation::kNone,
      .next_offset = token.span.begin(),
  };
}

}  // namespace

ParseResult ParseOne(Utf8View source, ParseOptions options) {
  if (source.size_bytes() > options.maximum_source_bytes) {
    const SourceSpan span = syntax_detail::MakeSpan(ByteOffset{0}, ByteOffset{source.size_bytes()});
    return std::unexpected(ParseError{
        .code = ParseErrorCode::kResourceLimitExceeded,
        .span = span,
        .actual = TokenKind::kEndOfInput,
        .expected = ParseExpectation::kNone,
        .next_offset = span.end(),
    });
  }
  Lexer lexer{source};
  while (true) {
    const Token token = syntax_detail::ReadRawSignificant(lexer);
    if (token.kind == TokenKind::kIllegal) {
      return std::unexpected(PrefixIllegal(token));
    }
    if (token.kind == TokenKind::kEndOfInput) {
      return ParseOutput{
          .tree = std::nullopt,
          .next_offset = token.span.begin(),
      };
    }
    if (token.kind == TokenKind::kSemicolon) {
      continue;
    }

    const std::size_t statement_begin = token.span.begin().value();
    const Utf8View statement_source{
        source.bytes().substr(statement_begin),
    };
    return syntax_detail::Parser{statement_source, token.span.begin(), options}.Parse();
  }
}

}  // namespace modern_sqlite
