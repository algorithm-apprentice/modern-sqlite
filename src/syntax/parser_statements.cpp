#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

std::expected<ResultColumn, ParseError> Parser::ParseResultColumn() {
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
std::expected<IndexHint, ParseError> Parser::ParseOptionalIndexHint() {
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

std::expected<void, ParseError> Parser::ParseOptionalJoinConstraint(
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

std::expected<TableSource, ParseError> Parser::ParseTableSource() {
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

std::expected<void, ParseError> Parser::ParseFromJoinList(std::vector<TableSource>& out,
                                                          std::size_t depth) {
  const auto parse_item = [&](SourceJoinKind join_kind, std::optional<SourceSpan> join_span,
                              bool natural) -> std::expected<void, ParseError> {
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
    out.push_back(std::move(*source));
    return {};
  };

  if (auto first = parse_item(SourceJoinKind::First, std::nullopt, false); !first.has_value()) {
    return first;
  }
  while (Peek().kind == TokenKind::Comma || Peek().kind == TokenKind::Join ||
         (Peek().kind == TokenKind::JoinKeyword &&
          (EqualsAsciiCaseInsensitive(Text(Peek()), "cross") ||
           EqualsAsciiCaseInsensitive(Text(Peek()), "inner") ||
           EqualsAsciiCaseInsensitive(Text(Peek()), "left") ||
           EqualsAsciiCaseInsensitive(Text(Peek()), "right") ||
           EqualsAsciiCaseInsensitive(Text(Peek()), "full") ||
           EqualsAsciiCaseInsensitive(Text(Peek()), "natural")))) {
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
std::expected<LimitClause, ParseError> Parser::ParseLimitClause() {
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
std::expected<NullOrder, ParseError> Parser::ParseNullOrder() {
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
std::expected<OrderingTerm, ParseError> Parser::ParseOrderingTerm(std::size_t recursion_depth) {
  const ByteOffset begin = Peek().span.begin();
  return FinishOrderingTerm(begin, ParseExpression(0, ExpressionOptions{}, recursion_depth));
}
std::expected<OrderingTerm, ParseError> Parser::FinishOrderingTerm(ByteOffset begin,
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
std::expected<std::vector<OrderingTerm>, ParseError> Parser::ParseOrderByClause(
    std::size_t recursion_depth) {
  static_cast<void>(Consume());
  TokenResult by = Expect(TokenKind::By, ParseExpectation::Expression);
  if (!by.has_value()) {
    return std::unexpected(by.error());
  }
  std::vector<OrderingTerm> terms;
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
std::expected<std::vector<ExpressionId>, ParseError> Parser::ParseNonemptyExpressionList(
    std::size_t recursion_depth) {
  if (options_.maximum_columns == 0U) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  ExpressionResult first = ParseExpression(0, ExpressionOptions{}, recursion_depth);
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  std::vector<ExpressionId> expressions{*first};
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
std::expected<std::vector<NamedWindowDefinition>, ParseError> Parser::ParseWindowClause() {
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
std::expected<std::vector<ExpressionId>, ParseError> Parser::ParseValuesRow() {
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
std::expected<WithClause, ParseError> Parser::ParseWithClause() {
  const Token with_keyword = Consume();
  const bool recursive = ConsumeIf(TokenKind::Recursive);
  std::vector<CommonTableExpression> expressions;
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
ExpressionResult Parser::ParseSubquery(SubqueryKind kind, std::size_t recursion_depth) {
  const Token start = Consume();
  if (recursion_depth >= RemainingParserDepth()) {
    return std::unexpected(ParserDepth(start));
  }
  if (kind == SubqueryKind::Exists) {
    auto left = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left.has_value()) {
      return std::unexpected(left.error());
    }
  }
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
  const std::size_t depth =
      SelectExpressionHeight(*query, [this](ExpressionId id) { return Depth(id); }) + 1U;
  const SelectQueryId id{select_queries_.size()};
  select_queries_.push_back(std::move(*query));
  return AppendExpression(MakeSpan(start.span.begin(), right->span.end()),
                          SubqueryExpression{.query = id, .kind = kind}, depth, start);
}
std::size_t Parser::RemainingParserDepth() const noexcept {
  return kMaximumParserRecursionDepth - query_recursion_depth_;
}
std::expected<ConflictAction, ParseError> Parser::ParseOrConflict() {
  if (!ConsumeIf(TokenKind::Or)) {
    return ConflictAction::Default;
  }
  const Token action = Peek();
  ConflictAction result = ConflictAction::Default;
  switch (action.kind) {
    case TokenKind::Rollback:
      result = ConflictAction::Rollback;
      break;
    case TokenKind::Abort:
      result = ConflictAction::Abort;
      break;
    case TokenKind::Fail:
      result = ConflictAction::Fail;
      break;
    case TokenKind::Ignore:
      result = ConflictAction::Ignore;
      break;
    case TokenKind::Replace:
      result = ConflictAction::Replace;
      break;
    default:
      return std::unexpected(Unexpected(action, ParseExpectation::Constraint));
  }
  static_cast<void>(Consume());
  return result;
}
std::expected<std::vector<UpsertClause>, ParseError> Parser::ParseUpsertClauses() {
  std::vector<UpsertClause> upserts;
  while (Peek().kind == TokenKind::On && Peek(1).kind == TokenKind::Conflict) {
    const Token on_kw = Consume();
    static_cast<void>(Consume());  // CONFLICT
    std::vector<IndexedTerm> conflict_target;
    std::optional<ExpressionId> target_where;
    if (ConsumeIf(TokenKind::LeftParenthesis)) {
      auto terms = ParseIndexedTerms();
      if (!terms.has_value()) {
        return std::unexpected(terms.error());
      }
      conflict_target = std::move(*terms);
      TokenResult rp =
          Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
      if (!rp.has_value()) {
        return std::unexpected(rp.error());
      }
      if (ConsumeIf(TokenKind::Where)) {
        ExpressionResult pred = ParseGeneralExpression();
        if (!pred.has_value()) {
          return std::unexpected(pred.error());
        }
        target_where = *pred;
      }
    }
    TokenResult do_kw = Expect(TokenKind::Do, ParseExpectation::SqlStatement);
    if (!do_kw.has_value()) {
      return std::unexpected(do_kw.error());
    }
    bool is_do_update = false;
    std::vector<UpdateAssignment> assignments;
    std::optional<ExpressionId> update_where;
    if (ConsumeIf(TokenKind::Nothing)) {
      is_do_update = false;
    } else if (ConsumeIf(TokenKind::Update)) {
      is_do_update = true;
      TokenResult set_kw = Expect(TokenKind::Set, ParseExpectation::SqlStatement);
      if (!set_kw.has_value()) {
        return std::unexpected(set_kw.error());
      }
      auto parsed_assignments = ParseUpdateAssignmentList();
      if (!parsed_assignments.has_value()) {
        return std::unexpected(parsed_assignments.error());
      }
      assignments = std::move(*parsed_assignments);
      if (ConsumeIf(TokenKind::Where)) {
        ExpressionResult pred = ParseGeneralExpression();
        if (!pred.has_value()) {
          return std::unexpected(pred.error());
        }
        update_where = *pred;
      }
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::SqlStatement));
    }
    const bool is_catch_all = conflict_target.empty();
    upserts.push_back(UpsertClause{
        .span = MakeSpan(on_kw.span.begin(), last_consumed_end_),
        .conflict_target = std::move(conflict_target),
        .target_where = target_where,
        .is_do_update = is_do_update,
        .update_assignments = std::move(assignments),
        .update_where = update_where,
    });
    if (is_catch_all) {
      break;
    }
  }
  return upserts;
}

std::expected<std::vector<ResultColumn>, ParseError> Parser::ParseReturningClause() {
  std::vector<ResultColumn> returning;
  if (!ConsumeIf(TokenKind::Returning)) {
    return returning;
  }
  while (true) {
    if (returning.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto col = ParseResultColumn();
    if (!col.has_value()) {
      return std::unexpected(col.error());
    }
    returning.push_back(*col);
    if (!ConsumeIf(TokenKind::Comma)) {
      break;
    }
  }
  return returning;
}

StatementResult Parser::ParseInsert(std::optional<WithClause> with_clause) {
  const Token insert_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : insert_keyword.span.begin();
  ConflictAction conflict = ConflictAction::Default;
  if (insert_keyword.kind == TokenKind::Replace) {
    conflict = ConflictAction::Replace;
  } else {
    auto parsed_conflict = ParseOrConflict();
    if (!parsed_conflict.has_value()) {
      return std::unexpected(parsed_conflict.error());
    }
    conflict = *parsed_conflict;
  }
  TokenResult into = Expect(TokenKind::Into, ParseExpectation::SqlStatement);
  if (!into.has_value()) {
    return std::unexpected(into.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::Nm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  std::optional<SourceSpan> alias;
  if (ConsumeIf(TokenKind::As)) {
    TokenResult parsed_alias = ParseNameToken(NameClass::Nm);
    if (!parsed_alias.has_value()) {
      return std::unexpected(parsed_alias.error());
    }
    alias = parsed_alias->span;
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
    TokenResult right =
        Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
  }

  InsertSource source;
  if (Peek().kind == TokenKind::Default) {
    const Token default_keyword = Consume();
    TokenResult values_keyword = Expect(TokenKind::Values, ParseExpectation::SqlStatement);
    if (!values_keyword.has_value()) {
      return std::unexpected(values_keyword.error());
    }
    source = InsertDefaultValuesSource{
        .span = MakeSpan(default_keyword.span.begin(), values_keyword->span.end()),
    };
  } else if (Peek().kind == TokenKind::Select || Peek().kind == TokenKind::With) {
    if (1U >= RemainingParserDepth()) {
      return std::unexpected(ParserDepth(Peek()));
    }
    ++query_recursion_depth_;
    auto query = ParseSelectQuery(true);
    --query_recursion_depth_;
    if (!query.has_value()) {
      return std::unexpected(query.error());
    }
    const SourceSpan query_span = query->span;
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    source = InsertSelectSource{
        .span = query_span,
        .query = id,
    };
  } else {
    TokenResult values_keyword = Expect(TokenKind::Values, ParseExpectation::SqlStatement);
    if (!values_keyword.has_value()) {
      return std::unexpected(values_keyword.error());
    }
    auto first_row = ParseValuesRow();
    if (!first_row.has_value()) {
      return std::unexpected(first_row.error());
    }
    if (Peek().kind != TokenKind::Comma && !IsCompoundOperator(Peek().kind)) {
      source = InsertValuesSource{
          .span = MakeSpan(values_keyword->span.begin(), last_consumed_end_),
          .values = std::move(*first_row),
      };
    } else {
      if (options_.maximum_compound_terms == 0U) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      if (1U >= RemainingParserDepth()) {
        return std::unexpected(ParserDepth(Peek()));
      }
      std::vector<std::vector<ExpressionId>> rows;
      rows.push_back(std::move(*first_row));
      while (ConsumeIf(TokenKind::Comma)) {
        auto row = ParseValuesRow();
        if (!row.has_value()) {
          return std::unexpected(row.error());
        }
        rows.push_back(std::move(*row));
      }
      ParsedQueryCore values_core{
          .core =
              ValuesCore{
                  .span = MakeSpan(values_keyword->span.begin(), last_consumed_end_),
                  .rows = std::move(rows),
              },
      };
      ++query_recursion_depth_;
      auto query = FinishSelectQuery(std::move(values_core));
      --query_recursion_depth_;
      if (!query.has_value()) {
        return std::unexpected(query.error());
      }
      const SourceSpan query_span = query->span;
      const SelectQueryId id{select_queries_.size()};
      select_queries_.push_back(std::move(*query));
      source = InsertSelectSource{
          .span = query_span,
          .query = id,
      };
    }
  }

  std::vector<UpsertClause> upserts;
  if (!std::holds_alternative<InsertDefaultValuesSource>(source)) {
    auto parsed_upserts = ParseUpsertClauses();
    if (!parsed_upserts.has_value()) {
      return std::unexpected(parsed_upserts.error());
    }
    upserts = std::move(*parsed_upserts);
  }
  auto returning = ParseReturningClause();
  if (!returning.has_value()) {
    return std::unexpected(returning.error());
  }
  return Statement{InsertStatement{
      .span = MakeSpan(statement_begin, last_consumed_end_),
      .conflict = conflict,
      .table = std::move(*table),
      .alias = alias,
      .columns = std::move(columns),
      .source = std::move(source),
      .with_clause = std::move(with_clause),
      .upserts = std::move(upserts),
      .returning = std::move(*returning),
  }};
}
std::expected<std::vector<UpdateAssignment>, ParseError> Parser::ParseUpdateAssignmentList() {
  std::vector<UpdateAssignment> assignments;
  std::size_t total_columns = 0U;
  while (true) {
    if (total_columns >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    const ByteOffset assign_begin = Peek().span.begin();
    SourceSpan first_column{};
    std::vector<SourceSpan> column_list;
    if (ConsumeIf(TokenKind::LeftParenthesis)) {
      while (true) {
        if (total_columns >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult col = ParseNameToken(NameClass::Nm);
        if (!col.has_value()) {
          return std::unexpected(col.error());
        }
        column_list.push_back(col->span);
        ++total_columns;
        if (!ConsumeIf(TokenKind::Comma)) {
          break;
        }
      }
      TokenResult right =
          Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      first_column = column_list.front();
    } else {
      TokenResult column = ParseNameToken(NameClass::Nm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      first_column = column->span;
      ++total_columns;
    }

    TokenResult equal = Expect(TokenKind::Equality, ParseExpectation::Expression);
    if (!equal.has_value()) {
      return std::unexpected(equal.error());
    }

    ExpressionId expression{};
    std::vector<ExpressionId> tuple_expressions;
    ByteOffset assign_end{};
    if (!column_list.empty() && Peek().kind == TokenKind::LeftParenthesis &&
        !IsQueryStart(Peek(1).kind)) {
      std::vector<Token> left_parens;
      while (Peek().kind == TokenKind::LeftParenthesis && !IsQueryStart(Peek(1).kind)) {
        if (left_parens.size() + 1U >= RemainingParserDepth()) {
          return std::unexpected(ParserDepth(Peek()));
        }
        left_parens.push_back(Consume());
      }
      ExpressionResult cur = ParseExpression(0, ExpressionOptions{}, left_parens.size());
      if (!cur.has_value()) {
        return std::unexpected(cur.error());
      }
      bool parsed_tuple = false;
      for (std::size_t level = left_parens.size(); level > 0U; --level) {
        if (ConsumeIf(TokenKind::Comma)) {
          tuple_expressions.push_back(*cur);
          while (true) {
            if (tuple_expressions.size() >= options_.maximum_columns) {
              return std::unexpected(ResourceLimit(Peek()));
            }
            ExpressionResult next_expr = ParseExpression(0, ExpressionOptions{}, level);
            if (!next_expr.has_value()) {
              return std::unexpected(next_expr.error());
            }
            tuple_expressions.push_back(*next_expr);
            if (!ConsumeIf(TokenKind::Comma)) {
              break;
            }
          }
          for (std::size_t close_i = 0U; close_i < level; ++close_i) {
            TokenResult right_paren =
                Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
            if (!right_paren.has_value()) {
              return std::unexpected(right_paren.error());
            }
            assign_end = right_paren->span.end();
          }
          expression = tuple_expressions.front();
          parsed_tuple = true;
          break;
        }
        TokenResult right_paren =
            Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
        if (!right_paren.has_value()) {
          return std::unexpected(right_paren.error());
        }
        const Token& lp = left_parens[level - 1U];
        const ExpressionResult paren =
            AppendExpression(MakeSpan(lp.span.begin(), right_paren->span.end()),
                             ParenthesizedExpression{.inner = *cur}, Depth(*cur), lp);
        cur = ParseExpressionTail(0, paren, level - 1U);
        if (!cur.has_value()) {
          return std::unexpected(cur.error());
        }
      }
      if (!parsed_tuple) {
        expression = *cur;
        assign_end = expressions_[expression.value].span.end();
      }
    } else {
      ExpressionResult rhs = ParseGeneralExpression();
      if (!rhs.has_value()) {
        return std::unexpected(rhs.error());
      }
      expression = *rhs;
      assign_end = expressions_[expression.value].span.end();
    }

    assignments.push_back(UpdateAssignment{
        .span = MakeSpan(assign_begin, assign_end),
        .column = first_column,
        .columns = std::move(column_list),
        .expression = expression,
        .tuple_expressions = std::move(tuple_expressions),
    });
    if (!ConsumeIf(TokenKind::Comma)) {
      break;
    }
  }
  return assignments;
}

StatementResult Parser::ParseUpdate(std::optional<WithClause> with_clause) {
  const Token update_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : update_keyword.span.begin();
  auto conflict = ParseOrConflict();
  if (!conflict.has_value()) {
    return std::unexpected(conflict.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::Nm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  std::optional<SourceSpan> alias;
  if (ConsumeIf(TokenKind::As)) {
    TokenResult parsed_alias = ParseNameToken(NameClass::Nm);
    if (!parsed_alias.has_value()) {
      return std::unexpected(parsed_alias.error());
    }
    alias = parsed_alias->span;
  }
  auto index_hint = ParseOptionalIndexHint();
  if (!index_hint.has_value()) {
    return std::unexpected(index_hint.error());
  }
  TokenResult set_keyword = Expect(TokenKind::Set, ParseExpectation::SqlStatement);
  if (!set_keyword.has_value()) {
    return std::unexpected(set_keyword.error());
  }

  auto assignments = ParseUpdateAssignmentList();
  if (!assignments.has_value()) {
    return std::unexpected(assignments.error());
  }

  std::vector<TableSource> from;
  std::optional<SourceSpan> from_span;
  if (ConsumeIf(TokenKind::From)) {
    const ByteOffset from_begin = Peek().span.begin();
    if (auto parsed_from = ParseFromJoinList(from); !parsed_from.has_value()) {
      return std::unexpected(parsed_from.error());
    }
    from_span = MakeSpan(from_begin, last_consumed_end_);
  }

  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::Where)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }
  if (Peek().kind == TokenKind::Order || Peek().kind == TokenKind::Limit) {
    return std::unexpected(Unsupported(Peek()));
  }
  auto returning = ParseReturningClause();
  if (!returning.has_value()) {
    return std::unexpected(returning.error());
  }
  return Statement{UpdateStatement{
      .span = MakeSpan(statement_begin, last_consumed_end_),
      .conflict = *conflict,
      .table = std::move(*table),
      .alias = alias,
      .index_hint = *index_hint,
      .assignments = std::move(*assignments),
      .from = std::move(from),
      .from_span = from_span,
      .where = where,
      .with_clause = std::move(with_clause),
      .returning = std::move(*returning),
  }};
}
StatementResult Parser::ParseDelete(std::optional<WithClause> with_clause) {
  const Token delete_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : delete_keyword.span.begin();
  TokenResult from = Expect(TokenKind::From, ParseExpectation::SqlStatement);
  if (!from.has_value()) {
    return std::unexpected(from.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::Nm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  std::optional<SourceSpan> alias;
  if (ConsumeIf(TokenKind::As)) {
    TokenResult parsed_alias = ParseNameToken(NameClass::Nm);
    if (!parsed_alias.has_value()) {
      return std::unexpected(parsed_alias.error());
    }
    alias = parsed_alias->span;
  }
  auto index_hint = ParseOptionalIndexHint();
  if (!index_hint.has_value()) {
    return std::unexpected(index_hint.error());
  }
  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::Where)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }
  if (Peek().kind == TokenKind::Order || Peek().kind == TokenKind::Limit) {
    return std::unexpected(Unsupported(Peek()));
  }
  auto returning = ParseReturningClause();
  if (!returning.has_value()) {
    return std::unexpected(returning.error());
  }
  return Statement{DeleteStatement{
      .span = MakeSpan(statement_begin, last_consumed_end_),
      .table = std::move(*table),
      .alias = alias,
      .index_hint = *index_hint,
      .where = where,
      .with_clause = std::move(with_clause),
      .returning = std::move(*returning),
  }};
}
StatementResult Parser::ParseBegin() {
  const Token begin_keyword = Consume();
  BeginTransactionMode mode = BeginTransactionMode::Deferred;
  if (ConsumeIf(TokenKind::Deferred)) {
    mode = BeginTransactionMode::Deferred;
  } else if (ConsumeIf(TokenKind::Immediate)) {
    mode = BeginTransactionMode::Immediate;
  } else if (ConsumeIf(TokenKind::Exclusive)) {
    mode = BeginTransactionMode::Exclusive;
  } else if (Peek().kind == TokenKind::Identifier &&
             EqualsAsciiCaseInsensitive(Text(Peek()), "concurrent")) {
    static_cast<void>(Consume());
    mode = BeginTransactionMode::Concurrent;
  }
  const bool transaction_keyword = ConsumeIf(TokenKind::Transaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::Nm)) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{BeginTransactionStatement{
      .span = MakeSpan(begin_keyword.span.begin(), last_consumed_end_),
      .mode = mode,
      .transaction_keyword = transaction_keyword,
  }};
}
StatementResult Parser::ParseCommit() {
  const Token keyword = Consume();
  const bool transaction_keyword = ConsumeIf(TokenKind::Transaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::Nm)) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{CommitTransactionStatement{
      .span = MakeSpan(keyword.span.begin(), last_consumed_end_),
      .syntax = keyword.kind == TokenKind::End ? CommitTransactionSyntax::End
                                               : CommitTransactionSyntax::Commit,
      .transaction_keyword = transaction_keyword,
  }};
}
StatementResult Parser::ParseRollback() {
  const Token rollback_keyword = Consume();
  const bool transaction_keyword = ConsumeIf(TokenKind::Transaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::Nm)) {
    return std::unexpected(Unsupported(Peek()));
  }
  if (!ConsumeIf(TokenKind::To)) {
    return Statement{RollbackTransactionStatement{
        .span = MakeSpan(rollback_keyword.span.begin(), last_consumed_end_),
        .transaction_keyword = transaction_keyword,
    }};
  }
  const bool savepoint_keyword = ConsumeIf(TokenKind::Savepoint);
  TokenResult name = ParseNameToken(NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::Dot) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{RollbackToSavepointStatement{
      .span = MakeSpan(rollback_keyword.span.begin(), last_consumed_end_),
      .name = name->span,
      .transaction_keyword = transaction_keyword,
      .savepoint_keyword = savepoint_keyword,
  }};
}
StatementResult Parser::ParseSavepoint() {
  const Token savepoint_keyword = Consume();
  TokenResult name = ParseNameToken(NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::Dot) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{SavepointStatement{
      .span = MakeSpan(savepoint_keyword.span.begin(), last_consumed_end_),
      .name = name->span,
  }};
}
StatementResult Parser::ParseRelease() {
  const Token release_keyword = Consume();
  const bool savepoint_keyword = ConsumeIf(TokenKind::Savepoint);
  TokenResult name = ParseNameToken(NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::Dot) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{ReleaseSavepointStatement{
      .span = MakeSpan(release_keyword.span.begin(), last_consumed_end_),
      .name = name->span,
      .savepoint_keyword = savepoint_keyword,
  }};
}
std::expected<bool, ParseError> Parser::ParseIfNotExists() {
  if (!ConsumeIf(TokenKind::If)) {
    return false;
  }
  TokenResult not_keyword = Expect(TokenKind::Not, ParseExpectation::SqlStatement);
  if (!not_keyword.has_value()) {
    return std::unexpected(not_keyword.error());
  }
  TokenResult exists = Expect(TokenKind::Exists, ParseExpectation::SqlStatement);
  if (!exists.has_value()) {
    return std::unexpected(exists.error());
  }
  return true;
}
std::expected<ConflictAction, ParseError> Parser::ParseConflictClause() {
  if (!ConsumeIf(TokenKind::On)) {
    return ConflictAction::Default;
  }
  TokenResult conflict = Expect(TokenKind::Conflict, ParseExpectation::Constraint);
  if (!conflict.has_value()) {
    return std::unexpected(conflict.error());
  }
  const Token action = Peek();
  ConflictAction result = ConflictAction::Default;
  switch (action.kind) {
    case TokenKind::Rollback:
      result = ConflictAction::Rollback;
      break;
    case TokenKind::Abort:
      result = ConflictAction::Abort;
      break;
    case TokenKind::Fail:
      result = ConflictAction::Fail;
      break;
    case TokenKind::Ignore:
      result = ConflictAction::Ignore;
      break;
    case TokenKind::Replace:
      result = ConflictAction::Replace;
      break;
    default:
      return std::unexpected(Unexpected(action, ParseExpectation::Constraint));
  }
  static_cast<void>(Consume());
  return result;
}
SortOrder Parser::ParseSortOrder() noexcept {
  if (ConsumeIf(TokenKind::Asc)) {
    return SortOrder::Ascending;
  }
  if (ConsumeIf(TokenKind::Desc)) {
    return SortOrder::Descending;
  }
  return SortOrder::Default;
}
bool Parser::IsTypeNumber(TokenKind kind) const noexcept {
  return kind == TokenKind::Integer || kind == TokenKind::Float;
}
std::expected<ByteOffset, ParseError> Parser::ParseSignedTypeNumber() {
  static_cast<void>(ConsumeIf(TokenKind::Plus) || ConsumeIf(TokenKind::Minus));
  const Token number = Peek();
  if (!IsTypeNumber(number.kind)) {
    return std::unexpected(Unexpected(number, ParseExpectation::Expression));
  }
  return Consume().span.end();
}
std::expected<std::optional<SourceSpan>, ParseError> Parser::ParseTypeName(bool stop_at_generated) {
  const auto at_generated_constraint = [&]() noexcept {
    return stop_at_generated && Peek().kind == TokenKind::Generated &&
           Peek(1).kind == TokenKind::Always && Peek(2).kind == TokenKind::As;
  };
  if (at_generated_constraint() || !IsNameToken(Peek().kind, NameClass::Ids)) {
    return std::optional<SourceSpan>{};
  }
  const Token first = Consume();
  ByteOffset end = first.span.end();
  while (!at_generated_constraint() && IsNameToken(Peek().kind, NameClass::Ids)) {
    end = Consume().span.end();
  }
  if (ConsumeIf(TokenKind::LeftParenthesis)) {
    auto first_number = ParseSignedTypeNumber();
    if (!first_number.has_value()) {
      return std::unexpected(first_number.error());
    }
    if (ConsumeIf(TokenKind::Comma)) {
      auto second_number = ParseSignedTypeNumber();
      if (!second_number.has_value()) {
        return std::unexpected(second_number.error());
      }
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    end = right_parenthesis->span.end();
  }
  return std::optional<SourceSpan>{
      MakeSpan(first.span.begin(), end),
  };
}
bool Parser::IsDefaultTerm(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::Null:
    case TokenKind::Integer:
    case TokenKind::Float:
    case TokenKind::String:
    case TokenKind::Blob:
    case TokenKind::QuotedNumber:
    case TokenKind::CurrentTimeKeyword:
      return true;
    default:
      return false;
  }
}
ExpressionResult Parser::ParseDefaultValue() {
  const Token token = Peek();
  if (token.kind == TokenKind::LeftParenthesis) {
    return ParseParenthesized(1U);
  }
  if (token.kind == TokenKind::Plus || token.kind == TokenKind::Minus) {
    const Token operation = Consume();
    if (!IsDefaultTerm(Peek().kind)) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::Expression));
    }
    ExpressionResult term = ParseLiteral();
    if (!term.has_value()) {
      return std::unexpected(term.error());
    }
    const UnaryOperator unary =
        operation.kind == TokenKind::Plus ? UnaryOperator::Positive : UnaryOperator::Negative;
    return AppendExpression(MakeSpan(operation.span.begin(), expressions_[term->value].span.end()),
                            UnaryExpression{
                                .op = unary,
                                .operator_span = operation.span,
                                .operand = *term,
                            },
                            Depth(*term) + 1U, operation);
  }
  if (IsDefaultTerm(token.kind)) {
    return ParseLiteral();
  }
  if (IsNameToken(token.kind, NameClass::Id)) {
    static_cast<void>(Consume());
    LiteralKind kind = LiteralKind::String;
    if (token.kind == TokenKind::Identifier && EqualsAsciiCaseInsensitive(Text(token), "true")) {
      kind = LiteralKind::True;
    } else if (token.kind == TokenKind::Identifier &&
               EqualsAsciiCaseInsensitive(Text(token), "false")) {
      kind = LiteralKind::False;
    }
    return AppendExpression(token.span,
                            LiteralExpression{
                                .kind = kind,
                                .token = token.span,
                            },
                            1U, token);
  }
  return std::unexpected(Unexpected(token, ParseExpectation::Expression));
}
bool Parser::IsColumnConstraintStart(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::Constraint:
    case TokenKind::Null:
    case TokenKind::Not:
    case TokenKind::Primary:
    case TokenKind::Unique:
    case TokenKind::Check:
    case TokenKind::Default:
    case TokenKind::Collate:
    case TokenKind::References:
    case TokenKind::Generated:
    case TokenKind::As:
    case TokenKind::Foreign:
    case TokenKind::Deferrable:
      return true;
    default:
      return false;
  }
}
std::expected<ForeignKeyAction, ParseError> Parser::ParseForeignKeyAction() {
  const Token first = Peek();
  if (first.kind == TokenKind::Set) {
    static_cast<void>(Consume());
    if (ConsumeIf(TokenKind::Null)) {
      return ForeignKeyAction::SetNull;
    }
    if (ConsumeIf(TokenKind::Default)) {
      return ForeignKeyAction::SetDefault;
    }
    return std::unexpected(Unexpected(Peek(), ParseExpectation::Constraint));
  }
  if (first.kind == TokenKind::Cascade) {
    static_cast<void>(Consume());
    return ForeignKeyAction::Cascade;
  }
  if (first.kind == TokenKind::Restrict) {
    static_cast<void>(Consume());
    return ForeignKeyAction::Restrict;
  }
  if (first.kind == TokenKind::No) {
    static_cast<void>(Consume());
    TokenResult action = Expect(TokenKind::Action, ParseExpectation::Constraint);
    if (!action.has_value()) {
      return std::unexpected(action.error());
    }
    return ForeignKeyAction::NoAction;
  }
  return std::unexpected(Unexpected(first, ParseExpectation::Constraint));
}

std::expected<ForeignKeyDeferrable, ParseError> Parser::ParseDeferrableSubclause() {
  const bool negated = ConsumeIf(TokenKind::Not);
  TokenResult deferrable = Expect(TokenKind::Deferrable, ParseExpectation::Constraint);
  if (!deferrable.has_value()) {
    return std::unexpected(deferrable.error());
  }
  bool initially_deferred = false;
  if (ConsumeIf(TokenKind::Initially)) {
    if (ConsumeIf(TokenKind::Deferred)) {
      initially_deferred = true;
    } else if (ConsumeIf(TokenKind::Immediate)) {
      initially_deferred = false;
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::Constraint));
    }
  }
  if (negated) {
    return ForeignKeyDeferrable::None;
  }
  return initially_deferred ? ForeignKeyDeferrable::DeferrableInitiallyDeferred
                            : ForeignKeyDeferrable::DeferrableInitiallyImmediate;
}

std::expected<ForeignKeyClause, ParseError> Parser::ParseForeignKeyClause() {
  TokenResult ref_keyword = Expect(TokenKind::References, ParseExpectation::Constraint);
  if (!ref_keyword.has_value()) {
    return std::unexpected(ref_keyword.error());
  }
  TokenResult parent_table = ParseNameToken(NameClass::Nm);
  if (!parent_table.has_value()) {
    return std::unexpected(parent_table.error());
  }
  std::vector<SourceSpan> parent_columns;
  if (ConsumeIf(TokenKind::LeftParenthesis)) {
    while (true) {
      if (parent_columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult col = ParseNameToken(NameClass::Nm);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      parent_columns.push_back(col->span);
      if (!ConsumeIf(TokenKind::Comma)) {
        break;
      }
    }
    TokenResult rp = Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!rp.has_value()) {
      return std::unexpected(rp.error());
    }
  }
  ForeignKeyAction on_delete = ForeignKeyAction::NoAction;
  ForeignKeyAction on_update = ForeignKeyAction::NoAction;
  while (true) {
    if (ConsumeIf(TokenKind::On)) {
      if (ConsumeIf(TokenKind::Delete)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
        on_delete = *act;
      } else if (ConsumeIf(TokenKind::Update)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
        on_update = *act;
      } else if (ConsumeIf(TokenKind::Insert)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
      } else {
        return std::unexpected(Unexpected(Peek(), ParseExpectation::Constraint));
      }
    } else if (ConsumeIf(TokenKind::Match)) {
      TokenResult match_name = ParseNameToken(NameClass::Nm);
      if (!match_name.has_value()) {
        return std::unexpected(match_name.error());
      }
    } else {
      break;
    }
  }
  ForeignKeyDeferrable deferrable = ForeignKeyDeferrable::None;
  if (Peek().kind == TokenKind::Deferrable ||
      (Peek().kind == TokenKind::Not && Peek(1).kind == TokenKind::Deferrable)) {
    auto parsed_def = ParseDeferrableSubclause();
    if (!parsed_def.has_value()) {
      return std::unexpected(parsed_def.error());
    }
    deferrable = *parsed_def;
  }
  return ForeignKeyClause{
      .span = MakeSpan(ref_keyword->span.begin(), last_consumed_end_),
      .parent_table = parent_table->span,
      .parent_columns = std::move(parent_columns),
      .on_delete = on_delete,
      .on_update = on_update,
      .deferrable = deferrable,
  };
}

std::expected<ColumnConstraint, ParseError> Parser::ParseColumnConstraint() {
  const Token first = Peek();
  std::optional<SourceSpan> name;
  if (ConsumeIf(TokenKind::Constraint)) {
    TokenResult parsed_name = ParseNameToken(NameClass::Nm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    name = parsed_name->span;
  }
  const Token constraint = Peek();
  ColumnConstraintPayload payload;

  if (constraint.kind == TokenKind::Foreign) {
    return std::unexpected(Unsupported(constraint));
  }

  if (constraint.kind == TokenKind::Generated || constraint.kind == TokenKind::As) {
    if (constraint.kind == TokenKind::Generated) {
      static_cast<void>(Consume());
      TokenResult always_kw = Expect(TokenKind::Always, ParseExpectation::Constraint);
      if (!always_kw.has_value()) {
        return std::unexpected(always_kw.error());
      }
      TokenResult as_kw = Expect(TokenKind::As, ParseExpectation::Constraint);
      if (!as_kw.has_value()) {
        return std::unexpected(as_kw.error());
      }
    } else {
      static_cast<void>(Consume());
    }
    TokenResult lp = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!lp.has_value()) {
      return std::unexpected(lp.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult rp = Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!rp.has_value()) {
      return std::unexpected(rp.error());
    }
    GeneratedColumnStorage storage = GeneratedColumnStorage::Virtual;
    if (ConsumeIf(TokenKind::Virtual)) {
      storage = GeneratedColumnStorage::Virtual;
    } else if (Peek().kind == TokenKind::Identifier) {
      const Token storage_tok = Peek();
      const std::string_view raw = source_.bytes().substr(storage_tok.span.begin().value(),
                                                          storage_tok.span.length().value());
      if (raw.size() == 6U && (raw[0] == 'S' || raw[0] == 's') &&
          (raw[1] == 'T' || raw[1] == 't') && (raw[2] == 'O' || raw[2] == 'o') &&
          (raw[3] == 'R' || raw[3] == 'r') && (raw[4] == 'E' || raw[4] == 'e') &&
          (raw[5] == 'D' || raw[5] == 'd')) {
        static_cast<void>(Consume());
        storage = GeneratedColumnStorage::Stored;
      } else {
        return std::unexpected(Unexpected(storage_tok, ParseExpectation::Constraint));
      }
    }
    payload = GeneratedColumnConstraint{
        .expression = *expression,
        .storage = storage,
    };
  } else if (constraint.kind == TokenKind::Null) {
    static_cast<void>(Consume());
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = NullColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::Not && Peek(1).kind == TokenKind::Deferrable) {
    auto parsed_def = ParseDeferrableSubclause();
    if (!parsed_def.has_value()) {
      return std::unexpected(parsed_def.error());
    }
    payload = DeferrableColumnConstraint{.deferrable = *parsed_def};
  } else if (constraint.kind == TokenKind::Deferrable) {
    auto parsed_def = ParseDeferrableSubclause();
    if (!parsed_def.has_value()) {
      return std::unexpected(parsed_def.error());
    }
    payload = DeferrableColumnConstraint{.deferrable = *parsed_def};
  } else if (constraint.kind == TokenKind::Not) {
    static_cast<void>(Consume());
    TokenResult null_keyword = Expect(TokenKind::Null, ParseExpectation::Constraint);
    if (!null_keyword.has_value()) {
      return std::unexpected(null_keyword.error());
    }
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = NotNullColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::Primary) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::Key, ParseExpectation::Constraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    const SortOrder order = ParseSortOrder();
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    const bool autoincrement = ConsumeIf(TokenKind::Autoincrement);
    payload = PrimaryKeyColumnConstraint{
        .order = order,
        .conflict = *conflict,
        .autoincrement = autoincrement,
    };
  } else if (constraint.kind == TokenKind::Unique) {
    static_cast<void>(Consume());
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = UniqueColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::Check) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    payload = CheckColumnConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::Default) {
    static_cast<void>(Consume());
    ExpressionResult expression = ParseDefaultValue();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    payload = DefaultColumnConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::Collate) {
    static_cast<void>(Consume());
    TokenResult collation = ParseNameToken(NameClass::Ids);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    payload = CollateColumnConstraint{.collation = collation->span};
  } else if (constraint.kind == TokenKind::References) {
    auto clause = ParseForeignKeyClause();
    if (!clause.has_value()) {
      return std::unexpected(clause.error());
    }
    payload = ForeignKeyColumnConstraint{.clause = std::move(*clause)};
  } else {
    return std::unexpected(Unexpected(constraint, ParseExpectation::Constraint));
  }

  return ColumnConstraint{
      .span = MakeSpan(first.span.begin(), last_consumed_end_),
      .name = name,
      .payload = std::move(payload),
  };
}
std::expected<ColumnDefinition, ParseError> Parser::ParseColumnDefinition() {
  TokenResult name = ParseNameToken(NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  auto type = ParseTypeName(true);
  if (!type.has_value()) {
    return std::unexpected(type.error());
  }
  std::vector<ColumnConstraint> constraints;
  while (IsColumnConstraintStart(Peek().kind)) {
    auto constraint = ParseColumnConstraint();
    if (!constraint.has_value()) {
      return std::unexpected(constraint.error());
    }
    constraints.push_back(std::move(*constraint));
  }
  return ColumnDefinition{
      .span = MakeSpan(name->span.begin(), last_consumed_end_),
      .name = name->span,
      .type_name = *type,
      .constraints = std::move(constraints),
  };
}
std::expected<IndexedTerm, ParseError> Parser::ParseIndexedTerm() {
  const Token first = Peek();
  ExpressionResult expression = ParseExpression(0, ExpressionOptions{}, 1U);
  if (!expression.has_value()) {
    return std::unexpected(expression.error());
  }
  std::optional<SourceSpan> collation;
  assert(expression->value + 1U == expressions_.size());
  const auto* outer_collation =
      std::get_if<CollateExpression>(&expressions_[expression->value].payload);
  if (outer_collation != nullptr) {
    const ExpressionId operand = outer_collation->operand;
    collation = outer_collation->collation;
    expressions_.pop_back();
    expression_depths_.pop_back();
    expression = operand;
  }
  const SortOrder order = ParseSortOrder();
  return IndexedTerm{
      .span = MakeSpan(first.span.begin(), last_consumed_end_),
      .expression = *expression,
      .collation = collation,
      .order = order,
  };
}
std::expected<std::vector<IndexedTerm>, ParseError> Parser::ParseIndexedTerms() {
  std::vector<IndexedTerm> terms;
  if (options_.maximum_columns == 0) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  auto first = ParseIndexedTerm();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }
  terms.push_back(*first);
  while (ConsumeIf(TokenKind::Comma)) {
    if (terms.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    auto term = ParseIndexedTerm();
    if (!term.has_value()) {
      return std::unexpected(term.error());
    }
    terms.push_back(*term);
  }
  return terms;
}
bool Parser::IsTableConstraintStart(TokenKind kind) const noexcept {
  return kind == TokenKind::Constraint || kind == TokenKind::Primary || kind == TokenKind::Unique ||
         kind == TokenKind::Check || kind == TokenKind::Foreign;
}
std::expected<TableConstraint, ParseError> Parser::ParseTableConstraint() {
  const Token first = Peek();
  std::optional<SourceSpan> name;
  if (ConsumeIf(TokenKind::Constraint)) {
    TokenResult parsed_name = ParseNameToken(NameClass::Nm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    name = parsed_name->span;
  }
  const Token constraint = Peek();
  TableConstraintPayload payload;

  if (constraint.kind == TokenKind::Primary) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::Key, ParseExpectation::Constraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    auto terms = ParseIndexedTerms();
    if (!terms.has_value()) {
      return std::unexpected(terms.error());
    }
    const bool autoincrement = ConsumeIf(TokenKind::Autoincrement);
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = PrimaryKeyTableConstraint{
        .terms = std::move(*terms),
        .conflict = *conflict,
        .autoincrement = autoincrement,
    };
  } else if (constraint.kind == TokenKind::Unique) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    auto terms = ParseIndexedTerms();
    if (!terms.has_value()) {
      return std::unexpected(terms.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = UniqueTableConstraint{
        .terms = std::move(*terms),
        .conflict = *conflict,
    };
  } else if (constraint.kind == TokenKind::Check) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::RightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    auto ignored_conflict = ParseConflictClause();
    if (!ignored_conflict.has_value()) {
      return std::unexpected(ignored_conflict.error());
    }
    payload = CheckTableConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::Foreign) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::Key, ParseExpectation::Constraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    std::vector<SourceSpan> child_columns;
    while (true) {
      if (child_columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult col = ParseNameToken(NameClass::Nm);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      child_columns.push_back(col->span);
      if (!ConsumeIf(TokenKind::Comma)) {
        break;
      }
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    auto clause = ParseForeignKeyClause();
    if (!clause.has_value()) {
      return std::unexpected(clause.error());
    }
    payload = ForeignKeyTableConstraint{
        .columns = std::move(child_columns),
        .clause = std::move(*clause),
    };
  } else {
    return std::unexpected(Unexpected(constraint, ParseExpectation::Constraint));
  }

  return TableConstraint{
      .span = MakeSpan(first.span.begin(), last_consumed_end_),
      .name = name,
      .payload = std::move(payload),
  };
}
bool Parser::IsStrictToken(Token token) const noexcept {
  return IsNameToken(token.kind, NameClass::Nm) &&
         EqualsAsciiCaseInsensitive(Text(token), "strict");
}
std::expected<ParsedTableOptions, ParseError> Parser::ParseTableOptions() {
  ParsedTableOptions options;
  bool require_option = ConsumeIf(TokenKind::Comma);
  while (true) {
    if (Peek().kind == TokenKind::Without) {
      static_cast<void>(Consume());
      const Token option = Peek();
      if (!IsNameToken(option.kind, NameClass::Nm)) {
        return std::unexpected(Unexpected(option, ParseExpectation::TableOption));
      }
      static_cast<void>(Consume());
      if (!EqualsAsciiCaseInsensitive(Text(option), "rowid")) {
        return std::unexpected(Unexpected(option, ParseExpectation::TableOption));
      }
      options.without_rowid = true;
    } else if (IsStrictToken(Peek())) {
      options.strict = true;
      static_cast<void>(Consume());
    } else if (require_option || IsNameToken(Peek().kind, NameClass::Nm)) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::TableOption));
    } else {
      break;
    }

    if (!ConsumeIf(TokenKind::Comma)) {
      break;
    }
    require_option = true;
  }
  return options;
}
StatementResult Parser::ParseCreateTable(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  NameResult name = ParseQualifiedName(2U, NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (ConsumeIf(TokenKind::As)) {
    auto select = ParseSelectQuery(true);
    if (!select.has_value()) {
      return std::unexpected(select.error());
    }
    const ByteOffset end = select->span.end();
    const SelectQueryId query_id{select_queries_.size()};
    select_queries_.push_back(std::move(*select));
    return CreateTableStatement{
        .span = MakeSpan(create_keyword.span.begin(), end),
        .temporary = temporary,
        .if_not_exists = *if_not_exists,
        .name = std::move(*name),
        .columns = {},
        .constraints = {},
        .without_rowid = false,
        .strict = false,
        .as_query = query_id,
    };
  }
  TokenResult left_parenthesis =
      Expect(TokenKind::LeftParenthesis, ParseExpectation::ColumnDefinition);
  if (!left_parenthesis.has_value()) {
    return std::unexpected(left_parenthesis.error());
  }
  if (IsTableConstraintStart(Peek().kind) || Peek().kind == TokenKind::RightParenthesis) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::ColumnDefinition));
  }

  std::vector<ColumnDefinition> columns;
  if (options_.maximum_columns == 0) {
    return std::unexpected(ResourceLimit(Peek()));
  }
  auto first_column = ParseColumnDefinition();
  if (!first_column.has_value()) {
    return std::unexpected(first_column.error());
  }
  columns.push_back(std::move(*first_column));

  std::vector<TableConstraint> constraints;
  bool parsing_constraints = false;
  while (true) {
    if (parsing_constraints && IsTableConstraintStart(Peek().kind)) {
      auto constraint = ParseTableConstraint();
      if (!constraint.has_value()) {
        return std::unexpected(constraint.error());
      }
      constraints.push_back(std::move(*constraint));
      continue;
    }
    if (!ConsumeIf(TokenKind::Comma)) {
      break;
    }
    if (Peek().kind == TokenKind::RightParenthesis || Peek().kind == TokenKind::Comma) {
      return std::unexpected(Unexpected(Peek(), parsing_constraints
                                                    ? ParseExpectation::Constraint
                                                    : ParseExpectation::ColumnDefinition));
    }
    if (IsTableConstraintStart(Peek().kind)) {
      parsing_constraints = true;
      auto constraint = ParseTableConstraint();
      if (!constraint.has_value()) {
        return std::unexpected(constraint.error());
      }
      constraints.push_back(std::move(*constraint));
    } else if (parsing_constraints) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::Constraint));
    } else {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      auto column = ParseColumnDefinition();
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(std::move(*column));
    }
  }

  TokenResult right_parenthesis =
      Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  auto options = ParseTableOptions();
  if (!options.has_value()) {
    return std::unexpected(options.error());
  }

  return Statement{CreateTableStatement{
      .span = MakeSpan(create_keyword.span.begin(), last_consumed_end_),
      .temporary = temporary,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .columns = std::move(columns),
      .constraints = std::move(constraints),
      .without_rowid = options->without_rowid,
      .strict = options->strict,
  }};
}
StatementResult Parser::ParseCreateIndex(Token create_keyword, bool unique) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  NameResult name = ParseQualifiedName(2U, NameClass::Nm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  TokenResult on = Expect(TokenKind::On, ParseExpectation::SqlStatement);
  if (!on.has_value()) {
    return std::unexpected(on.error());
  }
  NameResult table = ParseQualifiedName(1U, NameClass::Nm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  TokenResult left_parenthesis = Expect(TokenKind::LeftParenthesis, ParseExpectation::Expression);
  if (!left_parenthesis.has_value()) {
    return std::unexpected(left_parenthesis.error());
  }
  auto terms = ParseIndexedTerms();
  if (!terms.has_value()) {
    return std::unexpected(terms.error());
  }
  TokenResult right_parenthesis =
      Expect(TokenKind::RightParenthesis, ParseExpectation::CommaOrRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::Where)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }
  return Statement{CreateIndexStatement{
      .span = MakeSpan(create_keyword.span.begin(), last_consumed_end_),
      .unique = unique,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .table = std::move(*table),
      .terms = std::move(*terms),
      .where = where,
  }};
}
StatementResult Parser::ParseAnalyze() {
  const Token keyword = Consume();
  std::optional<QualifiedName> target;
  if (Peek().kind != TokenKind::Semicolon && Peek().kind != TokenKind::EndOfInput) {
    NameResult name = ParseQualifiedName(2U, NameClass::Nm);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    target = std::move(*name);
  }
  return Statement{AnalyzeStatement{
      .span = MakeSpan(keyword.span.begin(), last_consumed_end_),
      .target = std::move(target),
  }};
}

}  // namespace modern_sqlite::syntax_detail
