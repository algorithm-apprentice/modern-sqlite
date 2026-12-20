#include "tests/unit/syntax/ast_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace ast_test_support;

TEST(SyntaxTree, OwnsInListReferencesAndRejectsMalformedSpansAndFunctionProvenance) {
  constexpr std::string_view source = "SELECT 1 IN (2,3)";
  const auto operand = FindSpan(source, "1");
  const auto first = FindSpan(source, "2");
  const auto second = FindSpan(source, "3");
  const auto list = FindSpan(source, "(2,3)");
  const auto membership_span = Span(operand.begin().value(), source.size());
  for (std::size_t fault = 0; fault < 8U; ++fault) {
    SCOPED_TRACE(fault);
    std::vector<Expression> expressions;
    for (const auto span : {operand, first, second}) {
      expressions.push_back(Expression{
          .span = span,
          .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = span},
      });
    }
    InExpression membership{
        .operand = ExpressionId{fault == 1U ? 3U : 0U},
        .values = {ExpressionId{1}, ExpressionId{2}},
        .operator_span = fault == 2U ? list : FindSpan(source, "IN"),
        .list_span = fault == 3U ? Span(0, source.size()) : list,
        .has_local_function = fault == 4U,
    };
    if (fault == 5U) {
      std::swap(membership.values[0], membership.values[1]);
    } else if (fault == 6U) {
      membership.values[0] = ExpressionId{3};
    } else if (fault == 7U) {
      expressions[0].payload = WildcardExpression{.asterisk = operand};
    }
    expressions.push_back(Expression{.span = membership_span, .payload = std::move(membership)});
    const auto tree =
        SyntaxTree::Create(std::string{source}, std::move(expressions),
                           SelectStatement{
                               .span = Span(0, source.size()),
                               .first =
                                   SelectCore{
                                       .span = Span(0, source.size()),
                                       .result_columns = {ResultColumn{
                                           .span = membership_span, .expression = ExpressionId{3}}},
                                   },
                           });
    if (fault == 0U) {
      ASSERT_TRUE(tree.has_value()) << tree.error().ToString();
    } else {
      ASSERT_FALSE(tree.has_value());
      EXPECT_EQ(ErrorCode::Misuse, tree.error().code());
    }
  }
}

TEST(SyntaxTree, OwnsFlatNestedQueriesAndRejectsMalformedOwnership) {
  constexpr std::string_view source = "SELECT (SELECT 7)";
  const SourceSpan literal = FindSpan(source, "7");
  const SourceSpan expression = Span(7, source.size());
  const SourceSpan query_span = Span(8, literal.end().value());
  for (std::size_t fault = 0; fault < 6U; ++fault) {
    SCOPED_TRACE(fault);
    std::vector<Expression> expressions{
        Expression{.span = literal,
                   .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = literal}},
        Expression{
            .span = expression,
            .payload = SubqueryExpression{.query = SelectQueryId{fault == 1U ? 1U : 0U},
                                          .kind = fault == 4U ? static_cast<SubqueryKind>(255)
                                                              : SubqueryKind::Scalar}},
    };
    SelectStatement child{
        .span = fault == 5U ? Span(0, source.size()) : query_span,
        .first =
            SelectCore{
                .span = query_span,
                .result_columns = {ResultColumn{.span = literal,
                                                .expression = ExpressionId{fault == 2U ? 1U : 0U}}},
            },
    };
    std::vector<SelectStatement> queries{child};
    if (fault == 3U) {
      queries.push_back(child);
    }
    auto tree = SyntaxTree::Create(
        std::string{source}, std::move(expressions),
        SelectStatement{
            .span = Span(0, source.size()),
            .first = SelectCore{.span = Span(0, source.size()),
                                .result_columns = {ResultColumn{.span = expression,
                                                                .expression = ExpressionId{1}}}},
        },
        std::move(queries));
    if (fault == 0U) {
      ASSERT_TRUE(tree.has_value()) << tree.error().ToString();
      ASSERT_EQ(1U, tree->select_queries().size());
      EXPECT_EQ(query_span, tree->select_query(SelectQueryId{0}).span);
    } else {
      ASSERT_FALSE(tree.has_value());
      EXPECT_EQ(ErrorCode::Misuse, tree.error().code());
    }
  }
}

TEST(SyntaxTree, RejectsInvalidJoinOwnershipAndOperatorOrdering) {
  constexpr std::string_view sql = "SELECT 1 FROM a,b";
  const SourceSpan number = FindSpan(sql, "1");
  const SourceSpan left = FindSpan(sql, "a", 9U);
  const SourceSpan right = FindSpan(sql, "b");
  const SourceSpan comma = FindSpan(sql, ",");
  for (std::size_t fault = 0; fault < 4U; ++fault) {
    SCOPED_TRACE(fault);
    SelectCore core{
        .span = Span(0, sql.size()),
        .result_columns = {ResultColumn{.span = number, .expression = ExpressionId{0}}},
        .from =
            {
                TableSource{.span = left, .name = Name(left, {left})},
                TableSource{.span = right,
                            .name = Name(right, {right}),
                            .join = SourceJoinKind::Comma,
                            .join_span = comma},
            },
    };
    if (fault == 0U) {
      core.from[0].join = SourceJoinKind::Cross;
    } else if (fault == 1U) {
      core.from[1].join_span.reset();
    } else if (fault == 2U) {
      core.from[1].join = SourceJoinKind::First;
    } else {
      core.from[1].join_span = left;
    }
    std::vector<Expression> expressions{
        Expression{.span = number,
                   .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = number}},
    };
    const auto rejected =
        SyntaxTree::Create(std::string{sql}, std::move(expressions),
                           SelectStatement{.span = Span(0, sql.size()), .first = std::move(core)});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Misuse, rejected.error().code());
  }
}

TEST(SyntaxTree, ValidatesOwnedOnReferencesAndConditionOrdering) {
  constexpr std::string_view sql = "SELECT 1 FROM a LEFT JOIN b AS x ON 2";
  const SourceSpan result = FindSpan(sql, "1");
  const SourceSpan left = FindSpan(sql, "a", result.end().value());
  const SourceSpan right = FindSpan(sql, "b");
  const SourceSpan alias = FindSpan(sql, "x");
  const SourceSpan condition = FindSpan(sql, "2");
  for (std::size_t fault = 0; fault < 4U; ++fault) {
    SCOPED_TRACE(fault);
    SelectCore core{
        .span = Span(0, sql.size()),
        .result_columns = {ResultColumn{.span = result, .expression = ExpressionId{0}}},
        .from =
            {
                TableSource{.span = left, .name = Name(left, {left})},
                TableSource{.span = Span(right.begin().value(), condition.end().value()),
                            .name = Name(right, {right}),
                            .alias = alias,
                            .join = SourceJoinKind::Left,
                            .join_span = FindSpan(sql, "LEFT JOIN"),
                            .on = ExpressionId{1}},
            },
    };
    std::vector<Expression> expressions{
        Expression{.span = result,
                   .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = result}},
        Expression{.span = condition,
                   .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = condition}},
    };
    if (fault == 1U) {
      core.from[1].on = ExpressionId{2};
    } else if (fault == 2U) {
      core.from[1].span = Span(right.begin().value(), alias.end().value());
    } else if (fault == 3U) {
      expressions[1].span = alias;
      expressions[1].payload = IdentifierExpression{.name = Name(alias, {alias})};
    }
    const auto created =
        SyntaxTree::Create(std::string{sql}, std::move(expressions),
                           SelectStatement{.span = Span(0, sql.size()), .first = std::move(core)});
    if (fault == 0U) {
      ASSERT_TRUE(created.has_value()) << created.error().ToString();
    } else {
      ASSERT_FALSE(created.has_value());
      EXPECT_EQ(ErrorCode::Misuse, created.error().code());
    }
  }
}

TEST(SyntaxTree, ValidatesOwnedUsingNamesAndRejectsMixedJoinClauses) {
  constexpr std::string_view sql = "SELECT 1 FROM a LEFT JOIN b AS q USING(id,Name)";
  const SourceSpan result = FindSpan(sql, "1");
  const SourceSpan left = FindSpan(sql, "a", result.end().value());
  const SourceSpan right = FindSpan(sql, "b");
  const SourceSpan alias = FindSpan(sql, "q");
  const SourceSpan using_span = FindSpan(sql, "USING(id,Name)");
  for (std::size_t fault = 0; fault < 7U; ++fault) {
    SCOPED_TRACE(fault);
    SelectCore core{
        .span = Span(0, sql.size()),
        .result_columns = {ResultColumn{.span = result, .expression = ExpressionId{0}}},
        .from =
            {
                TableSource{.span = left, .name = Name(left, {left})},
                TableSource{.span = Span(right.begin().value(), sql.size()),
                            .name = Name(right, {right}),
                            .alias = alias,
                            .join = SourceJoinKind::Left,
                            .join_span = FindSpan(sql, "LEFT JOIN"),
                            .using_clause = JoinUsingClause{.span = using_span,
                                                            .columns = {FindSpan(sql, "id"),
                                                                        FindSpan(sql, "Name")}}},
            },
    };
    auto& clause = *core.from[1].using_clause;
    if (fault == 1U) {
      clause.columns.clear();
    } else if (fault == 2U) {
      std::swap(clause.columns[0], clause.columns[1]);
    } else if (fault == 3U) {
      clause.span = right;
    } else if (fault == 4U) {
      core.from[1].on = ExpressionId{0};
    } else if (fault == 5U) {
      clause.columns[0] = left;
    } else if (fault == 6U) {
      core.from[0].natural = true;
    }
    std::vector<Expression> expressions{
        Expression{.span = result,
                   .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = result}},
    };
    const auto created =
        SyntaxTree::Create(std::string{sql}, std::move(expressions),
                           SelectStatement{.span = Span(0, sql.size()), .first = std::move(core)});
    if (fault == 0U) {
      ASSERT_TRUE(created.has_value()) << created.error().ToString();
    } else {
      ASSERT_FALSE(created.has_value());
      EXPECT_EQ(ErrorCode::Misuse, created.error().code());
    }
  }
}

TEST(SyntaxTree, OwnsExactRawSourceAndPreservesTokenSpellings) {
  std::string expected{"SELECT "};
  const std::size_t identifier_begin = expected.size();
  expected.push_back('"');
  expected.push_back(static_cast<char>(0xFF));
  expected.push_back('"');
  const std::size_t identifier_end = expected.size();
  expected.append(", 'a''b', 1_000, x'00fF';");

  const SourceSpan statement_span = Span(0, expected.size() - 1U);
  const SourceSpan identifier_span = Span(identifier_begin, identifier_end);
  const SourceSpan string_span = FindSpan(expected, "'a''b'");
  const SourceSpan integer_span = FindSpan(expected, "1_000");
  const SourceSpan blob_span = FindSpan(expected, "x'00fF'");

  auto result = [&]() {
    std::string source = expected;
    std::vector<Expression> expressions{
        Expression{
            .span = identifier_span,
            .payload =
                IdentifierExpression{
                    .name = Name(identifier_span, {identifier_span}),
                },
        },
        Expression{
            .span = string_span,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::String,
                    .token = string_span,
                },
        },
        Expression{
            .span = integer_span,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = integer_span,
                },
        },
        Expression{
            .span = blob_span,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Blob,
                    .token = blob_span,
                },
        },
    };
    Statement statement = SelectStatement{
        .span = statement_span,
        .first =
            SelectCore{
                .span = statement_span,
                .quantifier = SelectQuantifier::Default,
                .result_columns =
                    {
                        ResultColumn{.span = identifier_span, .expression = ExpressionId{0}},
                        ResultColumn{.span = string_span, .expression = ExpressionId{1}},
                        ResultColumn{.span = integer_span, .expression = ExpressionId{2}},
                        ResultColumn{.span = blob_span, .expression = ExpressionId{3}},
                    },
            },
    };
    return SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement));
  }();

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  EXPECT_EQ(expected, result->source().bytes());
  ASSERT_EQ(4U, result->expressions().size());

  const auto raw_identifier = Slice(result->source(), identifier_span);
  const auto raw_string = Slice(result->source(), string_span);
  const auto raw_integer = Slice(result->source(), integer_span);
  const auto raw_blob = Slice(result->source(), blob_span);
  ASSERT_TRUE(raw_identifier.has_value());
  ASSERT_TRUE(raw_string.has_value());
  ASSERT_TRUE(raw_integer.has_value());
  ASSERT_TRUE(raw_blob.has_value());
  EXPECT_EQ(std::string_view{expected}.substr(identifier_begin, identifier_span.length().value()),
            raw_identifier->bytes());
  EXPECT_EQ("'a''b'", raw_string->bytes());
  EXPECT_EQ("1_000", raw_integer->bytes());
  EXPECT_EQ("x'00fF'", raw_blob->bytes());
}

TEST(SyntaxTree, UsesStatementLocalSpansForLaterStatements) {
  std::string input{" -- first\nSELECT 0; /* gap */ SELECT '"};
  input.push_back(static_cast<char>(0xFE));
  input.append("'; SELECT 2");

  const std::size_t statement_begin = input.find("SELECT '");
  ASSERT_NE(std::string::npos, statement_begin);
  const std::size_t statement_end = input.find(';', statement_begin) + 1U;
  ASSERT_NE(0U, statement_end);
  const std::size_t absolute_literal_begin = input.find('\'', statement_begin);
  const std::size_t absolute_literal_end = input.find('\'', absolute_literal_begin + 1U) + 1U;

  std::string source = input.substr(statement_begin, statement_end - statement_begin);
  const SourceSpan literal_span =
      Span(absolute_literal_begin - statement_begin, absolute_literal_end - statement_begin);
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  std::vector<Expression> expressions{
      Expression{
          .span = literal_span,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::String,
                  .token = literal_span,
              },
      },
  };

  auto result =
      SyntaxTree::Create(std::move(source), std::move(expressions),
                         SingleResultSelect(statement_span, literal_span, ExpressionId{0}));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  EXPECT_EQ(input.substr(statement_begin, statement_end - statement_begin),
            result->source().bytes());
  const auto literal = Slice(result->source(), literal_span);
  ASSERT_TRUE(literal.has_value());
  EXPECT_EQ(3U, literal->size_bytes());
  EXPECT_EQ(static_cast<unsigned char>(0xFE), static_cast<unsigned char>(literal->bytes()[1]));
}

TEST(SyntaxTree, RepresentsEveryLiteralKindWithoutDecoding) {
  struct Case {
    LiteralKind kind;
    std::string_view token;
  };
  constexpr std::array cases{
      Case{.kind = LiteralKind::Null, .token = "NULL"},
      Case{.kind = LiteralKind::Integer, .token = "0x7f"},
      Case{.kind = LiteralKind::Real, .token = "1_2.5e+2"},
      Case{.kind = LiteralKind::String, .token = "'text'"},
      Case{.kind = LiteralKind::Blob, .token = "x'CAFE'"},
      Case{.kind = LiteralKind::CurrentDate, .token = "CURRENT_DATE"},
      Case{.kind = LiteralKind::CurrentTime, .token = "CURRENT_TIME"},
      Case{.kind = LiteralKind::CurrentTimestamp, .token = "CURRENT_TIMESTAMP"},
      Case{.kind = LiteralKind::True, .token = "TRUE"},
      Case{.kind = LiteralKind::False, .token = "FALSE"},
  };

  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.token);
    std::string source = "SELECT ";
    source.append(test_case.token);
    const SourceSpan token = Span(7, source.size());
    std::vector<Expression> expressions{
        Expression{
            .span = token,
            .payload =
                LiteralExpression{
                    .kind = test_case.kind,
                    .token = token,
                },
        },
    };
    auto result = SyntaxTree::Create(
        std::move(source), std::move(expressions),
        SingleResultSelect(Span(0, token.end().value()), token, ExpressionId{0}));

    ASSERT_TRUE(result.has_value()) << result.error().ToString();
    const auto& literal = std::get<LiteralExpression>(result->expression(ExpressionId{0}).payload);
    EXPECT_EQ(test_case.kind, literal.kind);
    const auto text = Slice(result->source(), literal.token);
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(test_case.token, text->bytes());
  }
}

TEST(SyntaxTree, RepresentsTypedExpressionPayloadsInPostorder) {
  const std::string source =
      "SELECT -1 + ?1, (fn(DISTINCT col) COLLATE nocase) AS result, table.* "
      "FROM main.items AS i;";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan literal = FindSpan(source, "1");
  const SourceSpan variable = FindSpan(source, "?1");
  const SourceSpan identifier = FindSpan(source, "col");
  const SourceSpan wildcard = FindSpan(source, "table.*");
  const SourceSpan qualifier = FindSpan(source, "table");
  const SourceSpan asterisk = Span(wildcard.end().value() - 1U, wildcard.end().value());
  const SourceSpan unary = FindSpan(source, "-1");
  const SourceSpan binary = FindSpan(source, "-1 + ?1");
  const SourceSpan function = FindSpan(source, "fn(DISTINCT col)");
  const SourceSpan function_name = FindSpan(source, "fn");
  const SourceSpan collate = FindSpan(source, "fn(DISTINCT col) COLLATE nocase");
  const SourceSpan collate_keyword = FindSpan(source, "COLLATE");
  const SourceSpan collation = FindSpan(source, "nocase");
  const SourceSpan parenthesized = FindSpan(source, "(fn(DISTINCT col) COLLATE nocase)");
  const SourceSpan second_result = FindSpan(source, "(fn(DISTINCT col) COLLATE nocase) AS result");
  const SourceSpan alias = FindSpan(source, "result");
  const SourceSpan source_clause = FindSpan(source, "main.items AS i");
  const SourceSpan source_name = FindSpan(source, "main.items");
  const SourceSpan main_part = FindSpan(source, "main");
  const SourceSpan items_part = FindSpan(source, "items");
  const SourceSpan source_alias_suffix = FindSpan(source, " AS i", source_name.end().value());
  const SourceSpan source_alias =
      Span(source_alias_suffix.end().value() - 1U, source_alias_suffix.end().value());

  std::vector<Expression> expressions{
      Expression{
          .span = literal,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = literal,
              },
      },
      Expression{
          .span = variable,
          .payload = VariableExpression{.token = variable},
      },
      Expression{
          .span = identifier,
          .payload =
              IdentifierExpression{
                  .name = Name(identifier, {identifier}),
              },
      },
      Expression{
          .span = wildcard,
          .payload =
              WildcardExpression{
                  .asterisk = asterisk,
                  .qualifier = Name(qualifier, {qualifier}),
              },
      },
      Expression{
          .span = unary,
          .payload =
              UnaryExpression{
                  .op = UnaryOperator::Negative,
                  .operator_span = Span(unary.begin().value(), unary.begin().value() + 1U),
                  .operand = ExpressionId{0},
              },
      },
      Expression{
          .span = binary,
          .payload =
              BinaryExpression{
                  .op = BinaryOperator::Add,
                  .operator_span = FindSpan(source, "+"),
                  .left = ExpressionId{4},
                  .right = ExpressionId{1},
              },
      },
      Expression{
          .span = function,
          .payload =
              FunctionCallExpression{
                  .name = Name(function_name, {function_name}),
                  .arguments = {ExpressionId{2}},
                  .distinct = true,
              },
      },
      Expression{
          .span = collate,
          .payload =
              CollateExpression{
                  .operand = ExpressionId{6},
                  .keyword = collate_keyword,
                  .collation = collation,
              },
      },
      Expression{
          .span = parenthesized,
          .payload = ParenthesizedExpression{.inner = ExpressionId{7}},
      },
  };
  Statement statement = SelectStatement{
      .span = statement_span,
      .first =
          SelectCore{
              .span = statement_span,
              .quantifier = SelectQuantifier::Default,
              .result_columns =
                  {
                      ResultColumn{.span = binary, .expression = ExpressionId{5}},
                      ResultColumn{
                          .span = second_result,
                          .expression = ExpressionId{8},
                          .alias = alias,
                      },
                      ResultColumn{.span = wildcard, .expression = ExpressionId{3}},
                  },
              .from = {TableSource{
                  .span = source_clause,
                  .name = Name(source_name, {main_part, items_part}),
                  .alias = source_alias,
              }},
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  EXPECT_TRUE(
      std::holds_alternative<LiteralExpression>(result->expression(ExpressionId{0}).payload));
  EXPECT_TRUE(
      std::holds_alternative<VariableExpression>(result->expression(ExpressionId{1}).payload));
  EXPECT_TRUE(
      std::holds_alternative<IdentifierExpression>(result->expression(ExpressionId{2}).payload));
  EXPECT_TRUE(
      std::holds_alternative<WildcardExpression>(result->expression(ExpressionId{3}).payload));
  EXPECT_TRUE(std::holds_alternative<UnaryExpression>(result->expression(ExpressionId{4}).payload));
  EXPECT_TRUE(
      std::holds_alternative<BinaryExpression>(result->expression(ExpressionId{5}).payload));
  const auto& call = std::get<FunctionCallExpression>(result->expression(ExpressionId{6}).payload);
  EXPECT_TRUE(call.distinct);
  ASSERT_EQ(1U, call.arguments.size());
  EXPECT_EQ(ExpressionId{2}, call.arguments.front());
  EXPECT_EQ(ExpressionId{6},
            std::get<CollateExpression>(result->expression(ExpressionId{7}).payload).operand);
  EXPECT_EQ(ExpressionId{7},
            std::get<ParenthesizedExpression>(result->expression(ExpressionId{8}).payload).inner);
}

TEST(SyntaxTree, RepresentsSelectClausesAndNormalizesLimitOperands) {
  const std::string source =
      "SELECT DISTINCT a AS x FROM main.t AS source WHERE a > 0 LIMIT 10 OFFSET 2;";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan result_identifier = FindSpan(source, "a");
  const SourceSpan result_column = FindSpan(source, "a AS x");
  const SourceSpan result_alias = FindSpan(source, "x");
  const SourceSpan table_source = FindSpan(source, "main.t AS source");
  const SourceSpan table_name = FindSpan(source, "main.t");
  const SourceSpan main_part = FindSpan(source, "main");
  const SourceSpan table_part = FindSpan(source, "t", table_name.begin().value());
  const SourceSpan table_alias = FindSpan(source, "source");
  const SourceSpan where_expression = FindSpan(source, "a > 0");
  const SourceSpan where_identifier = FindSpan(source, "a", where_expression.begin().value());
  const SourceSpan where_literal = FindSpan(source, "0", where_expression.begin().value());
  const SourceSpan limit_value = FindSpan(source, "10");
  const SourceSpan offset_value = FindSpan(source, "2");
  const SourceSpan limit_clause = FindSpan(source, "LIMIT 10 OFFSET 2");

  std::vector<Expression> expressions{
      Expression{
          .span = result_identifier,
          .payload =
              IdentifierExpression{
                  .name = Name(result_identifier, {result_identifier}),
              },
      },
      Expression{
          .span = where_identifier,
          .payload =
              IdentifierExpression{
                  .name = Name(where_identifier, {where_identifier}),
              },
      },
      Expression{
          .span = where_literal,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = where_literal,
              },
      },
      Expression{
          .span = where_expression,
          .payload =
              BinaryExpression{
                  .op = BinaryOperator::Greater,
                  .operator_span = FindSpan(source, ">"),
                  .left = ExpressionId{1},
                  .right = ExpressionId{2},
              },
      },
      Expression{
          .span = limit_value,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = limit_value,
              },
      },
      Expression{
          .span = offset_value,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = offset_value,
              },
      },
  };
  Statement statement = SelectStatement{
      .span = statement_span,
      .first =
          SelectCore{
              .span = FindSpan(source, "SELECT DISTINCT a AS x FROM main.t AS source WHERE a > 0"),
              .quantifier = SelectQuantifier::Distinct,
              .result_columns =
                  {
                      ResultColumn{
                          .span = result_column,
                          .expression = ExpressionId{0},
                          .alias = result_alias,
                      },
                  },
              .from = {TableSource{
                  .span = table_source,
                  .name = Name(table_name, {main_part, table_part}),
                  .alias = table_alias,
              }},
              .where = ExpressionId{3},
          },
      .limit =
          LimitClause{
              .span = limit_clause,
              .limit = ExpressionId{4},
              .offset = ExpressionId{5},
              .syntax = LimitSyntax::OffsetKeyword,
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& select = std::get<SelectStatement>(result->statement());
  const auto& core = std::get<SelectCore>(select.first);
  EXPECT_EQ(SelectQuantifier::Distinct, core.quantifier);
  ASSERT_EQ(1U, core.from.size());
  EXPECT_EQ(table_alias, core.from.front().alias);
  EXPECT_EQ(ExpressionId{3}, core.where);
  ASSERT_TRUE(select.limit.has_value());
  EXPECT_EQ(ExpressionId{4}, select.limit->limit);
  EXPECT_EQ(ExpressionId{5}, select.limit->offset);
  EXPECT_EQ(LimitSyntax::OffsetKeyword, select.limit->syntax);
}

TEST(SyntaxTree, RepresentsAggregateClausesAndFunctionModifiers) {
  const std::string source =
      "SELECT f(x ORDER BY y DESC NULLS LAST) FILTER (WHERE z) "
      "FROM t WHERE w GROUP BY g HAVING h";
  const SourceSpan function = FindSpan(source, "f(x ORDER BY y DESC NULLS LAST) FILTER (WHERE z)");
  const SourceSpan function_name = FindSpan(source, "f");
  const SourceSpan argument = FindSpan(source, "x");
  const SourceSpan ordering = FindSpan(source, "y DESC NULLS LAST");
  const SourceSpan order_expression = FindSpan(source, "y");
  const SourceSpan filter = FindSpan(source, "z");
  const SourceSpan where = FindSpan(source, "w");
  const SourceSpan group = FindSpan(source, "g");
  const SourceSpan having = FindSpan(source, "h");
  const SourceSpan table = FindSpan(source, "t", function.end().value());

  std::vector<Expression> expressions{
      Expression{
          .span = argument,
          .payload = IdentifierExpression{.name = Name(argument, {argument})},
      },
      Expression{
          .span = order_expression,
          .payload = IdentifierExpression{.name = Name(order_expression, {order_expression})},
      },
      Expression{
          .span = filter,
          .payload = IdentifierExpression{.name = Name(filter, {filter})},
      },
      Expression{
          .span = function,
          .payload =
              FunctionCallExpression{
                  .name = Name(function_name, {function_name}),
                  .arguments = {ExpressionId{0}},
                  .order_by =
                      {
                          OrderingTerm{
                              .span = ordering,
                              .expression = ExpressionId{1},
                              .order = SortOrder::Descending,
                              .null_order = NullOrder::Last,
                          },
                      },
                  .filter = ExpressionId{2},
              },
      },
      Expression{
          .span = where,
          .payload = IdentifierExpression{.name = Name(where, {where})},
      },
      Expression{
          .span = group,
          .payload = IdentifierExpression{.name = Name(group, {group})},
      },
      Expression{
          .span = having,
          .payload = IdentifierExpression{.name = Name(having, {having})},
      },
  };
  Statement statement = SelectStatement{
      .span = Span(0, source.size()),
      .first =
          SelectCore{
              .span = Span(0, source.size()),
              .result_columns =
                  {
                      ResultColumn{.span = function, .expression = ExpressionId{3}},
                  },
              .from = {TableSource{
                  .span = table,
                  .name = Name(table, {table}),
              }},
              .where = ExpressionId{4},
              .group_by = {ExpressionId{5}},
              .having = ExpressionId{6},
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& select = std::get<SelectStatement>(result->statement());
  const auto& core = std::get<SelectCore>(select.first);
  ASSERT_EQ(1U, core.group_by.size());
  EXPECT_EQ(ExpressionId{5}, core.group_by[0]);
  EXPECT_EQ(ExpressionId{6}, core.having);
  const auto& call = std::get<FunctionCallExpression>(result->expression(ExpressionId{3}).payload);
  ASSERT_EQ(1U, call.order_by.size());
  EXPECT_EQ(ExpressionId{1}, call.order_by[0].expression);
  EXPECT_EQ(ExpressionId{2}, call.filter);
}

TEST(SyntaxTree, PreservesCommaLimitSyntaxWithNormalizedOperands) {
  const std::string source = "SELECT 1 LIMIT 2, 3";
  const SourceSpan result_value = FindSpan(source, "1");
  const SourceSpan source_offset = FindSpan(source, "2");
  const SourceSpan normalized_limit = FindSpan(source, "3");
  std::vector<Expression> expressions{
      Expression{
          .span = result_value,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = result_value,
              },
      },
      Expression{
          .span = source_offset,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = source_offset,
              },
      },
      Expression{
          .span = normalized_limit,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = normalized_limit,
              },
      },
  };
  Statement statement = SelectStatement{
      .span = Span(0, source.size()),
      .first =
          SelectCore{
              .span = FindSpan(source, "SELECT 1"),
              .result_columns =
                  {
                      ResultColumn{.span = result_value, .expression = ExpressionId{0}},
                  },
          },
      .limit =
          LimitClause{
              .span = FindSpan(source, "LIMIT 2, 3"),
              .limit = ExpressionId{2},
              .offset = ExpressionId{1},
              .syntax = LimitSyntax::Comma,
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& select = std::get<SelectStatement>(result->statement());
  ASSERT_TRUE(select.limit.has_value());
  const auto& limit = *select.limit;
  EXPECT_EQ(ExpressionId{2}, limit.limit);
  EXPECT_EQ(ExpressionId{1}, limit.offset);
  EXPECT_EQ(LimitSyntax::Comma, limit.syntax);
}

TEST(SyntaxTree, RepresentsValuesAndLeftAssociatedCompoundTerms) {
  const std::string source = "VALUES(1),(2) UNION SELECT 3";
  const SourceSpan first = FindSpan(source, "1");
  const SourceSpan second = FindSpan(source, "2");
  const SourceSpan third = FindSpan(source, "3");
  std::vector<Expression> expressions{
      Expression{
          .span = first,
          .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = first},
      },
      Expression{
          .span = second,
          .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = second},
      },
      Expression{
          .span = third,
          .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = third},
      },
  };
  Statement statement = SelectStatement{
      .span = Span(0, source.size()),
      .first =
          ValuesCore{
              .span = FindSpan(source, "VALUES(1),(2)"),
              .rows = {{ExpressionId{0}}, {ExpressionId{1}}},
          },
      .compounds =
          {
              CompoundTerm{
                  .span = FindSpan(source, "UNION SELECT 3"),
                  .operation = CompoundOperator::Union,
                  .core =
                      SelectCore{
                          .span = FindSpan(source, "SELECT 3"),
                          .result_columns =
                              {
                                  ResultColumn{
                                      .span = third,
                                      .expression = ExpressionId{2},
                                  },
                              },
                      },
              },
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& select = std::get<SelectStatement>(result->statement());
  ASSERT_EQ(2U, std::get<ValuesCore>(select.first).rows.size());
  ASSERT_EQ(1U, select.compounds.size());
  EXPECT_EQ(CompoundOperator::Union, select.compounds[0].operation);
  EXPECT_TRUE(std::holds_alternative<SelectCore>(select.compounds[0].core));
}

TEST(SyntaxTree, RepresentsCreateTableColumnConstraints) {
  const std::string source =
      "CREATE TABLE IF NOT EXISTS main.items ("
      "id INTEGER CONSTRAINT pk PRIMARY KEY ASC ON CONFLICT REPLACE AUTOINCREMENT, "
      "name TEXT NOT NULL ON CONFLICT FAIL UNIQUE ON CONFLICT IGNORE COLLATE nocase "
      "DEFAULT 'x', "
      "nickname TEXT NULL ON CONFLICT ABORT, "
      "score REAL CHECK (score > 0), "
      "CONSTRAINT uq UNIQUE (name COLLATE nocase DESC) ON CONFLICT ABORT, "
      "CHECK (id > 0)"
      ") STRICT;";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan table_name = FindSpan(source, "main.items");
  const SourceSpan main_part = FindSpan(source, "main");
  const SourceSpan items_part = FindSpan(source, "items");
  const SourceSpan id_name = FindSpan(source, "id");
  const SourceSpan id_type = FindSpan(source, "INTEGER");
  const SourceSpan primary_key =
      FindSpan(source, "CONSTRAINT pk PRIMARY KEY ASC ON CONFLICT REPLACE AUTOINCREMENT");
  const SourceSpan pk_name = FindSpan(source, "pk");
  const SourceSpan name_column =
      FindSpan(source,
               "name TEXT NOT NULL ON CONFLICT FAIL UNIQUE ON CONFLICT IGNORE COLLATE nocase "
               "DEFAULT 'x'");
  const SourceSpan name_name = FindSpan(source, "name");
  const SourceSpan name_type = FindSpan(source, "TEXT");
  const SourceSpan not_null = FindSpan(source, "NOT NULL ON CONFLICT FAIL");
  const SourceSpan unique_column = FindSpan(source, "UNIQUE ON CONFLICT IGNORE");
  const SourceSpan collate_column = FindSpan(source, "COLLATE nocase");
  const SourceSpan first_nocase = FindSpan(source, "nocase");
  const SourceSpan default_column = FindSpan(source, "DEFAULT 'x'");
  const SourceSpan default_literal = FindSpan(source, "'x'");
  const SourceSpan nickname_column = FindSpan(source, "nickname TEXT NULL ON CONFLICT ABORT");
  const SourceSpan nickname_name = FindSpan(source, "nickname");
  const SourceSpan nickname_type = FindSpan(source, "TEXT", name_type.end().value());
  const SourceSpan null_constraint = FindSpan(source, "NULL ON CONFLICT ABORT");
  const SourceSpan score_column = FindSpan(source, "score REAL CHECK (score > 0)");
  const SourceSpan score_name = FindSpan(source, "score");
  const SourceSpan score_type = FindSpan(source, "REAL");
  const SourceSpan score_check = FindSpan(source, "CHECK (score > 0)");
  const SourceSpan score_check_identifier = FindSpan(source, "score", score_name.end().value());
  const SourceSpan score_zero = FindSpan(source, "0", score_check_identifier.end().value());
  const SourceSpan score_expression = FindSpan(source, "score > 0");
  const SourceSpan table_unique =
      FindSpan(source, "CONSTRAINT uq UNIQUE (name COLLATE nocase DESC) ON CONFLICT ABORT");
  const SourceSpan uq_name = FindSpan(source, "uq");
  const SourceSpan unique_name_expression = FindSpan(source, "name", table_unique.begin().value());
  const SourceSpan second_nocase = FindSpan(source, "nocase", first_nocase.end().value());
  const SourceSpan unique_term = FindSpan(source, "name COLLATE nocase DESC");
  const SourceSpan table_check = FindSpan(source, "CHECK (id > 0)");
  const SourceSpan check_id = FindSpan(source, "id", table_check.begin().value());
  const SourceSpan check_zero = FindSpan(source, "0", check_id.end().value());
  const SourceSpan check_expression = FindSpan(source, "id > 0");

  std::vector<Expression> expressions{
      Expression{
          .span = default_literal,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::String,
                  .token = default_literal,
              },
      },
      Expression{
          .span = score_check_identifier,
          .payload =
              IdentifierExpression{
                  .name = Name(score_check_identifier, {score_check_identifier}),
              },
      },
      Expression{
          .span = score_zero,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = score_zero,
              },
      },
      Expression{
          .span = score_expression,
          .payload =
              BinaryExpression{
                  .op = BinaryOperator::Greater,
                  .operator_span = FindSpan(source, ">", score_check_identifier.end().value()),
                  .left = ExpressionId{1},
                  .right = ExpressionId{2},
              },
      },
      Expression{
          .span = unique_name_expression,
          .payload =
              IdentifierExpression{
                  .name = Name(unique_name_expression, {unique_name_expression}),
              },
      },
      Expression{
          .span = check_id,
          .payload =
              IdentifierExpression{
                  .name = Name(check_id, {check_id}),
              },
      },
      Expression{
          .span = check_zero,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = check_zero,
              },
      },
      Expression{
          .span = check_expression,
          .payload =
              BinaryExpression{
                  .op = BinaryOperator::Greater,
                  .operator_span = FindSpan(source, ">", check_id.end().value()),
                  .left = ExpressionId{5},
                  .right = ExpressionId{6},
              },
      },
  };
  Statement statement = CreateTableStatement{
      .span = statement_span,
      .temporary = false,
      .if_not_exists = true,
      .name = Name(table_name, {main_part, items_part}),
      .columns =
          {
              ColumnDefinition{
                  .span = FindSpan(
                      source,
                      "id INTEGER CONSTRAINT pk PRIMARY KEY ASC ON CONFLICT REPLACE AUTOINCREMENT"),
                  .name = id_name,
                  .type_name = id_type,
                  .constraints =
                      {
                          ColumnConstraint{
                              .span = primary_key,
                              .name = pk_name,
                              .payload =
                                  PrimaryKeyColumnConstraint{
                                      .order = SortOrder::Ascending,
                                      .conflict = ConflictAction::Replace,
                                      .autoincrement = true,
                                  },
                          },
                      },
              },
              ColumnDefinition{
                  .span = name_column,
                  .name = name_name,
                  .type_name = name_type,
                  .constraints =
                      {
                          ColumnConstraint{
                              .span = not_null,
                              .payload =
                                  NotNullColumnConstraint{
                                      .conflict = ConflictAction::Fail,
                                  },
                          },
                          ColumnConstraint{
                              .span = unique_column,
                              .payload =
                                  UniqueColumnConstraint{
                                      .conflict = ConflictAction::Ignore,
                                  },
                          },
                          ColumnConstraint{
                              .span = collate_column,
                              .payload =
                                  CollateColumnConstraint{
                                      .collation = first_nocase,
                                  },
                          },
                          ColumnConstraint{
                              .span = default_column,
                              .payload =
                                  DefaultColumnConstraint{
                                      .expression = ExpressionId{0},
                                  },
                          },
                      },
              },
              ColumnDefinition{
                  .span = nickname_column,
                  .name = nickname_name,
                  .type_name = nickname_type,
                  .constraints =
                      {
                          ColumnConstraint{
                              .span = null_constraint,
                              .payload =
                                  NullColumnConstraint{
                                      .conflict = ConflictAction::Abort,
                                  },
                          },
                      },
              },
              ColumnDefinition{
                  .span = score_column,
                  .name = score_name,
                  .type_name = score_type,
                  .constraints =
                      {
                          ColumnConstraint{
                              .span = score_check,
                              .payload =
                                  CheckColumnConstraint{
                                      .expression = ExpressionId{3},
                                  },
                          },
                      },
              },
          },
      .constraints =
          {
              TableConstraint{
                  .span = table_unique,
                  .name = uq_name,
                  .payload =
                      UniqueTableConstraint{
                          .terms =
                              {
                                  IndexedTerm{
                                      .span = unique_term,
                                      .expression = ExpressionId{4},
                                      .collation = second_nocase,
                                      .order = SortOrder::Descending,
                                  },
                              },
                          .conflict = ConflictAction::Abort,
                      },
              },
              TableConstraint{
                  .span = table_check,
                  .payload =
                      CheckTableConstraint{
                          .expression = ExpressionId{7},
                      },
              },
          },
      .strict = true,
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& table = std::get<CreateTableStatement>(result->statement());
  EXPECT_FALSE(table.temporary);
  EXPECT_TRUE(table.if_not_exists);
  EXPECT_TRUE(table.strict);
  EXPECT_FALSE(table.without_rowid);
  ASSERT_EQ(4U, table.columns.size());
  const auto& key = std::get<PrimaryKeyColumnConstraint>(table.columns[0].constraints[0].payload);
  EXPECT_EQ(SortOrder::Ascending, key.order);
  EXPECT_EQ(ConflictAction::Replace, key.conflict);
  EXPECT_TRUE(key.autoincrement);
  EXPECT_EQ(ConflictAction::Fail,
            std::get<NotNullColumnConstraint>(table.columns[1].constraints[0].payload).conflict);
  EXPECT_EQ(ConflictAction::Ignore,
            std::get<UniqueColumnConstraint>(table.columns[1].constraints[1].payload).conflict);
  EXPECT_EQ(first_nocase,
            std::get<CollateColumnConstraint>(table.columns[1].constraints[2].payload).collation);
  EXPECT_EQ(ExpressionId{0},
            std::get<DefaultColumnConstraint>(table.columns[1].constraints[3].payload).expression);
  EXPECT_EQ(ConflictAction::Abort,
            std::get<NullColumnConstraint>(table.columns[2].constraints[0].payload).conflict);
  ASSERT_EQ(2U, table.constraints.size());
  const auto& unique = std::get<UniqueTableConstraint>(table.constraints.front().payload);
  ASSERT_EQ(1U, unique.terms.size());
  EXPECT_EQ(SortOrder::Descending, unique.terms.front().order);
  EXPECT_EQ(ConflictAction::Abort, unique.conflict);
}

TEST(SyntaxTree, RepresentsCompositePrimaryKeysAndWithoutRowid) {
  const std::string source =
      "CREATE TABLE t (a TEXT, b TEXT, CONSTRAINT pk PRIMARY KEY "
      "(a COLLATE nocase DESC, b ASC) ON CONFLICT ROLLBACK) WITHOUT ROWID;";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan table_name = FindSpan(source, "t");
  const SourceSpan first_column = FindSpan(source, "a TEXT");
  const SourceSpan first_name = FindSpan(source, "a");
  const SourceSpan first_type = FindSpan(source, "TEXT");
  const SourceSpan second_column = FindSpan(source, "b TEXT");
  const SourceSpan second_name = FindSpan(source, "b", first_name.end().value());
  const SourceSpan second_type = FindSpan(source, "TEXT", first_type.end().value());
  const SourceSpan constraint = FindSpan(
      source, "CONSTRAINT pk PRIMARY KEY (a COLLATE nocase DESC, b ASC) ON CONFLICT ROLLBACK");
  const SourceSpan constraint_name = FindSpan(source, "pk");
  const SourceSpan first_term = FindSpan(source, "a COLLATE nocase DESC");
  const SourceSpan first_expression =
      Span(first_term.begin().value(), first_term.begin().value() + 1U);
  const SourceSpan collation = FindSpan(source, "nocase");
  const SourceSpan second_term = FindSpan(source, "b ASC");
  const SourceSpan second_expression =
      Span(second_term.begin().value(), second_term.begin().value() + 1U);

  std::vector<Expression> expressions{
      Expression{
          .span = first_expression,
          .payload =
              IdentifierExpression{
                  .name = Name(first_expression, {first_expression}),
              },
      },
      Expression{
          .span = second_expression,
          .payload =
              IdentifierExpression{
                  .name = Name(second_expression, {second_expression}),
              },
      },
  };
  Statement statement = CreateTableStatement{
      .span = statement_span,
      .name = Name(table_name, {table_name}),
      .columns =
          {
              ColumnDefinition{
                  .span = first_column,
                  .name = first_name,
                  .type_name = first_type,
              },
              ColumnDefinition{
                  .span = second_column,
                  .name = second_name,
                  .type_name = second_type,
              },
          },
      .constraints =
          {
              TableConstraint{
                  .span = constraint,
                  .name = constraint_name,
                  .payload =
                      PrimaryKeyTableConstraint{
                          .terms =
                              {
                                  IndexedTerm{
                                      .span = first_term,
                                      .expression = ExpressionId{0},
                                      .collation = collation,
                                      .order = SortOrder::Descending,
                                  },
                                  IndexedTerm{
                                      .span = second_term,
                                      .expression = ExpressionId{1},
                                      .order = SortOrder::Ascending,
                                  },
                              },
                          .conflict = ConflictAction::Rollback,
                      },
              },
          },
      .without_rowid = true,
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& table = std::get<CreateTableStatement>(result->statement());
  EXPECT_TRUE(table.without_rowid);
  const auto& primary_key = std::get<PrimaryKeyTableConstraint>(table.constraints.front().payload);
  ASSERT_EQ(2U, primary_key.terms.size());
  EXPECT_EQ(SortOrder::Descending, primary_key.terms[0].order);
  EXPECT_EQ(SortOrder::Ascending, primary_key.terms[1].order);
  EXPECT_EQ(ConflictAction::Rollback, primary_key.conflict);
  EXPECT_FALSE(primary_key.autoincrement);
}
}  // namespace
}  // namespace modern_sqlite
