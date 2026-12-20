#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace binder_test_support;

TEST(Binder, SharesNativeCompoundDispatchAndBalancedSplitRules) {
  const std::array unions{CompoundOperator::Union, CompoundOperator::Union, CompoundOperator::Union,
                          CompoundOperator::Union};
  EXPECT_FALSE(BoundCompoundSplit({}, true).has_value());
  EXPECT_EQ(2U, BoundCompoundSplit(std::span{unions}.first(2), true));
  EXPECT_EQ(2U, BoundCompoundSplit(std::span{unions}.first(3), true));
  EXPECT_EQ(2U, BoundCompoundSplit(unions, true));
  EXPECT_EQ(4U, BoundCompoundSplit(unions, false));
  const std::array mixed{CompoundOperator::Except, CompoundOperator::Union, CompoundOperator::Union,
                         CompoundOperator::Union};
  EXPECT_EQ(3U, BoundCompoundSplit(mixed, true));
  const std::array excepts{CompoundOperator::Except, CompoundOperator::Except,
                           CompoundOperator::Except};
  EXPECT_EQ(3U, BoundCompoundSplit(excepts, true));
  EXPECT_FALSE(BoundCompoundRequiresMerge(CompoundOperator::UnionAll, false, false));
  EXPECT_FALSE(BoundCompoundRequiresMerge(CompoundOperator::Union, false, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Union, true, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Union, false, false));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Except, false, true));
  EXPECT_TRUE(BoundCompoundRequiresMerge(CompoundOperator::Intersect, false, true));
}

TEST(Binder, PreservesNativeInFormsAndSemanticConstnessWithoutChoosingMaterialization) {
  const auto bound =
      BindOrThrow("SELECT 1 IN (1),1 IN (?1),1 IN (\"1\"),id IN (1,2,3),id IN (id,2,3) FROM Items",
                  TestCatalog());
  ASSERT_EQ(5U, bound.result_columns().size());
  for (std::size_t index = 0; index < 2U; ++index) {
    const auto& comparison = std::get<BoundComparisonExpression>(
        bound.expression(bound.result_columns()[index].expression).payload);
    EXPECT_EQ(SqlComparison::Equal, comparison.comparison);
    EXPECT_TRUE(
        std::holds_alternative<BoundUnaryExpression>(bound.expression(comparison.right).payload));
  }
  const auto& quoted =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[2].expression).payload);
  EXPECT_EQ(1U, quoted.values.size());
  EXPECT_TRUE(quoted.rhs_is_constant);
  const auto& constant =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[3].expression).payload);
  EXPECT_TRUE(constant.rhs_is_constant);
  EXPECT_EQ(TypeAffinity::Integer, constant.affinity);
  const auto& varying =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[4].expression).payload);
  EXPECT_FALSE(varying.rhs_is_constant);
  EXPECT_EQ("in", BoundExpressionKindName(BoundExpressionKind::In));
}

TEST(Binder, RetainsPartialInBooleanRewritesAndDiscardedAggregateIdentity) {
  const auto bound = BindOrThrow(
      "SELECT TRUE,TRUE IN (TRUE),1 IN (TRUE+id),1 IN (id+TRUE) FROM Items", TestCatalog());
  EXPECT_TRUE(std::holds_alternative<BoundColumnExpression>(
      bound.expression(bound.result_columns()[0].expression).payload));
  const auto& rewritten = std::get<BoundComparisonExpression>(
      bound.expression(bound.result_columns()[1].expression).payload);
  const auto& positive = std::get<BoundUnaryExpression>(bound.expression(rewritten.right).payload);
  EXPECT_TRUE(
      std::get<BoundLiteralExpression>(bound.expression(positive.operand).payload).boolean_keyword);
  const auto& prefix =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[2].expression).payload);
  const auto& prefix_sum =
      std::get<BoundBinaryExpression>(bound.expression(prefix.values.front()).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundLiteralExpression>(bound.expression(prefix_sum.left).payload));
  const auto& suffix =
      std::get<BoundInExpression>(bound.expression(bound.result_columns()[3].expression).payload);
  const auto& suffix_sum =
      std::get<BoundBinaryExpression>(bound.expression(suffix.values.front()).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundColumnExpression>(bound.expression(suffix_sum.right).payload));
  const auto aggregate = BindOrThrow("SELECT sum(id) IN () FROM Items", TestCatalog());
  const auto& empty = aggregate.expression(aggregate.result_columns().front().expression);
  EXPECT_TRUE(empty.properties.contains_aggregate);
  EXPECT_TRUE(std::holds_alternative<BoundBinaryExpression>(empty.payload));
}

TEST(Binder, ClassifiesInAfterNativeZeroIntegerConstruction) {
  const auto bound = BindOrThrow(
      "SELECT id IN (1,0 AND absent_column,3),id IN (1,id AND 0x0,3),"
      "id IN (1,0_0 AND id,3),id IN (1,+0 AND id,3),"
      "id IN (1,0 COLLATE BINARY AND id,3) FROM Items",
      TestCatalog());
  ASSERT_EQ(5U, bound.result_columns().size());
  for (std::size_t index = 0; index < bound.result_columns().size(); ++index) {
    const auto& membership = std::get<BoundInExpression>(
        bound.expression(bound.result_columns()[index].expression).payload);
    EXPECT_EQ(index < 2U, membership.rhs_is_constant);
    if (index < 2U) {
      const auto& zero =
          std::get<BoundLiteralExpression>(bound.expression(membership.values[1]).payload);
      EXPECT_EQ(0, zero.value.integer_value());
      EXPECT_FALSE(zero.boolean_keyword);
    }
  }
}

TEST(Binder, KeepsElidedInParameterSlotsAndCorrelatedMembershipOwners) {
  const auto parameters = BindOrThrow("SELECT ?9 IN (),? IN (1)", TestCatalog());
  EXPECT_EQ(10U, parameters.parameters().size());
  EXPECT_EQ(0, std::get<BoundLiteralExpression>(
                   parameters.expression(parameters.result_columns().front().expression).payload)
                   .value.integer_value());
  const auto correlated = BindOrThrow("SELECT (SELECT id IN (1,2,3)) FROM Items", TestCatalog());
  EXPECT_EQ(2U, correlated.query_count());
  EXPECT_EQ(1U, correlated.query(BoundQueryId{1}).captures.size());
}

TEST(Binder, NormalizesNativeConstructorsWithoutMembershipContext) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::int64_t value;
  };
  for (const auto& test : {
           Case{"SELECT missing_name AND 0", 0},
           Case{"SELECT 0 AND (missing_name+1)", 0},
           Case{"SELECT missing_name AND 0x0", 0},
           Case{"SELECT 0 AND (SELECT missing_name)", 0},
           Case{"SELECT 0 AND (SELECT missing_function(1))", 0},
           Case{"SELECT 0 AND (SELECT 1,2)", 0},
           Case{"SELECT 0 AND (SELECT 1 UNION ALL SELECT 1,2)", 0},
           Case{"SELECT 0x10000000000000000 IS NULL", 0},
           Case{"SELECT +0x10000000000000000 IS NULL", 0},
           Case{"SELECT 0x10000000000000000 IS NOT NULL", 1},
           Case{"SELECT x'CAFE' IS NOT NULL", 1},
           Case{"SELECT 'it''s' IS NULL", 0},
       }) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    ASSERT_EQ(1U, bound.result_columns().size());
    EXPECT_EQ(1U, bound.query_count());
    const auto* literal = std::get_if<BoundLiteralExpression>(&ResultExpression(bound, 0).payload);
    ASSERT_NE(nullptr, literal);
    EXPECT_EQ(test.value, literal->value.integer_value());
    EXPECT_FALSE(literal->boolean_keyword);
  }
}

TEST(Binder, PreservesNativeConstructionFlagAndWrapperBoundaries) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT -0 AND missing_name",
           "SELECT +0 AND missing_name",
           "SELECT 0_0 AND missing_name",
           "SELECT FALSE AND missing_name",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchColumn, "no such column: missing_name");
  }
  ExpectBindError("SELECT 0 AND missing_function(1)", catalog, BindErrorCode::NoSuchFunction,
                  "no such function: missing_function");
  for (const std::string_view sql : {
           "SELECT (0x10000000000000000 COLLATE BINARY) IS NULL",
           "SELECT likely(0x10000000000000000) IS NULL",
       }) {
    SCOPED_TRACE(sql);
    const auto bound = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::InvalidLiteral, bound.error().code);
  }
}

TEST(Binder, RetainsParameterMetadataAcrossOrdinaryConstructionDeletion) {
  const auto catalog = TestCatalog();
  auto bound = BindOrThrow("SELECT missing_name AND 0,0 AND ?9,?1 AND 0", catalog);
  EXPECT_EQ(9U, bound.parameters().size());
  EXPECT_EQ("?1", bound.parameters()[0].name);
  EXPECT_EQ("?9", bound.parameters()[8].name);
  for (const auto& result : bound.result_columns()) {
    const auto& literal =
        std::get<BoundLiteralExpression>(bound.expression(result.expression).payload);
    EXPECT_EQ(0, literal.value.integer_value());
    EXPECT_FALSE(literal.boolean_keyword);
  }
  BoundSelect moved = std::move(bound);
  EXPECT_EQ(9U, moved.parameters().size());
  EXPECT_EQ("SELECT missing_name AND 0,0 AND ?9,?1 AND 0", moved.source().bytes());
  const auto rejected = BindSelectStatement(ParseTree("SELECT 0 AND ?32767"), catalog);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::InvalidVariableNumber, rejected.error().code);
}

TEST(Binder, RejectsMalformedLiteralKindsBeforeConstructorDeletion) {
  const SourceSpan full = Span(0, 14);
  const SourceSpan result = Span(7, 14);
  std::vector<Expression> expressions{
      Expression{.span = Span(7, 8),
                 .payload = LiteralExpression{.kind = LiteralKind::Real, .token = Span(7, 8)}},
      Expression{.span = Span(13, 14),
                 .payload = LiteralExpression{.kind = LiteralKind::Integer, .token = Span(13, 14)}},
      Expression{.span = result,
                 .payload = BinaryExpression{.op = BinaryOperator::And,
                                             .operator_span = Span(9, 12),
                                             .left = ExpressionId{0},
                                             .right = ExpressionId{1}}},
  };
  Statement statement = SelectStatement{
      .span = full,
      .first = SelectCore{.span = full,
                          .result_columns = {ResultColumn{.span = result,
                                                          .expression = ExpressionId{2}}}},
  };
  auto tree = SyntaxTree::Create("SELECT 1 AND 0", std::move(expressions), std::move(statement));
  ASSERT_TRUE(tree.has_value());
  const auto bound = BindSelectStatement(std::move(*tree), TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::InternalInvariant, bound.error().code);
}

TEST(Binder, PreservesDoubleQuotedLiteralNameResolutionDuringConstruction) {
  const auto literal_tree = [](std::string_view sql) {
    auto parsed = ParseTree(sql);
    std::vector<Expression> expressions(parsed.expressions().begin(), parsed.expressions().end());
    for (auto& expression : expressions) {
      const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      if (identifier == nullptr || identifier->name.parts.size() != 1U) {
        continue;
      }
      const SourceSpan token = identifier->name.parts.front();
      if (!parsed.source()
               .bytes()
               .substr(token.begin().value(), token.length().value())
               .starts_with('"')) {
        continue;
      }
      expression.payload = LiteralExpression{.kind = LiteralKind::String, .token = token};
    }
    Statement statement = parsed.statement();
    auto tree = SyntaxTree::Create(std::string{parsed.source().bytes()}, std::move(expressions),
                                   std::move(statement));
    if (!tree.has_value()) {
      throw std::runtime_error{tree.error().ToString()};
    }
    return std::move(*tree);
  };
  const auto catalog = TestCatalog();
  auto column = BindSelectStatement(literal_tree("SELECT \"Name\" IS NULL FROM Items"), catalog);
  ASSERT_TRUE(column.has_value());
  const auto* comparison =
      std::get_if<BoundComparisonExpression>(&ResultExpression(*column, 0).payload);
  ASSERT_NE(nullptr, comparison);
  EXPECT_TRUE(
      std::holds_alternative<BoundColumnExpression>(column->expression(comparison->left).payload));
  auto rejected = BindSelectStatement(literal_tree("SELECT \"missing\" IS NULL"), catalog,
                                      BindEnvironment::Core(),
                                      BindOptions{.enable_double_quoted_strings = false});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  auto fallback = BindSelectStatement(literal_tree("SELECT \"missing\" IS NULL"), catalog);
  ASSERT_TRUE(fallback.has_value());
  const auto* fallback_comparison =
      std::get_if<BoundComparisonExpression>(&ResultExpression(*fallback, 0).payload);
  ASSERT_NE(nullptr, fallback_comparison);
  const auto& text =
      std::get<BoundLiteralExpression>(fallback->expression(fallback_comparison->left).payload);
  EXPECT_EQ("missing", RequiredOptional(text.value.text_value()).bytes());
}

TEST(StatementBinder, PreservesBareDefaultNamesDuringConstructionValidation) {
  const auto catalog = MutationCatalog();
  const auto ordinary = BindStatementOrThrow(
      "CREATE TABLE DefaultNames(a TEXT DEFAULT word,b INTEGER DEFAULT 1)", catalog);
  const auto& create = std::get<BoundCreateTable>(ordinary);
  EXPECT_EQ("word", CreateDefaultText(create, ColumnId{0}));
  const auto with_expr_default = BindStatement(
      ParseTree("CREATE TABLE DefaultNames(a TEXT DEFAULT word,b INTEGER DEFAULT (1 IS NULL))"),
      catalog);
  ASSERT_TRUE(with_expr_default.has_value());
}

TEST(Binder, RejectsValueEquivalentNonliteralIntegerOneHints) {
  for (const std::string_view expression :
       {"TRUE", "+TRUE", "likely(1)", "1 COLLATE BINARY", "-0xffffffffffffffff"}) {
    SCOPED_TRACE(expression);
    auto bound =
        BindSelectStatement(ParseTree("SELECT 1 LIMIT " + std::string{expression}), TestCatalog());
    ASSERT_TRUE(bound.has_value());
    ASSERT_NE(nullptr, bound->limit());
    EXPECT_FALSE(BoundExpressionIsIntegerOne(bound->expressions(), bound->limit()->limit));
  }
}

TEST(Binder, RecognizesOnlyNativeSignedIntegerLiteralValues) {
  struct Case {
    std::string_view expression;
    std::optional<std::int32_t> value;
  };
  for (const Case& test : {
           Case{"0", 0},
           Case{"+1", 1},
           Case{"-(+2)", -2},
           Case{"-(-2)", 2},
           Case{"2147483647", std::numeric_limits<std::int32_t>::max()},
           Case{"-2147483647", -std::numeric_limits<std::int32_t>::max()},
           Case{"2147483648", std::nullopt},
           Case{"-2147483648", std::nullopt},
           Case{"1.0", std::nullopt},
           Case{"TRUE", std::nullopt},
           Case{"likely(2)", std::nullopt},
           Case{"2 COLLATE BINARY", std::nullopt},
           Case{"-0xffffffffffffffff", std::nullopt},
       }) {
    SCOPED_TRACE(test.expression);
    auto bound = BindSelectStatement(ParseTree("SELECT 1 LIMIT " + std::string{test.expression}),
                                     TestCatalog());
    ASSERT_TRUE(bound.has_value());
    ASSERT_NE(nullptr, bound->limit());
    EXPECT_EQ(test.value,
              BoundExpressionIntegerLiteralValue(bound->expressions(), bound->limit()->limit));
    EXPECT_FALSE(
        BoundExpressionIntegerLiteralValue(
            bound->expressions(), BoundExpressionId{std::numeric_limits<std::uint32_t>::max()})
            .has_value());
  }
}

TEST(BinderApi, ExposesStableKindsErrorsAndOwnership) {
  EXPECT_EQ("literal", BoundExpressionKindName(BoundExpressionKind::Literal));
  EXPECT_EQ("truth_test", BoundExpressionKindName(BoundExpressionKind::TruthTest));
  EXPECT_EQ("aggregate_call", BoundExpressionKindName(BoundExpressionKind::AggregateCall));
  EXPECT_EQ("literal_token", BoundExpressionKindName(BoundExpressionKind::LiteralToken));
  EXPECT_EQ(BoundExpressionKind::Column,
            BoundExpressionKindOf(BoundExpression{
                .payload = BoundColumnExpression{.column = BoundSourceColumnId{0}}}));
  EXPECT_EQ(BoundExpressionKind::LiteralToken,
            BoundExpressionKindOf(
                BoundExpression{.payload = BoundLiteralTokenExpression{.token = Utf8View{"1"}}}));
  EXPECT_EQ("unknown",
            BoundExpressionKindName(static_cast<BoundExpressionKind>(255)));  // NOLINT

  EXPECT_EQ("no_such_table", BindErrorCodeName(BindErrorCode::NoSuchTable));
  EXPECT_EQ("invalid_variable_number", BindErrorCodeName(BindErrorCode::InvalidVariableNumber));
  EXPECT_EQ("indexed_table_unsupported", BindErrorCodeName(BindErrorCode::IndexedTableUnsupported));
  EXPECT_EQ("order_by_term_out_of_range", BindErrorCodeName(BindErrorCode::OrderByTermOutOfRange));
  EXPECT_EQ("group_by_term_out_of_range", BindErrorCodeName(BindErrorCode::GroupByTermOutOfRange));
  EXPECT_EQ("aggregate_misuse", BindErrorCodeName(BindErrorCode::AggregateMisuse));
  EXPECT_EQ("having_without_aggregate", BindErrorCodeName(BindErrorCode::HavingWithoutAggregate));
  EXPECT_EQ("aggregate_term_limit_exceeded",
            BindErrorCodeName(BindErrorCode::AggregateTermLimitExceeded));
  EXPECT_EQ("compound_order_by_term", BindErrorCodeName(BindErrorCode::CompoundOrderByTerm));
  EXPECT_EQ("compound_column_count", BindErrorCodeName(BindErrorCode::CompoundColumnCount));
  EXPECT_EQ("values_column_count", BindErrorCodeName(BindErrorCode::ValuesColumnCount));
  EXPECT_EQ("index_already_exists", BindErrorCodeName(BindErrorCode::IndexAlreadyExists));
  EXPECT_EQ("unknown", BindErrorCodeName(static_cast<BindErrorCode>(255)));  // NOLINT

  EXPECT_EQ(ErrorCode::Generic, BindError{.code = BindErrorCode::NoSuchColumn}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            BindError{.code = BindErrorCode::ResultColumnLimitExceeded}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            BindError{.code = BindErrorCode::AggregateTermLimitExceeded}.base_error_code());
  EXPECT_EQ(ErrorCode::Protocol,
            BindError{.code = BindErrorCode::IndexedTableUnsupported}.base_error_code());
  EXPECT_EQ(ErrorCode::Misuse, BindError{.code = BindErrorCode::InvalidInput}.base_error_code());
  EXPECT_EQ(0U, BindEnvironment::Core().registration_generation());
}

TEST(Binder, PublishesSchemaChecksFromResolverProvenanceRatherThanFinalErrorShape) {
  struct Case {
    std::string_view sql;
    bool schema_check;
  };
  const std::array cases{
      Case{.sql = "SELECT id FROM absent_table", .schema_check = true},
      Case{.sql = "SELECT absent_column FROM Items", .schema_check = true},
      Case{.sql = "SELECT id FROM Items a,Items b", .schema_check = true},
      Case{.sql = "SELECT id FROM Items UNION ALL SELECT id FROM Items ORDER BY absent_column",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY Score",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY Score+1",
           .schema_check = true},
      Case{.sql = "VALUES(1),(2) UNION ALL SELECT id FROM Items ORDER BY abs(7)",
           .schema_check = false},
      Case{.sql = R"(VALUES(1),(2) UNION ALL SELECT Name FROM Items ORDER BY "absent_column")",
           .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY x+1", .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 AS x ORDER BY abs(x)", .schema_check = false},
      Case{.sql = "SELECT (SELECT id) AS x FROM Items "
                  "UNION ALL SELECT (SELECT id) AS x FROM Items ORDER BY x+1",
           .schema_check = false},
      Case{.sql = "SELECT EXISTS(SELECT (SELECT o.id) AS x "
                  "UNION ALL SELECT (SELECT o.id) AS x ORDER BY x+1) FROM Items o",
           .schema_check = false},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1", .schema_check = true},
      Case{.sql = "SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3", .schema_check = false},
      Case{.sql = "SELECT EXISTS(SELECT 7 AS x UNION ALL SELECT 8 ORDER BY x+1,3)",
           .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY missing,3", .schema_check = true},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY absent_function(),3",
           .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY 3,missing", .schema_check = false},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY 1 COLLATE missing_collation,missing",
           .schema_check = true},
      Case{.sql = "SELECT 1 UNION ALL SELECT 2 ORDER BY missing,1 COLLATE missing_collation",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 0 AND missing,missing_later",
           .schema_check = false},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY missing_first,0 AND missing",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 1 IS NOT NULL,missing_later",
           .schema_check = true},
      Case{.sql = "SELECT 3 UNION ALL SELECT 2 ORDER BY 7 NOT IN (),missing_later",
           .schema_check = true},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY column1+0",
           .schema_check = false},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 AS column1 ORDER BY abs(column1)",
           .schema_check = false},
      Case{.sql = "VALUES(7),(8) UNION ALL SELECT 9 "
                  "ORDER BY \"2-ROW VALUES CLAUSE\".column1+0,3",
           .schema_check = false},
      Case{.sql = "SELECT absent_alias.* FROM Items", .schema_check = false},
      Case{.sql = "SELECT absent_function(id) FROM Items", .schema_check = false},
      Case{.sql = "SELECT id FROM Items UNION ALL SELECT id FROM Items ORDER BY 99",
           .schema_check = false},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindSelectStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(test.schema_check, bound.error().requires_schema_check);
    const auto statement = BindStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(statement.has_value());
    EXPECT_EQ(test.schema_check, statement.error().requires_schema_check);
  }
}

TEST(Binder, PublishesWritableSchemaChecksFromNativeFailureOrigins) {
  struct Case {
    std::string_view sql;
    bool schema_check;
  };
  const std::array cases{
      Case{.sql = "INSERT INTO absent_table VALUES(1)", .schema_check = true},
      Case{.sql = "INSERT INTO Items(absent_column) VALUES(1)", .schema_check = true},
      Case{.sql = "UPDATE absent_table SET id=1", .schema_check = true},
      Case{.sql = "UPDATE Items SET absent_column=1", .schema_check = true},
      Case{.sql = "DELETE FROM absent_table", .schema_check = true},
      Case{.sql = "CREATE TABLE Items(x)", .schema_check = true},
      Case{.sql = "CREATE TABLE sqlite_reserved(x)", .schema_check = true},
      Case{.sql = "CREATE INDEX candidate ON absent_table(x)", .schema_check = true},
      Case{.sql = "CREATE INDEX candidate ON Items(absent_column)", .schema_check = true},
      Case{.sql = "ANALYZE absent_table", .schema_check = true},
      Case{.sql = "CREATE TABLE duplicate_columns(x,x)", .schema_check = false},
      Case{.sql = "CREATE INDEX Items ON Items(id)", .schema_check = false},
      Case{.sql = "INSERT INTO Items(id) VALUES(absent_function())", .schema_check = false},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindStatement(ParseTree(test.sql), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(test.schema_check, bound.error().requires_schema_check);
  }
}

TEST(Binder, PreservesSchemaChecksThroughFailedCompoundOrderingCandidates) {
  const auto bound = BindSelectStatement(
      ParseTree("SELECT * FROM Items UNION ALL SELECT * FROM Items ORDER BY absent_column"),
      TestCatalog());
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(BindErrorCode::CompoundOrderByTerm, bound.error().code);
  EXPECT_TRUE(bound.error().requires_schema_check);
  const auto next =
      BindSelectStatement(ParseTree("SELECT absent_alias.* FROM Items"), TestCatalog());
  ASSERT_FALSE(next.has_value());
  EXPECT_EQ(BindErrorCode::NoSuchTable, next.error().code);
  EXPECT_FALSE(next.error().requires_schema_check);
}

TEST(Binder, PublishesOneCanonicalRootQueryMetadataOwner) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT id FROM Items ORDER BY id LIMIT ?1",
           "VALUES(1),(2) UNION ALL SELECT id FROM Items ORDER BY 1 LIMIT ?1 OFFSET ?2",
           "SELECT count() FROM Items a FULL JOIN Items b USING(id)",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const BoundQuery& query = bound.root_query();
    EXPECT_EQ(BoundQueryId{0}, query.id);
    EXPECT_FALSE(query.parent.has_value());
    EXPECT_TRUE(query.captures.empty());
    EXPECT_EQ(0U, query.core_begin);
    EXPECT_EQ(bound.query_cores().size(), query.core_count);
    EXPECT_EQ(bound.compound_operators().data(), query.compound_operators.data());
    EXPECT_EQ(bound.compound_collations().data(), query.compound_collations.data());
    EXPECT_EQ(bound.result_columns().data(), query.output_columns.data());
    EXPECT_EQ(bound.order_by().data(), query.order_by.data());
    EXPECT_EQ(bound.limit(), query.limit.has_value() ? &*query.limit : nullptr);
  }
}

TEST(Binder, PublishesRegisteredCollationsForSourceFreeSymbolDemand) {
  const auto environment = BindEnvironment::Core();
  const auto bound = BindOrThrow("SELECT 'A' COLLATE NOCASE='a'", TestCatalog(), environment);
  ASSERT_FALSE(bound.collations().empty());
  const auto registered = bound.registered_collations();
  ASSERT_EQ(environment.collations().size(), registered.size());
  for (std::size_t index = 0; index < registered.size(); ++index) {
    EXPECT_EQ(environment.collations()[index]->name(), registered[index]);
  }
}

TEST(Binder, PublishesRegisteredCollationsForUnindexedJoinedScopes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql :
       {"SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name",
        "SELECT (SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name LIMIT 1)"}) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    const std::span<const std::string> registered = bound.registered_collations();
    ASSERT_EQ(3U, registered.size());
    EXPECT_EQ("BINARY", registered[0]);
    EXPECT_EQ("NOCASE", registered[1]);
    EXPECT_EQ("RTRIM", registered[2]);
  }
  const BoundSelect single = BindOrThrow("SELECT Name FROM Items", catalog);
  const auto environment = BindEnvironment::Core();
  const auto registered = single.registered_collations();
  ASSERT_EQ(environment.collations().size(), registered.size());
  for (std::size_t index = 0; index < registered.size(); ++index) {
    EXPECT_EQ(environment.collations()[index]->name(), registered[index]);
  }
  const auto no_symbol = BindOrThrow("SELECT 1", catalog);
  EXPECT_TRUE(no_symbol.collations().empty());
  EXPECT_TRUE(no_symbol.registered_collations().empty());
}

TEST(Binder, RetainsRegisteredNamesWithoutRequiringUnusedCollations) {
  const auto catalog = TestCatalog();
  const auto environment = BindEnvironment::Core();
  for (const std::string_view sql :
       {"SELECT 1 COLLATE missing", "SELECT 0 AND (VALUES('a' COLLATE missing),('b'))"}) {
    SCOPED_TRACE(sql);
    const auto bound = BindOrThrow(sql, catalog);
    EXPECT_TRUE(std::ranges::any_of(bound.collations(), [](const BoundCollation& collation) {
      return CatalogNamesEqual(collation.name, "missing");
    }));
    const auto registered = bound.registered_collations();
    ASSERT_EQ(environment.collations().size(), registered.size());
    EXPECT_FALSE(std::ranges::any_of(
        registered, [](const std::string& name) { return CatalogNamesEqual(name, "missing"); }));
  }
  ExpectBindError("SELECT (1 COLLATE missing)=1", catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing");
  ExpectBindError("SELECT 1 COLLATE missing,missing_name", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: missing_name");
}

TEST(StatementBinder, RetainsCollationNamesAcrossEnvironmentRetirementAndOwnerMoves) {
  const std::array cases{
      "SELECT 'x' COLLATE NOCASE",
      "SELECT 1 AS a UNION ALL SELECT 2 AS b ORDER BY b COLLATE NOCASE",
      "INSERT INTO Items(id,Name) VALUES(1,'x' COLLATE NOCASE)",
      "UPDATE Items SET Name='x' COLLATE NOCASE WHERE id=1",
      "DELETE FROM Items WHERE Name='x' COLLATE NOCASE",
  };
  const auto catalog = TestCatalog();
  const auto core = BindEnvironment::Core();
  for (const auto sql : cases) {
    SCOPED_TRACE(sql);
    auto statement = [&] {
      const std::array collations{&NoCaseCollation(), &BinaryCollation()};
      return BindStatementOrThrow(sql, catalog, BindEnvironment{core.functions(), collations, 73});
    }();
    const auto* original = BoundStatementQueryOwner(statement);
    ASSERT_NE(nullptr, original);
    const auto names = original->registered_collations();
    ASSERT_EQ(2U, names.size());
    auto moved = std::move(statement);
    const auto* owner = BoundStatementQueryOwner(moved);
    ASSERT_NE(nullptr, owner);
    EXPECT_EQ(73U, owner->registration_generation());
    EXPECT_EQ(names.data(), owner->registered_collations().data());
    EXPECT_EQ("NOCASE", names[0]);
    EXPECT_EQ("BINARY", names[1]);
  }
}

TEST(Binder, KeepsNestedQueriesInReservedCoreRangesAndStatementGlobalArenas) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT id FROM Items WHERE id=:one) AS x,(SELECT 7) AS y FROM Items AS parent "
      "UNION ALL SELECT (VALUES(8)),EXISTS(SELECT sum(id) FROM Items)",
      TestCatalog());
  ASSERT_EQ(5U, bound.query_count());
  ASSERT_EQ(6U, bound.query_cores().size());
  EXPECT_EQ(0U, bound.root_query().core_begin);
  EXPECT_EQ(2U, bound.root_query().core_count);
  ASSERT_EQ(1U, bound.parameters().size());
  EXPECT_EQ(":one", bound.parameters()[0].name);
  for (std::uint32_t index = 1; index < 5U; ++index) {
    const BoundQueryView query{bound, BoundQueryId{index}};
    EXPECT_TRUE(query.valid());
    EXPECT_EQ(index + 1U, query.query().core_begin);
    EXPECT_EQ(1U, query.query().core_count);
    EXPECT_EQ(bound.expressions().data(), query.expressions().data());
    EXPECT_EQ(bound.source_columns().data(), query.source_columns().data());
    EXPECT_EQ(bound.parameters().data(), query.parameters().data());
    ASSERT_NE(nullptr, query.limit());
  }
  const auto& parent = std::get<BoundSelectCore>(bound.query_cores()[0]);
  const auto& first_child = std::get<BoundSelectCore>(bound.query_cores()[2]);
  const auto& last_child = std::get<BoundSelectCore>(bound.query_cores()[5]);
  EXPECT_EQ(BoundSourceId{0}, parent.table_sources[0].id);
  EXPECT_EQ(BoundSourceId{1}, first_child.table_sources[0].id);
  EXPECT_EQ(BoundSourceId{2}, last_child.table_sources[0].id);
  EXPECT_FALSE(parent.aggregate.has_value());
  ASSERT_TRUE(last_child.aggregate.has_value());
  EXPECT_EQ(BoundQueryDestination::Exists, bound.query(BoundQueryId{4}).destination);
}

TEST(Binder, PublishesScalarAffinityAndTypeWithoutBorrowingChildCollation) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT Name FROM Items),(SELECT id FROM Items WHERE 0),EXISTS(SELECT id,Name FROM "
      "Items)",
      TestCatalog());
  ASSERT_EQ(3U, bound.result_columns().size());
  EXPECT_EQ("TEXT", bound.result_columns()[0].declared_type);
  EXPECT_EQ(TypeAffinity::Text, bound.result_columns()[0].affinity);
  EXPECT_EQ("INTEGER", bound.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, bound.result_columns()[1].affinity);
  EXPECT_EQ(std::nullopt, ResultExpression(bound, 0).properties.collation);
  EXPECT_EQ(std::nullopt, bound.result_columns()[2].declared_type);
  EXPECT_FALSE(ResultExpression(bound, 2).properties.contains_aggregate);
  const BoundSelect values = BindOrThrow("VALUES((SELECT id FROM Items))", TestCatalog());
  EXPECT_EQ("INTEGER", values.result_columns()[0].declared_type);
}

TEST(Binder, DerivesResultValueDemandFromDestinationAndSetConsumers) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view suffix;
    bool compares_values;
  };
  for (const bool scalar : {false, true}) {
    SCOPED_TRACE(scalar);
    for (const Case& test_case :
         {Case{"", false}, Case{" LIMIT 1 OFFSET 1", false}, Case{" UNION SELECT 'other'", false},
          Case{" UNION ALL SELECT 'other'", false}, Case{" INTERSECT SELECT 'other'", true},
          Case{" EXCEPT SELECT 'other'", true},
          Case{" UNION SELECT 'other' LIMIT 1 OFFSET 1", true},
          Case{" UNION ALL SELECT 'other' LIMIT 1 OFFSET 1", false}}) {
      SCOPED_TRACE(test_case.suffix);
      const BoundSelect bound =
          BindOrThrow(std::string{scalar ? "SELECT (" : "SELECT EXISTS("} +
                          "SELECT Name AS x FROM Items WHERE EXISTS(SELECT x)" +
                          std::string{test_case.suffix} + ")",
                      catalog);
      EXPECT_TRUE(BoundQueryRequiresResultValues(bound.root_query(), bound.expressions()));
      EXPECT_EQ(scalar || test_case.compares_values,
                BoundQueryRequiresResultValues(bound.query(BoundQueryId{1}), bound.expressions()));
    }
  }
}

TEST(Binder, ChecksScalarWidthParentAliasesAndMutationQueryFeatures) {
  const auto catalog = TestCatalog();
  ExpectBindError("SELECT (SELECT id,Name FROM Items)", catalog, BindErrorCode::ColumnCountMismatch,
                  "sub-select returns 2 columns - expected 1");
  ExpectBindError("SELECT id AS x,(SELECT x) FROM Items", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: x");
  ExpectBindError("SELECT (SELECT x),1 AS x", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: x");
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT (SELECT Name) AS x FROM Items WHERE (SELECT x) IS NOT NULL"), catalog)
          .has_value());
  const BoundSelect outer =
      BindOrThrow("SELECT (SELECT sum(parent.Score)) FROM Items parent", catalog);
  ASSERT_EQ(2U, outer.query_count());
  const auto& outer_core = std::get<BoundSelectCore>(outer.query_cores()[0]);
  const auto& child_core = std::get<BoundSelectCore>(outer.query_cores()[1]);
  ASSERT_TRUE(outer_core.aggregate.has_value());
  EXPECT_EQ(1U, outer_core.aggregate->invocations.size());
  EXPECT_FALSE(child_core.aggregate.has_value());
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT Items.Score)", catalog,
                           BindErrorCode::UnsupportedFeature, ErrorCode::Generic,
                           "mutation-target correlated subqueries");
}

TEST(StatementBinder, RetainsOneMutationQueryOwnerAndTargetOnlySourceViewAcrossMoves) {
  const auto catalog = MutationCatalog();
  auto statement = BindStatementOrThrow(
      "UPDATE Items SET Name=(SELECT (SELECT inner_q.Name) FROM Items inner_q "
      "WHERE inner_q.id=?1),Score=(SELECT max(Score) FROM Items) "
      "WHERE id>?2 AND EXISTS(SELECT ?3)",
      catalog);
  const BoundSelect* owner = BoundStatementQueryOwner(statement);
  ASSERT_NE(nullptr, owner);
  ASSERT_EQ(5U, owner->query_count());
  EXPECT_EQ(0U, owner->root_query().core_count);
  ASSERT_TRUE(owner->table_sources().empty());
  EXPECT_FALSE(owner->where_expression().has_value());
  const BoundQueryView anchor{*owner};
  EXPECT_TRUE(anchor.table_sources().empty());
  EXPECT_FALSE(anchor.where_expression().has_value());
  EXPECT_TRUE(owner->query(BoundQueryId{1}).captures.empty());
  ASSERT_EQ(1U, owner->query(BoundQueryId{2}).captures.size());
  EXPECT_EQ(BoundQueryId{1}, owner->query(BoundQueryId{2}).parent);
  EXPECT_EQ(BoundQueryId{0}, owner->query(BoundQueryId{3}).parent);
  EXPECT_EQ(3U, owner->parameters().size());
  ASSERT_EQ(1U, owner->aggregate_invocations().size());
  EXPECT_EQ(BoundQueryId{3}, owner->aggregate_invocations()[0].owner);
  auto moved = std::move(statement);
  EXPECT_EQ(nullptr, BoundStatementQueryOwner(statement));
  EXPECT_EQ(owner, BoundStatementQueryOwner(moved));
  const auto& update = std::get<BoundUpdate>(moved);
  EXPECT_EQ(owner->expressions().data(), update.expressions().data());
  EXPECT_EQ(owner->parameters().data(), update.parameters().data());
  EXPECT_EQ(owner->catalog(), update.catalog());
  EXPECT_EQ(3U, update.source_columns().size());
  EXPECT_GT(owner->source_columns().size(), update.source_columns().size());
  for (const auto& core : owner->query_cores()) {
    if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
      for (const auto& source : select->table_sources) {
        EXPECT_NE(update.source_columns()[0].source, source.id);
      }
    }
  }
  ASSERT_TRUE(update.where_expression().has_value());
  EXPECT_TRUE(BoundExpressionContainsQuery(update.expressions(), *update.where_expression()));
}

TEST(StatementBinder, KeepsMutationQueryErrorsAndBindingOnlyCaptureBoundariesExplicit) {
  const auto catalog = MutationCatalog();
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT id,Name FROM Items)", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 2 columns - expected 1");
  ExpectStatementBindError("DELETE FROM Items WHERE EXISTS(SELECT missing FROM Items)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing");
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT sum(Items.Score))", catalog,
                           BindErrorCode::AggregateMisuse, ErrorCode::Generic,
                           "misuse of aggregate function sum()");
  ExpectStatementBindError(
      "DELETE FROM Items WHERE EXISTS(SELECT Items.Score FROM Items inner_q WHERE 0)", catalog,
      BindErrorCode::UnsupportedFeature, ErrorCode::Generic,
      "mutation-target correlated subqueries");
  ExpectStatementBindError("UPDATE Items SET Score=(SELECT 1 LIMIT Items.id)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: Items.id");
}

TEST(StatementBinder, PreservesNativeUpdateNameAndRequiredValueDiagnosticPhases) {
  const auto catalog = MutationCatalog();
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2),id=(SELECT missing_rhs)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_rhs");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2),id=(SELECT 1,2,3)", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 3 columns - expected 1");
  ExpectStatementBindError("UPDATE Items SET missing_target=(SELECT 1,2)", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_target");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE missing_rhs", catalog,
                           BindErrorCode::NoSuchColumn, ErrorCode::Generic,
                           "no such column: missing_rhs");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE ('a' COLLATE missing)='A'",
                           catalog, BindErrorCode::NoSuchCollation, ErrorCode::Generic,
                           "no such collation sequence: missing");
  ExpectStatementBindError("UPDATE Items SET Name=(SELECT 1,2) WHERE 0", catalog,
                           BindErrorCode::ColumnCountMismatch, ErrorCode::Generic,
                           "sub-select returns 2 columns - expected 1");
}

TEST(Binder, PreservesDependencyNodeOrderPruningAndImmediateAbort) {
  const BoundSelect bound = BindOrThrow("SELECT (Id+?1)*(Score+?2) FROM Items", TestCatalog());
  const BoundExpressionId root = bound.result_columns().front().expression;
  const auto& multiply = std::get<BoundBinaryExpression>(bound.expression(root).payload);
  const auto& left = std::get<BoundBinaryExpression>(bound.expression(multiply.left).payload);
  const auto& right = std::get<BoundBinaryExpression>(bound.expression(multiply.right).payload);
  using Control = binder_detail::ExpressionWalkControl;
  std::vector<BoundExpressionId> nodes;
  std::vector<BoundExpressionId> sources;
  const auto captures = [](BoundQueryId) -> std::optional<std::span<const BoundQueryCapture>> {
    return std::nullopt;
  };
  for (const auto dependency : {BoundSourceDependency::Binding, BoundSourceDependency::Value}) {
    const auto run = [&](Control left_control, bool accept_source) {
      nodes.clear();
      sources.clear();
      auto visitor = [&](const BoundQueryCapture& capture) {
        const auto& source = std::get<BoundSourceCapture>(capture);
        sources.push_back(source.value.value());
        return accept_source;
      };
      const auto node = [&](BoundExpressionId id, const BoundExpression&) {
        nodes.push_back(id);
        return id == multiply.left ? left_control : Control::Continue;
      };
      return binder_detail::VisitQueryDependencies(bound.expressions(), bound.source_columns(),
                                                   root, captures, dependency, visitor, node);
    };
    EXPECT_TRUE(run(Control::Continue, true));
    EXPECT_EQ((std::vector{root, multiply.left, left.left, left.right, multiply.right, right.left,
                           right.right}),
              nodes);
    EXPECT_EQ((std::vector{left.left, right.left}), sources);
    EXPECT_TRUE(run(Control::Prune, true));
    EXPECT_EQ((std::vector{root, multiply.left, multiply.right, right.left, right.right}), nodes);
    EXPECT_EQ((std::vector{right.left}), sources);
    EXPECT_FALSE(run(Control::Abort, true));
    EXPECT_EQ((std::vector{root, multiply.left}), nodes);
    EXPECT_TRUE(sources.empty());
    EXPECT_FALSE(run(Control::Continue, false));
    EXPECT_EQ((std::vector{root, multiply.left, left.left}), nodes);
    EXPECT_EQ((std::vector{left.left}), sources);
  }
}

TEST(Binder, ObservesAliasContextBeforeItsTargetAndTreatsQueriesAsTerminals) {
  const BoundSelect bound =
      BindOrThrow("SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", TestCatalog());
  const auto& core =
      std::get<BoundSelectCore>(bound.query_cores()[bound.query(BoundQueryId{2}).core_begin]);
  const BoundExpressionId root = core.result_columns.front().expression;
  const auto& alias = std::get<BoundAliasReferenceExpression>(bound.expression(root).payload);
  ASSERT_TRUE(alias.context.has_value());
  using Event = std::variant<BoundExpressionId, BoundQueryId>;
  using Control = binder_detail::ExpressionWalkControl;
  std::vector<Event> events;
  const auto captures = [](BoundQueryId) -> std::optional<std::span<const BoundQueryCapture>> {
    return std::nullopt;
  };
  const auto run = [&](Control root_control, bool accept_context) {
    events.clear();
    auto visitor = [&](const BoundQueryCapture& capture) {
      events.emplace_back(std::get<BoundQueryContextCapture>(capture).query);
      return accept_context;
    };
    const auto node = [&](BoundExpressionId id, const BoundExpression&) {
      events.emplace_back(id);
      return id == root ? root_control : Control::Continue;
    };
    return binder_detail::VisitQueryDependencies(bound.expressions(), bound.source_columns(), root,
                                                 captures, BoundSourceDependency::Binding, visitor,
                                                 node);
  };
  EXPECT_TRUE(run(Control::Continue, true));
  EXPECT_EQ((std::vector<Event>{root, *alias.context, alias.target}), events);
  EXPECT_TRUE(run(Control::Prune, true));
  EXPECT_EQ((std::vector<Event>{root}), events);
  EXPECT_FALSE(run(Control::Continue, false));
  EXPECT_EQ((std::vector<Event>{root, *alias.context}), events);

  std::size_t visited = 0;
  auto visitor = [&visited](const BoundQueryCapture&) {
    ++visited;
    return true;
  };
  const auto& first =
      std::get<BoundSelectCore>(bound.query_cores()[bound.query(BoundQueryId{1}).core_begin]);
  EXPECT_FALSE(binder_detail::VisitQueryDependencies(
      bound.expressions(), bound.source_columns(), first.result_columns.front().expression,
      captures, BoundSourceDependency::Binding, visitor));
  EXPECT_EQ(0U, visited);
  EXPECT_FALSE(binder_detail::VisitQueryDependencies(
      bound.expressions(), bound.source_columns(),
      BoundExpressionId{static_cast<std::uint32_t>(bound.expressions().size())}, captures,
      BoundSourceDependency::Binding, visitor));
  EXPECT_EQ(0U, visited);
}

TEST(Binder, PublishesTransitiveCapturesAndPreservesDiscardedBindingDependencies) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT (SELECT o.Name||i.Name) FROM Items i WHERE i.id=o.id),"
      "EXISTS(SELECT o.Score ORDER BY (SELECT o.Name)),(VALUES(o._rowid_)) FROM Items o",
      TestCatalog());
  ASSERT_EQ(5U, bound.query_count());
  EXPECT_TRUE(bound.root_query().captures.empty());
  const std::array parents{BoundQueryId{0}, BoundQueryId{1}, BoundQueryId{0}, BoundQueryId{0}};
  const std::array<std::size_t, 4> counts{2, 2, 2, 1};
  for (std::uint32_t index = 1; index < bound.query_count(); ++index) {
    const BoundQuery& query = bound.query(BoundQueryId{index});
    EXPECT_EQ(parents[index - 1U], query.parent);
    ASSERT_EQ(counts[index - 1U], query.captures.size());
    for (const BoundQueryCapture& dependency : query.captures) {
      const auto* captured = std::get_if<BoundSourceCapture>(&dependency);
      ASSERT_NE(nullptr, captured);
      const BoundSourceCapture& capture = *captured;
      if (index == 3U) {
        EXPECT_FALSE(capture.value.has_value());
      } else {
        ASSERT_TRUE(capture.value.has_value());
        EXPECT_EQ(capture.identity, BoundSourceLeafIdentityOf(bound.expression(*capture.value),
                                                              bound.source_columns()));
      }
    }
  }
  EXPECT_EQ(BoundSourceId{0},
            std::get<BoundSourceCapture>(bound.query(BoundQueryId{1}).captures[0]).identity.source);
  EXPECT_EQ(BoundSourceId{1},
            std::get<BoundSourceCapture>(bound.query(BoundQueryId{2}).captures[1]).identity.source);
  EXPECT_TRUE(bound.query(BoundQueryId{3}).order_by.empty());
  EXPECT_TRUE(
      std::get<BoundSourceCapture>(bound.query(BoundQueryId{4}).captures[0]).identity.is_rowid());

  const auto captures =
      [&bound](BoundQueryId query) -> std::optional<std::span<const BoundQueryCapture>> {
    if (query.value() >= bound.query_count()) {
      return std::nullopt;
    }
    return std::span<const BoundQueryCapture>{bound.query(query).captures};
  };
  for (const BoundSourceDependency dependency :
       {BoundSourceDependency::Binding, BoundSourceDependency::Value}) {
    std::size_t visited = 0;
    auto visitor = [&](const BoundSourceLeafIdentity&, std::optional<BoundExpressionId>) {
      ++visited;
      return true;
    };
    EXPECT_TRUE(binder_detail::VisitSourceLeaves(bound.expressions(), bound.source_columns(),
                                                 bound.result_columns()[1].expression, captures,
                                                 dependency, visitor));
    EXPECT_EQ(dependency == BoundSourceDependency::Binding ? 2U : 0U, visited);
    EXPECT_FALSE(binder_detail::VisitSourceLeaves(
        bound.expressions(), bound.source_columns(),
        BoundExpressionId{static_cast<std::uint32_t>(bound.expressions().size())}, captures,
        dependency, visitor));
  }
}

TEST(Binder, PropagatesFieldFreeAliasContextWithoutCapturingItsDefiningQuery) {
  const auto catalog = TestCatalog();
  const BoundSelect transitive =
      BindOrThrow("SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", catalog);
  ASSERT_EQ(3U, transitive.query_count());
  EXPECT_TRUE(transitive.root_query().captures.empty());
  EXPECT_EQ(BoundQueryId{0}, transitive.query(BoundQueryId{1}).parent);
  EXPECT_EQ(BoundQueryId{1}, transitive.query(BoundQueryId{2}).parent);
  ASSERT_EQ(1U, transitive.query(BoundQueryId{1}).captures.size());
  ASSERT_EQ(1U, transitive.query(BoundQueryId{2}).captures.size());
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}}) {
    const auto* context =
        std::get_if<BoundQueryContextCapture>(&transitive.query(query).captures[0]);
    ASSERT_NE(nullptr, context);
    EXPECT_EQ(BoundQueryId{0}, context->query);
  }

  const BoundSelect private_owner =
      BindOrThrow("SELECT (SELECT 1 AS x WHERE (SELECT x)>0)", catalog);
  ASSERT_EQ(3U, private_owner.query_count());
  EXPECT_TRUE(private_owner.root_query().captures.empty());
  EXPECT_TRUE(private_owner.query(BoundQueryId{1}).captures.empty());
  ASSERT_EQ(1U, private_owner.query(BoundQueryId{2}).captures.size());
  const auto* context =
      std::get_if<BoundQueryContextCapture>(&private_owner.query(BoundQueryId{2}).captures[0]);
  ASSERT_NE(nullptr, context);
  EXPECT_EQ(BoundQueryId{1}, context->query);
}

TEST(Binder, ReusesOriginalAliasSourcesAndRetainsDiscardedContextWithoutValueIds) {
  const auto catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    BoundQueryId child;
  };
  for (const Case& test_case : {
           Case{"SELECT o.Name AS x FROM Items o "
                "WHERE (SELECT x FROM Items o LIMIT 1) IS NOT NULL",
                BoundQueryId{1}},
           Case{"SELECT o.Name||o.Name AS x FROM Items o WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{1}},
           Case{"SELECT (SELECT 1),o.Name AS x FROM Items o WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{2}},
           Case{"SELECT o.*,(SELECT 1),o.Name AS x FROM Items o "
                "WHERE (SELECT x) IS NOT NULL",
                BoundQueryId{2}},
           Case{"SELECT o.*,(SELECT 1),o.Name AS x FROM Items o "
                "WHERE (SELECT x) IS NOT NULL "
                "UNION ALL SELECT *,1,Name FROM Items ORDER BY 7",
                BoundQueryId{2}},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    const BoundQuery& query = bound.query(test_case.child);
    ASSERT_EQ(2U, query.captures.size());
    const auto& context = std::get<BoundQueryContextCapture>(query.captures.at(0));
    const auto& source = std::get<BoundSourceCapture>(query.captures.at(1));
    EXPECT_EQ(BoundQueryId{0}, context.query);
    EXPECT_EQ(BoundSourceId{0}, source.identity.source);
    EXPECT_TRUE(source.value.has_value());
  }
  const BoundSelect discarded = BindOrThrow(
      "SELECT o.Name AS x FROM Items o WHERE EXISTS(SELECT x ORDER BY (SELECT x) LIMIT 1)",
      catalog);
  ASSERT_EQ(2U, discarded.query_count());
  const BoundQuery& query = discarded.query(BoundQueryId{1});
  ASSERT_EQ(2U, query.captures.size());
  EXPECT_TRUE(query.order_by.empty());
  const auto& context = std::get<BoundQueryContextCapture>(query.captures.at(0));
  const auto& source = std::get<BoundSourceCapture>(query.captures.at(1));
  EXPECT_EQ(BoundQueryId{0}, context.query);
  EXPECT_EQ(BoundSourceId{0}, source.identity.source);
  EXPECT_FALSE(source.value.has_value());
}

TEST(Binder, PreservesOuterAliasVisibilityPrecedenceAndScopeBarriers) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT Name AS x,id AS x FROM Items WHERE (SELECT x) IS NOT NULL",
           "SELECT 1 AS x FROM Items WHERE (SELECT 2 AS id WHERE (SELECT id)=2)=2",
           "SELECT \"later\" AS x,id AS later FROM Items WHERE (SELECT x)='later'",
           "SELECT id AS x FROM Items WHERE EXISTS(SELECT x ORDER BY x LIMIT 1)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  for (const std::string_view sql : {
           "SELECT Name AS x FROM Items o WHERE (SELECT o.x) IS NOT NULL",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT x)>0",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT (SELECT x))>0",
           "SELECT Name AS x FROM Items WHERE (SELECT 1 LIMIT 1 OFFSET (SELECT x))>0",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  }
}

TEST(Binder, PreservesOuterAggregateAliasClauseOwnership) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT sum(Score) AS x FROM Items WHERE (SELECT x)>0",
           "SELECT sum(Score) AS x FROM Items GROUP BY (SELECT x)",
           "SELECT sum(a.Score) AS x FROM Items a JOIN Items b ON (SELECT x)=b.id",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "misuse of aggregate function through result alias");
  }
  for (const std::string_view sql : {
           "SELECT sum(Score) AS x FROM Items HAVING (SELECT x)>0",
           "SELECT sum(Score) AS x FROM Items ORDER BY (SELECT x)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
}

TEST(Binder, ChecksAliasTargetWidthBeforeTheQueryDefinitionBoundary) {
  const auto catalog = TestCatalog();
  ExpectBindError("SELECT EXISTS(SELECT (SELECT 1,2) AS x WHERE EXISTS(SELECT x))", catalog,
                  BindErrorCode::ColumnCountMismatch, "row value misused");
  ExpectBindError("SELECT EXISTS(SELECT *,(SELECT 1,2) AS x FROM Items WHERE EXISTS(SELECT x))",
                  catalog, BindErrorCode::ColumnCountMismatch, "row value misused");
  for (const std::string_view sql : {
           "SELECT (SELECT 1) AS x WHERE (SELECT x)>0",
           "SELECT coalesce(1,(SELECT 1)) AS x WHERE (SELECT x)>0",
           "SELECT o.*,(SELECT 1),coalesce(1,(SELECT 2)) AS x FROM Items o "
           "WHERE (SELECT x)>0",
           "SELECT *,EXISTS(SELECT 1) AS x FROM Items WHERE (SELECT x)>0",
           "SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE EXISTS(SELECT x))",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError("SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE (SELECT x)>0)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
}

TEST(Binder, InstantiatesQueryContainingResultReferencesWithFreshOwners) {
  const auto catalog = TestCatalog();
  const BoundSelect local = BindOrThrow("SELECT (SELECT 1) AS x FROM Items WHERE x+x>0", catalog);
  ASSERT_EQ(4U, local.query_count());
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}, BoundQueryId{3}}) {
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, local.query(query).parent);
  }
  const auto* original = std::get_if<BoundSubqueryExpression>(
      &local.expression(local.result_columns()[0].expression).payload);
  ASSERT_NE(nullptr, original);
  EXPECT_EQ(BoundQueryId{1}, original->query);

  const BoundSelect shadowed = BindOrThrow(
      "SELECT (SELECT o.Name) AS x FROM Items o "
      "WHERE (SELECT x FROM Items o WHERE o.id=1) IS NOT NULL",
      catalog);
  ASSERT_EQ(4U, shadowed.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, shadowed.query(BoundQueryId{2}).parent);
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{2}}, shadowed.query(BoundQueryId{3}).parent);
  ASSERT_EQ(1U, shadowed.query(BoundQueryId{3}).captures.size());
  const auto* captured =
      std::get_if<BoundSourceCapture>(&shadowed.query(BoundQueryId{3}).captures.front());
  ASSERT_NE(nullptr, captured);
  EXPECT_EQ(BoundSourceId{0}, captured->identity.source);

  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT EXISTS("
                                    "SELECT coalesce(1,(SELECT 1,2)) AS x WHERE EXISTS(SELECT x))"),
                          catalog)
          .has_value());
  ExpectBindError("SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x WHERE x)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");

  for (const std::string_view sql : {
           "SELECT coalesce((SELECT NULL),\"later\") AS x,Name AS later "
           "FROM Items WHERE (SELECT x)='later'",
           "SELECT coalesce((SELECT NULL),true) AS x FROM Items "
           "WHERE (SELECT 0 AS true WHERE x=1)=0",
           "SELECT EXISTS(SELECT coalesce((SELECT NULL),(1 COLLATE missing)=2) AS x "
           "WHERE EXISTS(SELECT x))",
           "SELECT EXISTS(SELECT coalesce(1,(SELECT 1,2)) AS x ORDER BY x+0)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError(
      "SELECT EXISTS(SELECT coalesce((SELECT NULL),(1 COLLATE missing)=2) AS x WHERE x=0)", catalog,
      BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT ((1 COLLATE missing)=2) AS x WHERE x)", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT Value=1 FROM CustomCollation GROUP BY 1)", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT EXISTS(SELECT (SELECT 1,2) INTERSECT SELECT 1)", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  for (const std::string_view sql : {
           "SELECT EXISTS(VALUES((SELECT 1,2)))",
           "SELECT EXISTS(VALUES((1 COLLATE missing)=2))",
           "SELECT EXISTS(VALUES(1),((SELECT 1,2)))",
           "SELECT EXISTS(SELECT sum(id) FROM Items INTERSECT SELECT 1)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(BindSelectStatement(ParseTree(sql), catalog).has_value());
  }
  ExpectBindError("SELECT EXISTS(VALUES((SELECT 1,2)) INTERSECT VALUES(1))", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  ExpectBindError(
      "SELECT EXISTS(VALUES(1,Value=1),((SELECT 1,2),1) INTERSECT VALUES(1,1)) "
      "FROM CustomCollation",
      catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  for (const std::string_view sql : {
           "SELECT (SELECT 1) AS x,(SELECT x)",
           "SELECT (SELECT 1) AS x FROM Items o WHERE (SELECT o.x)>0",
           "SELECT (SELECT 1) AS x FROM Items WHERE (SELECT 1 LIMIT x)>0",
       }) {
    SCOPED_TRACE(sql);
    const auto rejected = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::NoSuchColumn, rejected.error().code);
  }
}

TEST(Binder, PreservesQueryCopyOrderingGroupingAndValidatedDepth) {
  const auto catalog = TestCatalog();
  const BoundSelect direct = BindOrThrow("SELECT (SELECT 1) AS x ORDER BY x", catalog);
  EXPECT_EQ(2U, direct.query_count());
  const BoundSelect ordered = BindOrThrow("SELECT (SELECT 1) AS x ORDER BY x+0", catalog);
  EXPECT_EQ(3U, ordered.query_count());
  const BoundSelect nested_order =
      BindOrThrow("SELECT (SELECT 1) AS x ORDER BY (SELECT x)", catalog);
  ASSERT_EQ(4U, nested_order.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{2}},
            nested_order.query(BoundQueryId{3}).parent);

  const BoundSelect grouped =
      BindOrThrow("SELECT (SELECT 1),count() FROM Items GROUP BY 1,1", catalog);
  ASSERT_EQ(4U, grouped.query_count());
  const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(2U, core.aggregate->group_by.size());
  const auto copied_query = [&](BoundExpressionId expression) {
    const auto* alias =
        std::get_if<BoundAliasReferenceExpression>(&grouped.expression(expression).payload);
    EXPECT_NE(nullptr, alias);
    const BoundExpressionId target = alias == nullptr ? expression : alias->target;
    const auto* query = std::get_if<BoundSubqueryExpression>(&grouped.expression(target).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  EXPECT_EQ(BoundQueryId{2}, copied_query(core.aggregate->group_by[0].expression));
  EXPECT_EQ(BoundQueryId{3}, copied_query(core.aggregate->group_by[1].expression));
  EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by[0].result_column);
  EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by[1].result_column);
  EXPECT_TRUE(core.aggregate->group_by[0].ordinal_reference);
  EXPECT_TRUE(core.aggregate->group_by[1].ordinal_reference);

  const auto nested = [](std::string expression, std::size_t depth) {
    for (std::size_t index = 0; index < depth; ++index) {
      expression = "(SELECT " + expression + ")";
    }
    return expression;
  };
  const std::string accepted =
      "SELECT " + nested("1", 43) + " AS x FROM Items WHERE " + nested("x", 43) + ">0";
  EXPECT_TRUE(BindSelectStatement(ParseTree(accepted), catalog).has_value());
  for (const std::pair<std::size_t, std::size_t> depths :
       {std::pair{44U, 1U}, std::pair{1U, 44U}}) {
    const std::string rejected = "SELECT " + nested("1", depths.first) + " AS x FROM Items WHERE " +
                                 nested("x", depths.second) + ">0";
    const auto bound = BindSelectStatement(ParseTree(rejected), catalog);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, bound.error().code);
  }
}

TEST(Binder, RegistersDirectQueryAggregateOrderingBeforeHaving) {
  const auto catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING sum((SELECT 2))>0 ORDER BY x",
      catalog);
  ASSERT_EQ(4U, bound.query_count());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores().front());
  ASSERT_TRUE(core.aggregate.has_value());
  ASSERT_EQ(3U, core.aggregate->invocations.size());
  EXPECT_EQ(2U, core.aggregate->having_invocation_begin);

  const auto invocation_query = [](const BoundSelect& select, BoundAggregateInvocationId id) {
    const BoundAggregateInvocation& invocation = select.aggregate_invocations()[id.value()];
    EXPECT_EQ(1U, invocation.arguments.size());
    if (invocation.arguments.empty()) {
      return BoundQueryId{0};
    }
    const auto* query =
        std::get_if<BoundSubqueryExpression>(&select.expression(invocation.arguments[0]).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  EXPECT_EQ(BoundQueryId{1}, invocation_query(bound, core.aggregate->invocations[0]));
  EXPECT_EQ(BoundQueryId{3}, invocation_query(bound, core.aggregate->invocations[1]));
  EXPECT_EQ(BoundQueryId{2}, invocation_query(bound, core.aggregate->invocations[2]));
  for (const BoundQueryId query : {BoundQueryId{1}, BoundQueryId{2}, BoundQueryId{3}}) {
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, bound.query(query).parent);
  }

  const auto* ordering_reference = std::get_if<BoundAliasReferenceExpression>(
      &bound.expression(bound.order_by().front().expression).payload);
  ASSERT_NE(nullptr, ordering_reference);
  EXPECT_EQ(core.result_columns.front().expression, ordering_reference->target);

  const BoundSelect sibling =
      BindOrThrow("SELECT sum(Id)+(SELECT 1) AS x FROM Items ORDER BY x", catalog);
  ASSERT_EQ(3U, sibling.query_count());
  const auto& sibling_core = std::get<BoundSelectCore>(sibling.query_cores().front());
  ASSERT_TRUE(sibling_core.aggregate.has_value());
  EXPECT_EQ(1U, sibling_core.aggregate->invocations.size());
  EXPECT_EQ(1U, sibling_core.aggregate->having_invocation_begin);
  ExpectBindError("SELECT sum((SELECT 1)) AS x FROM Items ORDER BY x", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});
}

TEST(Binder, RegistersCompoundQueryAggregateOrderingPerOwningCore) {
  const auto catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "SELECT sum((SELECT a.Score)) AS x FROM Items a "
      "UNION ALL SELECT sum((SELECT b.Id)) FROM Items b ORDER BY x",
      catalog);
  ASSERT_EQ(5U, bound.query_count());
  ASSERT_EQ(4U, bound.aggregate_invocations().size());
  EXPECT_TRUE(bound.root_query().captures.empty());

  const auto invocation_query = [](const BoundSelect& select, BoundAggregateInvocationId id) {
    const BoundAggregateInvocation& invocation = select.aggregate_invocations()[id.value()];
    EXPECT_EQ(1U, invocation.arguments.size());
    if (invocation.arguments.empty()) {
      return BoundQueryId{0};
    }
    const auto* query =
        std::get_if<BoundSubqueryExpression>(&select.expression(invocation.arguments[0]).payload);
    EXPECT_NE(nullptr, query);
    return query == nullptr ? BoundQueryId{0} : query->query;
  };
  for (std::size_t core_index = 0; core_index < 2U; ++core_index) {
    const auto& core = std::get<BoundSelectCore>(bound.query_cores()[core_index]);
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(2U, core.aggregate->invocations.size());
    EXPECT_EQ(2U, core.aggregate->having_invocation_begin);
    ASSERT_EQ(1U, core.table_sources.size());
    ASSERT_EQ(1U, core.aggregate->source_leaves.size());
    const auto retained = BoundSourceLeafIdentityOf(
        bound.expression(core.aggregate->source_leaves.front()), bound.source_columns());
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(core.table_sources.front().id, retained->source);

    const BoundQueryId original = invocation_query(bound, core.aggregate->invocations[0]);
    const BoundQueryId ordering = invocation_query(bound, core.aggregate->invocations[1]);
    EXPECT_EQ(BoundQueryId{static_cast<std::uint32_t>(core_index + 1U)}, original);
    EXPECT_EQ(BoundQueryId{static_cast<std::uint32_t>(core_index + 3U)}, ordering);
    EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, bound.query(ordering).parent);
    ASSERT_EQ(1U, bound.query(ordering).captures.size());
    const auto* capture = std::get_if<BoundSourceCapture>(&bound.query(ordering).captures.front());
    ASSERT_NE(nullptr, capture);
    EXPECT_EQ(core.table_sources.front().id, capture->identity.source);
  }

  const BoundSelect phased = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING sum((SELECT 2))>0 "
      "UNION ALL SELECT 0 ORDER BY x",
      catalog);
  const auto& left = std::get<BoundSelectCore>(phased.query_cores().front());
  ASSERT_TRUE(left.aggregate.has_value());
  ASSERT_EQ(3U, left.aggregate->invocations.size());
  EXPECT_EQ(2U, left.aggregate->having_invocation_begin);
  EXPECT_EQ(BoundQueryId{1}, invocation_query(phased, left.aggregate->invocations[0]));
  EXPECT_EQ(BoundQueryId{3}, invocation_query(phased, left.aggregate->invocations[1]));
  EXPECT_EQ(BoundQueryId{2}, invocation_query(phased, left.aggregate->invocations[2]));
}

TEST(Binder, ResolvesOuterSourcesWithCanonicalQualificationAndFallbackRules) {
  struct Case {
    std::string_view sql;
    std::size_t captures;
  };
  const auto catalog = TestCatalog();
  for (const Case& test_case : {
           Case{"SELECT (SELECT Name FROM Items i) FROM Items o", 0},
           Case{"SELECT (SELECT o.Name FROM CustomCollation o) FROM Items o", 1},
           Case{"SELECT (SELECT main.o.Name) FROM Items o", 1},
           Case{"SELECT (SELECT \"Name\") FROM Items o", 1},
           Case{"SELECT (SELECT TRUE) FROM Items o", 1},
           Case{"SELECT (VALUES(o.Name),(o.Name)) FROM Items o", 1},
           Case{"SELECT (SELECT o.rowid), (SELECT o._rowid_) FROM Items o", 1},
           Case{"SELECT (SELECT id) FROM Items a FULL JOIN Items b USING(id)", 2},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BoundSelect bound = BindOrThrow(test_case.sql, catalog);
    EXPECT_EQ(test_case.captures, bound.query(BoundQueryId{1}).captures.size());
    EXPECT_TRUE(bound.root_query().captures.empty());
  }
  ExpectBindError("SELECT (SELECT Items.Name) FROM Items o", catalog, BindErrorCode::NoSuchColumn,
                  "no such column: Items.Name");
  ExpectBindError("SELECT (SELECT z.Name FROM Items i) FROM Items o", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: z.Name");
  ExpectBindError("SELECT (SELECT (SELECT Name) FROM Items a JOIN Items b) FROM Items o", catalog,
                  BindErrorCode::AmbiguousColumn, "ambiguous column name: Name");
  for (const std::string_view sql : {
           "SELECT (SELECT 1 LIMIT o.id) FROM Items o",
           "SELECT (SELECT 1 LIMIT (SELECT o.id)) FROM Items o",
           "SELECT (SELECT 1 LIMIT 1 OFFSET (SELECT o.id)) FROM Items o",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchColumn, "no such column: o.id");
  }
}

TEST(Binder, RetainsOwnAggregateBindingLeavesWithoutSnapshottingAncestorInputs) {
  const auto catalog = TestCatalog();
  const BoundSelect representative = BindOrThrow(
      "SELECT count(*),(SELECT o.Name),EXISTS(SELECT o.Score ORDER BY o.rowid) FROM Items o",
      catalog);
  const auto& root = std::get<BoundSelectCore>(representative.query_cores()[0]);
  ASSERT_TRUE(root.aggregate.has_value());
  EXPECT_TRUE(root.aggregate->source_leaves.empty());
  ASSERT_EQ(3U, root.aggregate->representative_leaves.size());
  const std::array columns{BoundSourceColumnId{1}, BoundSourceColumnId{2}, BoundSourceColumnId{3}};
  for (std::size_t index = 0; index < columns.size(); ++index) {
    EXPECT_EQ((BoundSourceLeafIdentity{.source = BoundSourceId{0}, .column = columns[index]}),
              BoundSourceLeafIdentityOf(
                  representative.expression(root.aggregate->representative_leaves[index]),
                  representative.source_columns()));
  }
  const BoundSelect incoming = BindOrThrow(
      "SELECT (SELECT sum(i.Score+o.Score) FROM Items i GROUP BY i.id) FROM Items o", catalog);
  const BoundQueryView child{incoming, BoundQueryId{1}};
  ASSERT_EQ(1U, child.query().captures.size());
  const auto& inner = std::get<BoundSelectCore>(child.query_cores()[0]);
  ASSERT_TRUE(inner.aggregate.has_value());
  ASSERT_EQ(2U, inner.aggregate->source_leaves.size());
  EXPECT_TRUE(inner.aggregate->representative_leaves.empty());
  for (const BoundExpressionId leaf : inner.aggregate->source_leaves) {
    const auto identity =
        BoundSourceLeafIdentityOf(incoming.expression(leaf), incoming.source_columns());
    ASSERT_TRUE(identity.has_value());
    EXPECT_EQ(inner.table_sources[0].id, identity->source);
  }
  const BoundSelect outer =
      BindOrThrow("SELECT (SELECT sum(o.Score) FROM Items i) FROM Items o", catalog);
  const auto& outer_core = std::get<BoundSelectCore>(outer.query_cores()[0]);
  const auto& child_core = std::get<BoundSelectCore>(outer.query_cores()[1]);
  ASSERT_TRUE(outer_core.aggregate.has_value());
  EXPECT_EQ(1U, outer_core.aggregate->invocations.size());
  EXPECT_FALSE(child_core.aggregate.has_value());
}

TEST(Binder, AssignsValuesAggregatesToTheExistingOuterOwner) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (VALUES(sum(Id))) FROM Items",
           "SELECT (VALUES(sum(Id)),(8)) FROM Items",
           "SELECT (VALUES(8),(sum(Id))) FROM Items",
           "SELECT EXISTS(VALUES(8),(sum(Id))) FROM Items",
           "SELECT 1 OR (VALUES(8),(sum(Id))) FROM Items",
           "SELECT (VALUES(8),(9),(sum(Id))) FROM Items",
           "SELECT (VALUES(Id),(8),(9),(sum(Id))) FROM Items",
           "SELECT (VALUES(8),(sum(1) FILTER(WHERE Id>1))) FROM Items",
           "SELECT (VALUES(8),(group_concat(1 ORDER BY Id))) FROM Items",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(2U, bound.query_count());
    const auto& outer = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(outer.aggregate.has_value());
    ASSERT_EQ(1U, outer.aggregate->invocations.size());
    const auto& invocation =
        bound.aggregate_invocations()[outer.aggregate->invocations.front().value()];
    EXPECT_EQ(BoundQueryId{0}, invocation.owner);
    EXPECT_TRUE(invocation.source_anchored);
    EXPECT_TRUE(bound.root_query().captures.empty());
    const BoundQuery& child = bound.query(BoundQueryId{1});
    EXPECT_TRUE(std::holds_alternative<BoundValuesCore>(bound.query_cores()[child.core_begin]));
    EXPECT_TRUE(std::ranges::any_of(child.captures, [](const BoundQueryCapture& capture) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      return aggregate != nullptr && aggregate->query == BoundQueryId{0};
    }));
  }

  BoundSelect reparented = [&] {
    const std::string sql = "SELECT (VALUES(8),(sum((SELECT Id)))) FROM Items";
    return BindOrThrow(sql, catalog);
  }();
  const BoundSelect moved = std::move(reparented);
  ASSERT_EQ(3U, moved.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, moved.query(BoundQueryId{2}).parent);

  const BoundSelect nearest =
      BindOrThrow("SELECT (SELECT (VALUES(8),(sum(i.Id))) FROM Items i) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(nearest.query_cores()[0]).aggregate.has_value());
  const BoundQuery& middle = nearest.query(BoundQueryId{1});
  const auto& middle_core = std::get<BoundSelectCore>(nearest.query_cores()[middle.core_begin]);
  ASSERT_TRUE(middle_core.aggregate.has_value());
  ASSERT_EQ(1U, middle_core.aggregate->invocations.size());
  EXPECT_EQ(
      BoundQueryId{1},
      nearest.aggregate_invocations()[middle_core.aggregate->invocations.front().value()].owner);

  ExpectBindError("SELECT (VALUES(8),(sum(missing))) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  ExpectBindError("SELECT (VALUES(8),(sum(Id,Id))) FROM Items", catalog,
                  BindErrorCode::WrongFunctionArity, "wrong number of arguments to function sum()");
  ExpectBindError("SELECT (VALUES(8),(sum(sum(Id)))) FROM Items", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  ExpectBindError("SELECT Id FROM Items GROUP BY (VALUES(8),(sum(Id)))", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
}

TEST(Binder, AssignsAggregatesToTheNearestReferencedQuery) {
  const auto catalog = TestCatalog();

  const BoundSelect direct = BindOrThrow("SELECT (SELECT sum(o.Score)) FROM Items o", catalog);
  ASSERT_EQ(2U, direct.query_count());
  const auto& direct_outer = std::get<BoundSelectCore>(direct.query_cores()[0]);
  const auto& direct_child = std::get<BoundSelectCore>(direct.query_cores()[1]);
  ASSERT_TRUE(direct_outer.aggregate.has_value());
  EXPECT_EQ(1U, direct_outer.aggregate->invocations.size());
  EXPECT_FALSE(direct_child.aggregate.has_value());
  EXPECT_TRUE(direct.root_query().captures.empty());
  ASSERT_EQ(1U, direct.query(BoundQueryId{1}).captures.size());
  const auto* direct_context =
      std::get_if<BoundAggregateContextCapture>(&direct.query(BoundQueryId{1}).captures.front());
  ASSERT_NE(nullptr, direct_context);
  EXPECT_EQ(BoundQueryId{0}, direct_context->query);
  const BoundAggregateInvocation& direct_invocation =
      direct.aggregate_invocations()[direct_outer.aggregate->invocations.front().value()];
  EXPECT_EQ(BoundQueryId{0}, direct_invocation.owner);
  EXPECT_TRUE(direct_invocation.source_anchored);
  const BoundExpressionProperties& direct_properties =
      direct.expression(direct_child.result_columns.front().expression).properties;
  EXPECT_FALSE(direct_properties.contains_aggregate);
  EXPECT_TRUE(direct_properties.references_aggregate);

  const BoundSelect modifier = BindOrThrow(
      "SELECT (SELECT sum(1) FILTER(WHERE o.id>0)),"
      "(SELECT group_concat(1 ORDER BY o.id)) FROM Items o",
      catalog);
  const auto& modifier_outer = std::get<BoundSelectCore>(modifier.query_cores()[0]);
  ASSERT_TRUE(modifier_outer.aggregate.has_value());
  EXPECT_EQ(2U, modifier_outer.aggregate->invocations.size());
  for (std::size_t index = 1; index < modifier.query_count(); ++index) {
    EXPECT_FALSE(std::get<BoundSelectCore>(modifier.query_cores()[index]).aggregate.has_value());
  }

  const BoundSelect local =
      BindOrThrow("SELECT o.id,(SELECT sum(i.id+o.id) FROM Items i) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(local.query_cores()[0]).aggregate.has_value());
  const auto& local_child = std::get<BoundSelectCore>(local.query_cores()[1]);
  ASSERT_TRUE(local_child.aggregate.has_value());
  EXPECT_EQ(
      BoundQueryId{1},
      local.aggregate_invocations()[local_child.aggregate->invocations.front().value()].owner);

  const BoundSelect source_free = BindOrThrow("SELECT o.id,(SELECT sum(1)) FROM Items o", catalog);
  EXPECT_FALSE(std::get<BoundSelectCore>(source_free.query_cores()[0]).aggregate.has_value());
  const auto& source_free_child = std::get<BoundSelectCore>(source_free.query_cores()[1]);
  ASSERT_TRUE(source_free_child.aggregate.has_value());
  const BoundAggregateInvocation& source_free_invocation =
      source_free.aggregate_invocations()[source_free_child.aggregate->invocations.front().value()];
  EXPECT_EQ(BoundQueryId{1}, source_free_invocation.owner);
  EXPECT_FALSE(source_free_invocation.source_anchored);

  const BoundSelect aliases = BindOrThrow(
      "SELECT sum((SELECT 1)) AS x FROM Items "
      "HAVING (SELECT x)>0 ORDER BY (SELECT x)",
      catalog);
  const auto& alias_outer = std::get<BoundSelectCore>(aliases.query_cores()[0]);
  ASSERT_TRUE(alias_outer.aggregate.has_value());
  EXPECT_EQ(3U, alias_outer.aggregate->invocations.size());
  for (std::size_t index = 1; index < aliases.query_count(); ++index) {
    EXPECT_FALSE(std::get<BoundSelectCore>(aliases.query_cores()[index]).aggregate.has_value());
  }
  const BoundSelect repeated_alias =
      BindOrThrow("SELECT sum((SELECT 1)) AS x FROM Items HAVING (SELECT x+x)>0", catalog);
  const auto& repeated_outer = std::get<BoundSelectCore>(repeated_alias.query_cores()[0]);
  ASSERT_TRUE(repeated_outer.aggregate.has_value());
  EXPECT_EQ(3U, repeated_outer.aggregate->invocations.size());
  ExpectBindError("SELECT sum((SELECT 1)) AS x FROM Items HAVING (SELECT x)>0", catalog,
                  BindErrorCode::AggregateTermLimitExceeded, "too many aggregate terms",
                  BindEnvironment::Core(), BindOptions{.maximum_aggregate_terms = 1});

  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT count(*) AS x FROM Items "
                                            "HAVING (SELECT sum(x))>0"),
                                  catalog)
                  .has_value());
  ExpectBindError("SELECT count(Id) AS x FROM Items HAVING (SELECT sum(x))>0", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  for (const std::string_view expression : {"x+y", "y+x"}) {
    ExpectBindError("SELECT count(*) AS x,count(Id) AS y FROM Items HAVING (SELECT sum(" +
                        std::string{expression} + "))>0",
                    catalog, BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  }
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT (SELECT sum(o.Id) AS x WHERE (SELECT x)>0) FROM Items o"), catalog)
          .has_value());

  const BoundSelect nested =
      BindOrThrow("SELECT (SELECT sum((SELECT o.Id))) FROM Items o", catalog);
  ASSERT_EQ(3U, nested.query_count());
  EXPECT_EQ(std::optional<BoundQueryId>{BoundQueryId{0}}, nested.query(BoundQueryId{2}).parent);

  const BoundSelect transitive_order = BindOrThrow(
      "SELECT ("
      "SELECT (SELECT sum(o.Id+(SELECT 1))) AS x ORDER BY x"
      ") FROM Items o",
      catalog);
  const auto& transitive_outer = std::get<BoundSelectCore>(transitive_order.query_cores()[0]);
  ASSERT_TRUE(transitive_outer.aggregate.has_value());
  EXPECT_EQ(2U, transitive_outer.aggregate->invocations.size());

  const BoundSelect joined = BindOrThrow(
      "SELECT (SELECT sum(b.Score)) "
      "FROM Items a LEFT JOIN Items b ON b.Id=a.Id",
      catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(joined.query_cores()[0]).aggregate.has_value());

  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT count(*) AS x FROM Items o HAVING ("
                                            "SELECT sum(("
                                            "SELECT x UNION ALL "
                                            "SELECT sum(i.Id) FROM Items i ORDER BY sum(Id) LIMIT 1"
                                            "))"
                                            ")>0"),
                                  catalog)
                  .has_value());
  ExpectBindError(
      "SELECT ("
      "SELECT (SELECT sum(o.Id+(SELECT sum(d.Id)))) FROM Items d"
      ") FROM Items o",
      catalog, BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
}

TEST(Binder, PreservesOuterAggregateClauseAndDiscardedOrderingRules) {
  const auto catalog = TestCatalog();
  const BoundSelect discarded =
      BindOrThrow("SELECT EXISTS(SELECT 1 ORDER BY sum(o.Score)) FROM Items o", catalog);
  const auto& outer = std::get<BoundSelectCore>(discarded.query_cores()[0]);
  ASSERT_TRUE(outer.aggregate.has_value());
  EXPECT_EQ(1U, outer.aggregate->invocations.size());
  EXPECT_TRUE(discarded.query(BoundQueryId{1}).order_by.empty());

  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY sum(1)) FROM Items"), catalog)
          .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT (SELECT 1 ORDER BY sum((SELECT 1,2))) FROM Items"), catalog)
                  .has_value());
  ExpectBindError("SELECT (SELECT 1 ORDER BY sum((1 COLLATE missing)=2)) FROM Items", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT (SELECT 1 ORDER BY sum(missing)) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                            "sum(1) FILTER(WHERE (SELECT 1,2))) FROM Items"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                    "sum(1) FILTER(WHERE (1 COLLATE missing)=2)) FROM Items"),
                          catalog)
          .has_value());
  EXPECT_TRUE(
      BindSelectStatement(ParseTree("SELECT (SELECT 1 ORDER BY "
                                    "group_concat(1 ORDER BY (1 COLLATE missing)=2)) FROM Items"),
                          catalog)
          .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT sum(Id) FROM Items o "
                                            "HAVING (SELECT 1 GROUP BY sum(o.Id))"),
                                  catalog)
                  .has_value());
  {
    constexpr std::string_view sql =
        "SELECT sum(Id) AS x FROM Items o HAVING (SELECT 1 GROUP BY x)";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "aggregate functions are not allowed in the GROUP BY clause");
  }
  {
    constexpr std::string_view sql =
        "SELECT sum(Id) AS x FROM Items o HAVING (SELECT x GROUP BY 1)";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::AggregateMisuse,
                    "aggregate functions are not allowed in the GROUP BY clause");
  }
  ExpectBindError("SELECT Id FROM Items o WHERE (SELECT sum(o.Id))>0", catalog,
                  BindErrorCode::AggregateMisuse, "misuse of aggregate function sum()");
  ExpectBindError("SELECT Id FROM Items o GROUP BY (SELECT sum(o.Id))", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY sum((SELECT 1,2)+o.Id)) FROM Items o", catalog,
                  BindErrorCode::ColumnCountMismatch, "sub-select returns 2 columns - expected 1");
  {
    constexpr std::string_view sql =
        "SELECT (SELECT 1 ORDER BY sum((SELECT 1,2)+o.Id)) FROM Items o";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::ColumnCountMismatch,
                    "sub-select returns 2 columns - expected 1");
  }
  ExpectBindError("SELECT EXISTS(SELECT 1 ORDER BY sum(((1 COLLATE missing)=2)+o.Id)) FROM Items o",
                  catalog, BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  {
    constexpr std::string_view sql =
        "SELECT (SELECT 1 ORDER BY "
        "sum(1) FILTER(WHERE ((1 COLLATE missing)=2)+o.Id)) FROM Items o";
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchCollation,
                    "no such collation sequence: missing");
  }
  const BoundSelect retained_surviving_alias =
      BindOrThrow("SELECT EXISTS(SELECT o.Id AS x ORDER BY sum(x)) FROM Items o", catalog);
  ASSERT_TRUE(
      std::get<BoundSelectCore>(retained_surviving_alias.query_cores()[0]).aggregate.has_value());
  ExpectBindError(
      "SELECT EXISTS("
      "SELECT 1 ORDER BY (SELECT o.Id AS x ORDER BY sum(x))"
      ") FROM Items o",
      catalog, BindErrorCode::UnsupportedFeature,
      "discarded outer aggregate aliases are not supported");
  ExpectBindError(
      "SELECT ("
      "SELECT sum(i.Id+(SELECT sum(o.Id))) AS x FROM Items i "
      "UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      catalog, BindErrorCode::UnsupportedFeature,
      "compound aggregate ordering replay is not supported");
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT EXISTS("
                                            "SELECT 1 FROM Items i "
                                            "ORDER BY sum(EXISTS(SELECT 1 ORDER BY sum(i.Id)))"
                                            ")"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT o.Id,EXISTS("
                            "SELECT 0 UNION ALL SELECT sum(i.Id) FROM Items i ORDER BY sum(Id)"
                            ") FROM Items o ORDER BY o.Id"),
                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT Id AS x FROM Items GROUP BY Id "
                                            "HAVING EXISTS(SELECT 1 ORDER BY sum(x))"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT (SELECT 1 AS y ORDER BY sum(y+o.Id)) FROM Items o"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT Id FROM Items o WHERE (SELECT 1 ORDER BY sum(o.Id))"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(
                  ParseTree("SELECT sum((SELECT 1 ORDER BY sum(o.Id))) FROM Items o"), catalog)
                  .has_value());
  EXPECT_TRUE(BindSelectStatement(ParseTree("SELECT Id FROM Items o "
                                            "WHERE (SELECT 1 ORDER BY (SELECT sum(o.Id)))"),
                                  catalog)
                  .has_value());
  EXPECT_TRUE(
      BindSelectStatement(
          ParseTree("SELECT sum((SELECT 1 ORDER BY (SELECT sum(o.Id)))) FROM Items o"), catalog)
          .has_value());
  const BoundSelect retained_nested =
      BindOrThrow("SELECT (SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o", catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(retained_nested.query_cores()[0]).aggregate.has_value());
  const BoundSelect retained_across_nested_rollback = BindOrThrow(
      "SELECT ("
      "SELECT 1 ORDER BY EXISTS(SELECT 1 ORDER BY sum(o.Id))"
      ") FROM Items o",
      catalog);
  ASSERT_TRUE(std::get<BoundSelectCore>(retained_across_nested_rollback.query_cores()[0])
                  .aggregate.has_value());

  ASSERT_EQ(1U, discarded.query(BoundQueryId{1}).captures.size());
  const auto* context =
      std::get_if<BoundAggregateContextCapture>(&discarded.query(BoundQueryId{1}).captures.front());
  ASSERT_NE(nullptr, context);
  EXPECT_EQ(BoundQueryId{0}, context->query);
}
}  // namespace
}  // namespace modern_sqlite
