#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(ReadLowering, RetainsOriginalChildrenAndFlagsWhenRecursiveSelectionKeepsTheParent) {
  for (const std::string_view sql : {
           "SELECT (?1 OR 0) OR (?2 AND 1)",
           "SELECT ((SELECT ?1) OR 0) OR (?2 AND 1)",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, TestCatalog());
    const auto expressions = plan.logical_plan().bound_select().expressions();
    const auto results = plan.logical_plan().bound_select().result_columns();
    ASSERT_EQ(1U, results.size());
    const auto root = results[0].expression;
    const auto parent = std::get<BoundBinaryExpression>(expressions[root.value()].payload);
    const auto left = std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload);
    const auto right = std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload);
    const auto flags = expressions[root.value()].properties.has_subquery_flag;
    for (int attempt = 0; attempt < 2; ++attempt) {
      const auto lowered = LowerPlan(plan);
      ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
      const auto& retained = std::get<BoundBinaryExpression>(expressions[root.value()].payload);
      EXPECT_EQ(parent.left, retained.left);
      EXPECT_EQ(parent.right, retained.right);
      EXPECT_EQ(left.left,
                std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload).left);
      EXPECT_EQ(left.right,
                std::get<BoundBinaryExpression>(expressions[parent.left.value()].payload).right);
      EXPECT_EQ(right.left,
                std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload).left);
      EXPECT_EQ(right.right,
                std::get<BoundBinaryExpression>(expressions[parent.right.value()].payload).right);
      EXPECT_EQ(flags, expressions[root.value()].properties.has_subquery_flag);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, MatchesNativeLogicalQueryValueCallbackWork) {
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    std::optional<std::int64_t> value;
  };
  const std::array cases{
      Case{"SELECT trace_argument(10) OR (0 OR 1)", {}, 1},
      Case{"SELECT (1 OR 1) OR trace_key(0)", {}, 1},
      Case{"SELECT (SELECT trace_argument(10)) OR (0 OR 1)", {}, 1},
      Case{"SELECT trace_argument(10) OR ((SELECT trace_key(0)) OR 1)", {}, 1},
      Case{"SELECT trace_argument(0) OR (trace_key(1) OR 0)", {"argument", "key"}, 1},
      Case{"SELECT trace_argument(NULL) OR (trace_filter(0) AND 1)",
           {"argument", "filter"},
           std::nullopt},
      Case{"SELECT (SELECT trace_argument(10)) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT trace_key(1) OR (SELECT trace_argument(10))", {"key"}, 1},
      Case{"SELECT (SELECT trace_argument(10)) AND trace_filter(0)", {"filter"}, 0},
      Case{"SELECT trace_filter(0) AND (SELECT trace_argument(10))", {"filter"}, 0},
      Case{"SELECT (SELECT trace_key(1)) OR (SELECT trace_argument(10))", {"key"}, 1},
      Case{"SELECT (SELECT trace_filter(0)) AND (SELECT trace_argument(10))", {"filter"}, 0},
      Case{"SELECT trace_argument(10) OR trace_key(1)", {"argument", "key"}, 1},
      Case{"SELECT NULL OR (SELECT trace_filter(0))", {"filter"}, std::nullopt},
      Case{"SELECT NULL AND (SELECT trace_key(1))", {"key"}, std::nullopt},
      Case{"SELECT ((SELECT trace_argument(10)) COLLATE BINARY) OR trace_key(1)",
           {"argument", "key"},
           1},
      Case{"SELECT trace_key(1) OR ((SELECT trace_argument(10)) COLLATE BINARY)",
           {"key", "argument"},
           1},
      Case{"SELECT (+(SELECT trace_argument(10))) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT likely((SELECT trace_argument(10))) OR trace_key(1)", {"key"}, 1},
      Case{"SELECT trace_argument(-12) OR (SELECT failing())", {"argument"}, 1},
      Case{"SELECT trace_argument(NULL) OR (SELECT trace_key(0))",
           {"argument", "key"},
           std::nullopt},
  };
  const CustomEnvironment custom;
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    callback_count = 0;
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows[0].size());
    if (test.value.has_value()) {
      ExpectInteger(rows[0][0], *test.value);
    } else {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    }
    EXPECT_EQ(test.trace, callback_trace);
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsScalarValuesAndConstantGuardsEager) {
  const CustomEnvironment custom;
  callback_count = 0;
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT id>0 OR failing() FROM items", custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT id FROM items WHERE id<0 AND deterministic_failing()",
                                custom.Binder(), custom.Vm())),
      std::runtime_error);
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsEmptyRowIdRangeBeforeResidualErrors) {
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE (NULL OR abs(id-id-9223372036854775807-1)) AND id<0 "
                      "ORDER BY id")
                  .empty());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesRowIdRangesAcrossAggregateConsumers) {
  const auto global = Execute("SELECT count(),sum(id) FROM items WHERE id>1 AND id<=3");
  ASSERT_EQ(1U, global.size());
  EXPECT_EQ(2, global[0][0].integer_value());
  EXPECT_EQ(5, global[0][1].integer_value());

  const auto extremum = Execute("SELECT max(id) FROM items WHERE id<3");
  ASSERT_EQ(1U, extremum.size());
  EXPECT_EQ(2, extremum[0][0].integer_value());

  const auto grouped = Execute("SELECT id,count() FROM items WHERE id>=2 GROUP BY id ORDER BY id");
  ASSERT_EQ(2U, grouped.size());
  EXPECT_EQ(2, grouped[0][0].integer_value());
  EXPECT_EQ(1, grouped[0][1].integer_value());
  EXPECT_EQ(3, grouped[1][0].integer_value());
  EXPECT_EQ(1, grouped[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesRowIdRangesAcrossCompoundArms) {
  const auto rows = Execute(
      "SELECT id FROM items WHERE id<3 "
      "UNION ALL SELECT id FROM items WHERE id>2 ORDER BY id");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, UsesRowIdAccessInDemandOneCompoundArms) {
  const auto client = Execute("SELECT id FROM items WHERE id<3 UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, client.size());
  EXPECT_EQ(1, client[0][0].integer_value());

  const auto point = Execute("SELECT id FROM items WHERE id=1 UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, point.size());
  EXPECT_EQ(1, point[0][0].integer_value());

  const auto filtered = Execute(
      "SELECT id FROM items WHERE id<4 AND name='missing' "
      "UNION SELECT 99 LIMIT 1");
  ASSERT_EQ(1U, filtered.size());
  EXPECT_EQ(99, filtered[0][0].integer_value());

  const auto exists = Execute(
      "SELECT EXISTS(SELECT id FROM items WHERE id<0 "
      "UNION SELECT id FROM items WHERE id<0 LIMIT 1)");
  ASSERT_EQ(1U, exists.size());
  EXPECT_EQ(0, exists[0][0].integer_value());
  const auto point_exists = Execute(
      "SELECT EXISTS(SELECT id FROM items WHERE id=99 "
      "UNION SELECT id FROM items WHERE id=98 LIMIT 1)");
  ASSERT_EQ(1U, point_exists.size());
  EXPECT_EQ(0, point_exists[0][0].integer_value());

  const auto scalar = Execute(
      "SELECT (SELECT id FROM items WHERE id<0 "
      "UNION SELECT id FROM items WHERE id<0 LIMIT 1)");
  ASSERT_EQ(1U, scalar.size());
  EXPECT_EQ(SqlValueType::Null, scalar[0][0].type());
  const auto point_scalar = Execute(
      "SELECT (SELECT id FROM items WHERE id=99 "
      "UNION SELECT id FROM items WHERE id=98 LIMIT 1)");
  ASSERT_EQ(1U, point_scalar.size());
  EXPECT_EQ(SqlValueType::Null, point_scalar[0][0].type());
}

TEST_F(ReadLoweringAggregateIntegration, UsesUniqueShortcutsAcrossOrdinaryCompoundCores) {
  for (const std::string_view sql :
       {"SELECT DISTINCT id FROM items WHERE name=(SELECT name FROM items WHERE id=1)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "LIMIT 1",
        "SELECT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "UNION SELECT 99,NULL LIMIT +1",
        "SELECT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "UNION ALL SELECT 99,NULL ORDER BY 1 LIMIT 1"}) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
  }
  for (const std::string_view sql :
       {"SELECT DISTINCT id,score FROM items WHERE name='missing'",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=99)",
        "SELECT DISTINCT id,score FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
        "AND id<0"}) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(Execute(sql).empty());
  }

  const auto compound = Execute(
      "SELECT id FROM items WHERE name=(SELECT name FROM items WHERE id=1) "
      "UNION ALL SELECT count() FROM items WHERE id=99");
  ASSERT_EQ(2U, compound.size());
  EXPECT_EQ(1, compound[0][0].integer_value());
  EXPECT_EQ(0, compound[1][0].integer_value());
}

TEST_F(ReadLoweringJoin, EvaluatesNativeAccessKeysOncePerOuterRow) {
  const CustomEnvironment custom;
  for (const std::string_view sql :
       {"SELECT count() FROM items a CROSS JOIN items b ON b.id=trace_key(a.id)",
        "SELECT count() FROM items a CROSS JOIN items b WHERE b.id=trace_key(a.id)",
        "SELECT count() FROM items a CROSS JOIN items b ON b.name=trace_key(a.name)"}) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(3U, callback_trace.size());
  }
}

TEST_F(ReadLoweringAggregateIntegration, AppliesSqliteRowIdRangeKeyConversions) {
  const auto ids = [&](std::string_view sql, SqlValue key) {
    std::array<SqlValue, 1> parameters{std::move(key)};
    const auto rows = Execute(sql, BindEnvironment::Core(), VmEnvironment::Core(), parameters);
    std::vector<std::int64_t> result;
    result.reserve(rows.size());
    for (const auto& row : rows) {
      result.push_back(*row[0].integer_value());
    }
    return result;
  };

  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1}),
            ids("SELECT id FROM items WHERE id<?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(1.5)));
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Real(-0.5)));
  EXPECT_TRUE(ids("SELECT id FROM items WHERE id<?1 ORDER BY id", SqlValue::Real(-0.5)).empty());
  EXPECT_EQ((std::vector<std::int64_t>{2, 3}),
            ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Text("1.5")));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Text("not-numeric")).empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Text("not-numeric")));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>?1 ORDER BY id", SqlValue::Blob(ByteBuffer{ByteCount{1}}))
          .empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<?1 ORDER BY id",
                SqlValue::Blob(ByteBuffer{ByteCount{1}})));
  EXPECT_TRUE(ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue{}).empty());

  const double infinity = std::numeric_limits<double>::infinity();
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(infinity)));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(infinity)).empty());
  EXPECT_EQ((std::vector<std::int64_t>{1, 2, 3}),
            ids("SELECT id FROM items WHERE id>=?1 ORDER BY id", SqlValue::Real(-infinity)));
  EXPECT_TRUE(
      ids("SELECT id FROM items WHERE id<=?1 ORDER BY id", SqlValue::Real(-infinity)).empty());
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesRowIdRangeEndOnlyAfterPositioning) {
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE id>99 AND id<abs(-9223372036854775808)")
                  .empty());
  EXPECT_TRUE(Execute("SELECT id FROM items "
                      "WHERE id>NULL AND id<abs(-9223372036854775808)")
                  .empty());
  EXPECT_TRUE(Execute("SELECT id,count() FROM items "
                      "WHERE (NULL OR abs(id-id-9223372036854775807-1)) AND id<0 "
                      "GROUP BY id ORDER BY id")
                  .empty());
}

TEST_F(ReadLoweringAggregateIntegration, ReusesGroupedKeysInConditionalBranches) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT volatile_counter()>3 AS k,count() FROM items "
      "GROUP BY 1 HAVING k OR count()=0",
      custom.Binder(), custom.Vm());
  EXPECT_TRUE(rows.empty());
  EXPECT_EQ(3U, callback_count);
}

TEST_F(ReadLoweringAutomaticJoin, UsesNativePartialConstructionWithoutConsumingItsResidual) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    std::int64_t rows;
    std::size_t calls;
  };
  for (const Case& test : {
           Case{"SELECT count() FROM items a CROSS JOIN items b "
                "WHERE b.score IS a.score AND deterministic_trace(b.id)>1",
                3, 7},
           Case{"SELECT count() FROM items a CROSS JOIN items b "
                "WHERE b.score IS a.score AND trace_argument(b.id)>1",
                3, 0},
           Case{"SELECT count() FROM items a LEFT JOIN items b "
                "ON b.score IS a.score AND deterministic_trace(b.id)>1",
                4, 7},
           Case{"SELECT count() FROM items a LEFT JOIN items b "
                "ON b.score IS a.score WHERE deterministic_trace(b.id)>1",
                3, 4},
       }) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(test.rows, rows[0][0].integer_value());
    EXPECT_EQ(test.calls, callback_count);
    EXPECT_EQ(test.calls == 0U ? 4U : 0U, callback_trace.size());
  }
}

TEST_F(ReadLoweringJoinedPhase, KeepsDeclaredFieldsWhenCrossRightSourcesAreReordered) {
  const auto rows = Execute(
      "SELECT a.id,b.id,c.id FROM key_rows a CROSS JOIN key_rows b "
      "JOIN probe_rows c ON c.id=a.id WHERE a.id<=3 ORDER BY a.id,b.id,c.id");
  constexpr std::size_t kOuterRows = 3;
  constexpr std::size_t kInnerRows = 12;
  ASSERT_EQ(kOuterRows * kInnerRows, rows.size());
  for (std::size_t row = 0; row < rows.size(); ++row) {
    const auto outer = static_cast<std::int64_t>(row / kInnerRows + 1U);
    EXPECT_EQ(outer, rows[row][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(row % kInnerRows + 1U), rows[row][1].integer_value());
    EXPECT_EQ(outer, rows[row][2].integer_value());
  }
}

TEST_F(ReadLoweringJoinedPhase, MatchesJoinedOnReadinessAndCandidateMissPhases) {
  constexpr std::string_view kOverflow = "abs(-9223372036854775808)";
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN empty_key_rows b ON " +
                                std::string{kOverflow} + " AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM empty_key_rows a JOIN key_rows b ON " +
                                std::string{kOverflow} + " AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN empty_key_rows b "
                                "ON abs(a.id-a.id-9223372036854775807-1) AND b.id=a.id+1000")),
      std::runtime_error);

  const auto left = Execute(
      "SELECT count() FROM key_rows a LEFT JOIN key_rows b "
      "ON abs(-9223372036854775808) AND b.id=a.id+1000");
  ASSERT_EQ(1U, left.size());
  EXPECT_EQ(12, left[0][0].integer_value());

  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a LEFT JOIN empty_key_rows b "
                                "ON a.id<0 AND b.id=abs(a.id-a.id-9223372036854775807-1)")),
      std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                                "ON b.id=abs(a.id-a.id-9223372036854775807-1) AND b.id=a.id+1000")),
      std::runtime_error);
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                           "ON b.id=iif(a.id>0,abs(-9223372036854775808),1) AND b.id=a.id+1000")),
               std::runtime_error);
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows b "
                                "ON b.id=(SELECT abs(-9223372036854775808)) AND b.id=a.id+1000")),
      std::runtime_error);

  for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(join);
    const auto rows = Execute(
        "SELECT count() FROM key_rows a JOIN empty_key_rows x "
        "ON abs(a.id-a.id-9223372036854775807-1) " +
        std::string{join} + " key_rows b ON x.id=b.id");
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(12, rows[0][0].integer_value());
  }
  const auto source_free = Execute(
      "SELECT count() FROM key_rows a JOIN empty_key_rows x "
      "ON abs(-9223372036854775808) RIGHT JOIN key_rows b ON x.id=b.id");
  ASSERT_EQ(1U, source_free.size());
  EXPECT_EQ(12, source_free[0][0].integer_value());
  EXPECT_THROW(static_cast<void>(Execute("SELECT count() FROM key_rows a JOIN key_rows x "
                                         "ON abs(a.id-a.id-9223372036854775807-1) "
                                         "RIGHT JOIN key_rows b ON x.id=b.id")),
               std::runtime_error);
}

TEST_F(ReadLoweringJoinedPhase, UsesNativeProbeAffinityForStoredEquality) {
  const auto rows = Execute(
      "SELECT p.id,b.id FROM probe_rows p JOIN key_rows b "
      "ON b.text_key=p.raw_key ORDER BY p.id,b.id");
  constexpr std::array<std::array<std::int64_t, 2>, 4> kExpected{{
      {2, 4},
      {2, 5},
      {4, 8},
      {4, 9},
  }};
  ASSERT_EQ(kExpected.size(), rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(kExpected[index][0], rows[index][0].integer_value());
    EXPECT_EQ(kExpected[index][1], rows[index][1].integer_value());
  }
}

TEST_F(ReadLoweringJoinedPhase, AppliesProbeAffinitiesIndependentlyToRangeBounds) {
  const auto open = Execute(
      "SELECT p.id,count(b.id) FROM probe_rows p JOIN key_rows b "
      "ON b.text_key>p.raw_key GROUP BY p.id ORDER BY p.id");
  constexpr std::array<std::array<std::int64_t, 2>, 4> kOpen{{
      {1, 9},
      {2, 4},
      {4, 2},
      {5, 2},
  }};
  ASSERT_EQ(kOpen.size(), open.size());
  for (std::size_t row = 0; row < open.size(); ++row) {
    EXPECT_EQ(kOpen[row][0], open[row][0].integer_value());
    EXPECT_EQ(kOpen[row][1], open[row][1].integer_value());
  }
  const auto closed = Execute(
      "SELECT p.id,count(b.id) FROM probe_rows p JOIN key_rows b "
      "ON b.text_key>p.raw_key AND b.text_key<'same' GROUP BY p.id ORDER BY p.id");
  ASSERT_EQ(2U, closed.size());
  EXPECT_EQ(1, closed[0][0].integer_value());
  EXPECT_EQ(7, closed[0][1].integer_value());
  EXPECT_EQ(2, closed[1][0].integer_value());
  EXPECT_EQ(2, closed[1][1].integer_value());
}

TEST_F(ReadLoweringJoinedPhase, EvaluatesStoredEndKeysOnlyAfterSuccessfulPositioning) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view sql;
    std::size_t rows = 0;
    bool null_extended = false;
  };
  for (const Case& test : {
           Case{"SELECT default_text,numeric_key FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT payload FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT count(),sum(numeric_key) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT count(payload) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT min(numeric_key) FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()",
                1},
           Case{"SELECT DISTINCT default_text FROM key_rows "
                "WHERE default_text='zzzz' AND numeric_key<failing()"},
           Case{"SELECT p.id,b.payload FROM probe_rows p CROSS JOIN key_rows b "
                "WHERE p.id=1 AND b.default_text='zzzz' AND b.numeric_key<failing()"},
           Case{"SELECT text_key,numeric_key FROM empty_key_rows "
                "WHERE text_key<'x' AND text_key>failing()"},
           Case{"SELECT text_key,numeric_key FROM empty_key_rows "
                "WHERE text_key>'x' AND text_key<failing() ORDER BY text_key ASC"},
           Case{"SELECT payload FROM key_rows "
                "WHERE default_text='fallback' AND numeric_key<NULL"},
           Case{"SELECT count(payload) FROM key_rows "
                "WHERE default_text='fallback' AND numeric_key<NULL",
                1},
           Case{"SELECT p.id,b.payload FROM probe_rows p LEFT JOIN key_rows b "
                "ON b.default_text='fallback' AND b.numeric_key<NULL WHERE p.id=1",
                1, true},
       }) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    std::vector<std::vector<SqlValue>> rows;
    EXPECT_NO_THROW(rows = Execute(test.sql, custom.Binder(), custom.Vm()));
    EXPECT_EQ(test.rows, rows.size());
    EXPECT_EQ(0U, callback_count);
    if (test.null_extended) {
      ASSERT_EQ(1U, rows.size());
      ASSERT_EQ(2U, rows[0].size());
      EXPECT_EQ(1, rows[0][0].integer_value());
      EXPECT_EQ(SqlValueType::Null, rows[0][1].type());
    }
  }
  for (const std::string_view sql :
       {"SELECT default_text,numeric_key FROM key_rows "
        "WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT payload FROM key_rows WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT min(numeric_key) FROM key_rows "
        "WHERE default_text='fallback' AND numeric_key<failing()",
        "SELECT default_text,numeric_key FROM key_rows "
        "WHERE default_text='aaaa' AND numeric_key<failing()"}) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    EXPECT_THROW(static_cast<void>(Execute(sql, custom.Binder(), custom.Vm())), std::runtime_error);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringJoinedPhase, EvaluatesCompositeKeysInPhysicalPrefixOrder) {
  const CustomEnvironment custom;
  for (const std::string_view sql :
       {"SELECT text_key,numeric_key FROM key_rows "
        "WHERE numeric_key=trace_argument(1) AND text_key=trace_key('a')",
        "SELECT payload FROM key_rows "
        "WHERE numeric_key=trace_argument(1) AND text_key=trace_key('a')",
        "SELECT p.id,b.payload FROM probe_rows p CROSS JOIN key_rows b WHERE p.id=1 "
        "AND b.numeric_key=trace_argument(1) AND b.text_key=trace_key('a')"}) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    static_cast<void>(Execute(sql, custom.Binder(), custom.Vm()));
    EXPECT_EQ((std::vector<std::string>{"key", "argument"}), callback_trace);
  }
}

TEST_F(ReadLoweringAutomaticJoin,
       PreservesAutomaticSourcesAcrossOrderingDistinctAndAggregateConsumers) {
  const auto ordered = Execute(
      "SELECT a.id,b.id,c.id,b.score,c.name FROM items a JOIN items b ON b.score IS a.score "
      "JOIN items c ON c.score IS b.score WHERE a.id<=3 ORDER BY a.id DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, ordered.size());
  for (std::size_t row = 0; row < ordered.size(); ++row) {
    const auto id = static_cast<std::int64_t>(2U - row);
    for (std::size_t field = 0; field < 3U; ++field) {
      EXPECT_EQ(id, ordered[row][field].integer_value());
    }
    EXPECT_EQ(SqlValueType::Real, ordered[row][3].type());
    EXPECT_EQ(row == 0U ? 3.0 : 1.5, ordered[row][3].real_value());
    EXPECT_EQ(row == 0U ? "beta" : "alpha", TextBytes(ordered[row][4]));
  }
  const auto distinct = Execute(
      "SELECT DISTINCT b.name FROM items a JOIN items b ON b.score IS a.score WHERE a.id<=3 "
      "UNION SELECT 'tail' ORDER BY 1");
  ASSERT_EQ(4U, distinct.size());
  const std::array<std::string_view, 4> names{"alpha", "beta", "gamma", "tail"};
  for (std::size_t row = 0; row < distinct.size(); ++row) {
    EXPECT_EQ(names[row], TextBytes(distinct[row][0]));
  }
  const auto grouped = Execute(
      "SELECT a.id,count(DISTINCT b.score),group_concat(c.name ORDER BY c.id) "
      "FROM items a LEFT JOIN items b ON b.score IS a.score "
      "JOIN items c ON c.score IS b.score WHERE a.id<=3 GROUP BY a.id ORDER BY a.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t row = 0; row < grouped.size(); ++row) {
    EXPECT_EQ(static_cast<std::int64_t>(row + 1U), grouped[row][0].integer_value());
    EXPECT_EQ(row == 2U ? 0 : 1, grouped[row][1].integer_value());
    EXPECT_EQ(names[row], TextBytes(grouped[row][2]));
  }
  const auto global = Execute(
      "SELECT count(b.id),sum(b.score) FROM items a JOIN items b ON b.score IS a.score "
      "WHERE a.id<=3");
  ASSERT_EQ(1U, global.size());
  EXPECT_EQ(3, global[0][0].integer_value());
  EXPECT_EQ(4.5, global[0][1].real_value());
}

TEST_F(ReadLoweringAutomaticJoin, KeepsAutomaticPrivateDemandAndUnenteredSourcesLazy) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT (SELECT b.name FROM items a JOIN items b ON b.score IS a.score "
      "WHERE a.id<=3 ORDER BY b.id DESC LIMIT 1 OFFSET 1),"
      "EXISTS(SELECT failing() FROM items a JOIN items b ON b.score IS a.score),"
      "coalesce(9,(SELECT failing() FROM items a JOIN items b ON b.score IS a.score))",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("beta", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(9, rows[0][2].integer_value());
  EXPECT_EQ(0U, callback_count);
  EXPECT_TRUE(Execute("SELECT failing() FROM items a JOIN items b ON b.score IS a.score "
                      "LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_TRUE(Execute("SELECT failing() FROM items a JOIN items b ON b.score IS a.score "
                      "WHERE a.id<0 AND failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(PlanLowering, UsesTypedReadRegionsForFlatNestedQueryCalls) {
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT (SELECT id FROM items)),EXISTS(SELECT 1 FROM items)", TestCatalog());
  ASSERT_EQ(3U, program.subroutines().size());
  EXPECT_EQ(program.subroutines().size(), program.once_site_count());
  EXPECT_EQ(2U, program.cursors().size());
  EXPECT_EQ(2U, program.verification_metrics().maximum_subroutine_depth);
  const auto instructions = program.instructions();
  const auto* entry = std::get_if<JumpInstruction>(&instructions.front());
  ASSERT_NE(nullptr, entry);
  const std::size_t construction = entry->target.value();
  ASSERT_LT(construction, instructions.size());
  EXPECT_EQ(program.subroutines().size() + 1U, instructions.size() - construction);
  for (std::size_t index = construction; index + 1U < instructions.size(); ++index) {
    const auto* initialized = std::get_if<LoadConstantInstruction>(&instructions[index]);
    ASSERT_NE(nullptr, initialized);
    EXPECT_EQ(SqlValueType::Null, program.constant(initialized->constant).type());
  }
  const auto* continuation = std::get_if<JumpInstruction>(&instructions.back());
  ASSERT_NE(nullptr, continuation);
  EXPECT_EQ(1U, continuation->target.value());
  for (const SubroutineDescriptor& subroutine : program.subroutines()) {
    EXPECT_LE(subroutine.end.value(), construction);
  }
  std::size_t result_rows = 0;
  for (const Instruction& instruction : program.instructions()) {
    result_rows += std::holds_alternative<ResultRowInstruction>(instruction) ? 1U : 0U;
  }
  EXPECT_EQ(1U, result_rows);
  for (std::size_t index = 0; index < program.subroutines().size(); ++index) {
    const SubroutineDescriptor& subroutine = program.subroutines()[index];
    EXPECT_EQ(SubroutineKind::Read, subroutine.kind);
    ASSERT_LT(subroutine.entry.value(), subroutine.end.value());
    const auto* once = std::get_if<OnceInstruction>(&instructions[subroutine.entry.value()]);
    ASSERT_NE(nullptr, once);
    EXPECT_EQ(subroutine.end.value() - 1U, once->already_seen_target.value());
    EXPECT_EQ(1, std::ranges::count_if(instructions, [once](const Instruction& instruction) {
                const auto* gate = std::get_if<OnceInstruction>(&instruction);
                return gate != nullptr && gate->site == once->site;
              }));
    for (std::uint32_t address = subroutine.entry.value(); address < subroutine.end.value();
         ++address) {
      EXPECT_FALSE(std::holds_alternative<HaltInstruction>(program.instructions()[address]));
      EXPECT_FALSE(std::holds_alternative<ResultRowInstruction>(program.instructions()[address]));
    }
    const auto* returned = std::get_if<ReturnSubroutineInstruction>(
        &program.instructions()[subroutine.end.value() - 1U]);
    ASSERT_NE(nullptr, returned);
    EXPECT_EQ(SubroutineId{static_cast<std::uint32_t>(index)}, returned->subroutine);
  }
}

TEST_F(ReadLoweringAggregateIntegration, LazilyCachesVolatileUncorrelatedQueriesPerExecution) {
  const CustomEnvironment custom;
  const auto rows =
      Execute("SELECT (SELECT volatile_counter()) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(1U, callback_count);
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    EXPECT_EQ(1, row[0].integer_value());
  }
  const auto next_execution =
      Execute("SELECT (SELECT volatile_counter()) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_EQ(rows.size(), next_execution.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : next_execution) {
    EXPECT_EQ(2, row[0].integer_value());
  }
  callback_count = 0;
  const auto exists =
      Execute("SELECT EXISTS(SELECT failing() FROM Items)", custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, exists.size());
  EXPECT_EQ(1, exists[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  const auto lazy =
      Execute("SELECT coalesce(7,(SELECT failing())) FROM Items", custom.Binder(), custom.Vm());
  ASSERT_EQ(rows.size(), lazy.size());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, InstantiatesIndependentQueryAliasCopies) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();

  callback_count = 0;
  const auto local = Execute("SELECT (SELECT volatile_counter()) AS x FROM Items WHERE x+x>0",
                             custom.Binder(), custom.Vm());
  ASSERT_EQ(count, local.size());
  EXPECT_EQ(3U, callback_count);
  for (const auto& row : local) {
    EXPECT_EQ(3, row[0].integer_value());
  }

  callback_count = 0;
  const auto outer =
      Execute("SELECT (SELECT volatile_counter()) AS x FROM Items WHERE (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(count, outer.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : outer) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto named_group =
      Execute("SELECT (SELECT volatile_counter()) AS x,count() FROM Items GROUP BY x",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, named_group.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(2, named_group[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), named_group[0][1].integer_value());

  callback_count = 0;
  const auto ordinal_group =
      Execute("SELECT (SELECT volatile_counter()),count() FROM Items GROUP BY 1,1", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, ordinal_group.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(1, ordinal_group[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), ordinal_group[0][1].integer_value());

  callback_count = 0;
  const auto compound = Execute(
      "SELECT (SELECT volatile_counter() UNION ALL SELECT 0) AS x "
      "FROM Items WHERE (SELECT x)>0",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, compound.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : compound) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto values =
      Execute("SELECT (VALUES(volatile_counter()),(0)) AS x FROM Items WHERE (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(count, values.size());
  EXPECT_EQ(2U, callback_count);
  for (const auto& row : values) {
    EXPECT_EQ(2, row[0].integer_value());
  }

  callback_count = 0;
  const auto aggregate =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING x>0", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, aggregate.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), aggregate[0][0].integer_value());

  callback_count = 0;
  const auto direct_aggregate_order =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items ORDER BY x", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, direct_aggregate_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), direct_aggregate_order[0][0].integer_value());

  callback_count = 0;
  const auto ordinal_aggregate_order =
      Execute("SELECT sum((SELECT volatile_counter())) FROM Items ORDER BY 1", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, ordinal_aggregate_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), ordinal_aggregate_order[0][0].integer_value());

  callback_count = 0;
  const auto scalar_sibling_order =
      Execute("SELECT sum(Id)+(SELECT volatile_counter()) AS x FROM Items ORDER BY x",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, scalar_sibling_order.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const auto compound_order = Execute(
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "UNION ALL SELECT sum((SELECT volatile_counter())) FROM Items ORDER BY x",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(2U, compound_order.size());
  EXPECT_EQ(4U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), compound_order[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(3U * count), compound_order[1][0].integer_value());

  callback_count = 0;
  const std::string phased_sql =
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "HAVING sum((SELECT volatile_counter()))=" +
      std::to_string(3U * count) + " UNION ALL SELECT 0 ORDER BY x";
  const auto phased = Execute(phased_sql, custom.Binder(), custom.Vm());
  ASSERT_EQ(2U, phased.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(0, phased[0][0].integer_value());
  EXPECT_EQ(static_cast<std::int64_t>(count), phased[1][0].integer_value());

  callback_count = 0;
  const auto ignored_order = Execute(
      "SELECT EXISTS("
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "UNION ALL SELECT 0 ORDER BY x)",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, ignored_order.size());
  EXPECT_EQ(1, ignored_order[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesOuterOwnedAggregatesInOwnerPhases) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();

  callback_count = 0;
  const auto direct = Execute("SELECT (SELECT sum(volatile_counter()+o.id)) FROM Items o",
                              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, direct.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(12, direct[0][0].integer_value());

  callback_count = 0;
  const auto mixed = Execute(
      "SELECT o.id,(SELECT sum(volatile_counter()+i.id+o.id) FROM Items i) "
      "FROM Items o ORDER BY o.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, mixed.size());
  EXPECT_EQ(9U, callback_count);

  callback_count = 0;
  const auto pure_alias =
      Execute("SELECT sum(volatile_counter()) AS x FROM Items HAVING (SELECT x)>0", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, pure_alias.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(6, pure_alias[0][0].integer_value());

  callback_count = 0;
  const auto query_alias =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING (SELECT x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, query_alias.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), query_alias[0][0].integer_value());

  callback_count = 0;
  const auto repeated_alias =
      Execute("SELECT sum((SELECT volatile_counter())) AS x FROM Items HAVING (SELECT x+x)>0",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, repeated_alias.size());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto phases = Execute(
      "SELECT sum((SELECT volatile_counter())) AS x FROM Items "
      "HAVING (SELECT x)=9 ORDER BY (SELECT x)",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, phases.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(static_cast<std::int64_t>(count), phases[0][0].integer_value());

  callback_count = 0;
  const auto discarded =
      Execute("SELECT EXISTS(SELECT 1 ORDER BY sum(volatile_counter()+o.id)) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, discarded.size());
  EXPECT_EQ(1, discarded[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto discarded_surviving_alias = Execute(
      "SELECT EXISTS("
      "SELECT o.Id+volatile_counter() AS x ORDER BY sum(x)"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, discarded_surviving_alias.size());
  EXPECT_EQ(1, discarded_surviving_alias[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto outer_filter = Execute(
      "SELECT (SELECT sum(volatile_counter()) FILTER(WHERE o.Id>0) FROM Items i) "
      "FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, outer_filter.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ(6, outer_filter[0][0].integer_value());

  callback_count = 0;
  const auto outer_order = Execute(
      "SELECT (SELECT group_concat(volatile_counter() ORDER BY o.Id) FROM Items i) "
      "FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, outer_order.size());
  EXPECT_EQ(3U, callback_count);
  EXPECT_EQ("2,1,3", TextBytes(outer_order[0][0]));

  callback_count = 0;
  const auto source_free_order =
      Execute("SELECT (SELECT 1 ORDER BY sum(volatile_counter())) FROM Items", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(count, source_free_order.size());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const auto skipped =
      Execute("SELECT coalesce(1,(SELECT sum(volatile_counter()+o.id))) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, skipped.size());
  EXPECT_EQ(1, skipped[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto exists_zero =
      Execute("SELECT EXISTS(SELECT sum(volatile_counter()+o.Id) LIMIT 0) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, exists_zero.size());
  EXPECT_EQ(0, exists_zero[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto scalar_zero =
      Execute("SELECT (SELECT sum(volatile_counter()+o.Id) LIMIT 0) FROM Items o", custom.Binder(),
              custom.Vm());
  ASSERT_EQ(1U, scalar_zero.size());
  EXPECT_EQ(SqlValueType::Null, scalar_zero[0][0].type());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto direct_order =
      Execute("SELECT (SELECT sum(o.id+(SELECT volatile_counter())) AS x ORDER BY x) FROM Items o",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, direct_order.size());
  EXPECT_EQ(2U, callback_count);
  EXPECT_EQ(9, direct_order[0][0].integer_value());

  callback_count = 0;
  const auto compound_order = Execute(
      "SELECT ("
      "SELECT sum(o.id+(SELECT volatile_counter())) AS x "
      "UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, compound_order.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const auto mixed_direct_order = Execute(
      "SELECT ("
      "SELECT sum((SELECT volatile_counter())+0*o.id)+"
      "sum((SELECT volatile_counter())+0*i.id) AS x "
      "FROM Items i ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, mixed_direct_order.size());
  EXPECT_EQ(4U, callback_count);

  callback_count = 0;
  const auto mixed_compound_order = Execute(
      "SELECT ("
      "SELECT sum((SELECT volatile_counter())+0*o.id)+"
      "sum((SELECT volatile_counter())+0*i.id) AS x "
      "FROM Items i UNION ALL SELECT 0 ORDER BY x"
      ") FROM Items o",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, mixed_compound_order.size());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const auto grouped = Execute(
      "SELECT o.Name,(SELECT sum((SELECT volatile_counter())+o.Id)) "
      "FROM Items o GROUP BY o.Name ORDER BY o.Name",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(count, grouped.size());
  EXPECT_EQ(1U, callback_count);
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 2U), grouped[index][1].integer_value());
  }

  const auto intermediate_alias =
      Execute("SELECT (SELECT sum(o.Id) AS x WHERE (SELECT x)>0) FROM Items o");
  ASSERT_EQ(1U, intermediate_alias.size());
  EXPECT_EQ(6, intermediate_alias[0][0].integer_value());

  const auto nested_discarded = Execute(
      "SELECT EXISTS("
      "SELECT 1 FROM Items i "
      "ORDER BY sum(EXISTS(SELECT 1 ORDER BY sum(i.Id)))"
      ")");
  ASSERT_EQ(1U, nested_discarded.size());
  EXPECT_EQ(1, nested_discarded[0][0].integer_value());

  const auto speculative_compound = Execute(
      "SELECT o.Id,EXISTS("
      "SELECT 0 UNION ALL SELECT sum(i.Id) FROM Items i ORDER BY sum(Id)"
      ") FROM Items o ORDER BY o.Id");
  ASSERT_EQ(count, speculative_compound.size());
  for (std::size_t index = 0; index < speculative_compound.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U),
              speculative_compound[index][0].integer_value());
    EXPECT_EQ(1, speculative_compound[index][1].integer_value());
  }

  const auto capture_rollback = Execute(
      "SELECT count(*) AS x FROM Items o HAVING ("
      "SELECT sum(("
      "SELECT x UNION ALL "
      "SELECT sum(i.Id) FROM Items i ORDER BY sum(Id) LIMIT 1"
      "))"
      ")>0");
  ASSERT_EQ(1U, capture_rollback.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), capture_rollback[0][0].integer_value());

  const auto surviving_alias = Execute(
      "SELECT Id AS x FROM Items GROUP BY Id "
      "HAVING EXISTS(SELECT 1 ORDER BY sum(x)) ORDER BY Id");
  ASSERT_EQ(count, surviving_alias.size());

  const auto source_free_alias =
      Execute("SELECT (SELECT 1 AS y ORDER BY sum(y+o.Id)) FROM Items o");
  ASSERT_EQ(1U, source_free_alias.size());
  EXPECT_EQ(1, source_free_alias[0][0].integer_value());

  const auto discarded_where =
      Execute("SELECT Id FROM Items o WHERE (SELECT 1 ORDER BY sum(o.Id)) ORDER BY Id");
  ASSERT_EQ(count, discarded_where.size());

  const auto discarded_argument = Execute("SELECT sum((SELECT 1 ORDER BY sum(o.Id))) FROM Items o");
  ASSERT_EQ(1U, discarded_argument.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), discarded_argument[0][0].integer_value());

  const auto nested_discarded_where = Execute(
      "SELECT Id FROM Items o "
      "WHERE (SELECT 1 ORDER BY (SELECT sum(o.Id))) ORDER BY Id");
  ASSERT_EQ(count, nested_discarded_where.size());

  const auto nested_discarded_argument =
      Execute("SELECT sum((SELECT 1 ORDER BY (SELECT sum(o.Id)))) FROM Items o");
  ASSERT_EQ(1U, nested_discarded_argument.size());
  EXPECT_EQ(static_cast<std::int64_t>(count), nested_discarded_argument[0][0].integer_value());

  const auto nested_retained =
      Execute("SELECT (SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o");
  ASSERT_EQ(1U, nested_retained.size());
  EXPECT_EQ(1, nested_retained[0][0].integer_value());

  const auto nested_rollback_retained = Execute(
      "SELECT ("
      "SELECT 1 ORDER BY EXISTS(SELECT 1 ORDER BY sum(o.Id))"
      ") FROM Items o");
  ASSERT_EQ(1U, nested_rollback_retained.size());
  EXPECT_EQ(1, nested_rollback_retained[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ReevaluatesConstantAliasContextWithoutSourceFields) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT 1 AS x FROM Items WHERE (SELECT volatile_counter()+x)>0",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(rows.size(), callback_count);
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    EXPECT_EQ(1, row[0].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesAliasContextFrequencyAndSourceFreeCaching) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
  };
  for (const Case& test_case : {
           Case{"SELECT 1 AS x FROM Items ORDER BY (SELECT volatile_counter()+x)", count, count},
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT (SELECT volatile_counter()+x))>0", count,
                count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT x FROM Items WHERE volatile_counter()>0 LIMIT 1)",
                count, count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT 1 FROM Items WHERE volatile_counter()>0 ORDER BY x LIMIT 1)",
                count, count},
           Case{"SELECT 1 AS x FROM Items WHERE "
                "EXISTS(SELECT 1 FROM Items WHERE volatile_counter()>0 LIMIT 1)",
                1, count},
           Case{"SELECT 1 AS x FROM Items a CROSS JOIN Items b "
                "WHERE (SELECT volatile_counter()+x)>0",
                count, count * count},
           Case{"SELECT 1 AS x FROM Items WHERE id=(SELECT volatile_counter()+x)", 1, 1},
       }) {
    SCOPED_TRACE(test_case.sql);
    callback_count = 0;
    const auto rows = Execute(test_case.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(test_case.rows, rows.size());
    EXPECT_EQ(test_case.calls, callback_count);
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      EXPECT_EQ(1, row[0].integer_value());
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesVolatileAliasesOnlyAtReachedSites) {
  const CustomEnvironment custom;
  const std::size_t count = Execute("SELECT id FROM Items").size();
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
  };
  for (const Case& test_case : {
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT x)>0", 2U * count, count},
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT coalesce(1,x))=1", count,
                count},
           Case{"SELECT volatile_counter() AS x FROM Items WHERE (SELECT sum(x) FROM Items)>0",
                count * (count + 1U), count},
           Case{"SELECT (SELECT volatile_counter() AS x WHERE (SELECT x)>0) FROM Items", 2, count},
           Case{"SELECT failing() AS x FROM Items WHERE (SELECT coalesce(1,x))=0", 0, 0},
       }) {
    SCOPED_TRACE(test_case.sql);
    callback_count = 0;
    const auto rows = Execute(test_case.sql, custom.Binder(), custom.Vm());
    EXPECT_EQ(test_case.rows, rows.size());
    EXPECT_EQ(test_case.calls, callback_count);
  }
}

TEST(PlanLowering, KeepsAliasContextsInsideTheirNearestPrivateOwner) {
  struct Case {
    std::string_view sql;
    std::size_t private_queries;
  };
  for (const Case& test_case : {
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT x)>0", 0},
           Case{"SELECT (SELECT 1 AS x WHERE (SELECT x)>0)", 1},
           Case{"SELECT 1 AS x FROM Items WHERE (SELECT (SELECT x))>0", 0},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, TestCatalog());
    EXPECT_EQ(test_case.private_queries, program.subroutines().size());
    EXPECT_EQ(test_case.private_queries, program.verification_metrics().maximum_subroutine_depth);
    EXPECT_FALSE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<ReadFieldInstruction>(instruction);
    }));
  }
}

TEST(PlanLowering, PublishesDeferredLiteralsOnceInTheExistingConstantPool) {
  const auto program = LowerOrThrow(
      "SELECT EXISTS(SELECT 'it''s a retained literal' AS x GROUP BY x,x)", TestCatalog());
  std::size_t copies = 0;
  for (const auto& value : program.constants()) {
    const auto text = value.text_value();
    if (text.has_value() && text->bytes() == "it's a retained literal") {
      ++copies;
    }
  }
  EXPECT_EQ(1U, copies);
  std::size_t loads = 0;
  for (const auto& instruction : program.instructions()) {
    const auto* load = std::get_if<LoadConstantInstruction>(&instruction);
    if (load == nullptr) {
      continue;
    }
    const auto text = program.constant(load->constant).text_value();
    if (text.has_value() && text->bytes() == "it's a retained literal") {
      ++loads;
    }
  }
  EXPECT_GE(loads, 2U);
  const auto ignored =
      LowerOrThrow("SELECT EXISTS(SELECT 'not a value consumer',x'CAFE')", TestCatalog());
  EXPECT_FALSE(std::ranges::any_of(ignored.constants(), [](const SqlValue& value) {
    return value.type() == SqlValueType::Text || value.type() == SqlValueType::Blob;
  }));
}

TEST(PlanLowering, RetainsTypedLiteralMaterializationFailures) {
  PlanLoweringError literal{
      .code = PlanLoweringErrorCode::LiteralMaterialization,
      .cause = std::make_shared<const BindError>(
          BindError{.code = BindErrorCode::InvalidLiteral, .value_requirement = true}),
  };
  EXPECT_EQ(ErrorCode::Generic, literal.base_error_code());
  EXPECT_EQ("literal_materialization", PlanLoweringErrorCodeName(literal.code));
  const PlanLoweringError retained = literal;
  literal = PlanLoweringError{};
  const auto* retained_error = retained.bind_error();
  ASSERT_NE(nullptr, retained_error);
  EXPECT_EQ(BindErrorCode::InvalidLiteral, retained_error->code);
  EXPECT_TRUE(retained_error->value_requirement);
  EXPECT_EQ(nullptr, retained.program_error());
  EXPECT_EQ(
      ErrorCode::Internal,
      (PlanLoweringError{.code = PlanLoweringErrorCode::LiteralMaterialization}).base_error_code());
}

TEST_F(ReadLoweringAggregateIntegration, UsesCanonicalPrivatePointAccessAndStatementGuards) {
  for (const std::int64_t allowed : {0, 1}) {
    const std::array parameters{SqlValue::Integer(allowed)};
    const auto rows = Execute(
        "SELECT (SELECT id FROM Items WHERE ?1 AND id=1),"
        "EXISTS(SELECT Name FROM Items WHERE ?1)",
        BindEnvironment::Core(), VmEnvironment::Core(), parameters);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(2U, rows[0].size());
    if (allowed == 0) {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    } else {
      EXPECT_EQ(1, rows[0][0].integer_value());
    }
    EXPECT_EQ(allowed, rows[0][1].integer_value());
  }
}

TEST(PlanLowering, KeepsInlineCapturesInsideTheirNearestSourceFreeReadRegion) {
  struct Case {
    std::string_view sql;
    std::size_t private_queries;
  };
  for (const Case& test_case : {
           Case{"SELECT (SELECT (SELECT o.name)) FROM items o", 0},
           Case{"SELECT (SELECT (SELECT a.name) FROM items a)", 1},
           Case{"SELECT (SELECT (SELECT o.name)||(SELECT '!')) FROM items o", 1},
       }) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, TestCatalog());
    EXPECT_EQ(test_case.private_queries, program.subroutines().size());
    EXPECT_EQ(test_case.private_queries, program.once_site_count());
    EXPECT_EQ(test_case.private_queries, program.verification_metrics().maximum_subroutine_depth);
    std::size_t output_rows = 0;
    for (const Instruction& instruction : program.instructions()) {
      output_rows += std::holds_alternative<ResultRowInstruction>(instruction) ? 1U : 0U;
    }
    EXPECT_EQ(1U, output_rows);
  }
}

TEST(PlanLowering, ReadsFullUsingCaptureBranchesOnlyAfterTheirNullGuard) {
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT name) FROM items a FULL JOIN items b USING(name)", TestCatalog());
  EXPECT_TRUE(program.subroutines().empty());
  const auto instructions = program.instructions();
  bool guarded_source_read = false;
  for (std::size_t index = 2; index < instructions.size(); ++index) {
    const auto* left = std::get_if<ReadFieldInstruction>(&instructions[index - 2U]);
    const auto* guard = std::get_if<JumpIfInstruction>(&instructions[index - 1U]);
    const auto* right = std::get_if<ReadFieldInstruction>(&instructions[index]);
    if (left != nullptr && guard != nullptr && right != nullptr &&
        guard->condition == JumpCondition::IfNotNull && guard->input == left->output &&
        right->output == left->output && right->cursor != left->cursor &&
        guard->target.value() > index) {
      guarded_source_read = true;
    }
  }
  EXPECT_TRUE(guarded_source_read);
}

TEST_F(ReadLoweringAggregateIntegration,
       ReevaluatesBindingCorrelationsButCachesSourceFreeChildren) {
  const CustomEnvironment custom;
  for (const std::string_view expression : {
           "(SELECT volatile_counter()+o.id)",
           "(SELECT volatile_counter() WHERE o.id IS NOT NULL)",
           "EXISTS(SELECT o.name WHERE volatile_counter()>0)",
           "EXISTS(SELECT 1 WHERE volatile_counter()>0 ORDER BY o.name)",
           "EXISTS(SELECT 1 WHERE volatile_counter()>0 ORDER BY (SELECT o.name))",
           "EXISTS(SELECT (SELECT o.name) WHERE volatile_counter()>0)",
       }) {
    SCOPED_TRACE(expression);
    callback_count = 0;
    const auto rows = Execute("SELECT o.id," + std::string{expression} + " FROM items o",
                              custom.Binder(), custom.Vm());
    ASSERT_GT(rows.size(), 1U);
    EXPECT_EQ(rows.size(), callback_count);
    for (std::size_t index = 0; index < rows.size(); ++index) {
      if (expression.starts_with("EXISTS")) {
        EXPECT_EQ(1, rows[index][1].integer_value());
      } else {
        const std::int64_t rowid = TakeOptional(rows[index][0].integer_value(), "expected rowid");
        const auto expected = static_cast<std::int64_t>(index + 1U) +
                              (expression.find("+o.id") != std::string_view::npos ? rowid : 0);
        EXPECT_EQ(expected, rows[index][1].integer_value());
      }
    }
  }
  callback_count = 0;
  const auto rows = Execute("SELECT o.id,(SELECT o.id+(SELECT volatile_counter())) FROM items o",
                            custom.Binder(), custom.Vm());
  ASSERT_GT(rows.size(), 1U);
  EXPECT_EQ(1U, callback_count);
  for (const auto& row : rows) {
    EXPECT_EQ(TakeOptional(row[0].integer_value(), "expected rowid") + 1, row[1].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ReemitsEachCorrelatedProducerAtLocalAliasSites) {
  const std::array<std::string_view, 20> bodies{
      "SELECT o.id",
      "VALUES(o.id),(o.id+1)",
      "SELECT i.id FROM items i WHERE i.id=o.id",
      "SELECT o.id FROM items i ORDER BY i.name DESC LIMIT ?1",
      "SELECT DISTINCT o.id FROM items i",
      "SELECT DISTINCT o.id FROM items i ORDER BY i.name",
      "SELECT o.id UNION SELECT o.id",
      "SELECT o.id EXCEPT SELECT -1",
      "SELECT o.id UNION ALL SELECT o.id ORDER BY 1 DESC",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT i.id+count(*)-1 FROM items i WHERE i.id=o.id",
      "SELECT i.id FROM items i WHERE i.id=o.id GROUP BY i.id",
      "SELECT i.id FROM items i WHERE i.id=o.id GROUP BY i.name",
      "SELECT DISTINCT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id UNION ALL SELECT o.id",
      "SELECT max(i.id) FROM items i WHERE i.id=o.id EXCEPT SELECT -1",
      "SELECT o.id UNION SELECT max(i.id) FROM items i WHERE i.id=o.id",
      "SELECT b.id FROM items a JOIN items b ON b.id=a.id WHERE a.id=o.id",
      "SELECT max(b.id) FROM items a JOIN items b ON b.id=a.id WHERE a.id=o.id",
      "SELECT id FROM items a FULL JOIN items b USING(id) WHERE a.id=o.id",
  };
  const std::size_t expected_rows = Execute("SELECT id FROM items").size();
  for (const std::string_view body : bodies) {
    SCOPED_TRACE(body);
    const bool parameterized = body.find("?1") != std::string_view::npos;
    for (const std::int64_t limit : {1, -1}) {
      SCOPED_TRACE(limit);
      const std::string sql =
          "SELECT o.id,(" + std::string{body} + ") AS x FROM items o WHERE x IS o.id ORDER BY o.id";
      const std::array parameters{SqlValue::Integer(limit)};
      const auto rows = Execute(
          sql, BindEnvironment::Core(), VmEnvironment::Core(),
          parameterized ? std::span<const SqlValue>{parameters} : std::span<const SqlValue>{});
      ASSERT_EQ(expected_rows, rows.size());
      for (const auto& row : rows) {
        ASSERT_EQ(2U, row.size());
        EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
      }
      if (!parameterized) {
        break;
      }
    }
  }
}

TEST(PlanLowering, PreservesLazyCapturedFieldsAndNativeAggregateSnapshotPhases) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view sql;
    std::size_t rows = 0;
    bool too_large = false;
    std::optional<std::int64_t> integer{};
    std::optional<std::string_view> text{};
  };
  const std::array cases{
      Case{.sql = "SELECT (SELECT coalesce(1,o.Name)) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT coalesce(NULL,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT (SELECT iif(1,1,o.Name)) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT iif(0,1,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT (SELECT o.Name WHERE 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT (SELECT o.Name FROM Plain WHERE 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT (SELECT o.Name LIMIT 0) FROM Items o", .rows = 3},
      Case{.sql = "SELECT EXISTS(SELECT o.Name) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT EXISTS(SELECT 1 ORDER BY o.Name) FROM Items o", .rows = 3, .integer = 1},
      Case{.sql = "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
                  "ON t.rowid=o.id WHERE o.id=1",
           .rows = 1,
           .text = "left"},
      Case{.sql = "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
                  "ON t.rowid=o.id WHERE o.id=2",
           .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT coalesce(1,o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT coalesce(1,o.Name)) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT sum((SELECT coalesce(1,o.Name))) FROM Items o", .rows = 1, .integer = 3},
      Case{.sql = "SELECT sum((SELECT coalesce(1,o.Name))) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT o.Name LIMIT 0) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),(SELECT o.Name EXCEPT SELECT NULL UNION SELECT 1) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT 1 ORDER BY o.Name) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o", .rows = 1, .integer = 3},
      Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o GROUP BY o.id%2",
           .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT (SELECT o.Name)) FROM Items o", .too_large = true},
      Case{.sql = "SELECT count(*),EXISTS(SELECT o.Name UNION SELECT 1) FROM Items o",
           .too_large = true},
      Case{.sql = "SELECT min(o.id),EXISTS(SELECT o.Name) FROM Items o", .too_large = true},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
    Vm vm =
        TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 256}));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, temporary}));
    for (std::size_t index = 0; index < test_case.rows; ++index) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(1U, vm.row().size());
      if (test_case.integer.has_value()) {
        EXPECT_EQ(SqlValueType::Integer, vm.row()[0].type());
        EXPECT_EQ(*test_case.integer, vm.row()[0].integer_value());
      } else if (test_case.text.has_value()) {
        EXPECT_EQ(*test_case.text, TextBytes(vm.row()[0]));
      } else {
        EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
      }
    }
    const auto terminal = vm.Step();
    if (test_case.too_large) {
      ASSERT_FALSE(terminal.has_value());
      EXPECT_EQ(ErrorCode::TooLarge, terminal.error().code());
      EXPECT_EQ(VmState::Error, vm.state());
      EXPECT_TRUE(vm.row().empty());
    } else {
      ASSERT_TRUE(terminal.has_value()) << terminal.error().ToString();
      EXPECT_EQ(VmStep::Done, *terminal);
    }
    RequireStatus(vm.Reset());
  }
  RequireStatus(pager->EndRead());
}

TEST(PlanLowering, OwnsCapturedOverflowValuesBeyondOnePageCacheAndSourceLifetimes) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  struct Case {
    std::string_view sql;
    std::size_t fields;
  };
  for (const Case& test_case : {
           Case{"SELECT o.id,(SELECT o.Name),(SELECT (SELECT o.Name)),"
                "(SELECT i.Name FROM Items i WHERE i.id=o.id) FROM Items o ORDER BY o.id",
                4},
           Case{"SELECT o.id,o.Name AS payload FROM Items o "
                "WHERE (SELECT (SELECT length(payload)))=4096 ORDER BY o.id",
                2},
       }) {
    SCOPED_TRACE(test_case.sql);
    std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const auto temporary = TakeValue(TemporaryStorageFactory::Create(
        vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
    const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &temporary);
    RequireStatus(pager->EndRead());
    pager_database.reset();
    pager = nullptr;
    ASSERT_EQ(3U, rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(test_case.fields, rows[row].size());
      for (std::size_t field = 1; field < test_case.fields; ++field) {
        const ByteView blob = BlobBytes(rows[row][field]);
        ASSERT_EQ(4096U, blob.size());
        EXPECT_EQ(static_cast<std::byte>(row + 1U), blob[0]);
        EXPECT_TRUE(std::ranges::equal(BlobBytes(rows[row][1]), blob));
      }
    }
  }
}

TEST(PlanLowering, SkipsUnreachedOuterOverflowReadsAndReportsTakenIoAndCorruption) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  ByteBuffer corrupt = valid.Clone();
  const auto geometry = TakeValue(BtreePageGeometry::Create(ByteCount{test::kWritePagerPageSize},
                                                            ByteCount{test::kWritePagerPageSize}));
  const auto page = TakeValue(BtreePageView::Parse(
      valid.view().subspan(test::kWritePagerPageSize, test::kWritePagerPageSize), PageNumber{2},
      geometry));
  ASSERT_EQ(BtreePageType::LeafTable, page.type());
  const auto cell = TakeValue(page.cell(0));
  ASSERT_TRUE(cell.first_overflow_page().has_value());
  const auto overflow_offset = static_cast<std::size_t>(cell.first_overflow_page()->value() - 1U) *
                               test::kWritePagerPageSize;
  std::ranges::fill(corrupt.mutable_view().subspan(overflow_offset, 4U), std::byte{0});
  const std::array<std::string_view, 5> queries{
      "SELECT (SELECT coalesce(?1,o.Name)) FROM Items o",
      "SELECT (SELECT iif(?1 IS NULL,o.Name,1)) FROM Items o",
      "SELECT (SELECT coalesce(t.Value,o.Name)) FROM Plain t FULL JOIN Items o "
      "ON o.id=t.rowid-?1 WHERE o.id=1",
      "SELECT EXISTS(SELECT o.Name AS x FROM Items o WHERE "
      "(SELECT coalesce(?1,x)) IS 1)",
      "SELECT EXISTS(SELECT o.Name AS x FROM Items o WHERE "
      "(SELECT iif(?1 IS NULL,x,1)) IS 1)",
  };
  for (std::size_t query = 0; query < queries.size(); ++query) {
    for (const bool corrupt_input : {false, true}) {
      for (const bool taken : {false, true}) {
        const bool full_join = query == 2U;
        const bool existence = queries[query].starts_with("SELECT EXISTS(");
        SCOPED_TRACE(queries[query]);
        SCOPED_TRACE(::testing::Message{} << "corrupt=" << corrupt_input << " taken=" << taken);
        vfs.LoadDatabase(corrupt_input ? corrupt.view() : valid.view());
        std::unique_ptr<BtreeDatabase> pager_database =
            test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
        Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
        ASSERT_NE(nullptr, pager);
        RequireStatus(pager->BeginRead());
        const auto temporary = TakeValue(TemporaryStorageFactory::Create(
            vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
        const BytecodeProgram program = LowerOrThrow(queries[query], catalog);
        Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
        RequireStatus(vm.Bind(ParameterId{0}, full_join ? SqlValue::Integer(taken ? 1 : 0)
                                              : taken   ? SqlValue{}
                                                        : SqlValue::Integer(1)));
        RequireStatus(vm.AttachExecutionContext(
            VmExecutionContext{*pager_database, catalog->version().generation, temporary}));
        if (!corrupt_input) {
          vfs.FailDatabaseReadAfter(full_join ? 2U : 1U, ErrorCode::Io);
        }
        if (taken) {
          const auto failed = vm.Step();
          ASSERT_FALSE(failed.has_value());
          EXPECT_EQ(corrupt_input ? ErrorCode::Corruption : ErrorCode::Io, failed.error().code());
          EXPECT_TRUE(vm.row().empty());
          EXPECT_EQ(VmState::Error, vm.state());
        } else {
          for (std::size_t row = 0; row < (full_join || existence ? 1U : 3U); ++row) {
            ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
            if (full_join) {
              EXPECT_EQ("left", TextBytes(vm.row()[0]));
            } else {
              EXPECT_EQ(1, vm.row()[0].integer_value());
            }
          }
          EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
        }
        RequireStatus(vm.Reset());
        RequireStatus(pager->EndRead());
      }
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesDeepFlatQueryCallGraphs) {
  for (const std::uint32_t depth : {1U, 8U, 43U}) {
    SCOPED_TRACE(depth);
    std::string sql = "SELECT 7";
    for (std::uint32_t index = 0; index < depth; ++index) {
      sql = "SELECT (" + sql + ")";
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    EXPECT_EQ(depth, program.subroutines().size());
    EXPECT_EQ(depth, program.verification_metrics().maximum_subroutine_depth);
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(7, rows[0][0].integer_value());
  }
  for (const std::uint32_t depth : {1U, 8U, 42U}) {
    SCOPED_TRACE(depth);
    std::string sql = "o.id";
    for (std::uint32_t index = 0; index < depth; ++index) {
      sql = "(SELECT " + sql + ")";
    }
    sql = "SELECT o.id," + sql + " FROM items o";
    const BytecodeProgram correlated = LowerOrThrow(sql, catalog());
    EXPECT_TRUE(correlated.subroutines().empty());
    const auto correlated_rows = Execute(sql);
    ASSERT_GT(correlated_rows.size(), 1U);
    for (const auto& row : correlated_rows) {
      EXPECT_EQ(row[0].integer_value(), row[1].integer_value());
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesThePinnedOuterAliasDepthLimit) {
  for (const std::string_view definition : {"1", "o.id"}) {
    std::string expression = "x";
    for (std::size_t depth = 0; depth < 43U; ++depth) {
      expression = "(SELECT " + expression + ")";
    }
    const std::string prefix = "SELECT " + std::string{definition} + " AS x FROM Items o ORDER BY ";
    const auto rows = Execute(prefix + expression);
    ASSERT_GT(rows.size(), 1U);
    for (std::size_t row = 0; row < rows.size(); ++row) {
      EXPECT_EQ(definition == "1" ? 1 : static_cast<std::int64_t>(row + 1U),
                rows[row][0].integer_value());
    }
    const auto rejected =
        BindSelectStatement(ParseTree(prefix + "(SELECT " + expression + ")"), catalog());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, rejected.error().code);
  }
}

TEST(PlanLowering, RecoversCorrelatedQueryIoFailureWithAParentCursorOpen) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(9,'inline-')", catalog), vfs)
          .has_value());
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  for (const std::string_view sql : {
           "SELECT p.Value,(SELECT Name||p.Value FROM Items WHERE id=p.rowid+8) FROM Plain p",
           "SELECT p.Value AS suffix,(SELECT Name||p.Value FROM Items WHERE id=p.rowid+8) "
           "FROM Plain p WHERE "
           "(SELECT Name||suffix FROM Items WHERE id=p.rowid+8) IS NOT NULL",
       }) {
    SCOPED_TRACE(sql);
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_TRUE(program.subroutines().empty());
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(VmState::Error, vm.state());
    EXPECT_TRUE(vm.row().empty());
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ("parent", TextBytes(vm.row()[0]));
    EXPECT_EQ("inline-parent", TextBytes(vm.row()[1]));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(pager->EndRead());
  }
}

TEST(PlanLowering, RecoversPrivateQueryIoFailureWithAParentCursorOpen) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(9,'private')", catalog), vfs)
          .has_value());
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program =
      LowerOrThrow("SELECT Value,(SELECT Name FROM Items WHERE id=9) FROM Plain", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ("parent", TextBytes(vm.row()[0]));
  EXPECT_EQ("private", TextBytes(vm.row()[1]));
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}
}  // namespace
}  // namespace modern_sqlite
