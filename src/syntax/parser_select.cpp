#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

std::expected<ResultColumn, ParseFailure> Parser::ParseResultColumn() {
  const bool wildcard = Peek().kind == TokenKind::Asterisk ||
                        (IsNameToken(Peek().kind, NameClass::Nm) &&
                         Peek(1).kind == TokenKind::Dot && Peek(2).kind == TokenKind::Asterisk);
  if (wildcard) {
    ExpressionResult expression = ParsePrefix(ExpressionOptions{.allow_wildcard = true}, 1U);
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    const SourceSpan span = expressions_[expression->value].span;
    return ResultColumn{
        .span = span,
        .expression = *expression,
        .alias = std::nullopt,
    };
  }

  ExpressionResult expression = ParseGeneralExpression();
  if (!expression.has_value()) {
    return std::unexpected(expression.error());
  }
  auto alias = ParseOptionalAlias();
  if (!alias.has_value()) {
    return std::unexpected(alias.error());
  }
  const SourceSpan expression_span = expressions_[expression->value].span;
  const ByteOffset end = alias->has_value() ? (*alias)->end() : expression_span.end();
  return ResultColumn{
      .span = MakeSpan(expression_span.begin(), end),
      .expression = *expression,
      .alias = *alias,
  };
}
std::expected<IndexHint, ParseFailure> Parser::ParseOptionalIndexHint() {
  if (Peek().kind == TokenKind::Not && Peek(1).kind == TokenKind::Indexed) {
    const Token not_tok = Consume();
    const Token idx_tok = Consume();
    return IndexHint{
        .kind = IndexHintKind::NotIndexed,
        .span = MakeSpan(not_tok.span.begin(), idx_tok.span.end()),
    };
  }
  if (Peek().kind == TokenKind::Indexed) {
    const Token idx_tok = Consume();
    auto by_tok = Expect(TokenKind::By, ParseExpectation::Name);
    if (!by_tok.has_value()) {
      return std::unexpected(by_tok.error());
    }
    auto index_name = ParseNameToken(NameClass::Nm);
    if (!index_name.has_value()) {
      return std::unexpected(index_name.error());
    }
    return IndexHint{
        .kind = IndexHintKind::IndexedBy,
        .span = MakeSpan(idx_tok.span.begin(), index_name->span.end()),
        .index_name = index_name->span,
    };
  }
  return IndexHint{};
}

std::expected<void, ParseFailure> Parser::ParseOptionalJoinConstraint(
    std::optional<ExpressionId>& on, std::optional<JoinUsingClause>& using_clause,
    ByteOffset& end) {
  if (ConsumeIf(TokenKind::On)) {
    auto condition = ParseGeneralExpression();
    if (!condition.has_value()) {
      return std::unexpected(condition.error());
    }
    on = *condition;
    end = expressions_[condition->value].span.end();
  } else if (Peek().kind == TokenKind::Using) {
    const Token keyword = Consume();
    auto left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left.has_value()) {
      return std::unexpected(left.error());
    }
    std::vector<SourceSpan> columns;
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      auto column = ParseNameToken(NameClass::Nm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (!ConsumeIf(TokenKind::Comma)) {
        break;
      }
    }
    auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    end = right->span.end();
    using_clause = JoinUsingClause{
        .span = MakeSpan(keyword.span.begin(), end),
        .columns = std::move(columns),
    };
  }
  return {};
}

std::expected<TableSource, ParseFailure> Parser::ParseTableSource() {
  QualifiedName name;
  std::optional<SelectQueryId> subquery;
  std::optional<SourceSpan> subquery_span;
  bool is_table_function = false;
  std::optional<SourceSpan> function_span;
  std::vector<ExpressionId> function_arguments;
  SourceSpan target_span;
  if (Peek().kind == TokenKind::LeftParenthesis) {
    const Token left = Peek();
    if (!IsQueryStart(Peek(1).kind)) {
      return std::unexpected(Unsupported(left));
    }
    if (1U >= RemainingParserDepth()) {
      return std::unexpected(ParserDepth(left));
    }
    static_cast<void>(Consume());
    ++query_recursion_depth_;
    auto query = ParseSelectQuery();
    --query_recursion_depth_;
    if (!query.has_value()) {
      return std::unexpected(query.error());
    }
    auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    subquery = id;
    subquery_span = MakeSpan(left.span.begin(), right->span.end());
    target_span = *subquery_span;
  } else {
    NameResult parsed_name = ParseQualifiedName(2U, NameClass::Nm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    if (ConsumeIf(TokenKind::LeftParenthesis)) {
      is_table_function = true;
      if (Peek().kind != TokenKind::RightParenthesis) {
        while (true) {
          if (function_arguments.size() >= options_.maximum_columns) {
            return std::unexpected(ResourceLimit(Peek()));
          }
          auto arg = ParseGeneralExpression();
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
      function_span = MakeSpan(parsed_name->span.begin(), right->span.end());
      target_span = *function_span;
    } else {
      target_span = parsed_name->span;
    }
    name = std::move(*parsed_name);
  }
  auto alias = ParseOptionalAlias();
  if (!alias.has_value()) {
    return std::unexpected(alias.error());
  }
  ByteOffset end = alias->has_value() ? (*alias)->end() : target_span.end();
  IndexHint index_hint{};
  if (!subquery.has_value() && !is_table_function) {
    auto parsed_hint = ParseOptionalIndexHint();
    if (!parsed_hint.has_value()) {
      return std::unexpected(parsed_hint.error());
    }
    index_hint = *parsed_hint;
    if (index_hint.kind != IndexHintKind::None) {
      end = index_hint.span.end();
    }
  }
  std::optional<ExpressionId> on;
  std::optional<JoinUsingClause> using_clause;
  if (auto jc = ParseOptionalJoinConstraint(on, using_clause, end); !jc.has_value()) {
    return std::unexpected(jc.error());
  }
  return TableSource{
      .span = MakeSpan(target_span.begin(), end),
      .name = std::move(name),
      .subquery = subquery,
      .subquery_span = subquery_span,
      .is_table_function = is_table_function,
      .function_span = function_span,
      .function_arguments = std::move(function_arguments),
      .alias = *alias,
      .index_hint = index_hint,
      .on = on,
      .using_clause = std::move(using_clause),
  };
}

std::expected<void, ParseFailure> Parser::ParseFromJoinList(std::vector<TableSource>& out,
                                                            std::size_t depth) {
  const auto is_join_continuation = [&]() noexcept -> bool {
    return Peek().kind == TokenKind::Comma || Peek().kind == TokenKind::Join ||
           (Peek().kind == TokenKind::JoinKeyword &&
            (EqualsAsciiCaseInsensitive(Text(Peek()), "cross") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "inner") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "left") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "right") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "full") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "natural")));
  };
  const auto parse_item = [&](SourceJoinKind join_kind, std::optional<SourceSpan> join_span,
                              bool natural) -> std::expected<void, ParseFailure> {
    if (Peek().kind == TokenKind::LeftParenthesis && !IsQueryStart(Peek(1).kind)) {
      const Token left = Peek();
      if (depth + 1U >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(left));
      }
      static_cast<void>(Consume());
      std::vector<TableSource> inner;
      if (auto parsed = ParseFromJoinList(inner, depth + 1U); !parsed.has_value()) {
        return parsed;
      }
      auto right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      auto alias = ParseOptionalAlias();
      if (!alias.has_value()) {
        return std::unexpected(alias.error());
      }
      const SourceSpan paren_span = MakeSpan(left.span.begin(), right->span.end());
      ByteOffset end = alias->has_value() ? (*alias)->end() : paren_span.end();
      std::optional<ExpressionId> on;
      std::optional<JoinUsingClause> using_clause;
      if (auto jc = ParseOptionalJoinConstraint(on, using_clause, end); !jc.has_value()) {
        return std::unexpected(jc.error());
      }
      if (inner.size() == 1U) {
        if (out.size() >= kMaximumSelectSources) {
          return std::unexpected(ResourceLimit(left));
        }
        TableSource single = std::move(inner.front());
        if (alias->has_value()) {
          single.alias = *alias;
        }
        if ((single.on.has_value() || single.using_clause.has_value()) &&
            (on.has_value() || using_clause.has_value())) {
          return std::unexpected(Unexpected(left, ParseExpectation::EndOfStatement));
        }
        if (on.has_value()) {
          single.on = on;
        }
        if (using_clause.has_value()) {
          single.using_clause = std::move(using_clause);
        }
        single.span = MakeSpan(paren_span.begin(), end);
        single.join = join_kind;
        single.join_span = join_span;
        single.natural = natural;
        out.push_back(std::move(single));
        return {};
      }
      if (out.empty() && !alias->has_value() && !on.has_value() && !using_clause.has_value()) {
        if (inner.size() > kMaximumSelectSources) {
          return std::unexpected(ResourceLimit(left));
        }
        for (TableSource& src : inner) {
          out.push_back(std::move(src));
        }
        return {};
      }
      if (out.size() >= kMaximumSelectSources) {
        return std::unexpected(ResourceLimit(left));
      }
      const SourceSpan inner_span = MakeSpan(inner.front().span.begin(), inner.back().span.end());
      auto wildcard =
          AppendExpression(inner_span, WildcardExpression{.asterisk = inner_span}, 1U, left);
      if (!wildcard.has_value()) {
        return std::unexpected(wildcard.error());
      }
      SelectStatement synthetic_query{
          .span = inner_span,
          .first =
              SelectCore{
                  .span = inner_span,
                  .quantifier = SelectQuantifier::Default,
                  .result_columns =
                      {
                          ResultColumn{
                              .span = inner_span,
                              .expression = *wildcard,
                          },
                      },
                  .from = std::move(inner),
              },
      };
      const SelectQueryId id{select_queries_.size()};
      select_queries_.push_back(std::move(synthetic_query));
      out.push_back(TableSource{
          .span = MakeSpan(paren_span.begin(), end),
          .subquery = id,
          .subquery_span = paren_span,
          .is_parenthesized_join = true,
          .alias = *alias,
          .join = join_kind,
          .join_span = join_span,
          .on = on,
          .natural = natural,
          .using_clause = std::move(using_clause),
      });
      return {};
    }
    if (out.size() >= kMaximumSelectSources) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto source = ParseTableSource();
    if (!source.has_value()) {
      return std::unexpected(source.error());
    }
    source->join = join_kind;
    source->join_span = join_span;
    source->natural = natural;
    if (out.empty() && out.capacity() < 4U && is_join_continuation()) {
      out.reserve(4U);
    }
    out.push_back(std::move(*source));
    return {};
  };

  if (auto first = parse_item(SourceJoinKind::First, std::nullopt, false); !first.has_value()) {
    return first;
  }
  while (is_join_continuation()) {
    if (out.size() == 1U && out.capacity() < 4U) {
      out.reserve(4U);
    }
    const Token operation = Consume();
    const bool natural = operation.kind == TokenKind::JoinKeyword &&
                         EqualsAsciiCaseInsensitive(Text(operation), "natural");
    Token modifier = operation;
    if (natural && Peek().kind == TokenKind::JoinKeyword) {
      modifier = Consume();
      if (!EqualsAsciiCaseInsensitive(Text(modifier), "cross") &&
          !EqualsAsciiCaseInsensitive(Text(modifier), "inner") &&
          !EqualsAsciiCaseInsensitive(Text(modifier), "left") &&
          !EqualsAsciiCaseInsensitive(Text(modifier), "right") &&
          !EqualsAsciiCaseInsensitive(Text(modifier), "full")) {
        return std::unexpected(Unsupported(modifier));
      }
    }
    const SourceJoinKind kind =
        operation.kind == TokenKind::Comma                    ? SourceJoinKind::Comma
        : operation.kind == TokenKind::Join                   ? SourceJoinKind::Inner
        : EqualsAsciiCaseInsensitive(Text(modifier), "left")  ? SourceJoinKind::Left
        : EqualsAsciiCaseInsensitive(Text(modifier), "right") ? SourceJoinKind::Right
        : EqualsAsciiCaseInsensitive(Text(modifier), "full")  ? SourceJoinKind::Full
        : EqualsAsciiCaseInsensitive(Text(modifier), "cross") ? SourceJoinKind::Cross
                                                              : SourceJoinKind::Inner;
    SourceSpan operator_span = operation.span;
    if (operation.kind == TokenKind::JoinKeyword) {
      if ((SourceJoinPreservesLeft(kind) || SourceJoinPreservesRight(kind)) &&
          Peek().kind == TokenKind::JoinKeyword &&
          EqualsAsciiCaseInsensitive(Text(Peek()), "outer")) {
        static_cast<void>(Consume());
      }
      auto join = Expect(TokenKind::Join, ParseExpectation::Name);
      if (!join.has_value()) {
        return std::unexpected(join.error());
      }
      operator_span = MakeSpan(operation.span.begin(), join->span.end());
    }
    if (auto next = parse_item(kind, operator_span, natural); !next.has_value()) {
      return next;
    }
  }
  return {};
}
std::expected<LimitClause, ParseFailure> Parser::ParseLimitClause() {
  const Token limit_keyword = Consume();
  ExpressionResult first = ParseGeneralExpression();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }

  LimitSyntax syntax = LimitSyntax::LimitOnly;
  ExpressionId limit = *first;
  std::optional<ExpressionId> offset;
  ByteOffset end = expressions_[first->value].span.end();
  if (ConsumeIf(TokenKind::Offset)) {
    ExpressionResult parsed_offset = ParseGeneralExpression();
    if (!parsed_offset.has_value()) {
      return std::unexpected(parsed_offset.error());
    }
    syntax = LimitSyntax::OffsetKeyword;
    offset = *parsed_offset;
    end = expressions_[parsed_offset->value].span.end();
  } else if (ConsumeIf(TokenKind::Comma)) {
    ExpressionResult parsed_limit = ParseGeneralExpression();
    if (!parsed_limit.has_value()) {
      return std::unexpected(parsed_limit.error());
    }
    syntax = LimitSyntax::Comma;
    offset = *first;
    limit = *parsed_limit;
    end = expressions_[parsed_limit->value].span.end();
  }
  return LimitClause{
      .span = MakeSpan(limit_keyword.span.begin(), end),
      .limit = limit,
      .offset = offset,
      .syntax = syntax,
  };
}
std::expected<NullOrder, ParseFailure> Parser::ParseNullOrder() {
  if (!ConsumeIf(TokenKind::Nulls)) {
    return NullOrder::Default;
  }
  if (ConsumeIf(TokenKind::First)) {
    return NullOrder::First;
  }
  if (ConsumeIf(TokenKind::Last)) {
    return NullOrder::Last;
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
}
std::expected<OrderingTerm, ParseFailure> Parser::ParseOrderingTerm(std::size_t recursion_depth) {
  const ByteOffset begin = Peek().span.begin();
  return FinishOrderingTerm(begin, ParseExpression(0, ExpressionOptions{}, recursion_depth));
}
std::expected<OrderingTerm, ParseFailure> Parser::FinishOrderingTerm(ByteOffset begin,
                                                                     ExpressionResult expression) {
  if (!expression.has_value()) {
    return std::unexpected(expression.error());
  }
  const SortOrder order = ParseSortOrder();
  auto null_order = ParseNullOrder();
  if (!null_order.has_value()) {
    return std::unexpected(null_order.error());
  }
  return OrderingTerm{
      .span = MakeSpan(begin, last_consumed_end_),
      .expression = *expression,
      .order = order,
      .null_order = *null_order,
  };
}
std::expected<std::vector<OrderingTerm>, ParseFailure> Parser::ParseOrderByClause(
    std::size_t recursion_depth) {
  static_cast<void>(Consume());
  TokenResult by = Expect(TokenKind::By, ParseExpectation::Expression);
  if (!by.has_value()) {
    return std::unexpected(by.error());
  }
  std::vector<OrderingTerm> terms;
  if (recycled_ != nullptr && recycled_->order_by_.capacity() != 0U) {
    terms = std::move(recycled_->order_by_);
    terms.clear();
  }
  do {
    if (terms.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto term = ParseOrderingTerm(recursion_depth);
    if (!term.has_value()) {
      return std::unexpected(term.error());
    }
    terms.push_back(*term);
  } while (ConsumeIf(TokenKind::Comma));
  return terms;
}
std::expected<std::vector<ExpressionId>, ParseFailure> Parser::ParseNonemptyExpressionList(
    std::size_t recursion_depth) {
  if (options_.maximum_columns == 0U) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  ExpressionResult first = ParseExpression(0, ExpressionOptions{}, recursion_depth);
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  std::vector<ExpressionId> expressions;
  if (recycled_ != nullptr && recycled_->expr_lists_count_ > 0U) {
    expressions = std::move(recycled_->expr_lists_[--recycled_->expr_lists_count_]);
    expressions.clear();
  }
  expressions.push_back(*first);
  while (ConsumeIf(TokenKind::Comma)) {
    if (expressions.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    ExpressionResult expression = ParseExpression(0, ExpressionOptions{}, recursion_depth);
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    expressions.push_back(*expression);
  }
  return expressions;
}
std::expected<std::vector<NamedWindowDefinition>, ParseFailure> Parser::ParseWindowClause() {
  static_cast<void>(Consume());
  std::vector<NamedWindowDefinition> windows;
  do {
    if (windows.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    TokenResult name = ParseNameToken(NameClass::Nm);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    TokenResult as_keyword = Expect(TokenKind::As, ParseExpectation::Expression);
    if (!as_keyword.has_value()) {
      return std::unexpected(as_keyword.error());
    }
    auto spec = ParseWindowSpecification(1U);
    if (!spec.has_value()) {
      return std::unexpected(spec.error());
    }
    windows.push_back(NamedWindowDefinition{
        .span = MakeSpan(name->span.begin(), spec->span.end()),
        .name = name->span,
        .specification = std::move(*spec),
    });
  } while (ConsumeIf(TokenKind::Comma));
  return windows;
}
QueryCoreResult Parser::ParseSimpleSelectCore() {
  const Token select_keyword = Consume();
  SelectQuantifier quantifier = SelectQuantifier::Default;
  if (ConsumeIf(TokenKind::Distinct)) {
    quantifier = SelectQuantifier::Distinct;
  } else if (ConsumeIf(TokenKind::All)) {
    quantifier = SelectQuantifier::All;
  }

  std::vector<ResultColumn> columns;
  if (recycled_ != nullptr && recycled_->result_columns_count_ > 0U) {
    columns = std::move(recycled_->result_columns_[--recycled_->result_columns_count_]);
    columns.clear();
  }
  if (columns.capacity() < 4U) {
    columns.reserve(4U);
  }
  if (options_.maximum_columns == 0) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  auto first_column = ParseResultColumn();
  if (!first_column.has_value()) {
    return std::unexpected(first_column.error());
  }
  columns.push_back(*first_column);
  while (ConsumeIf(TokenKind::Comma)) {
    if (columns.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto column = ParseResultColumn();
    if (!column.has_value()) {
      return std::unexpected(column.error());
    }
    columns.push_back(*column);
  }

  std::vector<TableSource> from;
  if (ConsumeIf(TokenKind::From)) {
    if (recycled_ != nullptr && recycled_->from_count_ > 0U) {
      from = std::move(recycled_->from_[--recycled_->from_count_]);
      from.clear();
    }
    if (auto parsed_from = ParseFromJoinList(from, 0U); !parsed_from.has_value()) {
      return std::unexpected(parsed_from.error());
    }
    if (Peek().kind == TokenKind::Join || Peek().kind == TokenKind::JoinKeyword ||
        Peek().kind == TokenKind::Indexed ||
        (Peek().kind == TokenKind::Not && Peek(1).kind == TokenKind::Indexed)) {
      return std::unexpected(Unsupported(Peek()));
    }
    if (Peek().kind == TokenKind::On || Peek().kind == TokenKind::Using) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::EndOfStatement));
    }
  }

  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::Where)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }

  std::vector<ExpressionId> group_by;
  if (ConsumeIf(TokenKind::Group)) {
    TokenResult by = Expect(TokenKind::By, ParseExpectation::Expression);
    if (!by.has_value()) {
      return std::unexpected(by.error());
    }
    auto expressions = ParseNonemptyExpressionList();
    if (!expressions.has_value()) {
      return std::unexpected(expressions.error());
    }
    group_by = std::move(*expressions);
  }

  std::optional<ExpressionId> having;
  if (ConsumeIf(TokenKind::Having)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    having = *expression;
  }

  std::vector<NamedWindowDefinition> windows;
  if (Peek().kind == TokenKind::Window) {
    auto parsed_windows = ParseWindowClause();
    if (!parsed_windows.has_value()) {
      return std::unexpected(parsed_windows.error());
    }
    windows = std::move(*parsed_windows);
  }

  const ByteOffset core_end = last_consumed_end_;
  std::vector<OrderingTerm> order_by;
  if (Peek().kind == TokenKind::Order) {
    auto parsed_order_by = ParseOrderByClause();
    if (!parsed_order_by.has_value()) {
      return std::unexpected(parsed_order_by.error());
    }
    order_by = std::move(*parsed_order_by);
  }

  std::optional<LimitClause> limit;
  if (Peek().kind == TokenKind::Limit) {
    auto parsed_limit = ParseLimitClause();
    if (!parsed_limit.has_value()) {
      return std::unexpected(parsed_limit.error());
    }
    limit = *parsed_limit;
  }

  return ParsedQueryCore{
      .core =
          SelectCore{
              .span = MakeSpan(select_keyword.span.begin(), core_end),
              .quantifier = quantifier,
              .result_columns = std::move(columns),
              .from = std::move(from),
              .where = where,
              .group_by = std::move(group_by),
              .having = having,
              .windows = std::move(windows),
          },
      .order_by = std::move(order_by),
      .limit = limit,
  };
}
std::expected<std::vector<ExpressionId>, ParseFailure> Parser::ParseValuesRow() {
  TokenResult left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
  if (!left.has_value()) {
    return std::unexpected(left.error());
  }
  if (options_.maximum_columns == 0U) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  ExpressionResult first = ParseGeneralExpression();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  std::vector<ExpressionId> row{*first};
  while (ConsumeIf(TokenKind::Comma)) {
    if (row.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    row.push_back(*expression);
  }
  TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
  if (!right.has_value()) {
    return std::unexpected(right.error());
  }
  return row;
}
QueryCoreResult Parser::ParseValuesCore() {
  const Token values_keyword = Consume();
  auto first = ParseValuesRow();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  std::vector<std::vector<ExpressionId>> rows;
  rows.push_back(std::move(*first));
  while (ConsumeIf(TokenKind::Comma)) {
    auto row = ParseValuesRow();
    if (!row.has_value()) {
      return std::unexpected(row.error());
    }
    rows.push_back(std::move(*row));
  }
  return ParsedQueryCore{
      .core =
          ValuesCore{
              .span = MakeSpan(values_keyword.span.begin(), last_consumed_end_),
              .rows = std::move(rows),
          },
  };
}
QueryCoreResult Parser::ParseQueryCore() {
  if (Peek().kind == TokenKind::Select) {
    return ParseSimpleSelectCore();
  }
  if (Peek().kind == TokenKind::Values) {
    return ParseValuesCore();
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
}
bool Parser::IsCompoundOperator(TokenKind kind) noexcept {
  return kind == TokenKind::Union || kind == TokenKind::Intersect || kind == TokenKind::Except;
}
CompoundOperatorResult Parser::ParseCompoundOperator() {
  const Token token = Consume();
  CompoundOperator operation = CompoundOperator::Union;
  ByteOffset end = token.span.end();
  if (token.kind == TokenKind::Union) {
    if (ConsumeIf(TokenKind::All)) {
      operation = CompoundOperator::UnionAll;
      end = last_consumed_end_;
    }
  } else if (token.kind == TokenKind::Intersect) {
    operation = CompoundOperator::Intersect;
  } else if (token.kind == TokenKind::Except) {
    operation = CompoundOperator::Except;
  } else {
    return std::unexpected(Unexpected(token, ParseExpectation::SqlStatement));
  }
  return ParsedCompoundOperator{
      .operation = operation,
      .span = MakeSpan(token.span.begin(), end),
  };
}
SourceSpan Parser::QueryCoreSpan(const QueryCore& core) {
  return std::visit([](const auto& value) { return value.span; }, core);
}
std::expected<WithClause, ParseFailure> Parser::ParseWithClause() {
  const Token with_keyword = Consume();
  const bool recursive = ConsumeIf(TokenKind::Recursive);
  std::vector<CommonTableExpression> expressions;
  if (recycled_ != nullptr && recycled_->ctes_.capacity() != 0U) {
    expressions = std::move(recycled_->ctes_);
    expressions.clear();
  }
  while (true) {
    if (expressions.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    TokenResult name = ParseNameToken(NameClass::Nm);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    std::vector<SourceSpan> columns;
    if (ConsumeIf(TokenKind::LeftParenthesis)) {
      while (true) {
        if (columns.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::Nm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        columns.push_back(column->span);
        if (!ConsumeIf(TokenKind::Comma)) {
          break;
        }
      }
      TokenResult right_cols =
          Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
      if (!right_cols.has_value()) {
        return std::unexpected(right_cols.error());
      }
    }
    TokenResult as_keyword = Expect(TokenKind::As, ParseExpectation::SqlStatement);
    if (!as_keyword.has_value()) {
      return std::unexpected(as_keyword.error());
    }
    CteMaterialization materialization = CteMaterialization::Default;
    if (ConsumeIf(TokenKind::Materialized)) {
      materialization = CteMaterialization::Materialized;
    } else if (ConsumeIf(TokenKind::Not)) {
      TokenResult mat = Expect(TokenKind::Materialized, ParseExpectation::SqlStatement);
      if (!mat.has_value()) {
        return std::unexpected(mat.error());
      }
      materialization = CteMaterialization::NotMaterialized;
    }
    TokenResult left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left.has_value()) {
      return std::unexpected(left.error());
    }
    if (1U >= RemainingParserDepth()) {
      return std::unexpected(ParserDepth(*left));
    }
    ++query_recursion_depth_;
    auto query = ParseSelectQuery();
    --query_recursion_depth_;
    if (!query.has_value()) {
      return std::unexpected(query.error());
    }
    TokenResult right = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    const SourceSpan query_span = MakeSpan(left->span.begin(), right->span.end());
    expressions.push_back(CommonTableExpression{
        .span = MakeSpan(name->span.begin(), right->span.end()),
        .name = name->span,
        .columns = std::move(columns),
        .materialization = materialization,
        .query = id,
        .query_span = query_span,
    });
    if (!ConsumeIf(TokenKind::Comma)) {
      break;
    }
  }
  return WithClause{
      .span = MakeSpan(with_keyword.span.begin(), last_consumed_end_),
      .recursive = recursive,
      .expressions = std::move(expressions),
  };
}
SelectQueryResult Parser::ParseWithSelectQuery() {
  auto parsed_with = ParseWithClause();
  if (!parsed_with.has_value()) {
    return std::unexpected(parsed_with.error());
  }
  return ParseSelectQueryWithClause(std::move(*parsed_with));
}
SelectQueryResult Parser::ParseSelectQueryWithClause(WithClause with_clause) {
  auto query = ParseSelectQuery(false);
  if (!query.has_value()) {
    return std::unexpected(query.error());
  }
  query->span = MakeSpan(with_clause.span.begin(), query->span.end());
  query->with_clause = std::move(with_clause);
  return query;
}
SelectQueryResult Parser::FinishSelectQuery(ParsedQueryCore first) {
  const ByteOffset begin = QueryCoreSpan(first.core).begin();
  std::vector<OrderingTerm> order_by = std::move(first.order_by);
  std::optional<LimitClause> limit = first.limit;
  QueryCore first_core = std::move(first.core);
  std::vector<CompoundTerm> compounds;

  while (IsCompoundOperator(Peek().kind)) {
    if (!order_by.empty() || limit.has_value()) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::EndOfStatement));
    }
    if (compounds.size() >= options_.maximum_compound_terms - 1U) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto operation = ParseCompoundOperator();
    if (!operation.has_value()) {
      return std::unexpected(operation.error());
    }
    QueryCoreResult core = ParseQueryCore();
    if (!core.has_value()) {
      return std::unexpected(core.error());
    }
    const SourceSpan core_span = QueryCoreSpan(core->core);
    compounds.push_back(CompoundTerm{
        .span = MakeSpan(operation->span.begin(), core_span.end()),
        .operation = operation->operation,
        .core = std::move(core->core),
    });
    order_by = std::move(core->order_by);
    limit = core->limit;
  }

  return SelectStatement{
      .span = MakeSpan(begin, last_consumed_end_),
      .first = std::move(first_core),
      .compounds = std::move(compounds),
      .order_by = std::move(order_by),
      .limit = limit,
  };
}
SelectQueryResult Parser::ParseSelectQuery(bool allow_with) {
  if (allow_with && Peek().kind == TokenKind::With) {
    return ParseWithSelectQuery();
  }
  if (options_.maximum_compound_terms == 0U) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  QueryCoreResult first = ParseQueryCore();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  return FinishSelectQuery(std::move(*first));
}
StatementResult Parser::ParseSelect(std::optional<WithClause> with_clause) {
  auto query = with_clause.has_value() ? ParseSelectQueryWithClause(std::move(*with_clause))
                                       : ParseSelectQuery();
  if (!query.has_value()) {
    return std::unexpected(query.error());
  }
  return Statement{std::move(*query)};
}

}  // namespace modern_sqlite::syntax_detail
