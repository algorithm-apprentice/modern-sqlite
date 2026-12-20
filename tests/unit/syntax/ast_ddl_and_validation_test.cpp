#include "tests/unit/syntax/ast_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace ast_test_support;

TEST(SyntaxTree, PreservesTablePrimaryKeyAutoincrement) {
  const std::string source =
      "CREATE TABLE t (id INTEGER, PRIMARY KEY (id AUTOINCREMENT) ON CONFLICT REPLACE);";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan table_name = FindSpan(source, "t");
  const SourceSpan column = FindSpan(source, "id INTEGER");
  const SourceSpan column_name = FindSpan(source, "id");
  const SourceSpan column_type = FindSpan(source, "INTEGER");
  const SourceSpan constraint =
      FindSpan(source, "PRIMARY KEY (id AUTOINCREMENT) ON CONFLICT REPLACE");
  const SourceSpan key_expression = FindSpan(source, "id", constraint.begin().value());

  std::vector<Expression> expressions{
      Expression{
          .span = key_expression,
          .payload =
              IdentifierExpression{
                  .name = Name(key_expression, {key_expression}),
              },
      },
  };
  Statement statement = CreateTableStatement{
      .span = statement_span,
      .name = Name(table_name, {table_name}),
      .columns =
          {
              ColumnDefinition{
                  .span = column,
                  .name = column_name,
                  .type_name = column_type,
              },
          },
      .constraints =
          {
              TableConstraint{
                  .span = constraint,
                  .payload =
                      PrimaryKeyTableConstraint{
                          .terms =
                              {
                                  IndexedTerm{
                                      .span = key_expression,
                                      .expression = ExpressionId{0},
                                  },
                              },
                          .conflict = ConflictAction::Replace,
                          .autoincrement = true,
                      },
              },
          },
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& table = std::get<CreateTableStatement>(result->statement());
  const auto& primary_key = std::get<PrimaryKeyTableConstraint>(table.constraints.front().payload);
  EXPECT_TRUE(primary_key.autoincrement);
  EXPECT_EQ(ConflictAction::Replace, primary_key.conflict);
}

TEST(SyntaxTree, RepresentsCreateIndexTermsAndPartialPredicate) {
  const std::string source =
      "CREATE UNIQUE INDEX IF NOT EXISTS main.idx ON items "
      "(name COLLATE nocase DESC, lower(name) ASC) WHERE id > 0;";
  const SourceSpan statement_span = Span(0, source.size() - 1U);
  const SourceSpan index_name = FindSpan(source, "main.idx");
  const SourceSpan main_part = FindSpan(source, "main");
  const SourceSpan index_part = FindSpan(source, "idx");
  const SourceSpan table_name = FindSpan(source, "items");
  const SourceSpan first_term = FindSpan(source, "name COLLATE nocase DESC");
  const SourceSpan first_name = Span(first_term.begin().value(), first_term.begin().value() + 4U);
  const SourceSpan collation = FindSpan(source, "nocase");
  const SourceSpan second_term = FindSpan(source, "lower(name) ASC");
  const SourceSpan function = FindSpan(source, "lower(name)");
  const SourceSpan function_name = FindSpan(source, "lower");
  const SourceSpan argument = FindSpan(source, "name", function_name.end().value());
  const SourceSpan where = FindSpan(source, "id > 0");
  const SourceSpan where_id = FindSpan(source, "id", where.begin().value());
  const SourceSpan where_zero = FindSpan(source, "0", where.begin().value());

  std::vector<Expression> expressions{
      Expression{
          .span = first_name,
          .payload =
              IdentifierExpression{
                  .name = Name(first_name, {first_name}),
              },
      },
      Expression{
          .span = argument,
          .payload =
              IdentifierExpression{
                  .name = Name(argument, {argument}),
              },
      },
      Expression{
          .span = function,
          .payload =
              FunctionCallExpression{
                  .name = Name(function_name, {function_name}),
                  .arguments = {ExpressionId{1}},
              },
      },
      Expression{
          .span = where_id,
          .payload =
              IdentifierExpression{
                  .name = Name(where_id, {where_id}),
              },
      },
      Expression{
          .span = where_zero,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = where_zero,
              },
      },
      Expression{
          .span = where,
          .payload =
              BinaryExpression{
                  .op = BinaryOperator::Greater,
                  .operator_span = FindSpan(source, ">", where.begin().value()),
                  .left = ExpressionId{3},
                  .right = ExpressionId{4},
              },
      },
  };
  Statement statement = CreateIndexStatement{
      .span = statement_span,
      .unique = true,
      .if_not_exists = true,
      .name = Name(index_name, {main_part, index_part}),
      .table = Name(table_name, {table_name}),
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
                  .expression = ExpressionId{2},
                  .order = SortOrder::Ascending,
              },
          },
      .where = ExpressionId{5},
  };

  auto result = SyntaxTree::Create(source, std::move(expressions), std::move(statement));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  const auto& index = std::get<CreateIndexStatement>(result->statement());
  EXPECT_TRUE(index.unique);
  EXPECT_TRUE(index.if_not_exists);
  ASSERT_EQ(2U, index.terms.size());
  EXPECT_EQ(collation, index.terms[0].collation);
  EXPECT_EQ(ExpressionId{5}, index.where);
}

TEST(SyntaxTree, MovePreservesIdsAndSpansButRequiresReacquiredViews) {
  std::string source = "SELECT 1";
  const SourceSpan statement_span = Span(0, source.size());
  const SourceSpan literal_span = Span(7, source.size());
  const ExpressionId root{0};
  std::vector<Expression> expressions{
      Expression{
          .span = literal_span,
          .payload =
              LiteralExpression{
                  .kind = LiteralKind::Integer,
                  .token = literal_span,
              },
      },
  };
  auto result = SyntaxTree::Create(std::move(source), std::move(expressions),
                                   SingleResultSelect(statement_span, literal_span, root));
  ASSERT_TRUE(result.has_value()) << result.error().ToString();

  const SyntaxTree moved = std::move(*result);

  EXPECT_EQ("SELECT 1", moved.source().bytes());
  EXPECT_EQ(literal_span, moved.expression(root).span);
  ASSERT_EQ(1U, moved.expressions().size());
  const auto text = Slice(moved.source(), literal_span);
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ("1", text->bytes());
}

TEST(SyntaxTree, RejectsInvalidSpansAndQualifiedNames) {
  {
    std::string source = "SELECT 1";
    const SourceSpan literal = Span(7, source.size() + 1U);
    std::vector<Expression> expressions{
        Expression{
            .span = literal,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = literal,
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 8), Span(7, 8), ExpressionId{0})));
  }
  {
    std::string source = "SELECT a";
    const SourceSpan identifier = Span(7, 8);
    std::vector<Expression> expressions{
        Expression{
            .span = identifier,
            .payload =
                IdentifierExpression{
                    .name =
                        QualifiedName{
                            .span = identifier,
                            .parts = {},
                        },
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 8), identifier, ExpressionId{0})));
  }
  {
    std::string source = "SELECT a.b.c.d";
    const SourceSpan identifier = Span(7, source.size());
    std::vector<Expression> expressions{
        Expression{
            .span = identifier,
            .payload =
                IdentifierExpression{
                    .name = Name(identifier, {Span(7, 8), Span(9, 10), Span(11, 12), Span(13, 14)}),
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 14), identifier, ExpressionId{0})));
  }
  {
    std::string source = " SELECT 1";
    const SourceSpan literal = Span(8, 9);
    std::vector<Expression> expressions{
        Expression{
            .span = literal,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = literal,
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(1, 9), literal, ExpressionId{0})));
  }
}

TEST(SyntaxTree, SmallSpanVectorAndOptionalBoxHandleInlineOverflowCopyAndMove) {
  SmallSpanVector empty;
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(0U, empty.size());

  SmallSpanVector inline_two{Span(0, 1), Span(2, 3)};
  EXPECT_EQ(2U, inline_two.size());
  EXPECT_EQ(Span(0, 1), inline_two.front());
  EXPECT_EQ(Span(2, 3), inline_two.back());

  SmallSpanVector overflow = inline_two;
  overflow.push_back(Span(4, 5));
  overflow.push_back(Span(6, 7));
  ASSERT_EQ(4U, overflow.size());
  EXPECT_EQ(Span(0, 1), overflow[0]);
  EXPECT_EQ(Span(6, 7), overflow.back());

  SmallSpanVector copied = overflow;
  EXPECT_EQ(copied, overflow);
  SmallSpanVector moved = std::move(copied);
  EXPECT_EQ(moved, overflow);
  moved.clear();
  EXPECT_TRUE(moved.empty());

  OptionalBox<WindowSpecification> empty_box;
  EXPECT_FALSE(empty_box.has_value());
  WindowSpecification spec{};
  spec.span = Span(0, 5);
  spec.bare_name = true;
  OptionalBox<WindowSpecification> filled_box{spec};
  ASSERT_TRUE(filled_box.has_value());
  EXPECT_TRUE(filled_box->bare_name);
  OptionalBox<WindowSpecification> copied_box = filled_box;
  ASSERT_TRUE(copied_box.has_value());
  EXPECT_EQ(Span(0, 5), copied_box->span);
  copied_box.reset();
  EXPECT_FALSE(copied_box.has_value());
  EXPECT_TRUE(filled_box.has_value());
}

TEST(SyntaxTree, RejectsForwardDuplicateAndUnreferencedExpressionOwnership) {
  {
    std::string source = "SELECT (1)";
    const SourceSpan parent = Span(7, 10);
    std::vector<Expression> expressions{
        Expression{
            .span = parent,
            .payload = ParenthesizedExpression{.inner = ExpressionId{99}},
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 10), parent, ExpressionId{0})));
  }
  {
    std::string source = "SELECT (1)";
    const SourceSpan parent = Span(7, 10);
    std::vector<Expression> expressions{
        Expression{
            .span = parent,
            .payload = ParenthesizedExpression{.inner = ExpressionId{1}},
        },
        Expression{
            .span = Span(8, 9),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(8, 9),
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 10), parent, ExpressionId{0})));
  }
  {
    std::string source = "SELECT -1, 1";
    std::vector<Expression> expressions{
        Expression{
            .span = Span(8, 9),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(8, 9),
                },
        },
        Expression{
            .span = Span(7, 9),
            .payload =
                UnaryExpression{
                    .op = UnaryOperator::Negative,
                    .operator_span = Span(7, 8),
                    .operand = ExpressionId{0},
                },
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, source.size()),
        .first =
            SelectCore{
                .span = Span(0, source.size()),
                .result_columns =
                    {
                        ResultColumn{.span = Span(7, 9), .expression = ExpressionId{1}},
                        ResultColumn{.span = Span(11, 12), .expression = ExpressionId{0}},
                    },
            },
    };
    ExpectMisuse(
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement)));
  }
  {
    std::string source = "SELECT 2";
    std::vector<Expression> expressions{
        Expression{
            .span = Span(7, 8),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(7, 8),
                },
        },
        Expression{
            .span = Span(7, 8),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(7, 8),
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 8), Span(7, 8), ExpressionId{1})));
  }
}

TEST(SyntaxTree, RejectsChildAndComponentSpansOutsideTheirOwners) {
  {
    std::string source = "SELECT (1)";
    std::vector<Expression> expressions{
        Expression{
            .span = Span(0, source.size()),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(8, 9),
                },
        },
        Expression{
            .span = Span(7, 10),
            .payload = ParenthesizedExpression{.inner = ExpressionId{0}},
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 10), Span(7, 10), ExpressionId{1})));
  }
  {
    std::string source = "SELECT 1";
    const SourceSpan literal = Span(7, 8);
    std::vector<Expression> expressions{
        Expression{
            .span = literal,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = literal,
                },
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, 8),
        .first =
            SelectCore{
                .span = Span(0, 8),
                .result_columns =
                    {
                        ResultColumn{
                            .span = Span(0, 6),
                            .expression = ExpressionId{0},
                        },
                    },
            },
    };
    ExpectMisuse(
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement)));
  }
  {
    std::string source = "SELECT -1";
    std::vector<Expression> expressions{
        Expression{
            .span = Span(8, 9),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(8, 9),
                },
        },
        Expression{
            .span = Span(0, 9),
            .payload =
                UnaryExpression{
                    .op = UnaryOperator::Negative,
                    .operator_span = Span(7, 8),
                    .operand = ExpressionId{0},
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 9), Span(0, 9), ExpressionId{1})));
  }
  {
    std::string source = "SELECT 1 + 2";
    std::vector<Expression> expressions{
        Expression{
            .span = Span(7, 8),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(7, 8),
                },
        },
        Expression{
            .span = Span(11, 12),
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = Span(11, 12),
                },
        },
        Expression{
            .span = Span(0, 12),
            .payload =
                BinaryExpression{
                    .op = BinaryOperator::Add,
                    .operator_span = Span(9, 10),
                    .left = ExpressionId{0},
                    .right = ExpressionId{1},
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 12), Span(0, 12), ExpressionId{2})));
  }
  {
    const std::string source = "CREATE TABLE t(a TEXT)";
    const SourceSpan table_name = FindSpan(source, "t");
    const SourceSpan column = FindSpan(source, "a TEXT");
    const SourceSpan actual_name = FindSpan(source, "a", column.begin().value());
    const SourceSpan actual_type = FindSpan(source, "TEXT");
    Statement statement = CreateTableStatement{
        .span = Span(0, source.size()),
        .name = Name(table_name, {table_name}),
        .columns =
            {
                ColumnDefinition{
                    .span = column,
                    .name = actual_type,
                    .type_name = actual_name,
                },
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, {}, std::move(statement)));
  }
}

TEST(SyntaxTree, RejectsQualifiedFormsForbiddenBySQLiteGrammar) {
  {
    std::string source = "SELECT main.f(1)";
    const SourceSpan argument = FindSpan(source, "1");
    const SourceSpan function = FindSpan(source, "main.f(1)");
    const SourceSpan function_name = FindSpan(source, "main.f");
    std::vector<Expression> expressions{
        Expression{
            .span = argument,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = argument,
                },
        },
        Expression{
            .span = function,
            .payload =
                FunctionCallExpression{
                    .name = Name(function_name, {FindSpan(source, "main"), FindSpan(source, "f")}),
                    .arguments = {ExpressionId{0}},
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 16), function, ExpressionId{1})));
  }
  {
    std::string source = "SELECT main.t.*";
    const SourceSpan wildcard = FindSpan(source, "main.t.*");
    const SourceSpan qualifier = FindSpan(source, "main.t");
    std::vector<Expression> expressions{
        Expression{
            .span = wildcard,
            .payload =
                WildcardExpression{
                    .asterisk = Span(wildcard.end().value() - 1U, wildcard.end().value()),
                    .qualifier =
                        Name(qualifier, {FindSpan(source, "main"),
                                         FindSpan(source, "t", qualifier.begin().value())}),
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(std::move(source), std::move(expressions),
                                    SingleResultSelect(Span(0, 15), wildcard, ExpressionId{0})));
  }
  {
    const std::string source = "CREATE INDEX i ON main.t(a)";
    const SourceSpan index_name = FindSpan(source, "i");
    const SourceSpan table_name = FindSpan(source, "main.t");
    const SourceSpan term = FindSpan(source, "a", table_name.end().value());
    std::vector<Expression> expressions{
        Expression{
            .span = term,
            .payload =
                IdentifierExpression{
                    .name = Name(term, {term}),
                },
        },
    };
    Statement statement = CreateIndexStatement{
        .span = Span(0, source.size()),
        .name = Name(index_name, {index_name}),
        .table = Name(table_name, {FindSpan(source, "main"),
                                   FindSpan(source, "t", table_name.begin().value())}),
        .terms =
            {
                IndexedTerm{
                    .span = term,
                    .expression = ExpressionId{0},
                },
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
}

TEST(SyntaxTree, RejectsMisorderedAggregateSyntax) {
  {
    const std::string source = "SELECT f(x ORDER BY y)";
    const SourceSpan x = FindSpan(source, "x");
    const SourceSpan y = FindSpan(source, "y");
    const SourceSpan function = FindSpan(source, "f(x ORDER BY y)");
    const SourceSpan function_name = FindSpan(source, "f");
    std::vector<Expression> expressions{
        Expression{
            .span = x,
            .payload = IdentifierExpression{.name = Name(x, {x})},
        },
        Expression{
            .span = y,
            .payload = IdentifierExpression{.name = Name(y, {y})},
        },
        Expression{
            .span = function,
            .payload =
                FunctionCallExpression{
                    .name = Name(function_name, {function_name}),
                    .arguments = {ExpressionId{1}},
                    .order_by = {{.span = x, .expression = ExpressionId{0}}},
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions),
                                    SingleResultSelect(Span(0, 22), function, ExpressionId{2})));
  }
  {
    const std::string source = "SELECT f(x ORDER BY y) FILTER (WHERE z)";
    const SourceSpan x = FindSpan(source, "x");
    const SourceSpan y = FindSpan(source, "y");
    const SourceSpan function = FindSpan(source, "f(x ORDER BY y) FILTER (WHERE z)");
    const SourceSpan function_name = FindSpan(source, "f");
    std::vector<Expression> expressions{
        Expression{
            .span = x,
            .payload = IdentifierExpression{.name = Name(x, {x})},
        },
        Expression{
            .span = y,
            .payload = IdentifierExpression{.name = Name(y, {y})},
        },
        Expression{
            .span = function,
            .payload =
                FunctionCallExpression{
                    .name = Name(function_name, {function_name}),
                    .order_by = {{.span = y, .expression = ExpressionId{1}}},
                    .filter = ExpressionId{0},
                },
        },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions),
                                    SingleResultSelect(Span(0, 39), function, ExpressionId{2})));
  }
  {
    const std::string source = "SELECT a GROUP BY g HAVING h";
    const SourceSpan a = FindSpan(source, "a");
    const SourceSpan g = FindSpan(source, "g");
    const SourceSpan h = FindSpan(source, "h");
    std::vector<Expression> expressions{
        Expression{
            .span = a,
            .payload = IdentifierExpression{.name = Name(a, {a})},
        },
        Expression{
            .span = g,
            .payload = IdentifierExpression{.name = Name(g, {g})},
        },
        Expression{
            .span = h,
            .payload = IdentifierExpression{.name = Name(h, {h})},
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, source.size()),
        .first =
            SelectCore{
                .span = Span(0, source.size()),
                .result_columns = {{.span = a, .expression = ExpressionId{0}}},
                .group_by = {ExpressionId{2}},
                .having = ExpressionId{1},
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
}

TEST(SyntaxTree, RejectsInvalidStatementShapes) {
  {
    Statement statement = SelectStatement{
        .span = Span(0, 8),
        .first = SelectCore{.span = Span(0, 8), .result_columns = {}},
    };
    ExpectMisuse(SyntaxTree::Create("SELECT 1", {}, std::move(statement)));
  }
  {
    Statement statement = SelectStatement{
        .span = Span(0, 9),
        .first = ValuesCore{.span = Span(0, 9), .rows = {}},
    };
    ExpectMisuse(SyntaxTree::Create("VALUES(1)", {}, std::move(statement)));
  }
  {
    const std::string source = "VALUES(1) ORDER BY 1";
    const SourceSpan value = FindSpan(source, "1");
    const SourceSpan ordering = FindSpan(source, "1", value.end().value());
    std::vector<Expression> expressions{
        Expression{
            .span = value,
            .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = value},
        },
        Expression{
            .span = ordering,
            .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = ordering},
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, source.size()),
        .first = ValuesCore{.span = FindSpan(source, "VALUES(1)"), .rows = {{ExpressionId{0}}}},
        .order_by = {{.span = ordering, .expression = ExpressionId{1}}},
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "SELECT 1 UNION VALUES(2) LIMIT 3";
    const SourceSpan first = FindSpan(source, "1");
    const SourceSpan second = FindSpan(source, "2");
    const SourceSpan limit = FindSpan(source, "3");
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
            .span = limit,
            .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = limit},
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, source.size()),
        .first =
            SelectCore{
                .span = FindSpan(source, "SELECT 1"),
                .result_columns = {{.span = first, .expression = ExpressionId{0}}},
            },
        .compounds =
            {
                CompoundTerm{
                    .span = FindSpan(source, "UNION VALUES(2)"),
                    .operation = CompoundOperator::Union,
                    .core = ValuesCore{.span = FindSpan(source, "VALUES(2)"),
                                       .rows = {{ExpressionId{1}}}},
                },
            },
        .limit = LimitClause{.span = FindSpan(source, "LIMIT 3"), .limit = ExpressionId{2}},
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "SELECT 1 UNION SELECT 2";
    const SourceSpan first = FindSpan(source, "1");
    const SourceSpan second = FindSpan(source, "2");
    std::vector<Expression> expressions{
        Expression{
            .span = first,
            .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = first},
        },
        Expression{
            .span = second,
            .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = second},
        },
    };
    Statement statement = SelectStatement{
        .span = Span(0, source.size()),
        .first =
            SelectCore{
                .span = FindSpan(source, "SELECT 1"),
                .result_columns = {{.span = first, .expression = ExpressionId{0}}},
            },
        .compounds =
            {
                CompoundTerm{
                    .span = FindSpan(source, "UNION SELECT 2"),
                    .operation = InvalidEnumValue<CompoundOperator>(255),
                    .core =
                        SelectCore{
                            .span = FindSpan(source, "SELECT 2"),
                            .result_columns = {{.span = second, .expression = ExpressionId{1}}},
                        },
                },
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "SELECT 1 ORDER BY 1";
    const SourceSpan result = FindSpan(source, "1");
    const SourceSpan ordering = FindSpan(source, "1", result.end().value());
    std::vector<Expression> expressions{
        Expression{
            .span = result,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = result,
                },
        },
        Expression{
            .span = ordering,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = ordering,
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
                        ResultColumn{.span = result, .expression = ExpressionId{0}},
                    },
            },
        .order_by =
            {
                OrderingTerm{
                    .span = ordering,
                    .expression = ExpressionId{1},
                    .null_order = InvalidEnumValue<NullOrder>(255),
                },
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "SELECT 1 LIMIT 2 ORDER BY 3";
    const SourceSpan result = FindSpan(source, "1");
    const SourceSpan limit = FindSpan(source, "2");
    const SourceSpan ordering = FindSpan(source, "3");
    std::vector<Expression> expressions{
        Expression{
            .span = result,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = result,
                },
        },
        Expression{
            .span = limit,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = limit,
                },
        },
        Expression{
            .span = ordering,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = ordering,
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
                        ResultColumn{.span = result, .expression = ExpressionId{0}},
                    },
            },
        .order_by =
            {
                OrderingTerm{.span = ordering, .expression = ExpressionId{2}},
            },
        .limit =
            LimitClause{
                .span = FindSpan(source, "LIMIT 2"),
                .limit = ExpressionId{1},
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    Statement statement = CreateTableStatement{
        .span = Span(0, 16),
        .name = Name(Span(13, 14), {Span(13, 14)}),
        .columns = {},
    };
    ExpectMisuse(SyntaxTree::Create("CREATE TABLE t()", {}, std::move(statement)));
  }
  {
    Statement statement = CreateIndexStatement{
        .span = Span(0, 21),
        .name = Name(Span(13, 14), {Span(13, 14)}),
        .table = Name(Span(18, 19), {Span(18, 19)}),
        .terms = {},
    };
    ExpectMisuse(SyntaxTree::Create("CREATE INDEX i ON t()", {}, std::move(statement)));
  }
  {
    std::string source = "SELECT 1 LIMIT 1";
    const SourceSpan first = FindSpan(source, "1");
    const SourceSpan limit = FindSpan(source, "1", first.end().value());
    std::vector<Expression> expressions{
        Expression{
            .span = first,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = first,
                },
        },
        Expression{
            .span = limit,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = limit,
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
                        ResultColumn{.span = first, .expression = ExpressionId{0}},
                    },
            },
        .limit =
            LimitClause{
                .span = FindSpan(source, "LIMIT 1"),
                .limit = ExpressionId{1},
                .syntax = LimitSyntax::OffsetKeyword,
            },
    };
    ExpectMisuse(
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement)));
  }
}

TEST(SyntaxTree, RejectsInvalidDmlAndTransactionStatementShapes) {
  {
    const std::string source = "INSERT INTO t VALUES()";
    const SourceSpan table = FindSpan(source, "t");
    Statement statement = InsertStatement{
        .span = Span(0, source.size()),
        .table = Name(table, {table}),
        .columns = {},
        .source =
            InsertValuesSource{
                .span = FindSpan(source, "VALUES()"),
                .values = {},
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, {}, std::move(statement)));
  }
  {
    const std::string source = "INSERT INTO t VALUES(1,2)";
    const SourceSpan table = FindSpan(source, "t");
    const SourceSpan first = FindSpan(source, "1");
    const SourceSpan second = FindSpan(source, "2");
    std::vector<Expression> expressions{
        Expression{
            .span = first,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = first,
                },
        },
        Expression{
            .span = second,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = second,
                },
        },
    };
    Statement statement = InsertStatement{
        .span = Span(0, source.size()),
        .table = Name(table, {table}),
        .columns = {},
        .source =
            InsertValuesSource{
                .span = FindSpan(source, "VALUES(1,2)"),
                .values = {ExpressionId{1}, ExpressionId{0}},
            },
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "UPDATE t SET";
    const SourceSpan table = FindSpan(source, "t");
    Statement statement = UpdateStatement{
        .span = Span(0, source.size()),
        .table = Name(table, {table}),
        .assignments = {},
    };
    ExpectMisuse(SyntaxTree::Create(source, {}, std::move(statement)));
  }
  {
    const std::string source = "UPDATE t WHERE 1 SET a=2";
    const SourceSpan table = FindSpan(source, "t");
    const SourceSpan predicate = FindSpan(source, "1");
    const SourceSpan value = FindSpan(source, "2");
    std::vector<Expression> expressions{
        Expression{
            .span = predicate,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = predicate,
                },
        },
        Expression{
            .span = value,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = value,
                },
        },
    };
    Statement statement = UpdateStatement{
        .span = Span(0, source.size()),
        .table = Name(table, {table}),
        .assignments =
            {
                UpdateAssignment{
                    .span = FindSpan(source, "a=2"),
                    .column = FindSpan(source, "a"),
                    .expression = ExpressionId{1},
                },
            },
        .where = ExpressionId{0},
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    const std::string source = "WHERE 1 DELETE FROM t";
    const SourceSpan table = FindSpan(source, "t");
    const SourceSpan predicate = FindSpan(source, "1");
    std::vector<Expression> expressions{
        Expression{
            .span = predicate,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = predicate,
                },
        },
    };
    Statement statement = DeleteStatement{
        .span = Span(0, source.size()),
        .table = Name(table, {table}),
        .where = ExpressionId{0},
    };
    ExpectMisuse(SyntaxTree::Create(source, std::move(expressions), std::move(statement)));
  }
  {
    Statement statement = BeginTransactionStatement{
        .span = Span(0, 5),
        .mode = InvalidEnumValue<BeginTransactionMode>(255U),
    };
    ExpectMisuse(SyntaxTree::Create("BEGIN", {}, std::move(statement)));
  }
  {
    Statement statement = CommitTransactionStatement{
        .span = Span(0, 6),
        .syntax = InvalidEnumValue<CommitTransactionSyntax>(255U),
    };
    ExpectMisuse(SyntaxTree::Create("COMMIT", {}, std::move(statement)));
  }
  {
    Statement statement = SavepointStatement{
        .span = Span(0, 11),
        .name = Span(0, 1),
    };
    ExpectMisuse(SyntaxTree::Create("s SAVEPOINT", {}, std::move(statement)));
  }
}

TEST(SyntaxTree, RejectsLimitOperandsThatDisagreeWithRetainedSyntax) {
  {
    std::string source = "SELECT 1 LIMIT 2, 3";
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
                .limit = ExpressionId{1},
                .offset = ExpressionId{2},
                .syntax = LimitSyntax::Comma,
            },
    };
    ExpectMisuse(
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement)));
  }
  {
    std::string source = "SELECT 1 LIMIT 3 OFFSET 2";
    const SourceSpan result_value = FindSpan(source, "1");
    const SourceSpan source_limit = FindSpan(source, "3");
    const SourceSpan source_offset = FindSpan(source, "2");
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
            .span = source_limit,
            .payload =
                LiteralExpression{
                    .kind = LiteralKind::Integer,
                    .token = source_limit,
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
                .span = FindSpan(source, "LIMIT 3 OFFSET 2"),
                .limit = ExpressionId{2},
                .offset = ExpressionId{1},
                .syntax = LimitSyntax::OffsetKeyword,
            },
    };
    ExpectMisuse(
        SyntaxTree::Create(std::move(source), std::move(expressions), std::move(statement)));
  }
}

TEST(SyntaxTree, BuildsAndDestroysVeryDeepTreesWithoutRecursion) {
  constexpr std::size_t kDepth = 100'000;
  std::string source(kDepth, '(');
  source.push_back('1');
  source.append(kDepth, ')');

  std::vector<Expression> expressions(kDepth + 1U);
  const SourceSpan literal = Span(kDepth, kDepth + 1U);
  expressions[0].span = literal;
  expressions[0].payload.emplace<LiteralExpression>(LiteralExpression{
      .kind = LiteralKind::Integer,
      .token = literal,
  });
  for (std::size_t level = 1; level <= kDepth; ++level) {
    expressions[level].span = Span(kDepth - level, kDepth + 1U + level);
    expressions[level].payload.emplace<ParenthesizedExpression>(
        ParenthesizedExpression{.inner = ExpressionId{level - 1U}});
  }

  const SourceSpan statement_span = Span(0, source.size());
  auto result =
      SyntaxTree::Create(std::move(source), std::move(expressions),
                         SingleResultSelect(statement_span, statement_span, ExpressionId{kDepth}));

  ASSERT_TRUE(result.has_value()) << result.error().ToString();
  EXPECT_EQ(kDepth + 1U, result->expressions().size());
  EXPECT_EQ(statement_span, result->expression(ExpressionId{kDepth}).span);
}

TEST(SyntaxAstTest, SmallSpanVectorDirectConstructorsAndOptionalBoxOrdering) {
  const SourceSpan s0 = Span(0, 2);
  const SourceSpan s1 = Span(3, 6);
  const SourceSpan s2 = Span(7, 10);

  SmallSpanVector one(s0);
  ASSERT_EQ(1U, one.size());
  EXPECT_EQ(s0, one[0]);

  SmallSpanVector two(s0, s1);
  ASSERT_EQ(2U, two.size());
  EXPECT_EQ(s0, two[0]);
  EXPECT_EQ(s1, two[1]);

  two.push_back(s2);
  ASSERT_EQ(3U, two.size());
  EXPECT_EQ(s0, two[0]);
  EXPECT_EQ(s1, two[1]);
  EXPECT_EQ(s2, two[2]);

  OptionalBox<int> empty_a;
  OptionalBox<int> empty_b{std::nullopt};
  OptionalBox<int> val_10;
  val_10.emplace(10);
  OptionalBox<int> val_20{20};

  EXPECT_EQ(empty_a, empty_b);
  EXPECT_EQ(std::strong_ordering::equal, empty_a <=> empty_b);
  EXPECT_NE(empty_a, val_10);
  EXPECT_EQ(std::strong_ordering::less, empty_a <=> val_10);
  EXPECT_EQ(std::strong_ordering::greater, val_10 <=> empty_a);
  EXPECT_EQ(std::strong_ordering::less, val_10 <=> val_20);
  EXPECT_EQ(std::strong_ordering::greater, val_20 <=> val_10);
  val_10 = std::nullopt;
  EXPECT_FALSE(val_10.has_value());
  EXPECT_EQ(empty_a, val_10);

  // Programmatic SyntaxTree::Create computes expression flags accurately.
  std::string src = "SELECT ?";
  std::vector<Expression> exprs(1U);
  exprs[0].span = Span(7, 8);
  exprs[0].payload.emplace<VariableExpression>(VariableExpression{.token = Span(7, 8)});
  auto created = SyntaxTree::Create(src, std::move(exprs),
                                    SingleResultSelect(Span(0, 8), Span(7, 8), ExpressionId{0}));
  ASSERT_TRUE(created.has_value());
  EXPECT_TRUE(created->has_variables());
  EXPECT_FALSE(created->has_subquery_expressions());
  EXPECT_FALSE(created->needs_construction_normalization());
}

TEST(SyntaxAstTest, Stage5ErasedExpressionChildWalkAndLocalFunctionSwitchParity) {
  auto collect_children = [](const Expression& expr) {
    std::vector<ExpressionId> out;
    ForEachDirectExpressionChild(expr, [&](ExpressionId id) { out.push_back(id); });
    return out;
  };
  const Expression unary{
      .span = Span(0, 2),
      .payload =
          UnaryExpression{
              .op = UnaryOperator::Negative,
              .operator_span = Span(0, 1),
              .operand = ExpressionId{1},
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{1}}), collect_children(unary));

  const Expression binary_esc{
      .span = Span(0, 10),
      .payload =
          BinaryExpression{
              .op = BinaryOperator::Like,
              .operator_span = Span(2, 6),
              .left = ExpressionId{2},
              .right = ExpressionId{3},
              .escape = ExpressionId{4},
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{2}, ExpressionId{3}, ExpressionId{4}}),
            collect_children(binary_esc));
  EXPECT_TRUE(ExpressionHasLocalFunction(binary_esc, [](ExpressionId) { return false; }));

  const Expression between{
      .span = Span(0, 10),
      .payload =
          BetweenExpression{
              .operand = ExpressionId{5},
              .low = ExpressionId{6},
              .high = ExpressionId{7},
              .operator_span = Span(1, 8),
              .and_span = Span(8, 10),
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{5}, ExpressionId{6}, ExpressionId{7}}),
            collect_children(between));

  const Expression case_expr{
      .span = Span(0, 20),
      .payload =
          CaseExpression{
              .base = ExpressionId{8},
              .branches = {{.when = ExpressionId{9}, .then = ExpressionId{10}}},
              .else_expression = ExpressionId{11},
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{8}, ExpressionId{9}, ExpressionId{10},
                                       ExpressionId{11}}),
            collect_children(case_expr));

  const Expression fn_call{
      .span = Span(0, 20),
      .payload =
          FunctionCallExpression{
              .name = QualifiedName{.span = Span(0, 3), .parts = {Span(0, 3)}},
              .arguments = {ExpressionId{12}, ExpressionId{13}},
              .order_by = {{.span = Span(4, 6), .expression = ExpressionId{14}}},
              .filter = ExpressionId{15},
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{12}, ExpressionId{13}, ExpressionId{14},
                                       ExpressionId{15}}),
            collect_children(fn_call));
  EXPECT_TRUE(ExpressionHasLocalFunction(fn_call, [](ExpressionId) { return false; }));

  const Expression collate{
      .span = Span(0, 10),
      .payload =
          CollateExpression{
              .operand = ExpressionId{16},
              .keyword = Span(1, 8),
              .collation = Span(8, 10),
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{16}}), collect_children(collate));
  EXPECT_FALSE(ExpressionHasLocalFunction(collate, [](ExpressionId) { return true; }));

  const Expression leaf{
      .span = Span(0, 1),
      .payload = LiteralExpression{.kind = LiteralKind::CurrentTime, .token = Span(0, 1)},
  };
  EXPECT_TRUE(collect_children(leaf).empty());
  EXPECT_TRUE(ExpressionHasLocalFunction(leaf, [](ExpressionId) { return false; }));

  const Expression raise_msg{
      .span = Span(0, 10),
      .payload = RaiseExpression{.action = RaiseAction::Abort, .message = ExpressionId{17}},
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{17}}), collect_children(raise_msg));
  EXPECT_TRUE(ExpressionHasLocalFunction(raise_msg, [](ExpressionId) { return true; }));

  const Expression cast_expr{
      .span = Span(0, 10),
      .payload =
          CastExpression{
              .operand = ExpressionId{18},
              .as_keyword = Span(4, 6),
              .type_name = Span(7, 10),
          },
  };
  const Expression null_test{
      .span = Span(0, 10),
      .payload =
          NullTestExpression{
              .operand = ExpressionId{19},
              .operator_span = Span(2, 10),
              .negated = true,
          },
  };
  const Expression paren{
      .span = Span(0, 3),
      .payload = ParenthesizedExpression{.inner = ExpressionId{20}},
  };
  const Expression in_list{
      .span = Span(0, 12),
      .payload =
          InExpression{
              .operand = ExpressionId{21},
              .values = {ExpressionId{22}, ExpressionId{23}},
              .operator_span = Span(2, 4),
              .list_span = Span(5, 12),
              .has_local_function = true,
          },
  };
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{18}}), collect_children(cast_expr));
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{19}}), collect_children(null_test));
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{20}}), collect_children(paren));
  EXPECT_EQ((std::vector<ExpressionId>{ExpressionId{21}, ExpressionId{22}, ExpressionId{23}}),
            collect_children(in_list));
  EXPECT_TRUE(ExpressionHasLocalFunction(in_list, [](ExpressionId) { return false; }));

  // Mutable lambda callable with ForEachDirectExpressionChild.
  std::size_t visit_count = 0U;
  ForEachDirectExpressionChild(in_list, [visit_count](ExpressionId) mutable { ++visit_count; });
  EXPECT_EQ(0U, visit_count);
  ForEachDirectExpressionChild(in_list, [&visit_count](ExpressionId) { ++visit_count; });
  EXPECT_EQ(3U, visit_count);

  // SelectExpressionHeight across both SelectCore and ValuesCore.
  const SelectStatement select_stmt{
      .span = Span(0, 10),
      .first = SelectCore{.span = Span(0, 10),
                          .result_columns = {{.span = Span(0, 1), .expression = ExpressionId{3}}}},
      .compounds = {{.span = Span(0, 10),
                     .operation = CompoundOperator::UnionAll,
                     .core = ValuesCore{.span = Span(0, 10), .rows = {{ExpressionId{7}}}}}},
  };
  EXPECT_EQ(8U, SelectExpressionHeight(
                    select_stmt, [](ExpressionId id) -> std::size_t { return id.value + 1U; }));
}
}  // namespace
}  // namespace modern_sqlite
