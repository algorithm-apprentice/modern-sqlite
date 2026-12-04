#include "parser_internal.hpp"

namespace modern_sqlite::syntax_detail {

std::expected<ResultColumn, ParseError> Parser::ParseResultColumn() {
  const bool wildcard = Peek().kind == TokenKind::kAsterisk ||
                        (IsNameToken(Peek().kind, NameClass::kNm) &&
                         Peek(1).kind == TokenKind::kDot && Peek(2).kind == TokenKind::kAsterisk);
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
std::expected<TableSource, ParseError> Parser::ParseTableSource() {
  QualifiedName name;
  std::optional<SelectQueryId> subquery;
  std::optional<SourceSpan> subquery_span;
  SourceSpan target_span;
  if (Peek().kind == TokenKind::kLeftParenthesis) {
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
    auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    const SelectQueryId id{select_queries_.size()};
    select_queries_.push_back(std::move(*query));
    subquery = id;
    subquery_span = MakeSpan(left.span.begin(), right->span.end());
    target_span = *subquery_span;
  } else {
    NameResult parsed_name = ParseQualifiedName(2U, NameClass::kNm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    if (Peek().kind == TokenKind::kLeftParenthesis) {
      return std::unexpected(Unsupported(Peek()));
    }
    target_span = parsed_name->span;
    name = std::move(*parsed_name);
  }
  auto alias = ParseOptionalAlias();
  if (!alias.has_value()) {
    return std::unexpected(alias.error());
  }
  ByteOffset end = alias->has_value() ? (*alias)->end() : target_span.end();
  std::optional<ExpressionId> on;
  std::optional<JoinUsingClause> using_clause;
  if (ConsumeIf(TokenKind::kOn)) {
    auto condition = ParseGeneralExpression();
    if (!condition.has_value()) {
      return std::unexpected(condition.error());
    }
    on = *condition;
    end = expressions_[condition->value].span.end();
  } else if (Peek().kind == TokenKind::kUsing) {
    const Token keyword = Consume();
    auto left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left.has_value()) {
      return std::unexpected(left.error());
    }
    std::vector<SourceSpan> columns;
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      auto column = ParseNameToken(NameClass::kNm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (!ConsumeIf(TokenKind::kComma)) {
        break;
      }
    }
    auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    end = right->span.end();
    using_clause = JoinUsingClause{
        .span = MakeSpan(keyword.span.begin(), end),
        .columns = std::move(columns),
    };
  }
  return TableSource{
      .span = MakeSpan(target_span.begin(), end),
      .name = std::move(name),
      .subquery = subquery,
      .subquery_span = subquery_span,
      .alias = *alias,
      .on = on,
      .using_clause = std::move(using_clause),
  };
}
std::expected<LimitClause, ParseError> Parser::ParseLimitClause() {
  const Token limit_keyword = Consume();
  ExpressionResult first = ParseGeneralExpression();
  if (!first.has_value()) {
    return std::unexpected(first.error());
  }

  LimitSyntax syntax = LimitSyntax::kLimitOnly;
  ExpressionId limit = *first;
  std::optional<ExpressionId> offset;
  ByteOffset end = expressions_[first->value].span.end();
  if (ConsumeIf(TokenKind::kOffset)) {
    ExpressionResult parsed_offset = ParseGeneralExpression();
    if (!parsed_offset.has_value()) {
      return std::unexpected(parsed_offset.error());
    }
    syntax = LimitSyntax::kOffsetKeyword;
    offset = *parsed_offset;
    end = expressions_[parsed_offset->value].span.end();
  } else if (ConsumeIf(TokenKind::kComma)) {
    ExpressionResult parsed_limit = ParseGeneralExpression();
    if (!parsed_limit.has_value()) {
      return std::unexpected(parsed_limit.error());
    }
    syntax = LimitSyntax::kComma;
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
  if (!ConsumeIf(TokenKind::kNulls)) {
    return NullOrder::kDefault;
  }
  if (ConsumeIf(TokenKind::kFirst)) {
    return NullOrder::kFirst;
  }
  if (ConsumeIf(TokenKind::kLast)) {
    return NullOrder::kLast;
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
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
  TokenResult by = Expect(TokenKind::kBy, ParseExpectation::kExpression);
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
  } while (ConsumeIf(TokenKind::kComma));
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
  while (ConsumeIf(TokenKind::kComma)) {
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
    TokenResult name = ParseNameToken(NameClass::kNm);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    TokenResult as_keyword = Expect(TokenKind::kAs, ParseExpectation::kExpression);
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
  } while (ConsumeIf(TokenKind::kComma));
  return windows;
}
QueryCoreResult Parser::ParseSimpleSelectCore() {
  const Token select_keyword = Consume();
  SelectQuantifier quantifier = SelectQuantifier::kDefault;
  if (ConsumeIf(TokenKind::kDistinct)) {
    quantifier = SelectQuantifier::kDistinct;
  } else if (ConsumeIf(TokenKind::kAll)) {
    quantifier = SelectQuantifier::kAll;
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
  while (ConsumeIf(TokenKind::kComma)) {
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
  if (ConsumeIf(TokenKind::kFrom)) {
    auto source = ParseTableSource();
    if (!source.has_value()) {
      return std::unexpected(source.error());
    }
    from.push_back(std::move(*source));
    while (Peek().kind == TokenKind::kComma || Peek().kind == TokenKind::kJoin ||
           (Peek().kind == TokenKind::kJoinKeyword &&
            (EqualsAsciiCaseInsensitive(Text(Peek()), "cross") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "inner") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "left") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "right") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "full") ||
             EqualsAsciiCaseInsensitive(Text(Peek()), "natural")))) {
      const Token operation = Consume();
      const bool natural = operation.kind == TokenKind::kJoinKeyword &&
                           EqualsAsciiCaseInsensitive(Text(operation), "natural");
      Token modifier = operation;
      if (natural && Peek().kind == TokenKind::kJoinKeyword) {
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
          operation.kind == TokenKind::kComma                   ? SourceJoinKind::kComma
          : operation.kind == TokenKind::kJoin                  ? SourceJoinKind::kInner
          : EqualsAsciiCaseInsensitive(Text(modifier), "left")  ? SourceJoinKind::kLeft
          : EqualsAsciiCaseInsensitive(Text(modifier), "right") ? SourceJoinKind::kRight
          : EqualsAsciiCaseInsensitive(Text(modifier), "full")  ? SourceJoinKind::kFull
          : EqualsAsciiCaseInsensitive(Text(modifier), "cross") ? SourceJoinKind::kCross
                                                                : SourceJoinKind::kInner;
      SourceSpan operator_span = operation.span;
      if (operation.kind == TokenKind::kJoinKeyword) {
        if ((SourceJoinPreservesLeft(kind) || SourceJoinPreservesRight(kind)) &&
            Peek().kind == TokenKind::kJoinKeyword &&
            EqualsAsciiCaseInsensitive(Text(Peek()), "outer")) {
          static_cast<void>(Consume());
        }
        auto join = Expect(TokenKind::kJoin, ParseExpectation::kName);
        if (!join.has_value()) {
          return std::unexpected(join.error());
        }
        operator_span = MakeSpan(operation.span.begin(), join->span.end());
      }
      if (from.size() == kMaximumSelectSources) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      auto next = ParseTableSource();
      if (!next.has_value()) {
        return std::unexpected(next.error());
      }
      next->join = kind;
      next->join_span = operator_span;
      next->natural = natural;
      from.push_back(std::move(*next));
    }
    if (Peek().kind == TokenKind::kJoin || Peek().kind == TokenKind::kJoinKeyword ||
        Peek().kind == TokenKind::kIndexed ||
        (Peek().kind == TokenKind::kNot && Peek(1).kind == TokenKind::kIndexed)) {
      return std::unexpected(Unsupported(Peek()));
    }
    if (Peek().kind == TokenKind::kOn || Peek().kind == TokenKind::kUsing) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kEndOfStatement));
    }
  }

  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::kWhere)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }

  std::vector<ExpressionId> group_by;
  if (ConsumeIf(TokenKind::kGroup)) {
    TokenResult by = Expect(TokenKind::kBy, ParseExpectation::kExpression);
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
  if (ConsumeIf(TokenKind::kHaving)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    having = *expression;
  }

  std::vector<NamedWindowDefinition> windows;
  if (Peek().kind == TokenKind::kWindow) {
    auto parsed_windows = ParseWindowClause();
    if (!parsed_windows.has_value()) {
      return std::unexpected(parsed_windows.error());
    }
    windows = std::move(*parsed_windows);
  }

  const ByteOffset core_end = last_consumed_end_;
  std::vector<OrderingTerm> order_by;
  if (Peek().kind == TokenKind::kOrder) {
    auto parsed_order_by = ParseOrderByClause();
    if (!parsed_order_by.has_value()) {
      return std::unexpected(parsed_order_by.error());
    }
    order_by = std::move(*parsed_order_by);
  }

  std::optional<LimitClause> limit;
  if (Peek().kind == TokenKind::kLimit) {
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
  TokenResult left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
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
  while (ConsumeIf(TokenKind::kComma)) {
    if (row.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    row.push_back(*expression);
  }
  TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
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
  while (ConsumeIf(TokenKind::kComma)) {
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
  if (Peek().kind == TokenKind::kSelect) {
    return ParseSimpleSelectCore();
  }
  if (Peek().kind == TokenKind::kValues) {
    return ParseValuesCore();
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
}
bool Parser::IsCompoundOperator(TokenKind kind) noexcept {
  return kind == TokenKind::kUnion || kind == TokenKind::kIntersect || kind == TokenKind::kExcept;
}
CompoundOperatorResult Parser::ParseCompoundOperator() {
  const Token token = Consume();
  CompoundOperator operation = CompoundOperator::kUnion;
  ByteOffset end = token.span.end();
  if (token.kind == TokenKind::kUnion) {
    if (ConsumeIf(TokenKind::kAll)) {
      operation = CompoundOperator::kUnionAll;
      end = last_consumed_end_;
    }
  } else if (token.kind == TokenKind::kIntersect) {
    operation = CompoundOperator::kIntersect;
  } else if (token.kind == TokenKind::kExcept) {
    operation = CompoundOperator::kExcept;
  } else {
    return std::unexpected(Unexpected(token, ParseExpectation::kStatement));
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
  const bool recursive = ConsumeIf(TokenKind::kRecursive);
  std::vector<CommonTableExpression> expressions;
  while (true) {
    if (expressions.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    TokenResult name = ParseNameToken(NameClass::kNm);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    std::vector<SourceSpan> columns;
    if (ConsumeIf(TokenKind::kLeftParenthesis)) {
      while (true) {
        if (columns.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::kNm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        columns.push_back(column->span);
        if (!ConsumeIf(TokenKind::kComma)) {
          break;
        }
      }
      TokenResult right_cols =
          Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
      if (!right_cols.has_value()) {
        return std::unexpected(right_cols.error());
      }
    }
    TokenResult as_keyword = Expect(TokenKind::kAs, ParseExpectation::kStatement);
    if (!as_keyword.has_value()) {
      return std::unexpected(as_keyword.error());
    }
    CteMaterialization materialization = CteMaterialization::kDefault;
    if (ConsumeIf(TokenKind::kMaterialized)) {
      materialization = CteMaterialization::kMaterialized;
    } else if (ConsumeIf(TokenKind::kNot)) {
      TokenResult mat = Expect(TokenKind::kMaterialized, ParseExpectation::kStatement);
      if (!mat.has_value()) {
        return std::unexpected(mat.error());
      }
      materialization = CteMaterialization::kNotMaterialized;
    }
    TokenResult left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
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
    TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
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
    if (!ConsumeIf(TokenKind::kComma)) {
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
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kEndOfStatement));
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
  if (allow_with && Peek().kind == TokenKind::kWith) {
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
  if (kind == SubqueryKind::kExists) {
    auto left = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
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
  auto right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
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
  if (!ConsumeIf(TokenKind::kOr)) {
    return ConflictAction::kDefault;
  }
  const Token action = Peek();
  ConflictAction result = ConflictAction::kDefault;
  switch (action.kind) {
    case TokenKind::kRollback:
      result = ConflictAction::kRollback;
      break;
    case TokenKind::kAbort:
      result = ConflictAction::kAbort;
      break;
    case TokenKind::kFail:
      result = ConflictAction::kFail;
      break;
    case TokenKind::kIgnore:
      result = ConflictAction::kIgnore;
      break;
    case TokenKind::kReplace:
      result = ConflictAction::kReplace;
      break;
    default:
      return std::unexpected(Unexpected(action, ParseExpectation::kConstraint));
  }
  static_cast<void>(Consume());
  return result;
}
std::expected<std::vector<UpsertClause>, ParseError> Parser::ParseUpsertClauses() {
  std::vector<UpsertClause> upserts;
  while (Peek().kind == TokenKind::kOn && Peek(1).kind == TokenKind::kConflict) {
    const Token on_kw = Consume();
    static_cast<void>(Consume());  // CONFLICT
    std::vector<IndexedTerm> conflict_target;
    std::optional<ExpressionId> target_where;
    if (ConsumeIf(TokenKind::kLeftParenthesis)) {
      auto terms = ParseIndexedTerms();
      if (!terms.has_value()) {
        return std::unexpected(terms.error());
      }
      conflict_target = std::move(*terms);
      TokenResult rp =
          Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
      if (!rp.has_value()) {
        return std::unexpected(rp.error());
      }
      if (ConsumeIf(TokenKind::kWhere)) {
        ExpressionResult pred = ParseGeneralExpression();
        if (!pred.has_value()) {
          return std::unexpected(pred.error());
        }
        target_where = *pred;
      }
    }
    TokenResult do_kw = Expect(TokenKind::kDo, ParseExpectation::kStatement);
    if (!do_kw.has_value()) {
      return std::unexpected(do_kw.error());
    }
    bool is_do_update = false;
    std::vector<UpdateAssignment> assignments;
    std::optional<ExpressionId> update_where;
    if (ConsumeIf(TokenKind::kNothing)) {
      is_do_update = false;
    } else if (ConsumeIf(TokenKind::kUpdate)) {
      is_do_update = true;
      TokenResult set_kw = Expect(TokenKind::kSet, ParseExpectation::kStatement);
      if (!set_kw.has_value()) {
        return std::unexpected(set_kw.error());
      }
      while (true) {
        if (assignments.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        if (Peek().kind == TokenKind::kLeftParenthesis) {
          return std::unexpected(Unsupported(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::kNm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        TokenResult eq = Expect(TokenKind::kEquality, ParseExpectation::kExpression);
        if (!eq.has_value()) {
          return std::unexpected(eq.error());
        }
        ExpressionResult expr = ParseGeneralExpression();
        if (!expr.has_value()) {
          return std::unexpected(expr.error());
        }
        assignments.push_back(UpdateAssignment{
            .span = MakeSpan(column->span.begin(), expressions_[expr->value].span.end()),
            .column = column->span,
            .expression = *expr,
        });
        if (!ConsumeIf(TokenKind::kComma)) {
          break;
        }
      }
      if (ConsumeIf(TokenKind::kWhere)) {
        ExpressionResult pred = ParseGeneralExpression();
        if (!pred.has_value()) {
          return std::unexpected(pred.error());
        }
        update_where = *pred;
      }
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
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
  if (!ConsumeIf(TokenKind::kReturning)) {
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
    if (!ConsumeIf(TokenKind::kComma)) {
      break;
    }
  }
  return returning;
}

StatementResult Parser::ParseInsert(std::optional<WithClause> with_clause) {
  const Token insert_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : insert_keyword.span.begin();
  ConflictAction conflict = ConflictAction::kDefault;
  if (insert_keyword.kind == TokenKind::kReplace) {
    conflict = ConflictAction::kReplace;
  } else {
    auto parsed_conflict = ParseOrConflict();
    if (!parsed_conflict.has_value()) {
      return std::unexpected(parsed_conflict.error());
    }
    conflict = *parsed_conflict;
  }
  TokenResult into = Expect(TokenKind::kInto, ParseExpectation::kStatement);
  if (!into.has_value()) {
    return std::unexpected(into.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::kNm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  std::optional<SourceSpan> alias;
  if (ConsumeIf(TokenKind::kAs)) {
    TokenResult parsed_alias = ParseNameToken(NameClass::kNm);
    if (!parsed_alias.has_value()) {
      return std::unexpected(parsed_alias.error());
    }
    alias = parsed_alias->span;
  }

  std::vector<SourceSpan> columns;
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult column = ParseNameToken(NameClass::kNm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (!ConsumeIf(TokenKind::kComma)) {
        break;
      }
    }
    TokenResult right =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
  }

  InsertSource source;
  if (Peek().kind == TokenKind::kDefault) {
    const Token default_keyword = Consume();
    TokenResult values_keyword = Expect(TokenKind::kValues, ParseExpectation::kStatement);
    if (!values_keyword.has_value()) {
      return std::unexpected(values_keyword.error());
    }
    source = InsertDefaultValuesSource{
        .span = MakeSpan(default_keyword.span.begin(), values_keyword->span.end()),
    };
  } else if (Peek().kind == TokenKind::kSelect || Peek().kind == TokenKind::kWith) {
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
    TokenResult values_keyword = Expect(TokenKind::kValues, ParseExpectation::kStatement);
    if (!values_keyword.has_value()) {
      return std::unexpected(values_keyword.error());
    }
    auto first_row = ParseValuesRow();
    if (!first_row.has_value()) {
      return std::unexpected(first_row.error());
    }
    if (Peek().kind != TokenKind::kComma && !IsCompoundOperator(Peek().kind)) {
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
      while (ConsumeIf(TokenKind::kComma)) {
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
StatementResult Parser::ParseUpdate(std::optional<WithClause> with_clause) {
  const Token update_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : update_keyword.span.begin();
  auto conflict = ParseOrConflict();
  if (!conflict.has_value()) {
    return std::unexpected(conflict.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::kNm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  if (Peek().kind == TokenKind::kAs || Peek().kind == TokenKind::kIndexed ||
      (Peek().kind == TokenKind::kNot && Peek(1).kind == TokenKind::kIndexed)) {
    return std::unexpected(Unsupported(Peek()));
  }
  TokenResult set_keyword = Expect(TokenKind::kSet, ParseExpectation::kStatement);
  if (!set_keyword.has_value()) {
    return std::unexpected(set_keyword.error());
  }

  std::vector<UpdateAssignment> assignments;
  while (true) {
    if (assignments.size() >= options_.maximum_columns) {
      return std::unexpected(ResourceLimit(Peek()));
    }
    if (Peek().kind == TokenKind::kLeftParenthesis) {
      return std::unexpected(Unsupported(Peek()));
    }
    TokenResult column = ParseNameToken(NameClass::kNm);
    if (!column.has_value()) {
      return std::unexpected(column.error());
    }
    TokenResult equal = Expect(TokenKind::kEquality, ParseExpectation::kExpression);
    if (!equal.has_value()) {
      return std::unexpected(equal.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    assignments.push_back(UpdateAssignment{
        .span = MakeSpan(column->span.begin(), expressions_[expression->value].span.end()),
        .column = column->span,
        .expression = *expression,
    });
    if (!ConsumeIf(TokenKind::kComma)) {
      break;
    }
  }

  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::kWhere)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }
  if (Peek().kind == TokenKind::kFrom || Peek().kind == TokenKind::kOrder ||
      Peek().kind == TokenKind::kLimit) {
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
      .assignments = std::move(assignments),
      .where = where,
      .with_clause = std::move(with_clause),
      .returning = std::move(*returning),
  }};
}
StatementResult Parser::ParseDelete(std::optional<WithClause> with_clause) {
  const Token delete_keyword = Consume();
  const ByteOffset statement_begin =
      with_clause.has_value() ? with_clause->span.begin() : delete_keyword.span.begin();
  TokenResult from = Expect(TokenKind::kFrom, ParseExpectation::kStatement);
  if (!from.has_value()) {
    return std::unexpected(from.error());
  }
  NameResult table = ParseQualifiedName(2U, NameClass::kNm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  if (Peek().kind == TokenKind::kAs || Peek().kind == TokenKind::kIndexed ||
      (Peek().kind == TokenKind::kNot && Peek(1).kind == TokenKind::kIndexed)) {
    return std::unexpected(Unsupported(Peek()));
  }
  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::kWhere)) {
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    where = *expression;
  }
  if (Peek().kind == TokenKind::kOrder || Peek().kind == TokenKind::kLimit) {
    return std::unexpected(Unsupported(Peek()));
  }
  auto returning = ParseReturningClause();
  if (!returning.has_value()) {
    return std::unexpected(returning.error());
  }
  return Statement{DeleteStatement{
      .span = MakeSpan(statement_begin, last_consumed_end_),
      .table = std::move(*table),
      .where = where,
      .with_clause = std::move(with_clause),
      .returning = std::move(*returning),
  }};
}
StatementResult Parser::ParseBegin() {
  const Token begin_keyword = Consume();
  BeginTransactionMode mode = BeginTransactionMode::kDeferred;
  if (ConsumeIf(TokenKind::kDeferred)) {
    mode = BeginTransactionMode::kDeferred;
  } else if (ConsumeIf(TokenKind::kImmediate)) {
    mode = BeginTransactionMode::kImmediate;
  } else if (ConsumeIf(TokenKind::kExclusive)) {
    mode = BeginTransactionMode::kExclusive;
  }
  const bool transaction_keyword = ConsumeIf(TokenKind::kTransaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::kNm)) {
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
  const bool transaction_keyword = ConsumeIf(TokenKind::kTransaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::kNm)) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{CommitTransactionStatement{
      .span = MakeSpan(keyword.span.begin(), last_consumed_end_),
      .syntax = keyword.kind == TokenKind::kEnd ? CommitTransactionSyntax::kEnd
                                                : CommitTransactionSyntax::kCommit,
      .transaction_keyword = transaction_keyword,
  }};
}
StatementResult Parser::ParseRollback() {
  const Token rollback_keyword = Consume();
  const bool transaction_keyword = ConsumeIf(TokenKind::kTransaction);
  if (transaction_keyword && IsNameToken(Peek().kind, NameClass::kNm)) {
    return std::unexpected(Unsupported(Peek()));
  }
  if (!ConsumeIf(TokenKind::kTo)) {
    return Statement{RollbackTransactionStatement{
        .span = MakeSpan(rollback_keyword.span.begin(), last_consumed_end_),
        .transaction_keyword = transaction_keyword,
    }};
  }
  const bool savepoint_keyword = ConsumeIf(TokenKind::kSavepoint);
  TokenResult name = ParseNameToken(NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::kDot) {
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
  TokenResult name = ParseNameToken(NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::kDot) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{SavepointStatement{
      .span = MakeSpan(savepoint_keyword.span.begin(), last_consumed_end_),
      .name = name->span,
  }};
}
StatementResult Parser::ParseRelease() {
  const Token release_keyword = Consume();
  const bool savepoint_keyword = ConsumeIf(TokenKind::kSavepoint);
  TokenResult name = ParseNameToken(NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::kDot) {
    return std::unexpected(Unsupported(Peek()));
  }
  return Statement{ReleaseSavepointStatement{
      .span = MakeSpan(release_keyword.span.begin(), last_consumed_end_),
      .name = name->span,
      .savepoint_keyword = savepoint_keyword,
  }};
}
std::expected<bool, ParseError> Parser::ParseIfNotExists() {
  if (!ConsumeIf(TokenKind::kIf)) {
    return false;
  }
  TokenResult not_keyword = Expect(TokenKind::kNot, ParseExpectation::kStatement);
  if (!not_keyword.has_value()) {
    return std::unexpected(not_keyword.error());
  }
  TokenResult exists = Expect(TokenKind::kExists, ParseExpectation::kStatement);
  if (!exists.has_value()) {
    return std::unexpected(exists.error());
  }
  return true;
}
std::expected<ConflictAction, ParseError> Parser::ParseConflictClause() {
  if (!ConsumeIf(TokenKind::kOn)) {
    return ConflictAction::kDefault;
  }
  TokenResult conflict = Expect(TokenKind::kConflict, ParseExpectation::kConstraint);
  if (!conflict.has_value()) {
    return std::unexpected(conflict.error());
  }
  const Token action = Peek();
  ConflictAction result = ConflictAction::kDefault;
  switch (action.kind) {
    case TokenKind::kRollback:
      result = ConflictAction::kRollback;
      break;
    case TokenKind::kAbort:
      result = ConflictAction::kAbort;
      break;
    case TokenKind::kFail:
      result = ConflictAction::kFail;
      break;
    case TokenKind::kIgnore:
      result = ConflictAction::kIgnore;
      break;
    case TokenKind::kReplace:
      result = ConflictAction::kReplace;
      break;
    default:
      return std::unexpected(Unexpected(action, ParseExpectation::kConstraint));
  }
  static_cast<void>(Consume());
  return result;
}
SortOrder Parser::ParseSortOrder() noexcept {
  if (ConsumeIf(TokenKind::kAsc)) {
    return SortOrder::kAscending;
  }
  if (ConsumeIf(TokenKind::kDesc)) {
    return SortOrder::kDescending;
  }
  return SortOrder::kDefault;
}
bool Parser::IsTypeNumber(TokenKind kind) const noexcept {
  return kind == TokenKind::kInteger || kind == TokenKind::kFloat;
}
std::expected<ByteOffset, ParseError> Parser::ParseSignedTypeNumber() {
  static_cast<void>(ConsumeIf(TokenKind::kPlus) || ConsumeIf(TokenKind::kMinus));
  const Token number = Peek();
  if (!IsTypeNumber(number.kind)) {
    return std::unexpected(Unexpected(number, ParseExpectation::kExpression));
  }
  return Consume().span.end();
}
std::expected<std::optional<SourceSpan>, ParseError> Parser::ParseTypeName(bool stop_at_generated) {
  const auto at_generated_constraint = [&]() noexcept {
    return stop_at_generated && Peek().kind == TokenKind::kGenerated &&
           Peek(1).kind == TokenKind::kAlways && Peek(2).kind == TokenKind::kAs;
  };
  if (at_generated_constraint() || !IsNameToken(Peek().kind, NameClass::kIds)) {
    return std::optional<SourceSpan>{};
  }
  const Token first = Consume();
  ByteOffset end = first.span.end();
  while (!at_generated_constraint() && IsNameToken(Peek().kind, NameClass::kIds)) {
    end = Consume().span.end();
  }
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    auto first_number = ParseSignedTypeNumber();
    if (!first_number.has_value()) {
      return std::unexpected(first_number.error());
    }
    if (ConsumeIf(TokenKind::kComma)) {
      auto second_number = ParseSignedTypeNumber();
      if (!second_number.has_value()) {
        return std::unexpected(second_number.error());
      }
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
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
    case TokenKind::kNull:
    case TokenKind::kInteger:
    case TokenKind::kFloat:
    case TokenKind::kString:
    case TokenKind::kBlob:
    case TokenKind::kQuotedNumber:
    case TokenKind::kCurrentTimeKeyword:
      return true;
    default:
      return false;
  }
}
ExpressionResult Parser::ParseDefaultValue() {
  const Token token = Peek();
  if (token.kind == TokenKind::kLeftParenthesis) {
    return ParseParenthesized(1U);
  }
  if (token.kind == TokenKind::kPlus || token.kind == TokenKind::kMinus) {
    const Token operation = Consume();
    if (!IsDefaultTerm(Peek().kind)) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kExpression));
    }
    ExpressionResult term = ParseLiteral();
    if (!term.has_value()) {
      return std::unexpected(term.error());
    }
    const UnaryOperator unary =
        operation.kind == TokenKind::kPlus ? UnaryOperator::kPositive : UnaryOperator::kNegative;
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
  if (IsNameToken(token.kind, NameClass::kId)) {
    static_cast<void>(Consume());
    LiteralKind kind = LiteralKind::kString;
    if (token.kind == TokenKind::kIdentifier && EqualsAsciiCaseInsensitive(Text(token), "true")) {
      kind = LiteralKind::kTrue;
    } else if (token.kind == TokenKind::kIdentifier &&
               EqualsAsciiCaseInsensitive(Text(token), "false")) {
      kind = LiteralKind::kFalse;
    }
    return AppendExpression(token.span,
                            LiteralExpression{
                                .kind = kind,
                                .token = token.span,
                            },
                            1U, token);
  }
  return std::unexpected(Unexpected(token, ParseExpectation::kExpression));
}
bool Parser::IsColumnConstraintStart(TokenKind kind) const noexcept {
  switch (kind) {
    case TokenKind::kConstraint:
    case TokenKind::kNull:
    case TokenKind::kNot:
    case TokenKind::kPrimary:
    case TokenKind::kUnique:
    case TokenKind::kCheck:
    case TokenKind::kDefault:
    case TokenKind::kCollate:
    case TokenKind::kReferences:
    case TokenKind::kGenerated:
    case TokenKind::kAs:
    case TokenKind::kForeign:
    case TokenKind::kDeferrable:
      return true;
    default:
      return false;
  }
}
std::expected<ForeignKeyAction, ParseError> Parser::ParseForeignKeyAction() {
  const Token first = Peek();
  if (first.kind == TokenKind::kSet) {
    static_cast<void>(Consume());
    if (ConsumeIf(TokenKind::kNull)) {
      return ForeignKeyAction::kSetNull;
    }
    if (ConsumeIf(TokenKind::kDefault)) {
      return ForeignKeyAction::kSetDefault;
    }
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kConstraint));
  }
  if (first.kind == TokenKind::kCascade) {
    static_cast<void>(Consume());
    return ForeignKeyAction::kCascade;
  }
  if (first.kind == TokenKind::kRestrict) {
    static_cast<void>(Consume());
    return ForeignKeyAction::kRestrict;
  }
  if (first.kind == TokenKind::kNo) {
    static_cast<void>(Consume());
    TokenResult action = Expect(TokenKind::kAction, ParseExpectation::kConstraint);
    if (!action.has_value()) {
      return std::unexpected(action.error());
    }
    return ForeignKeyAction::kNoAction;
  }
  return std::unexpected(Unexpected(first, ParseExpectation::kConstraint));
}

std::expected<ForeignKeyDeferrable, ParseError> Parser::ParseDeferrableSubclause() {
  const bool negated = ConsumeIf(TokenKind::kNot);
  TokenResult deferrable = Expect(TokenKind::kDeferrable, ParseExpectation::kConstraint);
  if (!deferrable.has_value()) {
    return std::unexpected(deferrable.error());
  }
  bool initially_deferred = false;
  if (ConsumeIf(TokenKind::kInitially)) {
    if (ConsumeIf(TokenKind::kDeferred)) {
      initially_deferred = true;
    } else if (ConsumeIf(TokenKind::kImmediate)) {
      initially_deferred = false;
    } else {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kConstraint));
    }
  }
  if (negated) {
    return ForeignKeyDeferrable::kNone;
  }
  return initially_deferred ? ForeignKeyDeferrable::kDeferrableInitiallyDeferred
                            : ForeignKeyDeferrable::kDeferrableInitiallyImmediate;
}

std::expected<ForeignKeyClause, ParseError> Parser::ParseForeignKeyClause() {
  TokenResult ref_keyword = Expect(TokenKind::kReferences, ParseExpectation::kConstraint);
  if (!ref_keyword.has_value()) {
    return std::unexpected(ref_keyword.error());
  }
  TokenResult parent_table = ParseNameToken(NameClass::kNm);
  if (!parent_table.has_value()) {
    return std::unexpected(parent_table.error());
  }
  std::vector<SourceSpan> parent_columns;
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    while (true) {
      if (parent_columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult col = ParseNameToken(NameClass::kNm);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      parent_columns.push_back(col->span);
      if (!ConsumeIf(TokenKind::kComma)) {
        break;
      }
    }
    TokenResult rp =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
    if (!rp.has_value()) {
      return std::unexpected(rp.error());
    }
  }
  ForeignKeyAction on_delete = ForeignKeyAction::kNoAction;
  ForeignKeyAction on_update = ForeignKeyAction::kNoAction;
  while (true) {
    if (ConsumeIf(TokenKind::kOn)) {
      if (ConsumeIf(TokenKind::kDelete)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
        on_delete = *act;
      } else if (ConsumeIf(TokenKind::kUpdate)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
        on_update = *act;
      } else if (ConsumeIf(TokenKind::kInsert)) {
        auto act = ParseForeignKeyAction();
        if (!act.has_value()) {
          return std::unexpected(act.error());
        }
      } else {
        return std::unexpected(Unexpected(Peek(), ParseExpectation::kConstraint));
      }
    } else if (ConsumeIf(TokenKind::kMatch)) {
      TokenResult match_name = ParseNameToken(NameClass::kNm);
      if (!match_name.has_value()) {
        return std::unexpected(match_name.error());
      }
    } else {
      break;
    }
  }
  ForeignKeyDeferrable deferrable = ForeignKeyDeferrable::kNone;
  if (Peek().kind == TokenKind::kDeferrable ||
      (Peek().kind == TokenKind::kNot && Peek(1).kind == TokenKind::kDeferrable)) {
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
  if (ConsumeIf(TokenKind::kConstraint)) {
    TokenResult parsed_name = ParseNameToken(NameClass::kNm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    name = parsed_name->span;
  }
  const Token constraint = Peek();
  ColumnConstraintPayload payload;

  if (constraint.kind == TokenKind::kForeign) {
    return std::unexpected(Unsupported(constraint));
  }

  if (constraint.kind == TokenKind::kGenerated || constraint.kind == TokenKind::kAs) {
    if (constraint.kind == TokenKind::kGenerated) {
      static_cast<void>(Consume());
      TokenResult always_kw = Expect(TokenKind::kAlways, ParseExpectation::kConstraint);
      if (!always_kw.has_value()) {
        return std::unexpected(always_kw.error());
      }
      TokenResult as_kw = Expect(TokenKind::kAs, ParseExpectation::kConstraint);
      if (!as_kw.has_value()) {
        return std::unexpected(as_kw.error());
      }
    } else {
      static_cast<void>(Consume());
    }
    TokenResult lp = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!lp.has_value()) {
      return std::unexpected(lp.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult rp = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!rp.has_value()) {
      return std::unexpected(rp.error());
    }
    GeneratedColumnStorage storage = GeneratedColumnStorage::kVirtual;
    if (ConsumeIf(TokenKind::kVirtual)) {
      storage = GeneratedColumnStorage::kVirtual;
    } else if (Peek().kind == TokenKind::kIdentifier) {
      const Token storage_tok = Peek();
      const std::string_view raw = source_.bytes().substr(storage_tok.span.begin().value(),
                                                          storage_tok.span.length().value());
      if (raw.size() == 6U && (raw[0] == 'S' || raw[0] == 's') &&
          (raw[1] == 'T' || raw[1] == 't') && (raw[2] == 'O' || raw[2] == 'o') &&
          (raw[3] == 'R' || raw[3] == 'r') && (raw[4] == 'E' || raw[4] == 'e') &&
          (raw[5] == 'D' || raw[5] == 'd')) {
        static_cast<void>(Consume());
        storage = GeneratedColumnStorage::kStored;
      } else {
        return std::unexpected(Unexpected(storage_tok, ParseExpectation::kConstraint));
      }
    }
    payload = GeneratedColumnConstraint{
        .expression = *expression,
        .storage = storage,
    };
  } else if (constraint.kind == TokenKind::kNull) {
    static_cast<void>(Consume());
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = NullColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::kNot && Peek(1).kind == TokenKind::kDeferrable) {
    auto parsed_def = ParseDeferrableSubclause();
    if (!parsed_def.has_value()) {
      return std::unexpected(parsed_def.error());
    }
    payload = DeferrableColumnConstraint{.deferrable = *parsed_def};
  } else if (constraint.kind == TokenKind::kDeferrable) {
    auto parsed_def = ParseDeferrableSubclause();
    if (!parsed_def.has_value()) {
      return std::unexpected(parsed_def.error());
    }
    payload = DeferrableColumnConstraint{.deferrable = *parsed_def};
  } else if (constraint.kind == TokenKind::kNot) {
    static_cast<void>(Consume());
    TokenResult null_keyword = Expect(TokenKind::kNull, ParseExpectation::kConstraint);
    if (!null_keyword.has_value()) {
      return std::unexpected(null_keyword.error());
    }
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = NotNullColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::kPrimary) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::kKey, ParseExpectation::kConstraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    const SortOrder order = ParseSortOrder();
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    const bool autoincrement = ConsumeIf(TokenKind::kAutoincrement);
    payload = PrimaryKeyColumnConstraint{
        .order = order,
        .conflict = *conflict,
        .autoincrement = autoincrement,
    };
  } else if (constraint.kind == TokenKind::kUnique) {
    static_cast<void>(Consume());
    auto conflict = ParseConflictClause();
    if (!conflict.has_value()) {
      return std::unexpected(conflict.error());
    }
    payload = UniqueColumnConstraint{.conflict = *conflict};
  } else if (constraint.kind == TokenKind::kCheck) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis =
        Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    payload = CheckColumnConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::kDefault) {
    static_cast<void>(Consume());
    ExpressionResult expression = ParseDefaultValue();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    payload = DefaultColumnConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::kCollate) {
    static_cast<void>(Consume());
    TokenResult collation = ParseNameToken(NameClass::kIds);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    payload = CollateColumnConstraint{.collation = collation->span};
  } else if (constraint.kind == TokenKind::kReferences) {
    auto clause = ParseForeignKeyClause();
    if (!clause.has_value()) {
      return std::unexpected(clause.error());
    }
    payload = ForeignKeyColumnConstraint{.clause = std::move(*clause)};
  } else {
    return std::unexpected(Unexpected(constraint, ParseExpectation::kConstraint));
  }

  return ColumnConstraint{
      .span = MakeSpan(first.span.begin(), last_consumed_end_),
      .name = name,
      .payload = std::move(payload),
  };
}
std::expected<ColumnDefinition, ParseError> Parser::ParseColumnDefinition() {
  TokenResult name = ParseNameToken(NameClass::kNm);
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
  while (ConsumeIf(TokenKind::kComma)) {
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
  return kind == TokenKind::kConstraint || kind == TokenKind::kPrimary ||
         kind == TokenKind::kUnique || kind == TokenKind::kCheck || kind == TokenKind::kForeign;
}
std::expected<TableConstraint, ParseError> Parser::ParseTableConstraint() {
  const Token first = Peek();
  std::optional<SourceSpan> name;
  if (ConsumeIf(TokenKind::kConstraint)) {
    TokenResult parsed_name = ParseNameToken(NameClass::kNm);
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    name = parsed_name->span;
  }
  const Token constraint = Peek();
  TableConstraintPayload payload;

  if (constraint.kind == TokenKind::kPrimary) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::kKey, ParseExpectation::kConstraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    TokenResult left_parenthesis =
        Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    auto terms = ParseIndexedTerms();
    if (!terms.has_value()) {
      return std::unexpected(terms.error());
    }
    const bool autoincrement = ConsumeIf(TokenKind::kAutoincrement);
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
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
  } else if (constraint.kind == TokenKind::kUnique) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis =
        Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    auto terms = ParseIndexedTerms();
    if (!terms.has_value()) {
      return std::unexpected(terms.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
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
  } else if (constraint.kind == TokenKind::kCheck) {
    static_cast<void>(Consume());
    TokenResult left_parenthesis =
        Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    ExpressionResult expression = ParseGeneralExpression();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right_parenthesis.has_value()) {
      return std::unexpected(right_parenthesis.error());
    }
    auto ignored_conflict = ParseConflictClause();
    if (!ignored_conflict.has_value()) {
      return std::unexpected(ignored_conflict.error());
    }
    payload = CheckTableConstraint{.expression = *expression};
  } else if (constraint.kind == TokenKind::kForeign) {
    static_cast<void>(Consume());
    TokenResult key = Expect(TokenKind::kKey, ParseExpectation::kConstraint);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    TokenResult left_parenthesis =
        Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
    if (!left_parenthesis.has_value()) {
      return std::unexpected(left_parenthesis.error());
    }
    std::vector<SourceSpan> child_columns;
    while (true) {
      if (child_columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult col = ParseNameToken(NameClass::kNm);
      if (!col.has_value()) {
        return std::unexpected(col.error());
      }
      child_columns.push_back(col->span);
      if (!ConsumeIf(TokenKind::kComma)) {
        break;
      }
    }
    TokenResult right_parenthesis =
        Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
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
    return std::unexpected(Unexpected(constraint, ParseExpectation::kConstraint));
  }

  return TableConstraint{
      .span = MakeSpan(first.span.begin(), last_consumed_end_),
      .name = name,
      .payload = std::move(payload),
  };
}
bool Parser::IsStrictToken(Token token) const noexcept {
  return IsNameToken(token.kind, NameClass::kNm) &&
         EqualsAsciiCaseInsensitive(Text(token), "strict");
}
std::expected<ParsedTableOptions, ParseError> Parser::ParseTableOptions() {
  ParsedTableOptions options;
  bool require_option = ConsumeIf(TokenKind::kComma);
  while (true) {
    if (Peek().kind == TokenKind::kWithout) {
      static_cast<void>(Consume());
      const Token option = Peek();
      if (!IsNameToken(option.kind, NameClass::kNm)) {
        return std::unexpected(Unexpected(option, ParseExpectation::kTableOption));
      }
      static_cast<void>(Consume());
      if (!EqualsAsciiCaseInsensitive(Text(option), "rowid")) {
        return std::unexpected(Unexpected(option, ParseExpectation::kTableOption));
      }
      options.without_rowid = true;
    } else if (IsStrictToken(Peek())) {
      options.strict = true;
      static_cast<void>(Consume());
    } else if (require_option || IsNameToken(Peek().kind, NameClass::kNm)) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kTableOption));
    } else {
      break;
    }

    if (!ConsumeIf(TokenKind::kComma)) {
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
  NameResult name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  if (Peek().kind == TokenKind::kAs) {
    return std::unexpected(Unsupported(Peek()));
  }
  TokenResult left_parenthesis =
      Expect(TokenKind::kLeftParenthesis, ParseExpectation::kColumnDefinition);
  if (!left_parenthesis.has_value()) {
    return std::unexpected(left_parenthesis.error());
  }
  if (IsTableConstraintStart(Peek().kind) || Peek().kind == TokenKind::kRightParenthesis) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kColumnDefinition));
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
    if (!ConsumeIf(TokenKind::kComma)) {
      break;
    }
    if (Peek().kind == TokenKind::kRightParenthesis || Peek().kind == TokenKind::kComma) {
      return std::unexpected(Unexpected(Peek(), parsing_constraints
                                                    ? ParseExpectation::kConstraint
                                                    : ParseExpectation::kColumnDefinition));
    }
    if (IsTableConstraintStart(Peek().kind)) {
      parsing_constraints = true;
      auto constraint = ParseTableConstraint();
      if (!constraint.has_value()) {
        return std::unexpected(constraint.error());
      }
      constraints.push_back(std::move(*constraint));
    } else if (parsing_constraints) {
      return std::unexpected(Unexpected(Peek(), ParseExpectation::kConstraint));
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
      Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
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
  NameResult name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  TokenResult on = Expect(TokenKind::kOn, ParseExpectation::kStatement);
  if (!on.has_value()) {
    return std::unexpected(on.error());
  }
  NameResult table = ParseQualifiedName(1U, NameClass::kNm);
  if (!table.has_value()) {
    return std::unexpected(table.error());
  }
  TokenResult left_parenthesis = Expect(TokenKind::kLeftParenthesis, ParseExpectation::kExpression);
  if (!left_parenthesis.has_value()) {
    return std::unexpected(left_parenthesis.error());
  }
  auto terms = ParseIndexedTerms();
  if (!terms.has_value()) {
    return std::unexpected(terms.error());
  }
  TokenResult right_parenthesis =
      Expect(TokenKind::kRightParenthesis, ParseExpectation::kCommaOrRightParenthesis);
  if (!right_parenthesis.has_value()) {
    return std::unexpected(right_parenthesis.error());
  }
  std::optional<ExpressionId> where;
  if (ConsumeIf(TokenKind::kWhere)) {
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
  if (Peek().kind != TokenKind::kSemicolon && Peek().kind != TokenKind::kEndOfInput) {
    NameResult name = ParseQualifiedName(2U, NameClass::kNm);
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
StatementResult Parser::ParseCreateView(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  std::vector<SourceSpan> columns;
  if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    while (true) {
      if (columns.size() >= options_.maximum_columns) {
        return std::unexpected(ResourceLimit(Peek()));
      }
      TokenResult column = ParseNameToken(NameClass::kNm);
      if (!column.has_value()) {
        return std::unexpected(column.error());
      }
      columns.push_back(column->span);
      if (ConsumeIf(TokenKind::kComma)) {
        continue;
      }
      TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
      if (!right.has_value()) {
        return std::unexpected(right.error());
      }
      break;
    }
  }
  TokenResult as_keyword = Expect(TokenKind::kAs, ParseExpectation::kStatement);
  if (!as_keyword.has_value()) {
    return std::unexpected(as_keyword.error());
  }
  auto select = ParseSelectQuery(true);
  if (!select.has_value()) {
    return std::unexpected(select.error());
  }
  const ByteOffset end = select->span.end();
  const SelectQueryId query_id{select_queries_.size()};
  select_queries_.push_back(std::move(*select));
  return CreateViewStatement{
      .span = MakeSpan(create_keyword.span.begin(), end),
      .temporary = temporary,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .columns = std::move(columns),
      .query = query_id,
  };
}
StatementResult Parser::ParseCreateTrigger(Token create_keyword, bool temporary) {
  auto if_not_exists = ParseIfNotExists();
  if (!if_not_exists.has_value()) {
    return std::unexpected(if_not_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  TriggerTiming timing = TriggerTiming::kBefore;
  if (ConsumeIf(TokenKind::kBefore)) {
    timing = TriggerTiming::kBefore;
  } else if (ConsumeIf(TokenKind::kAfter)) {
    timing = TriggerTiming::kAfter;
  } else if (ConsumeIf(TokenKind::kInstead)) {
    TokenResult of_keyword = Expect(TokenKind::kOf, ParseExpectation::kStatement);
    if (!of_keyword.has_value()) {
      return std::unexpected(of_keyword.error());
    }
    timing = TriggerTiming::kInsteadOf;
  }
  TriggerEvent event = TriggerEvent::kInsert;
  std::vector<SourceSpan> update_columns;
  if (ConsumeIf(TokenKind::kInsert)) {
    event = TriggerEvent::kInsert;
  } else if (ConsumeIf(TokenKind::kDelete)) {
    event = TriggerEvent::kDelete;
  } else if (ConsumeIf(TokenKind::kUpdate)) {
    event = TriggerEvent::kUpdate;
    if (ConsumeIf(TokenKind::kOf)) {
      while (true) {
        if (update_columns.size() >= options_.maximum_columns) {
          return std::unexpected(ResourceLimit(Peek()));
        }
        TokenResult column = ParseNameToken(NameClass::kNm);
        if (!column.has_value()) {
          return std::unexpected(column.error());
        }
        update_columns.push_back(column->span);
        if (!ConsumeIf(TokenKind::kComma)) {
          break;
        }
      }
    }
  } else {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }
  TokenResult on_keyword = Expect(TokenKind::kOn, ParseExpectation::kStatement);
  if (!on_keyword.has_value()) {
    return std::unexpected(on_keyword.error());
  }
  auto target = ParseQualifiedName(1U, NameClass::kNm);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  bool for_each_row = false;
  if (ConsumeIf(TokenKind::kFor)) {
    TokenResult each_keyword = Expect(TokenKind::kEach, ParseExpectation::kStatement);
    if (!each_keyword.has_value()) {
      return std::unexpected(each_keyword.error());
    }
    TokenResult row_keyword = Expect(TokenKind::kRow, ParseExpectation::kStatement);
    if (!row_keyword.has_value()) {
      return std::unexpected(row_keyword.error());
    }
    for_each_row = true;
  }
  std::optional<ExpressionId> when_expr;
  if (ConsumeIf(TokenKind::kWhen)) {
    ExpressionResult parsed_when = ParseGeneralExpression();
    if (!parsed_when.has_value()) {
      return std::unexpected(parsed_when.error());
    }
    when_expr = *parsed_when;
  }
  TokenResult begin_keyword = Expect(TokenKind::kBegin, ParseExpectation::kStatement);
  if (!begin_keyword.has_value()) {
    return std::unexpected(begin_keyword.error());
  }
  std::vector<TriggerBodyStatement> body;
  while (Peek().kind != TokenKind::kEnd) {
    const Token stmt_token = Peek();
    if (stmt_token.kind == TokenKind::kIllegal) {
      return std::unexpected(IllegalToken(stmt_token));
    }
    std::optional<WithClause> with_clause;
    if (stmt_token.kind == TokenKind::kWith) {
      auto parsed_with = ParseWithClause();
      if (!parsed_with.has_value()) {
        return std::unexpected(parsed_with.error());
      }
      with_clause = std::move(*parsed_with);
    }
    const Token next = Peek();
    if (next.kind == TokenKind::kSelect || next.kind == TokenKind::kValues) {
      SelectQueryResult query = with_clause.has_value()
                                    ? ParseSelectQueryWithClause(std::move(*with_clause))
                                    : ParseSelectQuery(false);
      if (!query.has_value()) {
        return std::unexpected(query.error());
      }
      const SelectQueryId query_id{select_queries_.size()};
      select_queries_.push_back(std::move(*query));
      body.emplace_back(query_id);
    } else if (next.kind == TokenKind::kInsert || next.kind == TokenKind::kReplace) {
      StatementResult stmt = ParseInsert(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<InsertStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::kUpdate) {
      StatementResult stmt = ParseUpdate(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<UpdateStatement>(std::move(*stmt)));
    } else if (next.kind == TokenKind::kDelete) {
      StatementResult stmt = ParseDelete(std::move(with_clause));
      if (!stmt.has_value()) {
        return std::unexpected(stmt.error());
      }
      body.emplace_back(std::get<DeleteStatement>(std::move(*stmt)));
    } else {
      return std::unexpected(Unexpected(next, ParseExpectation::kStatement));
    }
    TokenResult semi = Expect(TokenKind::kSemicolon, ParseExpectation::kStatement);
    if (!semi.has_value()) {
      return std::unexpected(semi.error());
    }
  }
  if (body.empty()) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }
  TokenResult end_keyword = Expect(TokenKind::kEnd, ParseExpectation::kStatement);
  if (!end_keyword.has_value()) {
    return std::unexpected(end_keyword.error());
  }
  return CreateTriggerStatement{
      .span = MakeSpan(create_keyword.span.begin(), end_keyword->span.end()),
      .temporary = temporary,
      .if_not_exists = *if_not_exists,
      .name = std::move(*name),
      .timing = timing,
      .event = event,
      .update_columns = std::move(update_columns),
      .target = std::move(*target),
      .for_each_row = for_each_row,
      .when = when_expr,
      .body = std::move(body),
  };
}
std::expected<bool, ParseError> Parser::ParseIfExists() {
  if (!ConsumeIf(TokenKind::kIf)) {
    return false;
  }
  TokenResult exists = Expect(TokenKind::kExists, ParseExpectation::kStatement);
  if (!exists.has_value()) {
    return std::unexpected(exists.error());
  }
  return true;
}
StatementResult Parser::ParseDrop() {
  const Token drop_keyword = Consume();
  const Token kind_token = Peek();
  DropObjectKind kind = DropObjectKind::kView;
  if (kind_token.kind == TokenKind::kView) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kView;
  } else if (kind_token.kind == TokenKind::kTrigger) {
    static_cast<void>(Consume());
    kind = DropObjectKind::kTrigger;
  } else if (kind_token.kind == TokenKind::kTable || kind_token.kind == TokenKind::kIndex) {
    return std::unexpected(Unsupported(kind_token));
  } else {
    return std::unexpected(Unexpected(kind_token, ParseExpectation::kStatement));
  }
  auto if_exists = ParseIfExists();
  if (!if_exists.has_value()) {
    return std::unexpected(if_exists.error());
  }
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const ByteOffset end = name->span.end();
  return DropStatement{
      .span = MakeSpan(drop_keyword.span.begin(), end),
      .kind = kind,
      .if_exists = *if_exists,
      .name = std::move(*name),
  };
}
StatementResult Parser::ParsePragma() {
  const Token pragma_keyword = Consume();
  auto name = ParseQualifiedName(2U, NameClass::kNm);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const auto parse_pragma_value = [this]() -> std::expected<SourceSpan, ParseError> {
    const Token first = Peek();
    if (first.kind == TokenKind::kPlus || first.kind == TokenKind::kMinus) {
      static_cast<void>(Consume());
      const Token num = Peek();
      if (num.kind != TokenKind::kInteger && num.kind != TokenKind::kFloat &&
          num.kind != TokenKind::kQuotedNumber) {
        return std::unexpected(Unexpected(num, ParseExpectation::kExpression));
      }
      static_cast<void>(Consume());
      return MakeSpan(first.span.begin(), num.span.end());
    }
    if (first.kind == TokenKind::kInteger || first.kind == TokenKind::kFloat ||
        first.kind == TokenKind::kQuotedNumber || first.kind == TokenKind::kString ||
        first.kind == TokenKind::kIdentifier || IsKeyword(first.kind) ||
        IsNameToken(first.kind, NameClass::kNm)) {
      static_cast<void>(Consume());
      return first.span;
    }
    return std::unexpected(Unexpected(first, ParseExpectation::kExpression));
  };
  std::optional<SourceSpan> value;
  bool has_value = false;
  bool is_call_syntax = false;
  ByteOffset end = name->span.end();
  if (ConsumeIf(TokenKind::kEquality)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    value = *parsed;
    has_value = true;
    end = parsed->end();
  } else if (ConsumeIf(TokenKind::kLeftParenthesis)) {
    auto parsed = parse_pragma_value();
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    TokenResult right = Expect(TokenKind::kRightParenthesis, ParseExpectation::kRightParenthesis);
    if (!right.has_value()) {
      return std::unexpected(right.error());
    }
    value = *parsed;
    has_value = true;
    is_call_syntax = true;
    end = right->span.end();
  }
  return PragmaStatement{
      .span = MakeSpan(pragma_keyword.span.begin(), end),
      .name = std::move(*name),
      .value = value,
      .has_value = has_value,
      .is_call_syntax = is_call_syntax,
  };
}
StatementResult Parser::ParseCreate() {
  const Token create_keyword = Consume();
  bool temporary = false;
  if (ConsumeIf(TokenKind::kTemp)) {
    temporary = true;
  }
  if (ConsumeIf(TokenKind::kTable)) {
    return ParseCreateTable(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::kView)) {
    return ParseCreateView(create_keyword, temporary);
  }
  if (ConsumeIf(TokenKind::kTrigger)) {
    return ParseCreateTrigger(create_keyword, temporary);
  }
  if (temporary) {
    return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
  }

  bool unique = false;
  if (ConsumeIf(TokenKind::kUnique)) {
    unique = true;
  }
  if (ConsumeIf(TokenKind::kIndex)) {
    return ParseCreateIndex(create_keyword, unique);
  }
  if (!unique && Peek().kind == TokenKind::kVirtual) {
    return std::unexpected(Unsupported(Peek()));
  }
  return std::unexpected(Unexpected(Peek(), ParseExpectation::kStatement));
}

}  // namespace modern_sqlite::syntax_detail
