#include "tests/unit/binder/bound_select_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace binder_test_support;

TEST(Binder, PublishesNativeOnSourceOrdinalsInTheExistingProperties) {
  static_assert(sizeof(BoundExpressionProperties) == 16);
  static_assert(sizeof(BoundExpression) <= 112);
  const BoundSelect bound =
      BindOrThrow("SELECT a.id FROM Items a LEFT JOIN Items b ON a.id=b.id", TestCatalog());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
  ASSERT_EQ(2U, core.table_sources.size());
  ASSERT_TRUE(core.table_sources[1].on.has_value());
  const BoundExpression& condition = bound.expression(*core.table_sources[1].on);
  const auto& comparison = std::get<BoundComparisonExpression>(condition.payload);
  const std::optional<BoundOnOrigin> owner{BoundOnOrigin{1}};
  EXPECT_EQ(owner, condition.properties.on_origin);
  EXPECT_EQ(owner, bound.expression(comparison.left).properties.on_origin);
  EXPECT_EQ(owner, bound.expression(comparison.right).properties.on_origin);
  EXPECT_FALSE(
      bound.expression(core.result_columns[0].expression).properties.on_origin.has_value());
}

TEST(Binder, KeepsNativeOnOriginsAcrossAliasReplacementAndSyntheticConstructors) {
  const auto catalog = TestCatalog();
  const std::optional<BoundOnOrigin> owner{BoundOnOrigin{1}};
  const BoundSelect aliased = BindOrThrow(
      "SELECT 1 AS yes FROM Items a LEFT JOIN Items b ON abs(a.id) OR (0 OR yes)", catalog);
  const auto& core = std::get<BoundSelectCore>(aliased.query_cores()[0]);
  const auto& outer =
      std::get<BoundBinaryExpression>(aliased.expression(*core.table_sources[1].on).payload);
  const auto& inner = std::get<BoundBinaryExpression>(aliased.expression(outer.right).payload);
  EXPECT_EQ(owner, aliased.expression(outer.left).properties.on_origin);
  EXPECT_EQ(owner, aliased.expression(outer.right).properties.on_origin);
  EXPECT_EQ(owner, aliased.expression(inner.left).properties.on_origin);
  EXPECT_FALSE(aliased.expression(inner.right).properties.on_origin.has_value());
  EXPECT_EQ(BoundTruthHint::AlwaysTrue, aliased.expression(inner.right).properties.truth_hint);
  for (const std::string_view predicate : {"yes", "+yes", "likely(yes)"}) {
    const BoundSelect bound = BindOrThrow(
        "SELECT 1 AS yes FROM Items a LEFT JOIN Items b ON " + std::string{predicate}, catalog);
    const auto& select = std::get<BoundSelectCore>(bound.query_cores()[0]);
    EXPECT_EQ(predicate == "yes" ? std::nullopt : owner,
              bound.expression(*select.table_sources[1].on).properties.on_origin);
  }
  for (const std::string_view predicate :
       {"0 AND missing_name", "FALSE", "a.id IN (1)", "abs(a.id) IN ()", "1 IS NULL"}) {
    SCOPED_TRACE(predicate);
    const BoundSelect bound = BindOrThrow(
        "SELECT a.id FROM Items a LEFT JOIN Items b ON " + std::string{predicate}, catalog);
    const auto& select = std::get<BoundSelectCore>(bound.query_cores()[0]);
    EXPECT_EQ(owner, bound.expression(*select.table_sources[1].on).properties.on_origin);
  }
}

TEST(Binder, SeparatesGeneratedUsingOriginsFromChildQueryAndOutputValues) {
  const auto catalog = TestCatalog();
  const BoundSelect using_columns =
      BindOrThrow("SELECT * FROM Items a FULL JOIN Items b USING(id,Name)", catalog);
  const auto& core = std::get<BoundSelectCore>(using_columns.query_cores()[0]);
  const BoundExpression& root = using_columns.expression(*core.table_sources[1].on);
  EXPECT_FALSE(root.properties.on_origin.has_value());
  const auto& conjunction = std::get<BoundBinaryExpression>(root.payload);
  for (const auto id : {conjunction.left, conjunction.right}) {
    const BoundExpression& equality = using_columns.expression(id);
    EXPECT_EQ(std::optional{BoundOnOrigin{1}}, equality.properties.on_origin);
    const auto& comparison = std::get<BoundComparisonExpression>(equality.payload);
    EXPECT_FALSE(using_columns.expression(comparison.left).properties.on_origin.has_value());
    EXPECT_FALSE(using_columns.expression(comparison.right).properties.on_origin.has_value());
  }
  const BoundSelect nested = BindOrThrow(
      "SELECT 1 FROM Items a JOIN Items b ON a.id=b.id LEFT JOIN Items c "
      "ON (SELECT x.id FROM Items x FULL JOIN Items y USING(id) LIMIT 1)",
      catalog);
  const auto& parent = std::get<BoundSelectCore>(nested.query_cores()[0]);
  const BoundExpression& query = nested.expression(*parent.table_sources[2].on);
  EXPECT_EQ(std::optional{BoundOnOrigin{2}}, query.properties.on_origin);
  const auto& subquery = std::get<BoundSubqueryExpression>(query.payload);
  const auto& child =
      std::get<BoundSelectCore>(nested.query_cores()[nested.query(subquery.query).core_begin]);
  EXPECT_EQ(std::optional{BoundOnOrigin{1}},
            nested.expression(*child.table_sources[1].on).properties.on_origin);
  EXPECT_FALSE(
      nested.expression(child.result_columns[0].expression).properties.on_origin.has_value());
}

TEST(Binder, RestoresNativeOnOriginsForJoinKindsAndFreshQueryInstances) {
  const auto catalog = TestCatalog();
  for (const std::string_view join :
       {"JOIN", "INNER JOIN", "CROSS JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    const BoundSelect bound =
        BindOrThrow("SELECT a.id FROM Items a " + std::string{join} + " Items b ON ?1", catalog);
    const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
    ASSERT_TRUE(core.table_sources[1].on.has_value());
    EXPECT_EQ(std::optional{BoundOnOrigin{1}},
              bound.expression(*core.table_sources[1].on).properties.on_origin);
  }
  const BoundSelect copied =
      BindOrThrow("SELECT (SELECT 1) AS yes FROM Items a LEFT JOIN Items b ON yes", catalog);
  EXPECT_EQ(3U, copied.query_count());
  EXPECT_TRUE(std::ranges::all_of(copied.expressions(), [](const BoundExpression& expression) {
    return !expression.properties.on_origin.has_value();
  }));
}

TEST(Binder, ClearsParentOnOriginBeforeExpandingChildQueryWildcards) {
  const auto catalog = TestCatalog();
  for (const std::string_view projection : {"*", "x.*"}) {
    SCOPED_TRACE(projection);
    const BoundSelect bound =
        BindOrThrow("SELECT 1 FROM Items a LEFT JOIN Items b ON EXISTS(SELECT " +
                        std::string{projection} + " FROM Items x)",
                    catalog);
    const auto& parent = std::get<BoundSelectCore>(bound.query_cores()[0]);
    const BoundExpression& expression = bound.expression(*parent.table_sources[1].on);
    EXPECT_EQ(std::optional{BoundOnOrigin{1}}, expression.properties.on_origin);
    const auto& query = std::get<BoundSubqueryExpression>(expression.payload);
    const auto& child =
        std::get<BoundSelectCore>(bound.query_cores()[bound.query(query.query).core_begin]);
    ASSERT_EQ(1U, child.table_sources.size());
    ASSERT_FALSE(child.result_columns.empty());
    for (const BoundResultColumn& column : child.result_columns) {
      EXPECT_FALSE(bound.expression(column.expression).properties.on_origin.has_value());
    }
  }
}

TEST(Binder, BoundsNativeOnOrdinalsByDeclaredCorePosition) {
  std::string sql = "SELECT s0.id FROM Items s0";
  for (std::size_t index = 1; index < 64U; ++index) {
    sql += " LEFT JOIN Items s" + std::to_string(index) + " ON 1";
  }
  const BoundSelect bound = BindOrThrow(sql, TestCatalog());
  const auto& core = std::get<BoundSelectCore>(bound.query_cores()[0]);
  ASSERT_EQ(64U, core.table_sources.size());
  for (std::size_t index = 1; index < core.table_sources.size(); ++index) {
    const auto id = *core.table_sources[index].on;
    EXPECT_EQ(std::optional{BoundOnOrigin{static_cast<std::uint8_t>(index)}},
              bound.expression(id).properties.on_origin);
  }
}

TEST(Binder, RetainsTheWhereIdentityBeforeHavingTransfer) {
  const auto catalog = TestCatalog();
  const BoundSelect transferred = BindOrThrow(
      "SELECT a.id,count(*) FROM Items a LEFT JOIN Items b ON a.id=b.id "
      "WHERE a.id>0 GROUP BY a.id HAVING a.id<5",
      catalog);
  const auto& core = std::get<BoundSelectCore>(transferred.query_cores()[0]);
  ASSERT_TRUE(core.pre_having_where.has_value());
  ASSERT_TRUE(core.where.has_value());
  EXPECT_NE(core.pre_having_where, core.where);
  const auto& appended =
      std::get<BoundBinaryExpression>(transferred.expression(*core.where).payload);
  EXPECT_EQ(*core.pre_having_where, appended.left);
  const BoundSelect only_having = BindOrThrow(
      "SELECT a.id,count(*) FROM Items a LEFT JOIN Items b ON a.id=b.id "
      "GROUP BY a.id HAVING a.id IS NOT NULL",
      catalog);
  const auto& having_core = std::get<BoundSelectCore>(only_having.query_cores()[0]);
  EXPECT_FALSE(having_core.pre_having_where.has_value());
  EXPECT_TRUE(having_core.where.has_value());
  const BoundSelect ordinary = BindOrThrow("SELECT id FROM Items WHERE id>0", catalog);
  const auto& ordinary_core = std::get<BoundSelectCore>(ordinary.query_cores()[0]);
  EXPECT_EQ(ordinary_core.where, ordinary_core.pre_having_where);
}

TEST(Binder, KeepsPreHavingWhereIdentitiesInMovedCompoundQueryOwners) {
  BoundSelect original = BindOrThrow(
      "SELECT id,count(*) FROM Items WHERE id>0 GROUP BY id HAVING id<5 "
      "UNION ALL SELECT id,count(*) FROM Items WHERE id>1 GROUP BY id",
      TestCatalog());
  BoundSelect moved = std::move(original);
  ASSERT_EQ(2U, moved.query_cores().size());
  const auto& left = std::get<BoundSelectCore>(moved.query_cores()[0]);
  const auto& right = std::get<BoundSelectCore>(moved.query_cores()[1]);
  ASSERT_TRUE(left.pre_having_where.has_value());
  ASSERT_TRUE(right.pre_having_where.has_value());
  EXPECT_NE(left.where, left.pre_having_where);
  EXPECT_EQ(right.where, right.pre_having_where);
  EXPECT_NE(left.pre_having_where, right.pre_having_where);
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      moved.expression(*left.pre_having_where).payload));
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      moved.expression(*right.pre_having_where).payload));
}

TEST(Binder, PublishesNativeFunctionConstructionFlags) {
  const auto catalog = TestCatalog();
  BoundSelect select = BindOrThrow(
      "SELECT abs(1),+abs(1),abs(1)+2,abs(1) COLLATE BINARY,"
      "(abs(1) COLLATE BINARY)+2,coalesce(1,2),iif(1,2,3),likely(1)",
      catalog);
  const std::array expected{true, true, true, false, false, true, true, true};
  const BoundSelect moved = std::move(select);
  ASSERT_EQ(expected.size(), moved.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(expected[index], ResultExpression(moved, index).properties.has_function_flag);
  }
}

TEST(Binder, RetainsFunctionConstructionFlagsAcrossAliasParents) {
  struct Case {
    std::string_view predicate;
    bool has_function;
  };
  const std::array cases{
      Case{.predicate = "f", .has_function = true},
      Case{.predicate = "(f)", .has_function = true},
      Case{.predicate = "+f", .has_function = false},
      Case{.predicate = "f+0", .has_function = false},
      Case{.predicate = "f COLLATE BINARY", .has_function = false},
      Case{.predicate = "likely(f)", .has_function = true},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.predicate);
    const BoundSelect bound =
        BindOrThrow("SELECT abs(1) AS f FROM Items WHERE " + std::string{test.predicate}, catalog);
    EXPECT_TRUE(ResultExpression(bound, 0).properties.has_function_flag);
    const auto predicate = RequiredOptional(bound.where_expression());
    EXPECT_EQ(test.has_function, bound.expression(predicate).properties.has_function_flag);
    EXPECT_TRUE(std::ranges::any_of(bound.expressions(), [](const BoundExpression& expression) {
      return std::holds_alternative<BoundAliasReferenceExpression>(expression.payload) &&
             expression.properties.has_function_flag;
    }));
  }
}

TEST(Binder, PreservesFunctionFlagsAcrossQueriesAndNormalizedExpressions) {
  const BoundSelect bound = BindOrThrow(
      "SELECT (SELECT abs(1)),abs((SELECT 1)),0 AND abs(1),"
      "(abs(1) COLLATE BINARY) IN (),abs(1) IN (),"
      "abs(1) IN (1),1 IN (1,abs(1),2),(SELECT 1 LIMIT abs(1))",
      TestCatalog());
  const std::array expected{false, true, true, false, true, true, true, false};
  ASSERT_EQ(expected.size(), bound.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(expected[index], ResultExpression(bound, index).properties.has_function_flag);
  }
  const auto& empty = std::get<BoundBinaryExpression>(ResultExpression(bound, 4).payload);
  EXPECT_FALSE(bound.expression(empty.left).properties.has_function_flag);
  EXPECT_TRUE(bound.expression(empty.right).properties.has_function_flag);
  const auto& equality = std::get<BoundComparisonExpression>(ResultExpression(bound, 5).payload);
  EXPECT_TRUE(bound.expression(equality.left).properties.has_function_flag);
  EXPECT_FALSE(bound.expression(equality.right).properties.has_function_flag);
  const auto& query = std::get<BoundSubqueryExpression>(ResultExpression(bound, 7).payload);
  const auto& limit = RequiredOptional(bound.query(query.query).limit);
  EXPECT_TRUE(bound.expression(limit.limit).properties.has_function_flag);
}

TEST(Binder, DistinguishesConstructedAndNameReplacementCoalesceFlags) {
  const auto catalog = TestCatalog();
  const BoundSelect named =
      BindOrThrow("SELECT id,* FROM Items a FULL JOIN Items b USING(id)", catalog);
  bool found_name_replacement = false;
  for (const auto& expression : named.expressions()) {
    if (std::holds_alternative<BoundCoalesceExpression>(expression.payload)) {
      found_name_replacement = true;
      EXPECT_FALSE(expression.properties.has_function_flag);
    }
  }
  EXPECT_TRUE(found_name_replacement);
  for (const auto& column : named.result_columns()) {
    EXPECT_FALSE(named.expression(column.expression).properties.has_function_flag);
  }

  const BoundSelect constructed = BindOrThrow(
      "SELECT id FROM Items a FULL JOIN Items b USING(id) RIGHT JOIN Items c USING(id)", catalog);
  EXPECT_TRUE(std::ranges::any_of(constructed.expressions(), [](const BoundExpression& expression) {
    return std::holds_alternative<BoundCoalesceExpression>(expression.payload) &&
           expression.properties.has_function_flag;
  }));
  const auto& core = std::get<BoundSelectCore>(constructed.query_cores()[0]);
  ASSERT_EQ(3U, core.table_sources.size());
  const auto condition = RequiredOptional(core.table_sources[2].on);
  EXPECT_TRUE(constructed.expression(condition).properties.has_function_flag);
  EXPECT_FALSE(ResultExpression(constructed, 0).properties.has_function_flag);
}

TEST(Binder, PublishesNativeQueryFlagsWithoutReplacingSemanticContainment) {
  const auto catalog = TestCatalog();
  BoundSelect select = BindOrThrow(
      "SELECT (SELECT 1),+(SELECT 1),((SELECT 1) COLLATE BINARY),"
      "abs((SELECT 1)),coalesce((SELECT 1),2),iif(1,(SELECT 1),2),"
      "EXISTS(SELECT 1),0 AND (SELECT 1),(SELECT 1) IN (),"
      "(SELECT 1) IN (1)",
      catalog);
  const std::array flags{true, true, false, true, true, true, true, false, false, true};
  const std::array semantic{true, true, true, true, true, true, true, false, false, true};
  BoundSelect moved = std::move(select);
  ASSERT_EQ(flags.size(), moved.result_columns().size());
  for (std::size_t index = 0; index < flags.size(); ++index) {
    SCOPED_TRACE(index);
    const auto id = moved.result_columns()[index].expression;
    EXPECT_EQ(flags[index], moved.expression(id).properties.has_subquery_flag);
    EXPECT_EQ(semantic[index],
              BoundExpressionContainsQuery(moved.expressions(), id, moved.aggregate_invocations()));
  }
}

TEST(Binder, InspectsDeepMutationGuardQueriesOnTheDefaultStack) {
  const auto catalog = TestCatalog();
  for (const bool query : {false, true}) {
    SCOPED_TRACE(query);
    const std::string predicate =
        DeepInspectionExpression(query ? "Id+((SELECT ?1) COLLATE BINARY)" : "Id");
    const BoundStatement statement =
        BindStatementOrThrow("DELETE FROM Items WHERE " + predicate, catalog);
    const auto& deletion = std::get<BoundDelete>(statement);
    ASSERT_TRUE(deletion.where_expression().has_value());
    ASSERT_TRUE(deletion.target().indexes.empty());
    EXPECT_FALSE(
        deletion.expressions()[deletion.where_expression()->value()].properties.has_subquery_flag);
    EXPECT_EQ(query,
              BoundExpressionContainsQuery(deletion.expressions(), *deletion.where_expression()));
  }
}

TEST(Binder, InspectsAggregateQueryArgumentsBeforeFilterAndOrdering) {
  const BoundSelect bound = BindOrThrow(
      "SELECT group_concat(id ORDER BY (SELECT 2)) FILTER (WHERE (SELECT 1)) FROM Items",
      TestCatalog());
  ASSERT_EQ(1U, bound.aggregate_invocations().size());
  const auto root = bound.result_columns().front().expression;
  const auto& original = bound.aggregate_invocations().front();
  ASSERT_TRUE(original.filter.has_value());
  ASSERT_EQ(1U, original.order_by.size());
  const auto ordinary = original.arguments.front();
  const auto query = *original.filter;
  const BoundExpressionId unreachable{std::numeric_limits<std::uint32_t>::max()};
  std::array invocations{original};
  invocations[0].arguments = {query};
  invocations[0].filter = unreachable;
  invocations[0].order_by[0].expression = unreachable;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].arguments = {ordinary};
  invocations[0].filter = query;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].filter = ordinary;
  invocations[0].order_by[0].expression = query;
  EXPECT_TRUE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
  invocations[0].order_by[0].expression = ordinary;
  EXPECT_FALSE(BoundExpressionContainsQuery(bound.expressions(), root, invocations));
}

TEST(Binder, PreservesConstructionQueryFlagsAcrossAliasCopiesAndLateFunctionModifiers) {
  const auto catalog = TestCatalog();
  for (const std::string_view predicate : {"q OR id", "+q OR id", "likely(q) OR id", "(q+0) OR id",
                                           "(q COLLATE BINARY) OR id", "q=NULL", "NULL=q"}) {
    SCOPED_TRACE(predicate);
    const BoundSelect select =
        BindOrThrow("SELECT (SELECT 1) AS q FROM Items WHERE " + std::string{predicate}, catalog);
    const auto id = RequiredOptional(select.where_expression());
    EXPECT_FALSE(select.expression(id).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
    ASSERT_EQ(3U, select.query_count());
    EXPECT_TRUE(std::ranges::any_of(select.expressions(), [](const BoundExpression& expression) {
      return std::holds_alternative<BoundAliasReferenceExpression>(expression.payload) &&
             expression.properties.has_subquery_flag;
    }));
  }
  for (const std::string_view sql : {
           "SELECT sum(id ORDER BY (SELECT 1)) FROM Items",
           "SELECT sum(id) FILTER (WHERE (SELECT 1)) FROM Items",
           "SELECT sum(id ORDER BY (SELECT 1)) FILTER (WHERE (SELECT 1)) FROM Items",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect select = BindOrThrow(sql, catalog);
    const auto id = select.result_columns()[0].expression;
    EXPECT_FALSE(select.expression(id).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
  }
  const BoundSelect arguments =
      BindOrThrow("SELECT sum((SELECT 1) ORDER BY id) FROM Items", catalog);
  EXPECT_TRUE(ResultExpression(arguments, 0).properties.has_subquery_flag);
  const BoundSelect ordered =
      BindOrThrow("SELECT (SELECT 1) AS q ORDER BY q COLLATE BINARY", catalog);
  ASSERT_EQ(1U, ordered.order_by().size());
  EXPECT_FALSE(ordered.expression(ordered.order_by()[0].expression).properties.has_subquery_flag);
}

TEST(Binder, RestoresConstructionQueryFlagsForGeneratedJoinsAndEarlyValues) {
  const auto catalog = TestCatalog();
  const BoundSelect joined =
      BindOrThrow("SELECT (SELECT id FROM Items a FULL JOIN Items b USING(id) LIMIT 1)", catalog);
  EXPECT_TRUE(ResultExpression(joined, 0).properties.has_subquery_flag);
  for (const BoundExpression& expression : joined.expressions()) {
    if (!std::holds_alternative<BoundSubqueryExpression>(expression.payload)) {
      EXPECT_FALSE(expression.properties.has_subquery_flag);
    }
  }
  const BoundSelect values = BindOrThrow("VALUES((SELECT 1)),(2)", catalog);
  const auto& rows = std::get<BoundValuesCore>(values.query_cores()[0]).rows;
  ASSERT_EQ(2U, rows.size());
  EXPECT_TRUE(values.expression(rows[0][0]).properties.has_subquery_flag);
  EXPECT_FALSE(values.expression(rows[1][0]).properties.has_subquery_flag);
}

TEST(Binder, DerivesSyntheticConstructionQueryFlagsFromTheirOwnInputs) {
  const BoundSelect select = BindOrThrow(
      "SELECT (SELECT 1) IN (NULL),abs((SELECT 1)) IN (),"
      "(SELECT 1 LIMIT (SELECT 2))",
      TestCatalog());
  const auto& comparison = std::get<BoundComparisonExpression>(ResultExpression(select, 0).payload);
  EXPECT_TRUE(ResultExpression(select, 0).properties.has_subquery_flag);
  EXPECT_TRUE(select.expression(comparison.left).properties.has_subquery_flag);
  EXPECT_FALSE(select.expression(comparison.right).properties.has_subquery_flag);
  const auto& empty = std::get<BoundBinaryExpression>(ResultExpression(select, 1).payload);
  EXPECT_TRUE(ResultExpression(select, 1).properties.has_subquery_flag);
  EXPECT_FALSE(select.expression(empty.left).properties.has_subquery_flag);
  EXPECT_TRUE(select.expression(empty.right).properties.has_subquery_flag);
  const auto& scalar = std::get<BoundSubqueryExpression>(ResultExpression(select, 2).payload);
  const auto& limit = RequiredOptional(select.query(scalar.query).limit);
  EXPECT_TRUE(select.expression(limit.limit).properties.has_subquery_flag);
}

TEST(Binder, PreservesHavingShapeAndOriginalFlagsAcrossAliasResolution) {
  const auto catalog = TestCatalog();
  for (const bool alias : {false, true}) {
    const std::string projection = alias ? "id,(SELECT 1) AS q" : "id";
    const std::string operand = alias ? "q" : "(SELECT 1)";
    const BoundSelect select =
        BindOrThrow("SELECT " + projection + " FROM Items GROUP BY id HAVING " + operand +
                        " AND count() AND count()=0",
                    catalog);
    const auto& core = std::get<BoundSelectCore>(select.query_cores()[0]);
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_TRUE(core.aggregate->having.has_value());
    const auto id = *core.aggregate->having;
    EXPECT_EQ(!alias, select.expression(id).properties.has_subquery_flag);
    const auto& binary = std::get<BoundBinaryExpression>(select.expression(id).payload);
    EXPECT_EQ(!alias, select.expression(binary.left).properties.has_subquery_flag);
    EXPECT_TRUE(
        BoundExpressionContainsQuery(select.expressions(), id, select.aggregate_invocations()));
  }
  const BoundSelect right = BindOrThrow(
      "SELECT id FROM Items GROUP BY id HAVING (SELECT 1) AND (count() AND count()=0)", catalog);
  const auto& right_core = std::get<BoundSelectCore>(right.query_cores()[0]);
  const auto& right_root =
      std::get<BoundBinaryExpression>(right.expression(*right_core.aggregate->having).payload);
  EXPECT_TRUE(
      std::holds_alternative<BoundBinaryExpression>(right.expression(right_root.right).payload));
  const BoundSelect moved = BindOrThrow(
      "SELECT id FROM Items GROUP BY id HAVING id>0 AND (SELECT 1) AND count() AND count()=0",
      catalog);
  const auto& moved_core = std::get<BoundSelectCore>(moved.query_cores()[0]);
  ASSERT_TRUE(moved_core.where.has_value());
  ASSERT_TRUE(moved_core.aggregate->having.has_value());
  EXPECT_TRUE(moved.expression(*moved_core.aggregate->having).properties.has_subquery_flag);
}

TEST(Binder, PublishesExpressionMetadataAndTruthTestTransparency) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect metadata =
      BindOrThrow("SELECT Name, (Name), Name COLLATE BINARY, +Name, Name||'' FROM Items", catalog);

  EXPECT_EQ(std::optional<std::string>{"TEXT"}, metadata.result_columns()[0].declared_type);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, metadata.result_columns()[1].declared_type);
  EXPECT_FALSE(metadata.result_columns()[2].declared_type.has_value());
  EXPECT_FALSE(metadata.result_columns()[3].declared_type.has_value());
  EXPECT_FALSE(metadata.result_columns()[4].declared_type.has_value());
  EXPECT_EQ("Name COLLATE BINARY", metadata.result_columns()[2].name);
  EXPECT_EQ("+Name", metadata.result_columns()[3].name);
  EXPECT_EQ("Name||''", metadata.result_columns()[4].name);
  EXPECT_EQ(TypeAffinity::Text, metadata.result_columns()[2].affinity);
  EXPECT_EQ(TypeAffinity::None, metadata.result_columns()[3].affinity);

  const BoundSelect truth = BindOrThrow(
      "SELECT 0.5 IS TRUE, 0.5 IS (FALSE), "
      "0.5 IS TRUE COLLATE missing, 0.5 IS likely(TRUE), "
      "0.5 IS likelihood(TRUE,0.5), 0.5 IS NOT FALSE",
      catalog);
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 0).payload));
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 1).payload));
  EXPECT_TRUE(std::holds_alternative<BoundTruthTestExpression>(ResultExpression(truth, 2).payload));
  EXPECT_TRUE(
      std::holds_alternative<BoundComparisonExpression>(ResultExpression(truth, 3).payload));
  EXPECT_TRUE(
      std::holds_alternative<BoundComparisonExpression>(ResultExpression(truth, 4).payload));
  const auto& negated = std::get<BoundTruthTestExpression>(ResultExpression(truth, 5).payload);
  EXPECT_EQ(BoundTruthValue::False, negated.expected);
  EXPECT_TRUE(negated.negated);
  ASSERT_TRUE(ResultExpression(truth, 2).properties.collation.has_value());
  EXPECT_EQ(
      "missing",
      CollationName(truth, RequiredOptional(ResultExpression(truth, 2).properties.collation)));
}

TEST(Binder, PublishesOnlyPinnedSqliteScalarTruthHints) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT TRUE, FALSE, 0, 1, (0), 0x10, 0x7fffffff, "
      "0x80000000, 0x8000000000000000, 0xffffffffffffffff, "
      "-1, +1, 2147483648, 1_0, 0.0, NULL, "
      "1 IS NULL, 1 IS NOT NULL, +1 IS NULL, "
      "1 COLLATE BINARY",
      catalog);

  const std::array<BoundTruthHint, 20> expected{
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysFalse,
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysTrue,
      BoundTruthHint::AlwaysTrue,  BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::None,        BoundTruthHint::None,
      BoundTruthHint::None,        BoundTruthHint::AlwaysFalse, BoundTruthHint::AlwaysTrue,
      BoundTruthHint::AlwaysFalse, BoundTruthHint::None,
  };
  ASSERT_EQ(expected.size(), select.result_columns().size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(expected[index], ResultExpression(select, index).properties.truth_hint) << index;
  }

  const BoundSelect alias = BindOrThrow("SELECT 0 AS never WHERE never", catalog);
  ASSERT_TRUE(alias.where_expression().has_value());
  EXPECT_EQ(BoundTruthHint::AlwaysFalse,
            alias.expression(RequiredOptional(alias.where_expression())).properties.truth_hint);
}

TEST(Binder, ResolvesNormalizedIntegerClauseOrdinals) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view expression : {
           "1 IS NOT NULL",
           "1.5 IS NOT NULL",
           "'x' IS NOT NULL",
           "x'CAFE' IS NOT NULL",
           "(+1) IS NOT NULL",
           "+(1 IS NOT NULL)",
           "- - (1 IS NOT NULL)",
           "(1 IS NOT NULL) COLLATE BINARY",
       }) {
    SCOPED_TRACE(expression);
    for (const std::string_view prefix : {
             "SELECT Name FROM Items ORDER BY ",
             "SELECT 3 UNION ALL SELECT 2 ORDER BY ",
             "VALUES(3),(1) UNION ALL SELECT 2 ORDER BY ",
         }) {
      SCOPED_TRACE(prefix);
      const BoundSelect select =
          BindOrThrow(std::string{prefix} + std::string{expression}, catalog);
      ASSERT_EQ(1U, select.order_by().size());
      EXPECT_EQ(std::optional<std::size_t>{0}, select.order_by().front().result_column);
    }
    const BoundSelect grouped =
        BindOrThrow("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog);
    const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(1U, core.aggregate->group_by.size());
    EXPECT_EQ(std::optional<std::size_t>{0}, core.aggregate->group_by.front().result_column);
    EXPECT_TRUE(core.aggregate->group_by.front().ordinal_reference);
  }

  const BoundSelect copied = BindOrThrow(
      "SELECT (SELECT o.Name) AS x FROM Items o ORDER BY (1 IS NOT NULL) COLLATE BINARY", catalog);
  ASSERT_EQ(1U, copied.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, copied.order_by().front().result_column);
  EXPECT_EQ("BINARY", CollationName(copied, copied.order_by().front().collation));
  EXPECT_TRUE(
      copied.expression(copied.order_by().front().expression).properties.has_explicit_collation);
}

TEST(Binder, PreservesNormalizedOrdinalBoundariesAndRangePriority) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view expression : {
           "TRUE",
           "7 NOT IN ()",
           "1+0",
           "2147483648",
           "NULL IS NULL",
           "+((1 IS NOT NULL) COLLATE BINARY)",
       }) {
    SCOPED_TRACE(expression);
    const BoundSelect ordered =
        BindOrThrow("SELECT Name FROM Items ORDER BY " + std::string{expression}, catalog);
    ASSERT_EQ(1U, ordered.order_by().size());
    EXPECT_FALSE(ordered.order_by().front().result_column.has_value());
    const BoundSelect grouped =
        BindOrThrow("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog);
    const auto& core = std::get<BoundSelectCore>(grouped.query_cores().front());
    ASSERT_TRUE(core.aggregate.has_value());
    ASSERT_EQ(1U, core.aggregate->group_by.size());
    EXPECT_FALSE(core.aggregate->group_by.front().ordinal_reference);
  }
  for (const std::string_view expression : {
           "1 IS NULL",
           "'x' IS NULL",
           "-(1 IS NOT NULL)",
           "0 AND missing",
           "(7 IN ()) AND 999",
           "(0 AND missing) COLLATE missing_collation",
       }) {
    SCOPED_TRACE(expression);
    ExpectBindError("SELECT Name FROM Items ORDER BY " + std::string{expression}, catalog,
                    BindErrorCode::OrderByTermOutOfRange,
                    "1 ORDER BY term out of range - should be between 1 and 1");
    ExpectBindError("SELECT Name,count(*) FROM Items GROUP BY " + std::string{expression}, catalog,
                    BindErrorCode::GroupByTermOutOfRange,
                    "1 GROUP BY term out of range - should be between 1 and 2");
  }
  ExpectBindError("SELECT count(*) FROM Items GROUP BY 1 IS NOT NULL", catalog,
                  BindErrorCode::AggregateMisuse,
                  "aggregate functions are not allowed in the GROUP BY clause");
  ExpectBindError("SELECT 3 UNION ALL SELECT 2 ORDER BY missing_first,0 AND missing", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "2 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT 3 UNION ALL SELECT 2 ORDER BY 1 IS NOT NULL,missing_later", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "2 ORDER BY term does not match any column in the result set");
}

TEST(Binder, ResolvesOrderByAliasesOrdinalsExpressionsAndMetadata) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect select = BindOrThrow(
      "SELECT Name AS x,Score AS x,Name FROM Items "
      "ORDER BY x DESC NULLS FIRST,2 COLLATE nocase,Name,+1,2147483648",
      catalog);
  ASSERT_EQ(5U, select.order_by().size());

  const BoundOrderingTerm& alias = select.order_by()[0];
  EXPECT_EQ(0U, alias.result_column);
  EXPECT_EQ(SortOrder::Descending, alias.order);
  EXPECT_EQ(BoundNullPlacement::First, alias.null_placement);
  EXPECT_EQ("NOCASE", CollationName(select, alias.collation));
  const auto& alias_expression =
      std::get<BoundAliasReferenceExpression>(select.expression(alias.expression).payload);
  EXPECT_EQ(select.result_columns()[0].expression, alias_expression.target);

  const BoundOrderingTerm& ordinal = select.order_by()[1];
  EXPECT_EQ(1U, ordinal.result_column);
  EXPECT_EQ(SortOrder::Ascending, ordinal.order);
  EXPECT_EQ(BoundNullPlacement::First, ordinal.null_placement);
  EXPECT_EQ("NOCASE", CollationName(select, ordinal.collation));
  EXPECT_TRUE(select.expression(ordinal.expression).properties.has_explicit_collation);

  const BoundOrderingTerm& identical = select.order_by()[2];
  EXPECT_EQ(2U, identical.result_column);
  EXPECT_EQ("NOCASE", CollationName(select, identical.collation));

  const BoundOrderingTerm& unary = select.order_by()[3];
  EXPECT_EQ(0U, unary.result_column);

  const BoundOrderingTerm& large = select.order_by()[4];
  EXPECT_FALSE(large.result_column.has_value());
  EXPECT_EQ(BoundExpressionKind::Literal,
            BoundExpressionKindOf(select.expression(large.expression)));

  ExpectBindError("SELECT Name FROM Items ORDER BY 0", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT Name FROM Items ORDER BY -1", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");
  ExpectBindError("SELECT Name FROM Items ORDER BY 2", catalog,
                  BindErrorCode::OrderByTermOutOfRange,
                  "1 ORDER BY term out of range - should be between 1 and 1");

  const BoundSelect quoted =
      BindOrThrow("SELECT Score AS x,Name AS y FROM Items ORDER BY \"x\"", catalog);
  ASSERT_EQ(1U, quoted.order_by().size());
  EXPECT_EQ(0U, quoted.order_by()[0].result_column);

  const BoundSelect distinct_calls = BindOrThrow(
      "SELECT ifnull(Name,'x'),coalesce(Name,'x') FROM Items "
      "ORDER BY ifnull(Name,'x')",
      catalog);
  ASSERT_EQ(1U, distinct_calls.order_by().size());
  EXPECT_EQ(0U, distinct_calls.order_by()[0].result_column);

  const BoundSelect anonymous = BindOrThrow("SELECT ?,? FROM Items ORDER BY ?", catalog);
  EXPECT_FALSE(anonymous.order_by()[0].result_column.has_value());

  const BoundSelect wildcard = BindOrThrow("SELECT * FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(1U, wildcard.order_by()[0].result_column);
  const BoundSelect explicit_then_wildcard =
      BindOrThrow("SELECT Name,* FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(2U, explicit_then_wildcard.order_by()[0].result_column);

  const BoundSelect signed_ordinals =
      BindOrThrow("SELECT Name,Score FROM Items ORDER BY ++2,-2147483648", catalog);
  EXPECT_EQ(1U, signed_ordinals.order_by()[0].result_column);
  EXPECT_FALSE(signed_ordinals.order_by()[1].result_column.has_value());
  const BoundSelect collated_unary =
      BindOrThrow("SELECT Name,Score FROM Items ORDER BY +(2 COLLATE nocase)", catalog);
  EXPECT_FALSE(collated_unary.order_by()[0].result_column.has_value());

  const BoundSelect normalized =
      BindOrThrow("SELECT abs(Score)+01,Name FROM Items ORDER BY abs(Score)+1", catalog);
  EXPECT_EQ(0U, normalized.order_by()[0].result_column);
  const BoundSelect qualified = BindOrThrow("SELECT Name FROM Items ORDER BY Items.Name", catalog);
  EXPECT_EQ(0U, qualified.order_by()[0].result_column);
  const BoundSelect dqs = BindOrThrow("SELECT \"Name\" FROM Items ORDER BY Name", catalog);
  EXPECT_EQ(0U, dqs.order_by()[0].result_column);
  const BoundSelect dqs_text = BindOrThrow("SELECT 'missing' ORDER BY \"missing\"", catalog);
  EXPECT_EQ(0U, dqs_text.order_by()[0].result_column);

  const BoundSelect real_spelling = BindOrThrow(
      "SELECT abs(Score)+1.0,abs(Score)+1e0 FROM Items ORDER BY abs(Score)+1.0", catalog);
  EXPECT_EQ(0U, real_spelling.order_by()[0].result_column);
  const BoundSelect large_integer_spelling = BindOrThrow(
      "SELECT abs(Score)+2147483648,abs(Score)+02147483648 FROM Items "
      "ORDER BY abs(Score)+2147483648",
      catalog);
  EXPECT_EQ(0U, large_integer_spelling.order_by()[0].result_column);

  ExpectBindError("SELECT Name FROM Items ORDER BY Name COLLATE missing", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
}

TEST(Binder, BindsValuesAndCompoundQueryCores) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect bound = BindOrThrow(
      "VALUES(?1,?2 IS NULL),(?3,?4) "
      "UNION SELECT ?5 AS right_name,?6 COLLATE nocase "
      "ORDER BY right_name COLLATE binary DESC NULLS FIRST LIMIT ?7 OFFSET ?8",
      catalog);

  EXPECT_EQ(8U, bound.parameters().size());
  ASSERT_EQ(2U, bound.query_cores().size());
  ASSERT_EQ(1U, bound.compound_operators().size());
  EXPECT_EQ(CompoundOperator::Union, bound.compound_operators()[0]);

  const auto& values = std::get<BoundValuesCore>(bound.query_cores()[0]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.schedule);
  ASSERT_EQ(2U, values.rows.size());
  ASSERT_EQ(2U, values.result_columns.size());
  EXPECT_EQ("column1", values.result_columns[0].name);
  EXPECT_EQ("column2", values.result_columns[1].name);

  const auto& right = std::get<BoundSelectCore>(bound.query_cores()[1]);
  EXPECT_EQ(SelectQuantifier::Default, right.quantifier);
  EXPECT_EQ(0U, right.source_column_count);
  ASSERT_EQ(2U, right.result_columns.size());
  EXPECT_EQ("right_name", right.result_columns[0].name);

  ASSERT_EQ(2U, bound.compound_collations().size());
  EXPECT_EQ("BINARY", bound.collations()[bound.compound_collations()[0].value()].name);
  EXPECT_EQ("nocase", bound.collations()[bound.compound_collations()[1].value()].name);

  ASSERT_EQ(1U, bound.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by()[0].result_column);
  EXPECT_EQ(SortOrder::Descending, bound.order_by()[0].order);
  EXPECT_EQ(BoundNullPlacement::First, bound.order_by()[0].null_placement);
  EXPECT_EQ("BINARY", bound.collations()[bound.order_by()[0].collation.value()].name);

  ASSERT_NE(nullptr, bound.limit());
  const auto& limit =
      std::get<BoundParameterExpression>(bound.expression(bound.limit()->limit).payload);
  const auto& offset = std::get<BoundParameterExpression>(
      bound.expression(RequiredOptional(bound.limit()->offset)).payload);
  EXPECT_EQ(BoundParameterId{6}, limit.parameter);
  EXPECT_EQ(BoundParameterId{7}, offset.parameter);
}

TEST(Binder, PublishesNativeValuesConstructorChunksAndCaptureBoundaries) {
  const auto singleton = BindOrThrow("SELECT (VALUES(TRUE)) FROM Items", TestCatalog());
  EXPECT_EQ(1U, singleton.query(BoundQueryId{1}).captures.size());
  const auto& single_values = std::get<BoundValuesCore>(
      singleton.query_cores()[singleton.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, single_values.schedule);
  EXPECT_TRUE(single_values.chunks.empty());
  EXPECT_TRUE(singleton.native_values_generation_roots().empty());

  const auto constant = BindOrThrow("SELECT (VALUES(TRUE),(2)) FROM Items", TestCatalog());
  EXPECT_TRUE(constant.query(BoundQueryId{1}).captures.empty());
  const auto& constant_values =
      std::get<BoundValuesCore>(constant.query_cores()[constant.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, constant_values.schedule);
  EXPECT_TRUE(constant_values.chunks.empty());
  const auto constant_roots = constant.native_values_generation_roots();
  ASSERT_EQ(2U, constant_roots.size());
  EXPECT_EQ(constant_values.rows[0][0], constant_roots[0].expression);
  EXPECT_EQ(constant_values.rows[1][0], constant_roots[1].expression);

  const auto ordinary = BindOrThrow("SELECT (VALUES(id),(id+1)) FROM Items", TestCatalog());
  const auto& ordinary_values =
      std::get<BoundValuesCore>(ordinary.query_cores()[ordinary.query(BoundQueryId{1}).core_begin]);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, ordinary_values.schedule);
  EXPECT_TRUE(ordinary_values.chunks.empty());
  EXPECT_TRUE(ordinary.native_values_generation_roots().empty());

  const auto mixed = BindOrThrow("SELECT (VALUES(1),(2),(id),(4),(5)) FROM Items", TestCatalog());
  EXPECT_EQ(1U, mixed.query(BoundQueryId{1}).captures.size());
  const auto& values =
      std::get<BoundValuesCore>(mixed.query_cores()[mixed.query(BoundQueryId{1}).core_begin]);
  ASSERT_EQ(3U, values.chunks.size());
  EXPECT_EQ(0U, values.chunks[0].row_begin);
  EXPECT_EQ(2U, values.chunks[0].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[0].schedule);
  EXPECT_EQ(2U, values.chunks[1].row_begin);
  EXPECT_EQ(1U, values.chunks[1].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, values.chunks[1].schedule);
  EXPECT_EQ(3U, values.chunks[2].row_begin);
  EXPECT_EQ(2U, values.chunks[2].row_count);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[2].schedule);
  const auto mixed_roots = mixed.native_values_generation_roots();
  const std::array<std::size_t, 4> eager_rows{0, 1, 3, 4};
  ASSERT_EQ(eager_rows.size(), mixed_roots.size());
  for (std::size_t index = 0; index < eager_rows.size(); ++index) {
    EXPECT_EQ(values.rows[eager_rows[index]][0], mixed_roots[index].expression);
  }
}

TEST(Binder, PreservesFallbackValuesBindingAndGenerationBoundaries) {
  const auto catalog = TestCatalog();
  std::string sql = "SELECT (VALUES(8),(id+?1+0x10000000000000000)) AS v FROM Items WHERE v";
  auto bound = BindOrThrow(sql, catalog);
  sql.assign(200U, 'x');
  const auto moved = std::move(bound);
  ASSERT_EQ(3U, moved.query_count());
  ASSERT_EQ(1U, moved.parameters().size());
  for (const BoundQueryId id : {BoundQueryId{1}, BoundQueryId{2}}) {
    const auto& query = moved.query(id);
    const auto& values = std::get<BoundValuesCore>(moved.query_cores()[query.core_begin]);
    ASSERT_EQ(2U, values.rows.size());
    ASSERT_EQ(1U, query.captures.size());
    const auto* capture = std::get_if<BoundSourceCapture>(&query.captures.front());
    ASSERT_NE(nullptr, capture);
    EXPECT_FALSE(capture->value.has_value());
    const auto& addition =
        std::get<BoundBinaryExpression>(moved.expression(values.rows[1][0]).payload);
    const auto* token =
        std::get_if<BoundLiteralTokenExpression>(&moved.expression(addition.right).payload);
    ASSERT_NE(nullptr, token);
    EXPECT_EQ("0x10000000000000000", token->token.bytes());
  }

  const auto required = BindOrThrow("SELECT (VALUES(id),(?1)) FROM Items", catalog);
  ASSERT_EQ(1U, required.query(BoundQueryId{1}).captures.size());
  EXPECT_TRUE(std::get<BoundSourceCapture>(required.query(BoundQueryId{1}).captures.front())
                  .value.has_value());
  const auto metadata = BindOrThrow("SELECT (VALUES(8),(Name)) FROM Items", catalog);
  EXPECT_EQ("TEXT", metadata.result_columns().front().declared_type);

  for (const std::string_view required_value : {
           "SELECT (VALUES(0x10000000000000000),(id)) FROM Items",
           "SELECT (VALUES(8),(id+0x10000000000000000) UNION ALL SELECT 9) FROM Items",
           "SELECT (VALUES(8),(9),(id+0x10000000000000000)) FROM Items",
           "SELECT (VALUES(id),(8),(0x10000000000000000)) FROM Items",
       }) {
    SCOPED_TRACE(required_value);
    ExpectBindError(required_value, catalog, BindErrorCode::InvalidLiteral,
                    "hex literal too big: 0x10000000000000000");
  }
  ExpectBindError("SELECT (VALUES(8),(0x10000000000000000+missing_name)) FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing_name");
  ExpectBindError("SELECT (VALUES(8),(id,9)) FROM Items", catalog, BindErrorCode::ValuesColumnCount,
                  "all VALUES must have the same number of terms");
  ExpectBindError("SELECT (VALUES(8),(abs(id,1))) FROM Items", catalog,
                  BindErrorCode::WrongFunctionArity, "wrong number of arguments to function abs()");
  ExpectBindError("SELECT (VALUES(8),((VALUES('x' COLLATE missing_collation),('y')))) FROM Items",
                  catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing_collation");
}

TEST(Binder, RetainsOneCanonicalBindingForPreparedValuesRoots) {
  const auto bound = BindOrThrow("VALUES(abs(-1)),(2)", TestCatalog());
  const auto calls = std::ranges::count_if(bound.expressions(), [](const BoundExpression& value) {
    return std::holds_alternative<BoundScalarCallExpression>(value.payload);
  });
  EXPECT_EQ(1, calls);

  const auto aliased = BindOrThrow(
      "SELECT (VALUES(abs(7)),(8),(9 IS 9),(10)) AS v FROM Items WHERE v", TestCatalog());
  const auto& original =
      std::get<BoundValuesCore>(aliased.query_cores()[aliased.query(BoundQueryId{1}).core_begin]);
  const auto& copied =
      std::get<BoundValuesCore>(aliased.query_cores()[aliased.query(BoundQueryId{2}).core_begin]);
  ASSERT_EQ(2U, original.chunks.size());
  ASSERT_EQ(2U, copied.chunks.size());
  EXPECT_EQ(original.rows, copied.rows);
  const auto roots = aliased.native_values_generation_roots();
  ASSERT_EQ(original.rows.size(), roots.size());
  for (std::size_t index = 0; index < roots.size(); ++index) {
    EXPECT_EQ(original.rows[index][0], roots[index].expression);
  }
  for (std::size_t index = 0; index < original.chunks.size(); ++index) {
    EXPECT_EQ(original.chunks[index].row_begin, copied.chunks[index].row_begin);
    EXPECT_EQ(original.chunks[index].row_count, copied.chunks[index].row_count);
    EXPECT_EQ(original.chunks[index].schedule, copied.chunks[index].schedule);
  }
  EXPECT_EQ(1, std::ranges::count_if(aliased.expressions(), [](const BoundExpression& value) {
              return std::holds_alternative<BoundScalarCallExpression>(value.payload);
            }));
}

TEST(Binder, RetainsGenerationRootsOfUnconsumedValues) {
  struct Case {
    std::string_view sql;
    std::size_t queries;
  };
  const std::array cases{
      Case{"SELECT 1 OR (VALUES(abs(7)),(8))", 2},
      Case{"SELECT 0 AND (VALUES(abs(7)),(8))", 1},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    EXPECT_EQ(test.queries, bound.query_count());
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(2U, roots.size());
    const auto* call =
        std::get_if<BoundScalarCallExpression>(&bound.expression(roots[0].expression).payload);
    ASSERT_NE(nullptr, call);
    EXPECT_EQ("abs", bound.functions()[call->function.value()].name);
    ASSERT_EQ(1U, call->arguments.size());
    EXPECT_EQ(7, std::get<BoundLiteralExpression>(bound.expression(call->arguments[0]).payload)
                     .value.integer_value());
    EXPECT_EQ(8, std::get<BoundLiteralExpression>(bound.expression(roots[1].expression).payload)
                     .value.integer_value());
  }
}

TEST(Binder, RetainsOriginalValuesProducerIdentityAfterQueryPruning) {
  const auto bound =
      BindOrThrow("SELECT 0 AND (VALUES(10,11),(20,21),(30 IS 30,31),(40,41))", TestCatalog());
  ASSERT_EQ(1U, bound.query_count());
  const auto roots = bound.native_values_generation_roots();
  ASSERT_EQ(8U, roots.size());
  EXPECT_NE(roots[0].producer, roots[4].producer);
  for (std::size_t index = 0; index < roots.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(roots[index < 4U ? 0U : 4U].producer, roots[index].producer);
    EXPECT_EQ(index % 2U, roots[index].column);
    EXPECT_EQ(index % 4U < 2U ? BoundValuesGenerationPhase::FirstRow
                              : BoundValuesGenerationPhase::IncomingRow,
              roots[index].phase);
    EXPECT_LT(roots[index].expression.value(), bound.expressions().size());
  }
}

TEST(Binder, RetainsOriginalProducerIdentityAcrossInterleavedConstruction) {
  struct Case {
    std::string_view sql;
    std::vector<std::size_t> first_root;
  };
  const std::array cases{
      Case{"VALUES(1),(2),(0 AND (VALUES(3),(4))),(5)", {0, 0, 2, 2, 0, 0}},
      Case{"SELECT (VALUES(10),(20)) AS a,(VALUES(30),(40)) AS b FROM Items WHERE b>0",
           {0, 0, 2, 2}},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(test.first_root.size(), roots.size());
    EXPECT_NE(roots[0].producer, roots[2].producer);
    for (std::size_t index = 0; index < roots.size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_EQ(roots[test.first_root[index]].producer, roots[index].producer);
      EXPECT_EQ(0U, roots[index].column);
      EXPECT_EQ(index == test.first_root[index] ? BoundValuesGenerationPhase::FirstRow
                                                : BoundValuesGenerationPhase::IncomingRow,
                roots[index].phase);
    }
  }
}

TEST(Binder, KeepsNativeValuesGenerationOrderAcrossConsumerBindingAndSpeculation) {
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(10),(20)) AS a,(VALUES(30),(40)) AS b FROM Items WHERE b>0",
           {10, 20, 30, 40}},
      Case{"SELECT (VALUES(1),(2)) AS x FROM Items "
           "UNION ALL SELECT (VALUES(3),(4)) AS y FROM Items ORDER BY y",
           {1, 2, 3, 4}},
      Case{"VALUES(1),(2),(1 OR (VALUES(3),(4))),(5)", {1, 2, 3, 4}},
      Case{"VALUES(1),(2),(0 AND (VALUES(3),(4))),(5)", {1, 2, 3, 4, 0, 5}},
  };
  const auto catalog = TestCatalog();
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(test.expected.size(), roots.size());
    for (std::size_t index = 0; index < roots.size(); ++index) {
      SCOPED_TRACE(index);
      ASSERT_LT(roots[index].expression.value(), bound.expressions().size());
      const auto* literal =
          std::get_if<BoundLiteralExpression>(&bound.expression(roots[index].expression).payload);
      ASSERT_NE(nullptr, literal);
      EXPECT_EQ(test.expected[index], literal->value.integer_value());
    }
  }
}

TEST(StatementBinder, RetainsPreparedValuesRootsAcrossCommonOwnerMoves) {
  const std::array cases{
      "SELECT 0 AND (VALUES(abs(7)),(8))",
      "INSERT INTO Items(id,Score) VALUES(1,1 OR (VALUES(abs(7)),(8)))",
      "UPDATE Items SET Score=0 WHERE 0 AND (VALUES(abs(7)),(8))",
      "DELETE FROM Items WHERE 1 OR (VALUES(abs(7)),(8))",
  };
  const auto catalog = TestCatalog();
  for (const auto sql : cases) {
    SCOPED_TRACE(sql);
    auto statement = BindStatementOrThrow(sql, catalog);
    const auto* original = BoundStatementQueryOwner(statement);
    ASSERT_NE(nullptr, original);
    const auto roots = original->native_values_generation_roots();
    ASSERT_EQ(2U, roots.size());
    auto moved = std::move(statement);
    const auto* owner = BoundStatementQueryOwner(moved);
    ASSERT_NE(nullptr, owner);
    EXPECT_EQ(roots.data(), owner->native_values_generation_roots().data());
    const auto* call =
        std::get_if<BoundScalarCallExpression>(&owner->expression(roots[0].expression).payload);
    ASSERT_NE(nullptr, call);
    EXPECT_EQ("abs", owner->functions()[call->function.value()].name);
    EXPECT_EQ(8, std::get<BoundLiteralExpression>(owner->expression(roots[1].expression).payload)
                     .value.integer_value());
  }
}

TEST(Binder, RetainsDistinctEagerValuesCohortsWithTheSameSchedule) {
  struct Case {
    std::string_view sql;
    std::size_t cohorts;
  };
  const std::array cases{
      Case{"VALUES(7),(8),(9 IS 9),(10)", 2},
      Case{"VALUES(7),(8),(9 IS 9),(10),(11 IS 11),(12)", 3},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto bound = BindOrThrow(test.sql, catalog);
    const auto& values = std::get<BoundValuesCore>(bound.query_cores().front());
    ASSERT_EQ(test.cohorts * 2U, values.rows.size());
    ASSERT_EQ(test.cohorts, values.chunks.size());
    const auto roots = bound.native_values_generation_roots();
    ASSERT_EQ(values.rows.size(), roots.size());
    for (std::size_t index = 0; index < roots.size(); ++index) {
      EXPECT_EQ(values.rows[index][0], roots[index].expression);
    }
    for (std::size_t index = 0; index < values.chunks.size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_EQ(index * 2U, values.chunks[index].row_begin);
      EXPECT_EQ(2U, values.chunks[index].row_count);
      EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[index].schedule);
    }
  }
}

TEST(Binder, RetainsIncomingLikelihoodFunctionsInsteadOfAliasCarriers) {
  const auto bound = BindOrThrow(
      "VALUES(likely(1),unlikely(2),likelihood(3,0.25)),"
      "(likely(4),unlikely(5),likelihood(6,99))",
      TestCatalog());
  const auto cores = bound.query_cores();
  const auto& values = std::get<BoundValuesCore>(cores.front());
  ASSERT_EQ(2U, values.rows.size());
  const std::array probabilities{0.9375, 0.0625, 0.25};
  for (std::size_t row_index = 0; row_index < values.rows.size(); ++row_index) {
    SCOPED_TRACE(row_index);
    const auto& row = values.rows[row_index];
    ASSERT_EQ(3U, row.size());
    for (std::size_t column = 0; column < row.size(); ++column) {
      SCOPED_TRACE(column);
      const auto& expression = bound.expression(row[column]);
      const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&expression.payload);
      ASSERT_NE(nullptr, likelihood);
      EXPECT_EQ(row_index == 0U, likelihood->probability.has_value());
      if (row_index == 0U) {
        ASSERT_TRUE(likelihood->probability.has_value());
        EXPECT_DOUBLE_EQ(probabilities[column], *likelihood->probability);
      }
      EXPECT_EQ(BoundTruthHint::None, expression.properties.truth_hint);
      EXPECT_FALSE(expression.properties.has_subquery_flag);
    }
  }
}

TEST(Binder, PreservesValuesConstructorDiagnosticsAgainstParameterOrder) {
  struct Case {
    std::string_view sql;
    BindErrorCode code;
  };
  const std::array cases{
      Case{"SELECT (VALUES(min('a' COLLATE missing,'b')),(2)),?0", BindErrorCode::NoSuchCollation},
      Case{"SELECT ?0,(VALUES(min('a' COLLATE missing,'b')),(2))",
           BindErrorCode::InvalidVariableNumber},
      Case{"SELECT missing_name,(VALUES(min('a' COLLATE missing,'b')),(2))",
           BindErrorCode::NoSuchCollation},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rejected = BindSelectStatement(ParseTree(test.sql), TestCatalog());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(test.code, rejected.error().code);
  }
}

TEST(Binder, PublishesSetThenOrderMetadataFromTheRightmostCore) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect ordinary = BindOrThrow(
      "SELECT id,'left' FROM Items "
      "UNION SELECT Score,Name FROM Items "
      "ORDER BY 2",
      catalog);
  ASSERT_EQ(2U, ordinary.result_columns().size());
  EXPECT_EQ("id", ordinary.result_columns()[0].name);
  EXPECT_EQ("'left'", ordinary.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, ordinary.result_columns()[0].declared_type);
  EXPECT_EQ(std::nullopt, ordinary.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, ordinary.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::None, ordinary.result_columns()[1].affinity);

  const BoundSelect set_then_order = BindOrThrow(
      "SELECT id,'left' FROM Items "
      "UNION SELECT Score,Name FROM Items "
      "ORDER BY 2 COLLATE binary",
      catalog);
  ASSERT_EQ(2U, set_then_order.result_columns().size());
  EXPECT_EQ("id", set_then_order.result_columns()[0].name);
  EXPECT_EQ("'left'", set_then_order.result_columns()[1].name);
  EXPECT_EQ(std::optional<std::string>{"REAL"}, set_then_order.result_columns()[0].declared_type);
  EXPECT_EQ(std::optional<std::string>{"TEXT"}, set_then_order.result_columns()[1].declared_type);
  EXPECT_EQ(TypeAffinity::Real, set_then_order.result_columns()[0].affinity);
  EXPECT_EQ(TypeAffinity::Text, set_then_order.result_columns()[1].affinity);

  const auto& left = std::get<BoundSelectCore>(set_then_order.query_cores().front());
  EXPECT_EQ(std::optional<std::string>{"INTEGER"}, left.result_columns[0].declared_type);
  EXPECT_EQ(std::nullopt, left.result_columns[1].declared_type);
  EXPECT_EQ(TypeAffinity::Integer, left.result_columns[0].affinity);
  EXPECT_EQ(TypeAffinity::None, left.result_columns[1].affinity);
}

TEST(Binder, ClassifiesValuesSchedulesAndBindsDistinctCores) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect eager = BindOrThrow("VALUES(?1,abs(?2)),(?3,?4)", catalog);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager,
            std::get<BoundValuesCore>(eager.query_cores()[0]).schedule);

  const BoundSelect truth = BindOrThrow("VALUES(?1 IS NULL),(2)", catalog);
  EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager,
            std::get<BoundValuesCore>(truth.query_cores()[0]).schedule);

  constexpr std::array<ScalarFunction, 1> kFunctions{
      ScalarFunction{"volatile_value", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None, StubScalar},
  };
  const FunctionRegistry registry{kFunctions};
  const std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };
  const BoundSelect nondeterministic = BindOrThrow("VALUES(volatile_value()),(2)", catalog,
                                                   BindEnvironment{registry, collations, 17});
  EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered,
            std::get<BoundValuesCore>(nondeterministic.query_cores()[0]).schedule);

  const BoundSelect distinct = BindOrThrow("SELECT DISTINCT Name FROM Items", catalog);
  ASSERT_EQ(1U, distinct.query_cores().size());
  EXPECT_EQ(SelectQuantifier::Distinct,
            std::get<BoundSelectCore>(distinct.query_cores()[0]).quantifier);
}

TEST(Binder, IsolatesCompoundSourceScopesAndPublishesGlobalCollations) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect sources =
      BindOrThrow("SELECT Name FROM Items UNION SELECT Score FROM Items", catalog);
  ASSERT_EQ(2U, sources.query_cores().size());
  const auto& left = std::get<BoundSelectCore>(sources.query_cores()[0]);
  const auto& right = std::get<BoundSelectCore>(sources.query_cores()[1]);
  EXPECT_EQ(0U, left.source_column_begin);
  EXPECT_EQ(5U, left.source_column_count);
  EXPECT_EQ(5U, right.source_column_begin);
  EXPECT_EQ(5U, right.source_column_count);
  const auto& left_column = std::get<BoundColumnExpression>(
      sources.expression(left.result_columns[0].expression).payload);
  const auto& right_column = std::get<BoundColumnExpression>(
      sources.expression(right.result_columns[0].expression).payload);
  EXPECT_EQ(BoundSourceColumnId{1}, left_column.column);
  EXPECT_EQ(BoundSourceColumnId{7}, right_column.column);

  ExpectBindError("SELECT Name FROM Items UNION SELECT missing FROM Items", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: missing");

  const BoundSelect late = BindOrThrow("SELECT 'a' UNION SELECT 'A' COLLATE nocase", catalog);
  ASSERT_EQ(1U, late.compound_collations().size());
  EXPECT_EQ("nocase", late.collations()[late.compound_collations()[0].value()].name);

  const BoundSelect explicit_binary =
      BindOrThrow("SELECT 'a' COLLATE binary UNION SELECT 'A' COLLATE nocase", catalog);
  ASSERT_EQ(1U, explicit_binary.compound_collations().size());
  EXPECT_EQ("binary",
            explicit_binary.collations()[explicit_binary.compound_collations()[0].value()].name);

  const BoundSelect unused =
      BindOrThrow("SELECT 'a' COLLATE missing UNION ALL SELECT 'b'", catalog);
  EXPECT_EQ("missing", unused.collations()[unused.compound_collations()[0].value()].name);
  static_cast<void>(
      BindOrThrow("SELECT 1,'a' COLLATE missing UNION ALL SELECT 2,'b' ORDER BY 1", catalog));
  ExpectBindError("SELECT DISTINCT 'a' COLLATE missing", catalog, BindErrorCode::NoSuchCollation,
                  "no such collation sequence: missing");
  ExpectBindError("SELECT DISTINCT 'a' COLLATE missing ORDER BY no_match", catalog,
                  BindErrorCode::NoSuchColumn, "no such column: no_match");
  ExpectBindError("SELECT 'a' COLLATE missing UNION SELECT 'b'", catalog,
                  BindErrorCode::NoSuchCollation, "no such collation sequence: missing");
  ExpectBindError("SELECT 'a' COLLATE missing UNION SELECT 'b' ORDER BY no_match", catalog,
                  BindErrorCode::CompoundOrderByTerm,
                  "1 ORDER BY term does not match any column in the result set");
}

TEST(Binder, PreservesNativeExpressionIdentityAcrossCompoundOrderingCandidates) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect bound =
      BindOrThrow("SELECT 7.0 AS a,2 AS b UNION ALL SELECT 3,7.00 ORDER BY 7.00", catalog);
  ASSERT_EQ(1U, bound.order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{1}, bound.order_by()[0].result_column);

  const BoundSelect same_core =
      BindOrThrow("SELECT 7.0 AS a,7.00 AS b UNION ALL SELECT 3,8 ORDER BY 7.00", catalog);
  EXPECT_EQ(std::optional<std::size_t>{1}, same_core.order_by()[0].result_column);
}

TEST(Binder, RetainsNativeLeafAndSpecialFormIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT 7.0 UNION ALL SELECT 8.0 ORDER BY 7.00",
           "SELECT 7e0 UNION ALL SELECT 8e0 ORDER BY 7E0",
           "SELECT abs(2147483648) UNION ALL SELECT 9 ORDER BY abs(02147483648)",
           "SELECT abs(TRUE) UNION ALL SELECT 2 ORDER BY abs(1)",
           "SELECT abs(TRUE) UNION ALL SELECT 2 ORDER BY abs(true)",
           "SELECT x'aa' UNION ALL SELECT x'bb' ORDER BY X'aa'",
           "SELECT x'aa' UNION ALL SELECT x'bb' ORDER BY x'AA'",
           "SELECT ?1 UNION ALL SELECT ?2 ORDER BY ?01",
           "SELECT ifnull(NULL,7) UNION ALL SELECT 8 ORDER BY coalesce(NULL,7)",
           "SELECT iif(1,7,8) UNION ALL SELECT 9 ORDER BY if(1,7,8)",
           "SELECT abs(DISTINCT 7) UNION ALL SELECT 8 ORDER BY abs(7)",
           "SELECT likelihood(7.0,0.5) UNION ALL SELECT 8.0 ORDER BY likelihood(7.0,0.50)",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY -09223372036854775808",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY 0x8000000000000000",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }
  for (const std::string_view sql : {
           "SELECT abs(07_0) UNION ALL SELECT 80 ORDER BY abs(7_0)",
           "SELECT abs(2147_483648) UNION ALL SELECT 9 ORDER BY abs(2147483648)",
           "SELECT 7_0.0 UNION ALL SELECT 80.0 ORDER BY 70.0",
           "SELECT ABS(7.0) UNION ALL SELECT 8.0 ORDER BY abs(7.0)",
           "SELECT abs(7 IS NULL) UNION ALL SELECT 1 ORDER BY abs(0)",
           "SELECT abs(7 IN ()) UNION ALL SELECT 1 ORDER BY abs(false)",
           "SELECT 7 IN (1) UNION ALL SELECT 1 ORDER BY 7=+1",
           "SELECT -9223372036854775808 UNION ALL SELECT 1 ORDER BY -((9223372036854775808))",
           "SELECT 7.0 COLLATE binary UNION ALL SELECT 8.0 ORDER BY 7.0 COLLATE nocase",
           "SELECT abs(TRUE) FROM Items UNION ALL SELECT abs(id) FROM Items ORDER BY abs(true)",
           "SELECT abs('missing') UNION ALL SELECT 8 ORDER BY abs(\"missing\")",
       }) {
    SCOPED_TRACE(sql);
    const BoundSelect bound = BindOrThrow(sql, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional<std::size_t>{0}, bound.order_by()[0].result_column);
  }
}

TEST(Binder, SharesNativeIdentityAcrossOrderingGroupingAndAggregateReuse) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BoundSelect aggregates =
      BindOrThrow("SELECT sum(7.0),sum(7.00),sum(7.0) FROM Items", catalog);
  EXPECT_EQ(2U, aggregates.aggregate_invocations().size());
  const BoundSelect column_aggregates =
      BindOrThrow("SELECT sum(TRUE),sum(true) FROM Items", catalog);
  EXPECT_EQ(1U, column_aggregates.aggregate_invocations().size());

  const BoundSelect ordered = BindOrThrow("SELECT abs(7.0) FROM Items ORDER BY abs(7.00)", catalog);
  EXPECT_FALSE(ordered.order_by()[0].result_column.has_value());
  const BoundSelect grouped = BindOrThrow("SELECT abs(7.0) FROM Items GROUP BY abs(7.00)", catalog);
  const auto& grouped_core = std::get<BoundSelectCore>(grouped.query_cores().front());
  ASSERT_TRUE(grouped_core.aggregate.has_value());
  EXPECT_FALSE(grouped_core.aggregate->group_by[0].result_column.has_value());
  const BoundSelect column_ordered =
      BindOrThrow("SELECT abs(TRUE) FROM Items ORDER BY abs(true)", catalog);
  EXPECT_EQ(std::optional<std::size_t>{0}, column_ordered.order_by()[0].result_column);
  const BoundSelect signed_alias = BindOrThrow(
      "SELECT 9223372036854775808 AS x,-9223372036854775808 AS y "
      "FROM Items ORDER BY -x",
      catalog);
  EXPECT_EQ(std::optional<std::size_t>{1}, signed_alias.order_by()[0].result_column);
}

TEST(Binder, PreservesNativeIdentityAfterRetiringParserInputsAndMovingTheBoundOwner) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string sql = "SELECT 7.0,7.00,7.0";
  BoundSelect bound = BindOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundSelect moved = std::move(bound);
  const auto results = moved.result_columns();
  ASSERT_EQ(3U, results.size());

  const auto same =
      NativeBoundExpressionsEquivalent(moved, results[0].expression, results[2].expression);
  ASSERT_TRUE(same.has_value());
  EXPECT_TRUE(*same);
  const auto different =
      NativeBoundExpressionsEquivalent(moved, results[0].expression, results[1].expression);
  ASSERT_TRUE(different.has_value());
  EXPECT_FALSE(*different);
}

TEST(Binder, ComparesPublishedNativeFormsWithoutRebindingOrLosingShortSourceStorage) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::array cases{
      std::pair{std::string_view{"SELECT .5,.5"}, true},
      std::pair{std::string_view{"SELECT abs(07_0),abs(7_0)"}, true},
      std::pair{std::string_view{"SELECT ?1,?1"}, true},
      std::pair{std::string_view{"SELECT ?1,?01"}, false},
      std::pair{std::string_view{"SELECT abs(TRUE),abs(true)"}, false},
      std::pair{std::string_view{"SELECT abs(TRUE),abs(true) FROM Items"}, true},
      std::pair{std::string_view{"SELECT coalesce(NULL,7),ifnull(NULL,7)"}, false},
      std::pair{std::string_view{"SELECT iif(1,7,8),if(1,7,8)"}, false},
      std::pair{std::string_view{"SELECT abs(DISTINCT 7),abs(7)"}, false},
      std::pair{std::string_view{"SELECT likelihood(7.0,0.5),likelihood(7.0,0.50)"}, false},
      std::pair{std::string_view{"SELECT -9223372036854775808,-((9223372036854775808))"}, true},
      std::pair{std::string_view{"SELECT abs(7 IS NULL),abs(0)"}, true},
      std::pair{std::string_view{"SELECT 7 IN (),false"}, true},
      std::pair{std::string_view{"SELECT 7.0 COLLATE binary,7.0"}, false},
      std::pair{std::string_view{"SELECT sum(Score),sum(Score) FROM Items"}, true},
      std::pair{std::string_view{"SELECT sum(7.0),sum(7.00) FROM Items"}, false},
      std::pair{std::string_view{"SELECT (SELECT 7),(SELECT 7)"}, false},
  };
  for (const auto& [sql, expected] : cases) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect moved = std::move(original);
    BoundSelect owner = std::move(moved);
    EXPECT_EQ(sql, owner.source().bytes());
    const auto results = owner.result_columns();
    ASSERT_EQ(2U, results.size());
    const auto compared =
        NativeBoundExpressionsEquivalent(owner, results[0].expression, results[1].expression);
    ASSERT_TRUE(compared.has_value());
    EXPECT_EQ(expected, *compared);
  }
}

TEST(Binder, SharesPublishedNativeIdentityWithTheMovedMutationOwner) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  std::string sql = "UPDATE Items SET Score=7.0,Score=7.0,Name=7.00";
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundStatement moved = std::move(statement);
  const auto& update = std::get<BoundUpdate>(moved);
  const BoundSelect* owner = update.query_owner();
  ASSERT_NE(nullptr, owner);
  const auto assignments = update.assignments();
  ASSERT_EQ(3U, assignments.size());
  EXPECT_FALSE(assignments[0].effective);
  EXPECT_TRUE(std::holds_alternative<BoundLiteralTokenExpression>(
      owner->expression(assignments[0].expression).payload));
  const auto same = NativeBoundExpressionsEquivalent(*owner, assignments[0].expression,
                                                     assignments[1].expression);
  ASSERT_TRUE(same.has_value());
  EXPECT_TRUE(*same);
  const auto different = NativeBoundExpressionsEquivalent(*owner, assignments[1].expression,
                                                          assignments[2].expression);
  ASSERT_TRUE(different.has_value());
  EXPECT_FALSE(*different);
}

TEST(Binder, RejectsInvalidNativeComparisonOperandsWithoutRetiringTheValidOwner) {
  BoundSelect original = BindOrThrow("SELECT .5", TestCatalog());
  BoundSelect owner = std::move(original);
  const BoundExpressionId valid = owner.result_columns().front().expression;
  const BoundExpressionId invalid{std::numeric_limits<std::uint32_t>::max()};
  for (const auto& operands : {std::pair{invalid, valid}, std::pair{valid, invalid}}) {
    const auto rejected = NativeBoundExpressionsEquivalent(owner, operands.first, operands.second);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::InvalidInput, rejected.error().code);
  }
  const auto moved_from = NativeBoundExpressionsEquivalent(original, valid, valid);
  ASSERT_FALSE(moved_from.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, moved_from.error().code);
  const auto recovered = NativeBoundExpressionsEquivalent(owner, valid, valid);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(*recovered);
}

TEST(Binder, MatchesGeneratedIntegersWithoutCoercingNativeLiteralIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::int32_t value;
    bool expected;
  };
  constexpr std::array cases{
      Case{"SELECT 0", 0, true},
      Case{"SELECT 00", 0, true},
      Case{"SELECT 0_0", 0, true},
      Case{"SELECT 0x0", 0, true},
      Case{"SELECT (0)", 0, true},
      Case{"SELECT 7_0", 70, true},
      Case{"SELECT 2147483647", std::numeric_limits<std::int32_t>::max(), true},
      Case{"SELECT 0x7fffffff", std::numeric_limits<std::int32_t>::max(), true},
      Case{"SELECT 2147483648", std::numeric_limits<std::int32_t>::max(), false},
      Case{"SELECT -2147483648", std::numeric_limits<std::int32_t>::min(), false},
      Case{"SELECT 0xffffffffffffffff", -1, false},
      Case{"SELECT -9223372036854775808", std::numeric_limits<std::int32_t>::min(), false},
      Case{"SELECT 0", 1, false},
      Case{"SELECT 0.0", 0, false},
      Case{"SELECT FALSE", 0, false},
      Case{"SELECT TRUE", 1, false},
      Case{"SELECT TRUE FROM Items", 1, false},
      Case{"SELECT '0'", 0, false},
      Case{"SELECT X'30'", 0, false},
      Case{"SELECT +0", 0, false},
      Case{"SELECT -0", 0, false},
      Case{"SELECT 0 COLLATE binary", 0, false},
      Case{"SELECT likelihood(0,0.5)", 0, false},
      Case{"SELECT ?1", 0, false},
      Case{"SELECT abs(0)", 0, false},
      Case{"SELECT NULL", 0, false},
      Case{"SELECT (SELECT 0)", 0, false},
      Case{"SELECT 7 IS NULL", 0, true},
      Case{"SELECT 7 IN ()", 0, false},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    std::string input{test.sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect owner = std::move(original);
    const auto results = owner.result_columns();
    ASSERT_EQ(1U, results.size());
    const auto matched =
        NativeBoundExpressionMatchesInteger(owner, results.front().expression, test.value);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(test.expected, *matched);
  }
}

TEST(Binder, RetainsGeneratedIntegerIdentityAcrossAliasesAndMutationOwnerMoves) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::array aliases{
      std::pair{std::string_view{"SELECT 0 AS x FROM Items WHERE x"}, true},
      std::pair{std::string_view{"SELECT 0.0 AS x FROM Items WHERE x"}, false},
      std::pair{std::string_view{"SELECT Score AS x FROM Items WHERE x"}, false},
  };
  for (const auto& [sql, expected] : aliases) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    BoundSelect owner = std::move(original);
    ASSERT_TRUE(owner.where_expression().has_value());
    const auto matched = NativeBoundExpressionMatchesInteger(owner, *owner.where_expression(), 0);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(expected, *matched);
  }

  std::string sql = "UPDATE Items SET Score=0,Score=0,Name=0.0";
  BoundStatement statement = BindStatementOrThrow(sql, catalog);
  sql.assign(sql.size(), 'x');
  BoundStatement moved = std::move(statement);
  const auto& update = std::get<BoundUpdate>(moved);
  const BoundSelect* owner = update.query_owner();
  ASSERT_NE(nullptr, owner);
  const auto assignments = update.assignments();
  ASSERT_EQ(3U, assignments.size());
  ASSERT_TRUE(std::holds_alternative<BoundLiteralTokenExpression>(
      owner->expression(assignments[0].expression).payload));
  for (std::size_t index = 0; index < assignments.size(); ++index) {
    const auto matched =
        NativeBoundExpressionMatchesInteger(*owner, assignments[index].expression, 0);
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(index < 2U, *matched);
  }
}

TEST(Binder, RejectsInvalidGeneratedIntegerComparisonsWithoutRetiringTheOwner) {
  BoundSelect original = BindOrThrow("SELECT 0", TestCatalog());
  BoundSelect owner = std::move(original);
  const BoundExpressionId valid = owner.result_columns().front().expression;
  const BoundExpressionId invalid{std::numeric_limits<std::uint32_t>::max()};
  const auto rejected = NativeBoundExpressionMatchesInteger(owner, invalid, 0);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, rejected.error().code);
  const auto moved_from = NativeBoundExpressionMatchesInteger(original, valid, 0);
  ASSERT_FALSE(moved_from.has_value());
  EXPECT_EQ(BindErrorCode::InvalidInput, moved_from.error().code);
  const auto recovered = NativeBoundExpressionMatchesInteger(owner, valid, 0);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(*recovered);
}

TEST(Binder, ResolvesNativeEagerSourceColumnsBeforeValueChecks) {
  const auto bound = BindSelectStatement(ParseTree("VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
                                                   "ORDER BY \"2-ROW VALUES CLAUSE\".column2,1"),
                                         TestCatalog());
  ASSERT_TRUE(bound.has_value()) << bound.error().detail;
  ASSERT_EQ(2U, bound->order_by().size());
  EXPECT_EQ(std::optional<std::size_t>{1}, bound->order_by()[0].result_column);
  EXPECT_EQ(std::optional<std::size_t>{0}, bound->order_by()[1].result_column);
  EXPECT_TRUE(bound->source_columns().empty());

  struct Case {
    std::string_view sql;
    std::size_t column;
  };
  const auto catalog = TestCatalog();
  for (const Case& test : {
           Case{"VALUES(7,30),(8,20),(9,10) UNION ALL SELECT 2,40 "
                "ORDER BY \"3-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
                "ORDER BY \"*\".\"2-row values clause\".CoLuMn2",
                1},
           Case{"VALUES(7),(8) UNION ALL SELECT 9 "
                "ORDER BY (\"2-ROW VALUES CLAUSE\".column1) COLLATE NOCASE DESC",
                0},
           Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11,50) "
                "UNION ALL SELECT 2,60 ORDER BY \"3-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11 IS 11,50),(12,60) "
                "UNION ALL SELECT 2,70 ORDER BY \"2-ROW VALUES CLAUSE\".column2",
                1},
           Case{"VALUES(7,3),(8,4),(9 IS 9,5),(10,6) "
                "UNION ALL SELECT 2 AS column1,2+1 ORDER BY column1+1,1",
                1},
       }) {
    SCOPED_TRACE(test.sql);
    const BoundSelect selected = BindOrThrow(test.sql, catalog);
    ASSERT_FALSE(selected.order_by().empty());
    EXPECT_EQ(std::optional{test.column}, selected.order_by()[0].result_column);
    EXPECT_TRUE(selected.source_columns().empty());
    EXPECT_EQ(1U, selected.query_count());
  }
  for (const std::string_view sql : {
           "VALUES(7) UNION ALL SELECT 8 ORDER BY \"1-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8),(9) UNION ALL SELECT 2 ORDER BY \"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY main.\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY temp.\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".rowid",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\"._rowid_",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY +\"2-ROW VALUES CLAUSE\".column1",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY likely(\"2-ROW VALUES CLAUSE\".column1)",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY abs(\"2-ROW VALUES CLAUSE\".column1)",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY \"2-ROW VALUES CLAUSE\".column1+0",
           "VALUES(7),(8) UNION ALL SELECT 9 ORDER BY (SELECT \"2-ROW VALUES CLAUSE\".column1)",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }
  for (const std::string_view sql : {
           "VALUES(7),(8) UNION ALL SELECT 9 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1 COLLATE missing_collation",
           "VALUES('b' COLLATE missing_collation),('A') UNION ALL SELECT 'x' "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::NoSuchCollation,
                    "no such collation sequence: missing_collation");
  }
}

TEST(Binder, RetiresEagerComparisonSourcesAcrossNestedCopies) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM Items o WHERE v",
           "SELECT EXISTS(VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM Items o WHERE v",
       }) {
    SCOPED_TRACE(sql);
    std::string input{sql};
    BoundSelect original = BindOrThrow(input, catalog);
    input.assign(input.size(), 'x');
    const BoundSelect moved = std::move(original);
    EXPECT_EQ(sql, moved.source().bytes());
    ASSERT_EQ(3U, moved.query_count());
    ASSERT_EQ(1U, moved.table_sources().size());
    ASSERT_EQ(5U, moved.source_columns().size());
    for (const BoundSourceColumn& column : moved.source_columns()) {
      EXPECT_EQ(moved.table_sources()[0].id, column.source);
    }
    for (const BoundQueryId child : {BoundQueryId{1}, BoundQueryId{2}}) {
      EXPECT_EQ(std::optional{BoundQueryId{0}}, moved.query(child).parent);
      EXPECT_FALSE(moved.query(child).captures.empty());
    }
  }
  ExpectBindError(
      "SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 ORDER BY o.id) FROM Items o", catalog,
      BindErrorCode::CompoundOrderByTerm,
      "1 ORDER BY term does not match any column in the result set");
}

TEST(Binder, ResolvesCompoundNamesThroughTheirNativeOutputTerms) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    std::size_t column;
  };
  const std::array cases{
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 1},
      Case{R"(VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY "COLUMN1")", 1},
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1 COLLATE NOCASE DESC", 1},
      Case{R"(SELECT 7,3 UNION ALL SELECT 2,9 AS "7" ORDER BY "7")", 1},
      Case{R"(SELECT 5+2,3 UNION ALL SELECT 2,9 AS "5+2" ORDER BY "5+2")", 1},
      Case{R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY y)", 1},
      Case{R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY "y")", 0},
      Case{"SELECT 7 AS column1,3 UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{"VALUES(7,3),(8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{"VALUES(7,3),(8 IS 8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 1},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", 0},
      Case{R"(VALUES(7,'column1'),(8 IS 8,'z'),(9,'a') )"
           R"(UNION ALL SELECT 2,'b' AS column1 ORDER BY "column1")",
           1},
      Case{"VALUES(7),(8 IS 8) UNION ALL SELECT 9 ORDER BY (8 IS 8)", 0},
      Case{"VALUES(1),(2) UNION ALL SELECT abs(7) ORDER BY abs(7)", 0},
      Case{"SELECT a.* FROM Items a,Items b "
           "UNION ALL SELECT 9,'x',9,'last',0 AS id ORDER BY id",
           0},
      Case{"SELECT a.id,a.Name FROM Items a,Items b "
           "UNION ALL SELECT 9,'x' AS id ORDER BY id",
           1},
      Case{"SELECT id,Name FROM Items UNION ALL SELECT 9,'x' AS id ORDER BY id", 0},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const BoundSelect bound = BindOrThrow(test.sql, catalog);
    ASSERT_EQ(1U, bound.order_by().size());
    EXPECT_EQ(std::optional{test.column}, bound.order_by()[0].result_column);
  }

  for (const std::string_view sql : {
           "VALUES(7,3) UNION ALL SELECT 2,9 ORDER BY column1",
           R"(VALUES(7,3) UNION ALL SELECT 2,9 ORDER BY "column1")",
           "VALUES(abs(7)),(8) UNION ALL SELECT 9 ORDER BY abs(7)",
           "SELECT a.id FROM Items a,Items b UNION ALL SELECT 8 ORDER BY id",
           "SELECT (SELECT o.id UNION ALL SELECT 0 ORDER BY id) FROM Items o",
           "SELECT (SELECT o.id+1 UNION ALL SELECT 0 ORDER BY o.id+1) FROM Items o",
           "SELECT (VALUES(o.id),(o.Name) UNION ALL SELECT 0 ORDER BY id) FROM Items o",
           "SELECT (SELECT 1) UNION ALL SELECT (SELECT 2) ORDER BY (SELECT 1)",
       }) {
    SCOPED_TRACE(sql);
    ExpectBindError(sql, catalog, BindErrorCode::CompoundOrderByTerm,
                    "1 ORDER BY term does not match any column in the result set");
  }

  for (const bool exists : {false, true}) {
    SCOPED_TRACE(exists);
    BoundSelect original = [&] {
      const std::string sql =
          exists ? "SELECT EXISTS(VALUES(o.id,'column1'),(8 IS 8,'z'),(?1,'a') "
                   "UNION ALL SELECT ?2,'b' AS id ORDER BY id) AS v FROM Items o WHERE v"
                 : "SELECT (VALUES(o.id),(8 IS 8),(?1) "
                   "UNION ALL SELECT ?2 AS id ORDER BY id) AS v FROM Items o WHERE v";
      return BindOrThrow(sql, catalog);
    }();
    const BoundSelect moved = std::move(original);
    ASSERT_EQ(3U, moved.query_count());
    ASSERT_EQ(2U, moved.parameters().size());
    for (const BoundQueryId id : {BoundQueryId{1}, BoundQueryId{2}}) {
      const BoundQuery& query = moved.query(id);
      EXPECT_EQ(std::optional{BoundQueryId{0}}, query.parent);
      EXPECT_FALSE(query.captures.empty());
      ASSERT_EQ(exists ? 0U : 1U, query.order_by.size());
      if (!exists) {
        EXPECT_EQ(std::optional<std::size_t>{0}, query.order_by[0].result_column);
      }
      ASSERT_EQ(exists ? 2U : 1U, query.output_columns.size());
      EXPECT_EQ("column1", query.output_columns[0].name);
      const auto& values = std::get<BoundValuesCore>(moved.query_cores()[query.core_begin]);
      ASSERT_EQ(3U, values.rows.size());
      ASSERT_EQ(2U, values.chunks.size());
      EXPECT_EQ(BoundValuesEvaluationSchedule::ConsumerFiltered, values.chunks[0].schedule);
      EXPECT_EQ(BoundValuesEvaluationSchedule::ProducerEager, values.chunks[1].schedule);
    }
  }
}
}  // namespace
}  // namespace modern_sqlite
