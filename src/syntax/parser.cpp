#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
Parser::Parser(Utf8View source, ParseOptions options,
               SyntaxTree::RecycledStorage* recycled) noexcept
    : source_(source), options_(options), recycled_(recycled) {}

ParseResult Parser::ParseOne() {
  const auto prefix_illegal = [](const RawToken& tok) noexcept {
    return ParseError{
        .code = ParseErrorCode::IllegalToken,
        .span = MakeSpan(ByteOffset{tok.begin}, ByteOffset{tok.end}),
        .actual = TokenKind::Illegal,
        .expected = ParseExpectation::None,
        .next_offset = ByteOffset{tok.begin},
    };
  };
  const auto refill_prefix = [&]() noexcept {
    const auto batch = LexSignificantBatchRaw(
        source_, lexer_pos_, std::span<RawToken>{tokens_.data(), kTokenBatchLimit}, true);
    token_pos_ = 0U;
    raw_count_ = batch.count;
    eof_reached_ = batch.hit_eof;
    unctx_has_contextual_ = batch.has_contextual_keyword;
  };
  const auto peek_prefix_token = [&]() noexcept -> const RawToken& {
    if (token_pos_ >= raw_count_) {
      if (eof_reached_) {
        return tokens_[raw_count_ - 1U];
      }
      refill_prefix();
    }
    return tokens_[token_pos_];
  };

  while (true) {
    const RawToken& tok = peek_prefix_token();
    if (tok.kind == TokenKind::Semicolon) [[unlikely]] {
      ++token_pos_;
      continue;
    }
    if (tok.kind == TokenKind::Illegal) [[unlikely]] {
      return std::unexpected(prefix_illegal(tok));
    }
    if (tok.kind == TokenKind::EndOfInput) [[unlikely]] {
      return ParseOutput{
          .tree = std::nullopt,
          .next_offset = ByteOffset{tok.begin},
      };
    }
    break;
  }

  if (tokens_[token_pos_].kind == TokenKind::Explain) [[unlikely]] {
    ++token_pos_;
    explain_mode_ = ExplainMode::Bytecode;
    const RawToken after_explain = peek_prefix_token();
    if (after_explain.kind == TokenKind::Illegal) {
      return std::unexpected(prefix_illegal(after_explain));
    }
    if (after_explain.kind == TokenKind::Query) {
      ++token_pos_;
      const RawToken after_query = peek_prefix_token();
      if (after_query.kind == TokenKind::Illegal) {
        return std::unexpected(prefix_illegal(after_query));
      }
      if (after_query.kind != TokenKind::Plan) {
        return std::unexpected(ParseError{
            .code = ParseErrorCode::UnexpectedToken,
            .span = MakeSpan(ByteOffset{after_query.begin}, ByteOffset{after_query.end}),
            .actual = after_query.kind,
            .expected = ParseExpectation::SqlStatement,
            .next_offset = ByteOffset{after_query.begin},
        });
      }
      ++token_pos_;
      explain_mode_ = ExplainMode::QueryPlan;
    }
    const RawToken first_stmt_token = peek_prefix_token();
    if (first_stmt_token.kind == TokenKind::Illegal) {
      return std::unexpected(prefix_illegal(first_stmt_token));
    }
    if (first_stmt_token.kind == TokenKind::EndOfInput ||
        first_stmt_token.kind == TokenKind::Semicolon ||
        first_stmt_token.kind == TokenKind::Explain) {
      return std::unexpected(ParseError{
          .code = ParseErrorCode::UnexpectedToken,
          .span = MakeSpan(ByteOffset{first_stmt_token.begin}, ByteOffset{first_stmt_token.end}),
          .actual = first_stmt_token.kind,
          .expected = ParseExpectation::SqlStatement,
          .next_offset = ByteOffset{first_stmt_token.begin},
      });
    }
  }

  const std::size_t statement_begin = tokens_[token_pos_].begin;
  if (statement_begin != 0U || token_pos_ != 0U) [[unlikely]] {
    base_offset_ = ByteOffset{statement_begin};
    source_ = Utf8View{source_.bytes().substr(statement_begin)};
    lexer_pos_ = ByteOffset{lexer_pos_.value() - statement_begin};
    const std::size_t remaining = raw_count_ - token_pos_;
    for (std::size_t i = 0U; i < remaining; ++i) {
      const RawToken src = tokens_[token_pos_ + i];
      tokens_[i] = RawToken{
          .kind = src.kind,
          .begin = src.begin - statement_begin,
          .end = src.end - statement_begin,
      };
    }
    raw_count_ = remaining;
    token_pos_ = 0U;
  }
  saw_create_ = raw_count_ > 0U && tokens_[0].kind == TokenKind::Create;
  FinalizeReadyTokens();
  if (token_count_ == 0U) [[unlikely]] {
    static_cast<void>(RefillTokens(0U));
  }

  if (recycled_ != nullptr) {
    expressions_ = std::move(recycled_->expressions_);
    expressions_.clear();
    select_queries_ = std::move(recycled_->select_queries_);
    select_queries_.clear();
  }
  const auto return_on_error = [&]() noexcept {
    if (recycled_ != nullptr) {
      expressions_.clear();
      if (expressions_.capacity() <= 256U) {
        recycled_->expressions_ = std::move(expressions_);
      }
      select_queries_.clear();
      if (select_queries_.capacity() <= 8U) {
        recycled_->select_queries_ = std::move(select_queries_);
      }
    }
  };
  const std::size_t estimated_expressions =
      std::clamp<std::size_t>(source_.size_bytes() / 7U, 8U, 256U);
  if (expressions_.capacity() < estimated_expressions) {
    expressions_.reserve(estimated_expressions);
  }
  if (estimated_expressions > 64U) [[unlikely]] {
    expression_depths_.reserve(estimated_expressions);
  }
  Statement statement;
  if (const auto parsed_stmt = ParseStatementInto(statement); !parsed_stmt.has_value()) {
    return_on_error();
    return std::unexpected(TakeFailure());
  }

  const Token terminator = Peek();
  std::size_t source_end = 0;
  ByteOffset next_offset;
  Token invariant_token = terminator;
  if (terminator.kind == TokenKind::Semicolon) {
    const Token semicolon = Consume();
    source_end = semicolon.span.end().value();
    next_offset = AbsoluteOffset(semicolon.span.end());
    invariant_token = semicolon;
  } else if (terminator.kind == TokenKind::EndOfInput) {
    source_end = StatementSpan(statement).end().value();
    next_offset = AbsoluteOffset(terminator.span.begin());
  } else if (terminator.kind == TokenKind::Illegal) {
    return_on_error();
    static_cast<void>(IllegalToken(terminator));
    return std::unexpected(TakeFailure());
  } else {
    return_on_error();
    static_cast<void>(Unexpected(terminator, ParseExpectation::EndOfStatement));
    return std::unexpected(TakeFailure());
  }

  std::string owned_source;
  if (recycled_ != nullptr && recycled_->source_.capacity() != 0U) {
    owned_source = std::move(recycled_->source_);
  }
  owned_source.assign(source_.bytes().substr(0, source_end));
#ifdef NDEBUG
  (void)invariant_token;
  ParseOutput output{
      .tree = std::nullopt,
      .next_offset = next_offset,
  };
  output.tree.emplace(SyntaxTree{std::move(owned_source), std::move(expressions_),
                                 std::move(statement), std::move(select_queries_), explain_mode_,
                                 base_offset_, expression_flags_});
  return output;
#else
  auto tree = SyntaxTree::CreateFromParser(std::move(owned_source), std::move(expressions_),
                                           std::move(statement), std::move(select_queries_),
                                           explain_mode_, base_offset_, expression_flags_);
  if (!tree.has_value()) {
    return std::unexpected(ParseError{
        .code = ParseErrorCode::InternalInvariant,
        .span = AbsoluteSpan(invariant_token.span),
        .actual = invariant_token.kind,
        .expected = ParseExpectation::None,
        .next_offset = next_offset,
    });
  }
  return ParseOutput{
      .tree = std::move(*tree),
      .next_offset = next_offset,
  };
#endif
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
ParseFailure Parser::IllegalToken(Token token) const noexcept {
  error_slot_ = ParseError{
      .code = ParseErrorCode::IllegalToken,
      .span = AbsoluteSpan(token.span),
      .actual = TokenKind::Illegal,
      .expected = ParseExpectation::None,
      .next_offset = AbsoluteOffset(token.span.begin()),
  };
  return ParseFailure{};
}
ParseFailure Parser::Unexpected(Token token, ParseExpectation expected) const noexcept {
  if (token.kind == TokenKind::Illegal) {
    return IllegalToken(token);
  }
  const ByteOffset next =
      token.kind == TokenKind::EndOfInput ? token.span.begin() : token.span.end();
  error_slot_ = ParseError{
      .code = ParseErrorCode::UnexpectedToken,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = expected,
      .next_offset = AbsoluteOffset(next),
  };
  return ParseFailure{};
}
ParseFailure Parser::Unsupported(Token token) const noexcept {
  if (token.kind == TokenKind::Illegal) {
    return IllegalToken(token);
  }
  const ByteOffset next =
      token.kind == TokenKind::EndOfInput ? token.span.begin() : token.span.end();
  error_slot_ = ParseError{
      .code = ParseErrorCode::UnsupportedSyntax,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::None,
      .next_offset = AbsoluteOffset(next),
  };
  return ParseFailure{};
}
ParseFailure Parser::ResourceLimit(Token token) const noexcept {
  const ByteOffset next =
      token.kind == TokenKind::EndOfInput ? token.span.begin() : token.span.end();
  error_slot_ = ParseError{
      .code = ParseErrorCode::ResourceLimitExceeded,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::None,
      .next_offset = AbsoluteOffset(next),
  };
  return ParseFailure{};
}
ParseFailure Parser::ExpressionDepth(Token trigger) const noexcept {
  const std::size_t consumed_end = std::max(last_consumed_end_.value(), trigger.span.end().value());
  error_slot_ = ParseError{
      .code = ParseErrorCode::ExpressionDepthExceeded,
      .span = AbsoluteSpan(trigger.span),
      .actual = trigger.kind,
      .expected = ParseExpectation::None,
      .next_offset = AbsoluteOffset(ByteOffset{consumed_end}),
  };
  return ParseFailure{};
}
ParseFailure Parser::ParserDepth(Token token) const noexcept {
  if (token.kind == TokenKind::Illegal) {
    return IllegalToken(token);
  }
  error_slot_ = ParseError{
      .code = ParseErrorCode::ParserDepthExceeded,
      .span = AbsoluteSpan(token.span),
      .actual = token.kind,
      .expected = ParseExpectation::Expression,
      .next_offset = AbsoluteOffset(token.span.begin()),
  };
  return ParseFailure{};
}
ParseError Parser::TakeFailure() const noexcept {
  assert(error_slot_.has_value());
  if (error_slot_.has_value()) {
    const ParseError out = *error_slot_;
    error_slot_.reset();
    return out;
  }
  return ParseError{.code = ParseErrorCode::InternalInvariant};
}
void Parser::FinalizeReadyTokens() noexcept {
  std::size_t ready_end = token_count_;
  if (eof_reached_) {
    const RawToken eof = tokens_[raw_count_ - 1U];
    tokens_[raw_count_] = eof;
    tokens_[raw_count_ + 1U] = eof;
    tokens_[raw_count_ + 2U] = eof;
    ready_end = raw_count_;
  } else if (raw_count_ > 0U && tokens_[raw_count_ - 1U].kind == TokenKind::Semicolon) {
    ready_end = raw_count_;
  } else if (raw_count_ > 2U) {
    ready_end = raw_count_ - 2U;
  }

  if (ready_end > token_count_) {
    if (!unctx_has_contextual_) [[likely]] {
      last_ctx_kind_ = tokens_[ready_end - 1U].kind;
    } else {
      for (std::size_t i = token_count_; i < ready_end; ++i) {
        const TokenKind k = tokens_[i].kind;
        if (k == TokenKind::Window) {
          const TokenKind k1 = (i + 1U < raw_count_) ? tokens_[i + 1U].kind : TokenKind::EndOfInput;
          const TokenKind k2 = (i + 2U < raw_count_) ? tokens_[i + 2U].kind : TokenKind::EndOfInput;
          if (!IsContextLookaheadIdentifier(k1) || k2 != TokenKind::As) {
            tokens_[i].kind = TokenKind::Identifier;
          }
        } else if (k == TokenKind::Over) {
          const TokenKind k1 = (i + 1U < raw_count_) ? tokens_[i + 1U].kind : TokenKind::EndOfInput;
          if (!last_ctx_kind_.has_value() || *last_ctx_kind_ != TokenKind::RightParenthesis ||
              (k1 != TokenKind::LeftParenthesis && !IsContextLookaheadIdentifier(k1))) {
            tokens_[i].kind = TokenKind::Identifier;
          }
        } else if (k == TokenKind::Filter) {
          const TokenKind k1 = (i + 1U < raw_count_) ? tokens_[i + 1U].kind : TokenKind::EndOfInput;
          if (!last_ctx_kind_.has_value() || *last_ctx_kind_ != TokenKind::RightParenthesis ||
              k1 != TokenKind::LeftParenthesis) {
            tokens_[i].kind = TokenKind::Identifier;
          }
        }
        last_ctx_kind_ = tokens_[i].kind;
      }
      unctx_has_contextual_ = false;
      for (std::size_t j = ready_end; j < raw_count_; ++j) {
        const TokenKind tk = tokens_[j].kind;
        if (tk == TokenKind::Window || tk == TokenKind::Over || tk == TokenKind::Filter) {
          unctx_has_contextual_ = true;
          break;
        }
      }
    }
    token_count_ = eof_reached_ ? (raw_count_ + 3U) : ready_end;
  }
}

Token Parser::RefillTokens(std::size_t index) noexcept {
  assert(index < 4U);
  if (token_pos_ + index < token_count_) {
    return ToToken(tokens_[token_pos_ + index]);
  }
  const std::size_t already_ctx = (token_count_ > token_pos_) ? (token_count_ - token_pos_) : 0U;
  const std::size_t remaining_raw = (raw_count_ > token_pos_) ? (raw_count_ - token_pos_) : 0U;
  if (token_pos_ != 0U && remaining_raw != 0U) {
    for (std::size_t i = 0U; i < remaining_raw; ++i) {
      tokens_[i] = tokens_[token_pos_ + i];
    }
  }
  raw_count_ = remaining_raw;
  token_count_ = already_ctx;
  token_pos_ = 0U;

  while (token_count_ <= index) {
    if (!eof_reached_) {
      const bool ends_with_semi =
          raw_count_ > 0U && tokens_[raw_count_ - 1U].kind == TokenKind::Semicolon;
      const bool allow_semi_stop = !saw_create_ && !ends_with_semi;
      const auto batch = LexSignificantBatchRaw(
          source_, lexer_pos_,
          std::span<RawToken>{tokens_.data() + raw_count_, kTokenBatchLimit - raw_count_},
          allow_semi_stop);
      raw_count_ += batch.count;
      eof_reached_ = batch.hit_eof;
      if (batch.has_contextual_keyword) [[unlikely]] {
        unctx_has_contextual_ = true;
      }
      if (raw_count_ > 0U && tokens_[0].kind == TokenKind::Create) {
        saw_create_ = true;
      }
    }
    FinalizeReadyTokens();
  }
  return ToToken(tokens_[index]);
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
    return std::unexpected(Unexpected(token, ParseExpectation::Name));
  }
  return Consume();
}
NameResult Parser::ParseQualifiedName(std::size_t maximum_parts, NameClass name_class) {
  const Token first = Peek();
  if (!IsNameToken(first.kind, name_class)) [[unlikely]] {
    return std::unexpected(Unexpected(first, ParseExpectation::Name));
  }
  AdvanceLookahead(1U, first.span.end());
  if (maximum_parts <= 1U || Peek().kind != TokenKind::Dot) [[likely]] {
    return QualifiedName{
        .span = first.span,
        .parts = SmallSpanVector(first.span),
    };
  }
  static_cast<void>(Consume());
  const Token second = Peek();
  if (!IsNameToken(second.kind, name_class)) [[unlikely]] {
    return std::unexpected(Unexpected(second, ParseExpectation::Name));
  }
  AdvanceLookahead(1U, second.span.end());
  if (maximum_parts <= 2U || Peek().kind != TokenKind::Dot) [[likely]] {
    return QualifiedName{
        .span = MakeSpan(first.span.begin(), second.span.end()),
        .parts = SmallSpanVector(first.span, second.span),
    };
  }
  SmallSpanVector parts(first.span, second.span);
  ByteOffset end = second.span.end();
  while (parts.size() < maximum_parts && Peek().kind == TokenKind::Dot) {
    static_cast<void>(Consume());
    const Token part = Peek();
    if (!IsNameToken(part.kind, name_class)) [[unlikely]] {
      return std::unexpected(Unexpected(part, ParseExpectation::Name));
    }
    AdvanceLookahead(1U, part.span.end());
    end = part.span.end();
    parts.push_back(part.span);
  }
  return QualifiedName{
      .span = MakeSpan(first.span.begin(), end),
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
    return LiteralKind::Integer;
  }
  for (const char value : text) {
    if (value == '.' || value == 'e' || value == 'E') {
      return LiteralKind::Real;
    }
  }
  return LiteralKind::Integer;
}
LiteralKind Parser::CurrentTimeKind(Token token) const noexcept {
  if (EqualsAsciiCaseInsensitive(Text(token), "current_date")) {
    return LiteralKind::CurrentDate;
  }
  if (EqualsAsciiCaseInsensitive(Text(token), "current_time")) {
    return LiteralKind::CurrentTime;
  }
  return LiteralKind::CurrentTimestamp;
}
std::optional<LiteralKind> Parser::LiteralKindFor(Token token) const noexcept {
  switch (token.kind) {
    case TokenKind::Null:
      return LiteralKind::Null;
    case TokenKind::Integer:
      return LiteralKind::Integer;
    case TokenKind::Float:
      return LiteralKind::Real;
    case TokenKind::String:
      return LiteralKind::String;
    case TokenKind::Blob:
      return LiteralKind::Blob;
    case TokenKind::QuotedNumber:
      return QuotedNumberKind(token);
    case TokenKind::CurrentTimeKeyword:
      return CurrentTimeKind(token);
    default:
      return std::nullopt;
  }
}
ExpressionResult Parser::ParseLiteral() {
  const Token token = Peek();
  const std::optional<LiteralKind> kind = LiteralKindFor(token);
  if (!kind.has_value()) {
    return std::unexpected(Unexpected(token, ParseExpectation::Expression));
  }
  static_cast<void>(Consume());
  return AppendExpression(token.span,
                          LiteralExpression{
                              .kind = *kind,
                              .token = token.span,
                          },
                          1U, token);
}
ExpressionResult Parser::ParseVariablePrefix() {
  const Token token = Consume();
  return AppendExpression(token.span, VariableExpression{.token = token.span}, 1U, token);
}
ExpressionResult Parser::FinishSimpleFunctionCall(const Token& name_token,
                                                  std::vector<ExpressionId> arguments,
                                                  bool distinct, ByteOffset end) {
  return FinishFunctionCall(name_token, std::move(arguments), distinct, {}, std::nullopt, {}, end);
}
ExpressionResult Parser::ParseFunctionCall(std::size_t recursion_depth) {
  const Token name_token = Consume();
  if (!ConsumeIf(TokenKind::LeftParenthesis)) [[unlikely]] {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
  }
  bool distinct = false;
  bool quantified = false;
  const TokenKind after_lparen = PeekKind();
  if (after_lparen == TokenKind::Distinct) [[unlikely]] {
    static_cast<void>(Consume());
    distinct = true;
    quantified = true;
  } else if (after_lparen == TokenKind::All) [[unlikely]] {
    static_cast<void>(Consume());
    quantified = true;
  }

  std::vector<ExpressionId> arguments;
  if (recycled_ != nullptr && recycled_->expr_lists_count_ > 0U) {
    arguments = std::move(recycled_->expr_lists_[--recycled_->expr_lists_count_]);
    arguments.clear();
  }
  bool bare_star = false;
  const TokenKind first_arg_kind = PeekKind();
  if (first_arg_kind == TokenKind::Asterisk && !quantified) {
    ExpressionResult wildcard =
        ParseAtomicPrefix(Peek(), ExpressionOptions{.allow_wildcard = true});
    if (!wildcard.has_value()) {
      return std::unexpected(wildcard.error());
    }
    arguments.push_back(*wildcard);
    bare_star = true;
  } else if (first_arg_kind != TokenKind::RightParenthesis &&
             !(first_arg_kind == TokenKind::Order && PeekKind(1U) == TokenKind::By)) {
    while (true) {
      ExpressionResult argument = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
      if (!argument.has_value()) {
        return std::unexpected(argument.error());
      }
      arguments.push_back(*argument);
      if (!ConsumeIf(TokenKind::Comma)) [[likely]] {
        break;
      }
      if (PeekKind() == TokenKind::RightParenthesis) [[unlikely]] {
        return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
      }
    }
  }
  std::vector<OrderingTerm> order_by;
  if (!bare_star && PeekKind() == TokenKind::Order && PeekKind(1U) == TokenKind::By) [[unlikely]] {
    auto parsed_order_by = ParseOrderByClause(recursion_depth + 1U);
    if (!parsed_order_by.has_value()) {
      return std::unexpected(parsed_order_by.error());
    }
    order_by = std::move(*parsed_order_by);
  }
  TokenResult right_parenthesis =
      Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  const TokenKind after_rparen = PeekKind();
  if (order_by.empty() && after_rparen != TokenKind::Filter && after_rparen != TokenKind::Over)
      [[likely]] {
    return FinishSimpleFunctionCall(name_token, std::move(arguments), distinct,
                                    right_parenthesis->span.end());
  }
  return ParseFunctionCallAfterRightParen(name_token, std::move(arguments), distinct,
                                          std::move(order_by), *right_parenthesis, recursion_depth);
}

ExpressionResult Parser::ParseFunctionCallAfterRightParen(const Token& name_token,
                                                          std::vector<ExpressionId> arguments,
                                                          bool distinct,
                                                          std::vector<OrderingTerm> order_by,
                                                          const Token& right_parenthesis,
                                                          std::size_t recursion_depth) {
  std::optional<ExpressionId> filter;
  ByteOffset end = right_parenthesis.span.end();
  if (ConsumeIf(TokenKind::Filter)) {
    TokenResult filter_left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!filter_left.has_value()) {
      return std::unexpected(filter_left.error());
    }
    TokenResult where = Expect(TokenKind::Where, ParseExpectation::Expression);
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    ExpressionResult predicate = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!predicate.has_value()) {
      return std::unexpected(predicate.error());
    }
    TokenResult filter_right =
        Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!filter_right.has_value()) {
      return std::unexpected(filter_right.error());
    }
    filter = *predicate;
    end = filter_right->span.end();
  }
  OptionalBox<WindowSpecification> over;
  if (ConsumeIf(TokenKind::Over)) {
    if (Peek().kind == TokenKind::LeftParenthesis) {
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
      TokenResult window_name = ParseNameToken(NameClass::Nm);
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
  return FinishFunctionCall(name_token, std::move(arguments), distinct, std::move(order_by), filter,
                            std::move(over), end);
}
std::expected<WindowFrameBound, ParseFailure> Parser::ParseWindowFrameBound(
    bool is_start, std::size_t recursion_depth) {
  if (Peek().kind == TokenKind::Unbounded) {
    const Token unbounded = Consume();
    if (is_start) {
      TokenResult preceding = Expect(TokenKind::Preceding, ParseExpectation::Expression);
      if (!preceding.has_value()) {
        return std::unexpected(preceding.error());
      }
      return WindowFrameBound{
          .span = MakeSpan(unbounded.span.begin(), preceding->span.end()),
          .kind = WindowFrameBoundKind::UnboundedPreceding,
      };
    }
    TokenResult following = Expect(TokenKind::Following, ParseExpectation::Expression);
    if (!following.has_value()) {
      return std::unexpected(following.error());
    }
    return WindowFrameBound{
        .span = MakeSpan(unbounded.span.begin(), following->span.end()),
        .kind = WindowFrameBoundKind::UnboundedFollowing,
    };
  }
  if (Peek().kind == TokenKind::Current && Peek(1).kind == TokenKind::Row) {
    const Token current = Consume();
    const Token row = Consume();
    return WindowFrameBound{
        .span = MakeSpan(current.span.begin(), row.span.end()),
        .kind = WindowFrameBoundKind::CurrentRow,
    };
  }
  ExpressionResult offset = ParseExpression(0, ExpressionOptions{}, recursion_depth);
  if (!offset.has_value()) {
    return std::unexpected(offset.error());
  }
  const ByteOffset begin = expressions_[offset->value].span.begin();
  if (Peek().kind == TokenKind::Preceding) {
    const Token keyword = Consume();
    return WindowFrameBound{
        .span = MakeSpan(begin, keyword.span.end()),
        .kind = WindowFrameBoundKind::Preceding,
        .offset = *offset,
    };
  }
  if (Peek().kind == TokenKind::Following) {
    const Token keyword = Consume();
    return WindowFrameBound{
        .span = MakeSpan(begin, keyword.span.end()),
        .kind = WindowFrameBoundKind::Following,
        .offset = *offset,
    };
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
}
std::expected<WindowFrameSpec, ParseFailure> Parser::ParseWindowFrameSpec(
    std::size_t recursion_depth) {
  const Token units_token = Consume();
  const WindowFrameUnits units = units_token.kind == TokenKind::Rows     ? WindowFrameUnits::Rows
                                 : units_token.kind == TokenKind::Groups ? WindowFrameUnits::Groups
                                                                         : WindowFrameUnits::Range;
  WindowFrameBound start;
  WindowFrameBound end;
  if (ConsumeIf(TokenKind::Between)) {
    auto parsed_start = ParseWindowFrameBound(true, recursion_depth);
    if (!parsed_start.has_value()) {
      return std::unexpected(parsed_start.error());
    }
    TokenResult and_token = Expect(TokenKind::And, ParseExpectation::Expression);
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
        .kind = WindowFrameBoundKind::CurrentRow,
    };
  }
  WindowFrameExclude exclude = WindowFrameExclude::NoOthers;
  if (ConsumeIf(TokenKind::Exclude)) {
    if (ConsumeIf(TokenKind::No)) {
      TokenResult others = Expect(TokenKind::Others, ParseExpectation::Expression);
      if (!others.has_value()) {
        return std::unexpected(others.error());
      }
      exclude = WindowFrameExclude::NoOthers;
    } else if (ConsumeIf(TokenKind::Current)) {
      TokenResult row = Expect(TokenKind::Row, ParseExpectation::Expression);
      if (!row.has_value()) {
        return std::unexpected(row.error());
      }
      exclude = WindowFrameExclude::CurrentRow;
    } else if (ConsumeIf(TokenKind::Group)) {
      exclude = WindowFrameExclude::Group;
    } else if (ConsumeIf(TokenKind::Ties)) {
      exclude = WindowFrameExclude::Ties;
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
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
std::expected<WindowSpecification, ParseFailure> Parser::ParseWindowSpecification(
    std::size_t recursion_depth) {
  TokenResult left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  std::optional<SourceSpan> base_name;
  std::vector<ExpressionId> partition_by;
  std::vector<OrderingTerm> order_by;
  std::optional<WindowFrameSpec> frame;

  const auto is_frame_unit = [](TokenKind kind) noexcept {
    return kind == TokenKind::Range || kind == TokenKind::Rows || kind == TokenKind::Groups;
  };
  const auto starts_frame = [&](Token first, Token second, Token third) noexcept {
    if (!is_frame_unit(first.kind)) {
      return false;
    }
    if (second.kind == TokenKind::RightParenthesis) {
      return false;
    }
    if (second.kind == TokenKind::Partition && third.kind == TokenKind::By) {
      return false;
    }
    if (second.kind == TokenKind::Order && third.kind == TokenKind::By) {
      return false;
    }
    if (is_frame_unit(second.kind) && third.kind != TokenKind::Preceding &&
        third.kind != TokenKind::Following) {
      return false;
    }
    return true;
  };

  if (Peek().kind != TokenKind::RightParenthesis) {
    const bool starts_partition =
        Peek().kind == TokenKind::Partition && Peek(1).kind == TokenKind::By;
    const bool starts_order = Peek().kind == TokenKind::Order && Peek(1).kind == TokenKind::By;
    if (!starts_partition && !starts_order && !starts_frame(Peek(), Peek(1), Peek(2)) &&
        IsNameToken(Peek().kind, NameClass::Nm)) {
      TokenResult base = ParseNameToken(NameClass::Nm);
      if (!base.has_value()) {
        return std::unexpected(base.error());
      }
      base_name = base->span;
    }
    if (ConsumeIf(TokenKind::Partition)) {
      TokenResult by = Expect(TokenKind::By, ParseExpectation::Expression);
      if (!by.has_value()) {
        return std::unexpected(by.error());
      }
      auto partitions = ParseNonemptyExpressionList(recursion_depth);
      if (!partitions.has_value()) {
        return std::unexpected(partitions.error());
      }
      partition_by = std::move(*partitions);
    }
    if (Peek().kind == TokenKind::Order) {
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
  TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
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
ExpressionResult Parser::FinishFunctionCall(const Token& name_token,
                                            std::vector<ExpressionId> arguments, bool distinct,
                                            std::vector<OrderingTerm> order_by,
                                            std::optional<ExpressionId> filter,
                                            OptionalBox<WindowSpecification> over, ByteOffset end) {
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
    const WindowSpecification& spec = *over;
    for (const ExpressionId partition : spec.partition_by) {
      depth = std::max(depth, Depth(partition) + 1U);
    }
    for (const OrderingTerm& term : spec.order_by) {
      depth = std::max(depth, Depth(term.expression) + 1U);
    }
    if (spec.frame.has_value()) {
      const WindowFrameSpec& frame = *spec.frame;
      if (frame.start.offset.has_value()) {
        depth = std::max(depth, Depth(*frame.start.offset) + 1U);
      }
      if (frame.end.offset.has_value()) {
        depth = std::max(depth, Depth(*frame.end.offset) + 1U);
      }
    }
  }
  return AppendExpression(MakeSpan(name_token.span.begin(), end),
                          FunctionCallExpression{
                              .name =
                                  QualifiedName{
                                      .span = name_token.span,
                                      .parts = SmallSpanVector(name_token.span),
                                  },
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
  const std::size_t limit = RemainingParserDepth();
  if (recursion_depth >= limit) {
    return ParserDepthFailure(Peek());
  }
  if (IsQueryStart(Peek(1).kind)) {
    return ParseSubquery(SubqueryKind::Scalar, recursion_depth);
  }
  const Token first_left = Consume();
  if (PeekKind() != TokenKind::LeftParenthesis) [[likely]] {
    return FinishParenthesized(first_left,
                               ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U));
  }
  // Iterative multi-'(' path avoids deep C++ recursion and repeated prefix/tail dispatch on
  // deeply nested parenthesized expressions (e.g. SELECT (((...id...)))).
  std::vector<Token> open_parens;
  open_parens.reserve(8U);
  open_parens.push_back(first_left);
  std::optional<ExpressionResult> parsed_subquery;
  while (PeekKind() == TokenKind::LeftParenthesis) {
    const std::size_t depth = recursion_depth + open_parens.size();
    if (depth >= limit) {
      return ParserDepthFailure(Peek());
    }
    if (IsQueryStart(Peek(1).kind)) {
      parsed_subquery.emplace(ParseSubquery(SubqueryKind::Scalar, depth));
      break;
    }
    open_parens.push_back(Consume());
  }
  ExpressionResult cur =
      parsed_subquery.has_value()
          ? *parsed_subquery
          : ParseExpression(0, ExpressionOptions{}, recursion_depth + open_parens.size());
  if (parsed_subquery.has_value() && cur.has_value() && PeekKind() != TokenKind::RightParenthesis &&
      PeekKind() != TokenKind::Comma) {
    cur = ParseExpressionTail(0, cur, recursion_depth + open_parens.size());
  }
  if (!cur.has_value()) {
    return cur;
  }
  if (const std::size_t needed = expressions_.size() + open_parens.size() + 16U;
      expressions_.capacity() < needed) {
    expressions_.reserve(needed);
    expression_depths_.reserve(needed);
  }
  for (std::size_t k = open_parens.size(); k > 0U; --k) {
    cur = FinishParenthesized(open_parens[k - 1U], cur);
    if (!cur.has_value()) {
      return cur;
    }
    if (k > 1U && PeekKind() != TokenKind::RightParenthesis && PeekKind() != TokenKind::Comma) {
      cur = ParseExpressionTail(0, cur, recursion_depth + (k - 1U));
      if (!cur.has_value()) {
        return cur;
      }
    }
  }
  return cur;
}
ExpressionResult Parser::FinishParenthesized(const Token& left_parenthesis,
                                             ExpressionResult inner) {
  if (!inner.has_value()) {
    return std::unexpected(inner.error());
  }
  if (Peek().kind == TokenKind::Comma) {
    return std::unexpected(Unsupported(Peek()));
  }
  TokenResult right_parenthesis =
      Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  return AppendExpression(MakeSpan(left_parenthesis.span.begin(), right_parenthesis->span.end()),
                          ParenthesizedExpression{.inner = *inner}, Depth(*inner),
                          left_parenthesis);
}
ExpressionResult Parser::ParseQualifiedOrWildcard(ExpressionOptions options) {
  const Token first = Peek();
  if (Peek(1).kind == TokenKind::Dot) [[likely]] {
    const Token second = Peek(2);
    if (options.allow_wildcard && second.kind == TokenKind::Asterisk) {
      AdvanceLookahead(3U, second.span.end());
      return AppendExpression(MakeSpan(first.span.begin(), second.span.end()),
                              WildcardExpression{
                                  .asterisk = second.span,
                                  .qualifier =
                                      QualifiedName{
                                          .span = first.span,
                                          .parts = SmallSpanVector(first.span),
                                      },
                              },
                              2U, first);
    }
    if (IsNameToken(first.kind, NameClass::Nm) && IsNameToken(second.kind, NameClass::Nm) &&
        Peek(3).kind != TokenKind::Dot) [[likely]] {
      AdvanceLookahead(3U, second.span.end());
      const SourceSpan span = MakeSpan(first.span.begin(), second.span.end());
      return AppendExpression(span,
                              IdentifierExpression{
                                  .name =
                                      QualifiedName{
                                          .span = span,
                                          .parts = SmallSpanVector(first.span, second.span),
                                      },
                              },
                              2U, first);
    }
  }

  NameResult name = ParseQualifiedName(3U, NameClass::Nm);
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
ExpressionResult Parser::ParseIdentifierPrefix(TokenKind next_kind, ExpressionOptions options) {
  if (next_kind == TokenKind::Dot) {
    return ParseQualifiedOrWildcard(options);
  }
  const Token token = Peek();
  AdvanceLookahead(1U, token.span.end());
  return AppendExpression(token.span,
                          IdentifierExpression{
                              .name =
                                  QualifiedName{
                                      .span = token.span,
                                      .parts = SmallSpanVector(token.span),
                                  },
                          },
                          1U, token);
}
ExpressionResult Parser::ParsePrefix(ExpressionOptions options, std::size_t recursion_depth) {
  if (recursion_depth > RemainingParserDepth()) [[unlikely]] {
    return ParserDepthFailure(Peek());
  }
  const TokenKind kind = PeekKind();
  if (kind == TokenKind::Identifier) [[likely]] {
    const TokenKind next_kind = PeekKind(1U);
    if (next_kind != TokenKind::LeftParenthesis) [[likely]] {
      return ParseIdentifierPrefix(next_kind, options);
    }
    return ParseFunctionCall(recursion_depth);
  }
  if (kind == TokenKind::Integer || kind == TokenKind::Null || kind == TokenKind::Float ||
      kind == TokenKind::Blob || (kind == TokenKind::String && PeekKind(1U) != TokenKind::Dot)) {
    return ParseLiteral();
  }
  if (kind == TokenKind::Variable) {
    return ParseVariablePrefix();
  }
  if (kind == TokenKind::LeftParenthesis) {
    return ParseParenthesized(recursion_depth);
  }
  if (kind == TokenKind::Plus || kind == TokenKind::Minus || kind == TokenKind::BitwiseNot ||
      kind == TokenKind::Not) {
    return ParseUnaryPrefix(recursion_depth);
  }
  if (kind == TokenKind::Exists) {
    return ParseSubquery(SubqueryKind::Exists, recursion_depth);
  }
  if (kind == TokenKind::Cast || kind == TokenKind::Case || kind == TokenKind::Raise) {
    return ParseSpecialPrefix(recursion_depth);
  }
  const bool reserved = kind == TokenKind::Illegal || kind == TokenKind::CurrentTimeKeyword ||
                        kind == TokenKind::Select || kind == TokenKind::Values;
  if (!reserved && IsNameToken(kind, NameClass::Idj) &&
      PeekKind(1U) == TokenKind::LeftParenthesis) {
    return ParseFunctionCall(recursion_depth);
  }
  return ParseNonrecursivePrefix(options);
}
ExpressionResult Parser::ParseSpecialPrefix(std::size_t recursion_depth) {
  const Token token = Peek();
  if (token.kind == TokenKind::Case) {
    return ParseCaseExpression(recursion_depth);
  }
  if (token.kind == TokenKind::Cast && PeekKind(1U) == TokenKind::LeftParenthesis) {
    return ParseCastExpression(recursion_depth);
  }
  if (token.kind == TokenKind::Raise && PeekKind(1U) == TokenKind::LeftParenthesis) {
    return ParseRaiseExpression(recursion_depth);
  }
  static_cast<void>(Consume());
  return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
}
ExpressionResult Parser::ParseNonrecursivePrefix(ExpressionOptions options) {
  const Token token = Peek();
  if (token.kind == TokenKind::Illegal) {
    return std::unexpected(IllegalToken(token));
  }

  if (token.kind == TokenKind::CurrentTimeKeyword) {
    return ParseLiteral();
  }
  if (token.kind == TokenKind::Select || token.kind == TokenKind::Values) {
    return std::unexpected(Unsupported(token));
  }
  if (IsNameToken(token.kind, NameClass::Nm) && PeekKind(1U) == TokenKind::Dot) {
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
  if (Peek().kind != TokenKind::When) {
    ExpressionResult parsed_base = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!parsed_base.has_value()) {
      return std::unexpected(parsed_base.error());
    }
    max_depth = std::max(max_depth, Depth(*parsed_base));
    base = *parsed_base;
  }
  std::vector<CaseWhenClause> branches;
  while (ConsumeIf(TokenKind::When)) {
    ExpressionResult when_expr = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!when_expr.has_value()) {
      return std::unexpected(when_expr.error());
    }
    TokenResult then_keyword = Expect(TokenKind::Then, ParseExpectation::Expression);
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
    return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
  }
  std::optional<ExpressionId> else_expr;
  if (ConsumeIf(TokenKind::Else)) {
    ExpressionResult parsed_else = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
    if (!parsed_else.has_value()) {
      return std::unexpected(parsed_else.error());
    }
    max_depth = std::max(max_depth, Depth(*parsed_else));
    else_expr = *parsed_else;
  }
  TokenResult end_keyword = Expect(TokenKind::End, ParseExpectation::Expression);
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
  TokenResult left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  ExpressionResult operand = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  TokenResult as_keyword = Expect(TokenKind::As, ParseExpectation::Expression);
  if (!as_keyword.has_value()) {
    return std::unexpected(as_keyword.error());
  }
  auto type_name = ParseTypeName();
  if (!type_name.has_value()) {
    return std::unexpected(type_name.error());
  }
  if (!type_name->has_value()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
  }
  TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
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
  TokenResult left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  const Token action_token = Peek();
  RaiseAction action = RaiseAction::Ignore;
  if (action_token.kind == TokenKind::Ignore) {
    static_cast<void>(Consume());
    action = RaiseAction::Ignore;
  } else if (action_token.kind == TokenKind::Rollback) {
    static_cast<void>(Consume());
    action = RaiseAction::Rollback;
  } else if (action_token.kind == TokenKind::Abort) {
    static_cast<void>(Consume());
    action = RaiseAction::Abort;
  } else if (action_token.kind == TokenKind::Fail) {
    static_cast<void>(Consume());
    action = RaiseAction::Fail;
  } else {
    return std::unexpected(Unexpected(action_token, ParseExpectation::Expression));
  }
  std::optional<ExpressionId> message;
  std::size_t depth = 1U;
  if (action != RaiseAction::Ignore) {
    TokenResult comma = Expect(TokenKind::Comma, ParseExpectation::Expression);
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
  TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  return AppendExpression(MakeSpan(raise_keyword.span.begin(), right->span.end()),
                          RaiseExpression{.action = action, .message = message}, depth,
                          raise_keyword);
}
ExpressionResult Parser::ParseUnaryPrefix(std::size_t recursion_depth) {
  const Token token = Peek();
  if (recursion_depth >= RemainingParserDepth()) {
    return ParserDepthFailure(token);
  }
  static_cast<void>(Consume());
  const int binding = token.kind == TokenKind::Not ? kNotPrefixBinding : kUnaryBinding;
  return FinishUnaryPrefix(token,
                           ParseExpression(binding, ExpressionOptions{}, recursion_depth + 1U));
}
ExpressionResult Parser::FinishUnaryPrefix(Token token, ExpressionResult operand) {
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  UnaryOperator operation = UnaryOperator::Not;
  if (token.kind == TokenKind::Plus) {
    operation = UnaryOperator::Positive;
  } else if (token.kind == TokenKind::Minus) {
    operation = UnaryOperator::Negative;
  } else if (token.kind == TokenKind::BitwiseNot) {
    operation = UnaryOperator::BitwiseNot;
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
  if (token.kind == TokenKind::Asterisk && options.allow_wildcard) {
    static_cast<void>(Consume());
    return AppendExpression(token.span,
                            WildcardExpression{
                                .asterisk = token.span,
                            },
                            1U, token);
  }
  if (IsNameToken(token.kind, NameClass::Idj)) {
    static_cast<void>(Consume());
    return AppendExpression(token.span,
                            IdentifierExpression{
                                .name =
                                    QualifiedName{
                                        .span = token.span,
                                        .parts = SmallSpanVector(token.span),
                                    },
                            },
                            1U, token);
  }
  return std::unexpected(Unexpected(token, ParseExpectation::Expression));
}
std::optional<InfixOperator> Parser::FindInfix() noexcept {
  const Token token = Peek();
  switch (token.kind) {
    case TokenKind::Or:
      return InfixOperator{
          .op = BinaryOperator::Or,
          .binding = kOrBinding,
      };
    case TokenKind::And:
      return InfixOperator{
          .op = BinaryOperator::And,
          .binding = kAndBinding,
      };
    case TokenKind::Equality:
      return InfixOperator{
          .op = BinaryOperator::Equal,
          .binding = kComparisonBinding,
      };
    case TokenKind::NotEqual:
      return InfixOperator{
          .op = BinaryOperator::NotEqual,
          .binding = kComparisonBinding,
      };
    case TokenKind::Is:
      return InfixOperator{
          .op = Peek(1).kind == TokenKind::Not ? BinaryOperator::IsNot : BinaryOperator::Is,
          .binding = kComparisonBinding,
          .token_count = Peek(1).kind == TokenKind::Not ? 2U : 1U,
      };
    case TokenKind::LessThan:
      return InfixOperator{
          .op = BinaryOperator::Less,
          .binding = kRelationalBinding,
      };
    case TokenKind::LessThanOrEqual:
      return InfixOperator{
          .op = BinaryOperator::LessOrEqual,
          .binding = kRelationalBinding,
      };
    case TokenKind::GreaterThan:
      return InfixOperator{
          .op = BinaryOperator::Greater,
          .binding = kRelationalBinding,
      };
    case TokenKind::GreaterThanOrEqual:
      return InfixOperator{
          .op = BinaryOperator::GreaterOrEqual,
          .binding = kRelationalBinding,
      };
    case TokenKind::BitwiseAnd:
      return InfixOperator{
          .op = BinaryOperator::BitwiseAnd,
          .binding = kBitwiseBinding,
      };
    case TokenKind::BitwiseOr:
      return InfixOperator{
          .op = BinaryOperator::BitwiseOr,
          .binding = kBitwiseBinding,
      };
    case TokenKind::LeftShift:
      return InfixOperator{
          .op = BinaryOperator::LeftShift,
          .binding = kBitwiseBinding,
      };
    case TokenKind::RightShift:
      return InfixOperator{
          .op = BinaryOperator::RightShift,
          .binding = kBitwiseBinding,
      };
    case TokenKind::Plus:
      return InfixOperator{
          .op = BinaryOperator::Add,
          .binding = kAdditiveBinding,
      };
    case TokenKind::Minus:
      return InfixOperator{
          .op = BinaryOperator::Subtract,
          .binding = kAdditiveBinding,
      };
    case TokenKind::Asterisk:
      return InfixOperator{
          .op = BinaryOperator::Multiply,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::Slash:
      return InfixOperator{
          .op = BinaryOperator::Divide,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::Remainder:
      return InfixOperator{
          .op = BinaryOperator::Remainder,
          .binding = kMultiplicativeBinding,
      };
    case TokenKind::Concatenate:
      return InfixOperator{
          .op = BinaryOperator::Concatenate,
          .binding = kConcatenateBinding,
      };
    case TokenKind::Pointer:
      return InfixOperator{
          .op = token.span.length().value() == 3U ? BinaryOperator::JsonExtractText
                                                  : BinaryOperator::JsonExtract,
          .binding = kConcatenateBinding,
      };
    case TokenKind::Match:
      return InfixOperator{
          .op = BinaryOperator::Match,
          .binding = kComparisonBinding,
      };
    case TokenKind::LikeKeyword:
      if (EqualsAsciiCaseInsensitive(Text(token), "glob")) {
        return InfixOperator{
            .op = BinaryOperator::Glob,
            .binding = kComparisonBinding,
        };
      }
      if (EqualsAsciiCaseInsensitive(Text(token), "regexp")) {
        return InfixOperator{
            .op = BinaryOperator::Regexp,
            .binding = kComparisonBinding,
        };
      }
      return InfixOperator{
          .op = BinaryOperator::Like,
          .binding = kComparisonBinding,
      };
    case TokenKind::Not:
      if (Peek(1).kind == TokenKind::Match) {
        return InfixOperator{
            .op = BinaryOperator::NotMatch,
            .binding = kComparisonBinding,
            .token_count = 2U,
            .adds_negation_level = true,
        };
      }
      if (Peek(1).kind == TokenKind::LikeKeyword) {
        BinaryOperator operation = BinaryOperator::NotLike;
        if (EqualsAsciiCaseInsensitive(Text(Peek(1)), "glob")) {
          operation = BinaryOperator::NotGlob;
        } else if (EqualsAsciiCaseInsensitive(Text(Peek(1)), "regexp")) {
          operation = BinaryOperator::NotRegexp;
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
  TokenResult and_keyword = Expect(TokenKind::And, ParseExpectation::Expression);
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
  if (Peek().kind != TokenKind::LeftParenthesis) {
    NameResult table_name = ParseQualifiedName(2U, NameClass::Nm);
    if (!table_name.has_value()) {
      return std::unexpected(table_name.error());
    }
    bool is_table_function = false;
    std::optional<SourceSpan> function_span;
    std::vector<ExpressionId> function_arguments;
    SourceSpan target_span = table_name->span;
    if (ConsumeIf(TokenKind::LeftParenthesis)) {
      is_table_function = true;
      if (Peek().kind != TokenKind::RightParenthesis) {
        while (true) {
          if (function_arguments.size() >= options_.maximum_columns) {
            return std::unexpected(ResourceLimit(Peek()));
          }
          auto arg = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
          if (!arg.has_value()) {
            return std::unexpected(arg.error());
          }
          function_arguments.push_back(*arg);
          if (!ConsumeIf(TokenKind::Comma)) {
            break;
          }
        }
      }
      auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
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
                .quantifier = SelectQuantifier::Default,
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
        target_span, SubqueryExpression{.query = id, .kind = SubqueryKind::Membership}, query_depth,
        first);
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
    auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SourceSpan query_span = query->span;
    const std::size_t query_depth =
        SelectExpressionHeight(*query, [this](ExpressionId id) { return Depth(id); }) + 1U;
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    auto subquery_expr = AppendExpression(
        query_span, SubqueryExpression{.query = id, .kind = SubqueryKind::Membership}, query_depth,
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
  if (Peek().kind != TokenKind::RightParenthesis) {
    while (true) {
      auto value = ParseExpression(0, ExpressionOptions{}, recursion_depth + 1U);
      if (!value.has_value()) {
        return std::unexpected(value.error());
      }
      depth = std::max(depth, Depth(*value));
      values.push_back(*value);
      if (Peek().kind != TokenKind::Comma) {
        break;
      }
      static_cast<void>(Consume());
    }
  }
  auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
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
        subquery != nullptr && subquery->kind == SubqueryKind::Scalar) {
      subquery->kind = SubqueryKind::Membership;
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
    const TokenKind kind = PeekKind();
    if (!MayContinueExpression(kind)) [[likely]] {
      break;
    }
    if (kind == TokenKind::Illegal) [[unlikely]] {
      return std::unexpected(IllegalToken(Peek()));
    }
    if (kind == TokenKind::Collate) {
      if (kCollateBinding < minimum_binding) {
        break;
      }
      const Token keyword = Consume();
      TokenResult collation = ParseNameToken(NameClass::Ids);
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
    if (kind == TokenKind::Is &&
        (PeekKind(1U) == TokenKind::Distinct ||
         (PeekKind(1U) == TokenKind::Not && PeekKind(2U) == TokenKind::Distinct))) [[unlikely]] {
      const Token distinct = PeekKind(1U) == TokenKind::Distinct ? Peek(1U) : Peek(2U);
      return std::unexpected(Unsupported(distinct));
    }
    if (kind == TokenKind::In || (kind == TokenKind::Not && PeekKind(1U) == TokenKind::In)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      if (recursion_depth >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(Peek()));
      }
      left = ParseInExpression(*left, kind == TokenKind::Not, recursion_depth);
      if (!left.has_value()) {
        return std::unexpected(left.error());
      }
      continue;
    }
    if (kind == TokenKind::IsNull || kind == TokenKind::NotNull ||
        (kind == TokenKind::Not && PeekKind(1U) == TokenKind::Null)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      const Token first = Consume();
      Token last = first;
      const bool negated = first.kind != TokenKind::IsNull;
      if (first.kind == TokenKind::Not) {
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
    if (kind == TokenKind::Between ||
        (kind == TokenKind::Not && PeekKind(1U) == TokenKind::Between)) {
      if (kComparisonBinding < minimum_binding) {
        break;
      }
      if (recursion_depth >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(Peek()));
      }
      left = ParseBetweenExpression(*left, kind == TokenKind::Not, recursion_depth);
      if (!left.has_value()) {
        return std::unexpected(left.error());
      }
      continue;
    }

    const std::optional<InfixOperator> operation = FindInfix();
    if (!operation.has_value() || operation->binding < minimum_binding) {
      break;
    }
    if (recursion_depth >= RemainingParserDepth()) [[unlikely]] {
      return std::unexpected(ParserDepth(Peek()));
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
    std::optional<ExpressionId> escape;
    ByteOffset end_offset = expressions_[right->value].span.end();
    std::size_t operand_depth = std::max(Depth(*left), Depth(*right));
    if ((operation->op == BinaryOperator::Like || operation->op == BinaryOperator::NotLike) &&
        Peek().kind == TokenKind::Escape) {
      static_cast<void>(Consume());
      ExpressionResult parsed_escape =
          ParseExpression(operation->binding + 1, ExpressionOptions{}, recursion_depth + 1U);
      if (!parsed_escape.has_value()) {
        return std::unexpected(parsed_escape.error());
      }
      escape = *parsed_escape;
      end_offset = expressions_[escape->value].span.end();
      operand_depth = std::max(operand_depth, Depth(*escape));
    }
    const SourceSpan expression_span = MakeSpan(expressions_[left->value].span.begin(), end_offset);
    const SourceSpan operator_span =
        MakeSpan(first_operator.span.begin(), last_operator.span.end());
    const std::size_t added_depth = operation->adds_negation_level ? 2U : 1U;
    ExpressionResult combined = AppendExpression(expression_span,
                                                 BinaryExpression{
                                                     .op = operation->op,
                                                     .operator_span = operator_span,
                                                     .left = *left,
                                                     .right = *right,
                                                     .escape = escape,
                                                 },
                                                 operand_depth + added_depth, first_operator);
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
std::expected<std::optional<SourceSpan>, ParseFailure> Parser::ParseOptionalAlias() {
  if (ConsumeIf(TokenKind::As)) {
    TokenResult alias = ParseNameToken(NameClass::Nm);
    if (!alias.has_value()) {
      return std::unexpected(alias.error());
    }
    return std::optional<SourceSpan>{alias->span};
  }
  if (IsNameToken(Peek().kind, NameClass::Ids)) {
    return std::optional<SourceSpan>{Consume().span};
  }
  return std::optional<SourceSpan>{};
}
bool Parser::IsUnsupportedStatementStart(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::Insert:
    case TokenKind::Update:
    case TokenKind::Delete:
    case TokenKind::Replace:
    case TokenKind::Begin:
    case TokenKind::Commit:
    case TokenKind::Rollback:
    case TokenKind::Savepoint:
    case TokenKind::Release:
    case TokenKind::Pragma:
    case TokenKind::Drop:
      return true;
    default:
      return false;
  }
}
std::expected<void, ParseFailure> Parser::ParseStatementInto(Statement& out) {
  const TokenKind kind = PeekKind();
  if (kind == TokenKind::Select || kind == TokenKind::Values) [[likely]] {
    auto& select = out.emplace<SelectStatement>();
    return ParseSelectQueryInto(select, false);
  }
  if (kind == TokenKind::With) {
    auto with_clause = ParseWithClause();
    if (!with_clause.has_value()) {
      return std::unexpected(with_clause.error());
    }
    const TokenKind next_kind = PeekKind();
    if (next_kind == TokenKind::Select || next_kind == TokenKind::Values) [[likely]] {
      auto& select = out.emplace<SelectStatement>();
      if (const auto parsed = ParseSelectQueryInto(select, false); !parsed.has_value()) {
        return std::unexpected(parsed.error());
      }
      select.span = MakeSpan(with_clause->span.begin(), select.span.end());
      select.with_clause = std::move(*with_clause);
      return {};
    }
    StatementResult dml = [&]() -> StatementResult {
      if (next_kind == TokenKind::Insert || next_kind == TokenKind::Replace) {
        return ParseInsert(std::move(*with_clause));
      }
      if (next_kind == TokenKind::Update) {
        return ParseUpdate(std::move(*with_clause));
      }
      if (next_kind == TokenKind::Delete) {
        return ParseDelete(std::move(*with_clause));
      }
      return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
    }();
    if (!dml.has_value()) {
      return std::unexpected(dml.error());
    }
    out = std::move(*dml);
    return {};
  }
  const Token token = Peek();
  StatementResult parsed = [&]() -> StatementResult {
    switch (token.kind) {
      case TokenKind::Illegal:
        return std::unexpected(IllegalToken(token));
      case TokenKind::Analyze:
        return ParseAnalyze();
      case TokenKind::Create:
        return ParseCreate();
      case TokenKind::Drop:
        return ParseDrop();
      case TokenKind::Reindex:
        return ParseReindex();
      case TokenKind::Pragma:
        return ParsePragma();
      case TokenKind::Alter:
        return ParseAlter();
      case TokenKind::Insert:
      case TokenKind::Replace:
        return ParseInsert();
      case TokenKind::Update:
        return ParseUpdate();
      case TokenKind::Delete:
        return ParseDelete();
      case TokenKind::Begin:
        return ParseBegin();
      case TokenKind::Commit:
      case TokenKind::End:
        return ParseCommit();
      case TokenKind::Rollback:
        return ParseRollback();
      case TokenKind::Savepoint:
        return ParseSavepoint();
      case TokenKind::Release:
        return ParseRelease();
      case TokenKind::Attach:
        return ParseAttach();
      case TokenKind::Detach:
        return ParseDetach();
      case TokenKind::Vacuum:
        return ParseVacuum();
      default:
        if (IsUnsupportedStatementStart(token.kind)) {
          return std::unexpected(Unsupported(token));
        }
        return std::unexpected(Unexpected(token, ParseExpectation::SqlStatement));
    }
  }();
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  out = std::move(*parsed);
  return {};
}
SourceSpan Parser::StatementSpan(const Statement& statement) {
  return std::visit([](const auto& value) { return value.span; }, statement);
}

}  // namespace modern_sqlite::syntax_detail

namespace modern_sqlite {

[[nodiscard]] ParseResult ParseOneImpl(Utf8View source, ParseOptions options,
                                       SyntaxTree::RecycledStorage* recycled) {
  if (source.size_bytes() > options.maximum_source_bytes) {
    const SourceSpan span = syntax_detail::MakeSpan(ByteOffset{0}, ByteOffset{source.size_bytes()});
    return std::unexpected(ParseError{
        .code = ParseErrorCode::ResourceLimitExceeded,
        .span = span,
        .actual = TokenKind::EndOfInput,
        .expected = ParseExpectation::None,
        .next_offset = span.end(),
    });
  }
  return syntax_detail::Parser{source, options, recycled}.ParseOne();
}

ParseResult ParseOne(Utf8View source, ParseOptions options) {
  return ParseOneImpl(source, options, nullptr);
}

ParseResult ParseOneReusing(SyntaxTree::RecycledStorage& storage, Utf8View source,
                            ParseOptions options) {
  return ParseOneImpl(source, options, &storage);
}

}  // namespace modern_sqlite
