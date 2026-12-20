#include "tests/unit/optimizer/physical_plan_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace physical_plan_test_support;

TEST(PhysicalPlan, DiscoversJoinedIndexFieldsInTheirActualCompoundCore) {
  struct Case {
    std::string_view sql;
    std::size_t indexes;
    bool covering;
    bool range = false;
  };
  const std::array cases{
      Case{.sql = "SELECT Payload FROM Items WHERE id=1 UNION ALL "
                  "SELECT b.Category FROM Items a CROSS JOIN Items b ON b.Category=a.Category",
           .indexes = 1,
           .covering = true},
      Case{.sql = "SELECT Category FROM Items WHERE id=1 UNION ALL "
                  "SELECT b.Payload FROM Items a CROSS JOIN Items b ON b.Category=a.Category",
           .indexes = 1,
           .covering = false},
      Case{.sql = "SELECT Payload FROM Items WHERE id=1 UNION ALL "
                  "SELECT b.Category FROM Items a CROSS JOIN Items b ON b.Category>a.Category",
           .indexes = 1,
           .covering = true,
           .range = true},
      Case{.sql = "SELECT Category FROM Items WHERE id=1 UNION ALL "
                  "SELECT b.Payload FROM Items a CROSS JOIN Items b ON b.Category>a.Category",
           .indexes = 1,
           .covering = false,
           .range = true},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, IndexedCatalog());
    std::size_t indexes = 0;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* index = std::get_if<PhysicalIndexScanNode>(&node.payload); index != nullptr) {
        if (index->equalities.empty() && !index->range.has_value()) {
          EXPECT_TRUE(index->covering);
          continue;
        }
        EXPECT_EQ(1U, index->core_index);
        EXPECT_EQ(test_case.covering, index->covering);
        EXPECT_EQ(test_case.range, index->range.has_value());
        ++indexes;
      }
    }
    EXPECT_EQ(test_case.indexes, indexes);
  }
}

TEST(PhysicalPlan, KeepsJoinedRowidKeysBehindForwardAndOuterPreservationBarriers) {
  struct Case {
    std::string_view sql;
    std::vector<BoundSourceId> lookups;
  };
  const std::array cases{
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b ON b.Name=a.Name "
                  "WHERE b.id IS NULL",
           .lookups = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b ON 1 WHERE a.id=1",
           .lookups = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b ON 1 "
                  "WHERE a.id=1 OR a.id IS NULL",
           .lookups = {}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.id=c.id "
                  "LEFT JOIN Items c ON c.id=a.id",
           .lookups = {BoundSourceId{0}, BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON +b.id=a.id",
           .lookups = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=b.Value", .lookups = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=abs(a.id)",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.key FROM Items a JOIN wr b ON b.key=a.id",
           .lookups = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                  "WHERE a.id=2 AND b.id=a.id",
           .lookups = {BoundSourceId{0}, BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a RIGHT JOIN Items b ON b.id=a.id WHERE a.id=2",
           .lookups = {BoundSourceId{0}, BoundSourceId{1}}},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, TestCatalog());
    std::vector<BoundSourceId> lookups;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
          lookup != nullptr) {
        lookups.push_back(lookup->source);
      }
    }
    EXPECT_EQ(test_case.lookups, lookups);
  }
}

TEST(PhysicalPlan, SelectsComputedJoinedRowidProbesInValueOnlyOnContexts) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a FULL JOIN Items b "
      "ON b.id=a.id+?3 AND a.id<=?1 AND b.id<=?2 "
      "WHERE (a.id<=?1 OR a.id IS NULL) AND (b.id<=?2 OR b.id IS NULL)",
      TestCatalog());
  const auto lookup = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    const auto* point = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return point != nullptr && point->source == BoundSourceId{1};
  });
  ASSERT_NE(plan.nodes().end(), lookup);
  const auto key = std::get<PhysicalRowIdLookupNode>(lookup->payload).key;
  const auto* arithmetic = std::get_if<BoundBinaryExpression>(
      &plan.logical_plan().bound_select().expression(key).payload);
  ASSERT_NE(nullptr, arithmetic);
  EXPECT_EQ(BoundBinaryOperation::Add, arithmetic->operation);
}

TEST(PhysicalPlan, SelectsOnOriginDeterministicScalarRowidProbes) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=abs(a.id)",
           "SELECT a.id,b.id FROM Items a LEFT JOIN Items b "
           "ON b.id=a.id+1 AND abs(a.Value)>0",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_TRUE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
      const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
      return lookup != nullptr && lookup->source == BoundSourceId{1};
    }));
  }

  const PhysicalPlan where_function = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Items b ON 1 WHERE b.id=abs(a.id)", catalog);
  EXPECT_TRUE(std::ranges::any_of(where_function.nodes(), [](const PhysicalNode& node) {
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return lookup != nullptr && lookup->source == BoundSourceId{1};
  }));

  const PhysicalPlan volatile_function =
      OptimizeOrThrow("SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=volatile_key()", catalog,
                      TestEnvironment());
  EXPECT_TRUE(std::ranges::any_of(volatile_function.nodes(), [](const PhysicalNode& node) {
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return lookup != nullptr && lookup->source == BoundSourceId{1};
  }));
}

TEST(PhysicalPlan, UsesTermPhasesForComputedKeysAndSiblingCallbacks) {
  struct Case {
    std::string_view sql;
    std::vector<BoundSourceId> lookups;
  };
  const std::array cases{
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id+1 AND abs(a.Value)>0",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b "
                  "ON b.id=a.id+1 AND (SELECT a.id)>0",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id+1 AND a.Name||a.Name!=''",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id+1 AND iif(a.id>0,1,0)",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id AND abs(a.Value)>0",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=b.Value+1", .lookups = {}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.id=c.id+1 "
                  "LEFT JOIN Items c ON c.id=a.id",
           .lookups = {BoundSourceId{1}, BoundSourceId{2}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b ON 1 "
                  "WHERE b.id=a.id+1",
           .lookups = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b "
                  "ON c.id>0 AND abs(a.Value)>0 JOIN Items c ON c.id=a.id+1000",
           .lookups = {BoundSourceId{2}}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.id=a.id+1000 "
                  "JOIN Items c ON b.id>0 AND abs(a.Value)>0",
           .lookups = {BoundSourceId{1}}},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto plan = OptimizeOrThrow(test_case.sql, TestCatalog());
    std::vector<BoundSourceId> lookups;
    for (const auto& node : plan.nodes()) {
      if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
          lookup != nullptr) {
        lookups.push_back(lookup->source);
      }
    }
    EXPECT_EQ(test_case.lookups, lookups);
  }
}

TEST(PhysicalPlan, AdmitsNumericJoinedRowidShapesAndPreservesOriginOrdering) {
  for (const std::string_view join : {"JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    for (const std::string_view key :
         {"a.id+?1", "?1+a.id", "a.Value-1", "a.id*2", "a.id/2", "a.id%2", "a.id<<1", "a.id>>1",
          "a.id&?1", "a.id|?1", "-a.id", "+a.id", "~a.id", "coalesce(a.id,?1)+1",
          "(a.id+?1) COLLATE NOCASE"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << key);
      const auto plan = OptimizeOrThrow("SELECT a.id,b.id FROM Items a " + std::string{join} +
                                            " Items b ON b.id=" + std::string{key},
                                        TestCatalog());
      EXPECT_TRUE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
        const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
        return lookup != nullptr && lookup->source == BoundSourceId{1};
      }));
    }
  }
  const PhysicalPlan fenced = OptimizeOrThrow(
      "SELECT count() FROM Items a JOIN Items x "
      "ON abs(a.id-a.id-9223372036854775807-1) "
      "RIGHT JOIN Items b ON x.id=b.id",
      TestCatalog());
  const auto fenced_join = std::ranges::find_if(fenced.nodes(), [](const PhysicalNode& node) {
    const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
    return join != nullptr && join->join == SourceJoinKind::Inner;
  });
  ASSERT_NE(fenced.nodes().end(), fenced_join);
  const auto& fenced_predicates =
      std::get<PhysicalNestedLoopJoinNode>(fenced_join->payload).predicates;
  ASSERT_EQ(1U, fenced_predicates.size());
  EXPECT_EQ(std::optional{BoundSourceId{1}}, fenced_predicates[0].source);

  const auto plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Items b ON b.id=a.id+1 AND b.id=?1", TestCatalog());
  const auto lookup = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    const auto* point = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return point != nullptr && point->source == BoundSourceId{1};
  });
  ASSERT_NE(plan.nodes().end(), lookup);
  EXPECT_TRUE(std::holds_alternative<BoundParameterExpression>(
      plan.logical_plan()
          .bound_select()
          .expression(std::get<PhysicalRowIdLookupNode>(lookup->payload).key)
          .payload));

  const auto where = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Items b ON 1 "
      "WHERE b.id=a.id+1 AND b.id=?1",
      TestCatalog());
  const auto where_lookup = std::ranges::find_if(where.nodes(), [](const PhysicalNode& node) {
    const auto* point = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return point != nullptr && point->source == BoundSourceId{1};
  });
  ASSERT_NE(where.nodes().end(), where_lookup);
  EXPECT_TRUE(std::holds_alternative<BoundParameterExpression>(
      where.logical_plan()
          .bound_select()
          .expression(std::get<PhysicalRowIdLookupNode>(where_lookup->payload).key)
          .payload));
}

TEST(PhysicalPlan, UsesNativeExpressionKeysForSingleAndJoinedIndexes) {
  const auto point = OptimizeOrThrow("SELECT Name FROM Items WHERE id=abs(?1)+?2", TestCatalog());
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(point.nodes().front().payload));
  const auto index_plan =
      OptimizeOrThrow("SELECT Category FROM Items WHERE Category=lower(?1)", IndexedCatalog());
  EXPECT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(index_plan.nodes().front().payload));
  for (const bool automatic : {false, true}) {
    const auto joined =
        OptimizeOrThrow("SELECT a.id,b.Score FROM Items a JOIN Items b ON b.Score=a.Score+?1",
                        IndexedCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = automatic});
    EXPECT_TRUE(std::ranges::any_of(joined.nodes(), [](const PhysicalNode& node) {
      const auto* index = std::get_if<PhysicalIndexScanNode>(&node.payload);
      return index != nullptr && index->source == BoundSourceId{1} && !index->equalities.empty();
    }));
  }
}

TEST(PhysicalPlan, RetainsOnConditionsAndPinsLeftReadinessToItsOwnSource) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id FROM Items a JOIN Items b ON b.id=abs(c.id) "
      "LEFT JOIN Items c ON a.id>0 INNER JOIN Items d ON 1",
      TestCatalog());
  const std::array kinds{SourceJoinKind::Inner, SourceJoinKind::Left, SourceJoinKind::Inner};
  const std::array<std::optional<BoundSourceId>, 3> ready{
      BoundSourceId{2},
      BoundSourceId{2},
      std::nullopt,
  };
  const auto cores = plan.logical_plan().bound_select().query_cores();
  const auto& sources = std::get<BoundSelectCore>(cores.front()).table_sources;
  std::size_t index = 0;
  for (std::size_t node_index = 0; node_index < plan.nodes().size(); ++node_index) {
    const PhysicalNode& node = plan.nodes()[node_index];
    if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
        join != nullptr) {
      ASSERT_LT(index, kinds.size());
      EXPECT_EQ(kinds[index], join->join);
      ASSERT_EQ(1U, join->predicates.size());
      EXPECT_EQ(ready[index], join->predicates[0].source);
      ASSERT_TRUE(join->on.has_value());
      EXPECT_EQ(sources[index + 1U].on, join->on);
      const auto* logical =
          std::get_if<LogicalJoinNode>(&plan.logical_plan().nodes()[node_index].payload);
      ASSERT_NE(nullptr, logical);
      EXPECT_EQ(logical->on, join->on);
      ++index;
    }
  }
  EXPECT_EQ(kinds.size(), index);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("NESTED LOOP LEFT JOIN"));
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("NESTED LOOP INNER JOIN"));
  const PhysicalPlan reduced = OptimizeOrThrow(
      "SELECT a.id FROM Items a JOIN Items b ON c.id=b.id "
      "LEFT JOIN Items c ON a.id>0 INNER JOIN Items d ON 1",
      TestCatalog());
  std::size_t reduced_joins = 0;
  for (const PhysicalNode& node : reduced.nodes()) {
    if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
        join != nullptr) {
      EXPECT_EQ(SourceJoinKind::Inner, join->join);
      if (reduced_joins == 1U) {
        ASSERT_EQ(1U, join->predicates.size());
        EXPECT_EQ(std::optional{BoundSourceId{0}}, join->predicates[0].source);
      }
      ++reduced_joins;
    }
  }
  EXPECT_EQ(3U, reduced_joins);
  ASSERT_EQ(1U, reduced.core_access_plans().size());
  EXPECT_EQ(0U, reduced.core_access_plans().front().outer_on_owners);
}

TEST(PhysicalPlan, SeparatesNativeTermFlagsFromTheirOnOccurrenceOwner) {
  for (const std::string_view join : {"LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    for (const std::string_view condition : {"no", "no COLLATE BINARY", "likely(no)"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << condition);
      const PhysicalPlan plan = OptimizeOrThrow("SELECT 0 AS no FROM Items a " + std::string{join} +
                                                    " Items b ON " + std::string{condition},
                                                TestCatalog());
      const auto found = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
      });
      ASSERT_NE(plan.nodes().end(), found);
      const auto& predicates = std::get<PhysicalNestedLoopJoinNode>(found->payload).predicates;
      ASSERT_EQ(1U, predicates.size());
      EXPECT_EQ(0U, predicates[0].conjunct_position);
      EXPECT_FALSE(predicates[0].source.has_value());
      EXPECT_FALSE(predicates[0].consumed_by_access);
      EXPECT_FALSE(predicates[0].outer_on);
      ASSERT_EQ(1U, plan.core_access_plans().size());
      EXPECT_EQ(2U, plan.core_access_plans().front().outer_on_owners);
    }
  }
}

TEST(PhysicalPlan, MatchesNativeJoinReductionRootsAndDeliberateProofMisses) {
  struct Case {
    std::string_view join;
    std::string_view predicate;
    SourceJoinKind expected;
  };
  const std::array cases{
      Case{"LEFT", "", SourceJoinKind::Left},
      Case{"LEFT", " WHERE b.id IS NOT NULL", SourceJoinKind::Inner},
      Case{"LEFT", " WHERE b.id>0", SourceJoinKind::Inner},
      Case{"LEFT", " WHERE abs(b.id)>0", SourceJoinKind::Left},
      Case{"LEFT", " WHERE b.id=2 OR b.id=4", SourceJoinKind::Inner},
      Case{"LEFT", " WHERE b.id=2 OR a.id=1", SourceJoinKind::Left},
      Case{"LEFT", " WHERE b.id IS NOT NULL OR b.id=4", SourceJoinKind::Left},
      Case{"LEFT", " WHERE NOT(b.id=2 AND a.id=2)", SourceJoinKind::Left},
      Case{"LEFT", " WHERE b.id IS NOT NULL AND 1", SourceJoinKind::Inner},
      Case{"LEFT", " WHERE 1 AND b.id IS NOT NULL", SourceJoinKind::Left},
      Case{"RIGHT", " WHERE a.id IS NOT NULL", SourceJoinKind::Inner},
      Case{"RIGHT", " WHERE b.id IS NOT NULL", SourceJoinKind::Right},
      Case{"FULL", " WHERE b.id IS NOT NULL", SourceJoinKind::Right},
      Case{"FULL", " WHERE a.id IS NOT NULL", SourceJoinKind::Left},
      Case{"FULL", " WHERE a.id IS NOT NULL AND b.id IS NOT NULL", SourceJoinKind::Left},
      Case{"FULL", " WHERE b.id IS NOT NULL AND a.id IS NOT NULL", SourceJoinKind::Right},
      Case{"FULL", " WHERE a.id>0 AND b.id>0", SourceJoinKind::Inner},
  };
  const auto catalog = TestCatalog();
  for (const Case& test : cases) {
    SCOPED_TRACE(::testing::Message() << test.join << test.predicate);
    const PhysicalPlan plan =
        OptimizeOrThrow("SELECT a.id,b.id FROM Items a " + std::string{test.join} +
                            " JOIN Items b ON b.id=a.id" + std::string{test.predicate},
                        catalog);
    const auto found = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), found);
    EXPECT_EQ(test.expected, std::get<PhysicalNestedLoopJoinNode>(found->payload).join);
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(
        SourceJoinPreservesLeft(test.expected) || SourceJoinPreservesRight(test.expected) ? 2U : 0U,
        plan.core_access_plans().front().outer_on_owners);
    const auto cores = plan.logical_plan().bound_select().query_cores();
    const auto& declared = std::get<BoundSelectCore>(cores.front()).table_sources[1];
    EXPECT_EQ(test.join == "LEFT"    ? SourceJoinKind::Left
              : test.join == "RIGHT" ? SourceJoinKind::Right
                                     : SourceJoinKind::Full,
              declared.join);
  }
}

TEST(PhysicalPlan, ReducesBeforeHavingTransferAndRetiresOnlyEffectiveOuterOwners) {
  struct Case {
    std::string_view sql;
    SourceJoinKind expected;
  };
  const std::array cases{
      Case{"SELECT b.id AS rid FROM Items a LEFT JOIN Items b ON b.id=a.id "
           "WHERE rid IS NOT NULL",
           SourceJoinKind::Inner},
      Case{"SELECT b.id,count() FROM Items a LEFT JOIN Items b ON b.id=a.id "
           "GROUP BY b.id HAVING b.id IS NOT NULL",
           SourceJoinKind::Left},
      Case{"SELECT a.id,b.id FROM Items a LEFT JOIN Items b ON b.id=a.id "
           "JOIN Items c ON b.id=c.id",
           SourceJoinKind::Inner},
      Case{"SELECT a.id,b.id FROM Items a RIGHT JOIN Items b ON b.id=a.id "
           "JOIN Items c ON a.id=c.id",
           SourceJoinKind::Right},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test.sql, TestCatalog());
    const auto found = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), found);
    EXPECT_EQ(test.expected, std::get<PhysicalNestedLoopJoinNode>(found->payload).join);
  }
}

TEST(PhysicalPlan, PreservesThePinnedNullRowProofDepthOnTheDefaultStack) {
  const auto catalog = TestCatalog();
  for (const std::size_t terms : {256U, 512U, 997U}) {
    SCOPED_TRACE(terms);
    std::string predicate = "b.id>0";
    for (std::size_t index = 1; index < terms; ++index) {
      predicate += " OR b.id>0";
    }
    const PhysicalPlan plan = OptimizeOrThrow(
        "SELECT a.id FROM Items a LEFT JOIN Items b ON b.id=a.id WHERE " + predicate + " LIMIT 0",
        catalog);
    const auto found = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), found);
    EXPECT_EQ(SourceJoinKind::Inner, std::get<PhysicalNestedLoopJoinNode>(found->payload).join);
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(0U, plan.core_access_plans().front().outer_on_owners);
  }
  std::string rejected_predicate = "b.id>0";
  for (std::size_t index = 1; index < 998U; ++index) {
    rejected_predicate += " OR b.id>0";
  }
  const std::string rejected_sql =
      "SELECT a.id FROM Items a LEFT JOIN Items b ON b.id=a.id WHERE " + rejected_predicate +
      " LIMIT 0";
  auto parsed = ParseOne(Utf8View{rejected_sql});
  if (!parsed.has_value()) {
    EXPECT_EQ(ParseErrorCode::ExpressionDepthExceeded, parsed.error().code);
  } else {
    ASSERT_TRUE(parsed->tree.has_value());
    const auto rejected = BindSelectStatement(std::move(*parsed->tree), catalog);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(BindErrorCode::ExpressionDepthExceeded, rejected.error().code);
  }
}

TEST(PhysicalPlan, PublishesExactJoinedPredicatePhasesAndConsumedOnIdentity) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan inner = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Items b "
      "ON abs(-9223372036854775808) AND a.id<0 AND b.id=abs(a.id)",
      catalog);
  const auto inner_join = std::ranges::find_if(inner.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
  });
  ASSERT_NE(inner.nodes().end(), inner_join);
  const auto& inner_predicates =
      std::get<PhysicalNestedLoopJoinNode>(inner_join->payload).predicates;
  ASSERT_EQ(3U, inner_predicates.size());
  EXPECT_EQ(std::nullopt, inner_predicates[0].source);
  EXPECT_EQ(std::optional{BoundSourceId{0}}, inner_predicates[1].source);
  EXPECT_EQ(std::optional{BoundSourceId{1}}, inner_predicates[2].source);
  const auto inner_lookup = std::ranges::find_if(inner.nodes(), [](const PhysicalNode& node) {
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return lookup != nullptr && lookup->source == BoundSourceId{1};
  });
  ASSERT_NE(inner.nodes().end(), inner_lookup);
  const auto& inner_lookup_access = std::get<PhysicalRowIdLookupNode>(inner_lookup->payload);
  ASSERT_TRUE(inner_lookup_access.constraint.has_value());
  EXPECT_EQ(PhysicalPredicateOrigin::On, inner_lookup_access.constraint->origin);
  EXPECT_EQ(inner_predicates[2].predicate, inner_lookup_access.constraint->predicate);

  const PhysicalPlan outer = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a LEFT JOIN Items b "
      "ON abs(-9223372036854775808) AND a.id<0 AND b.id=a.id+1000",
      catalog);
  const auto outer_join = std::ranges::find_if(outer.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
  });
  ASSERT_NE(outer.nodes().end(), outer_join);
  for (const auto& predicate :
       std::get<PhysicalNestedLoopJoinNode>(outer_join->payload).predicates) {
    EXPECT_EQ(std::optional{BoundSourceId{1}}, predicate.source);
  }

  const PhysicalPlan repeated = OptimizeOrThrow(
      "SELECT (b.id=stable_guard(a.id) AND 1) AS x "
      "FROM Items a LEFT JOIN Items b ON x AND x",
      catalog, TestEnvironment());
  const auto repeated_join = std::ranges::find_if(repeated.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
  });
  ASSERT_NE(repeated.nodes().end(), repeated_join);
  const auto& repeated_predicates =
      std::get<PhysicalNestedLoopJoinNode>(repeated_join->payload).predicates;
  ASSERT_EQ(4U, repeated_predicates.size());
  EXPECT_EQ(repeated_predicates[0].predicate, repeated_predicates[2].predicate);
  EXPECT_NE(repeated_predicates[0].conjunct_position, repeated_predicates[2].conjunct_position);
  const auto repeated_lookup = std::ranges::find_if(repeated.nodes(), [](const PhysicalNode& node) {
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
    return lookup != nullptr && lookup->source == BoundSourceId{1};
  });
  ASSERT_NE(repeated.nodes().end(), repeated_lookup);
  const auto& repeated_constraint =
      std::get<PhysicalRowIdLookupNode>(repeated_lookup->payload).constraint;
  ASSERT_TRUE(repeated_constraint.has_value());
  EXPECT_EQ(repeated_predicates[0].conjunct_position, repeated_constraint->conjunct_position);

  const PhysicalPlan ordered_key = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Items b "
      "ON b.id=abs(a.id) AND b.id=a.id+1000",
      catalog);
  const auto ordered_join = std::ranges::find_if(ordered_key.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
  });
  const auto ordered_lookup =
      std::ranges::find_if(ordered_key.nodes(), [](const PhysicalNode& node) {
        const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
        return lookup != nullptr && lookup->source == BoundSourceId{1};
      });
  ASSERT_NE(ordered_key.nodes().end(), ordered_join);
  ASSERT_NE(ordered_key.nodes().end(), ordered_lookup);
  const auto& ordered_predicates =
      std::get<PhysicalNestedLoopJoinNode>(ordered_join->payload).predicates;
  const auto& ordered_constraint =
      std::get<PhysicalRowIdLookupNode>(ordered_lookup->payload).constraint;
  ASSERT_EQ(2U, ordered_predicates.size());
  ASSERT_TRUE(ordered_constraint.has_value());
  EXPECT_EQ(ordered_predicates[0].predicate, ordered_constraint->predicate);
  EXPECT_EQ(ordered_predicates[0].conjunct_position, ordered_constraint->conjunct_position);

  for (const std::string_view sql : {
           "SELECT a.id,b.id FROM Items a JOIN Items b "
           "ON b.id=iif(a.id>0,abs(-9223372036854775808),1) AND b.id=a.id+1000",
           "SELECT a.id,b.id FROM Items a JOIN Items b "
           "ON b.id=(SELECT abs(-9223372036854775808)) AND b.id=a.id+1000",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan barrier = OptimizeOrThrow(sql, catalog);
    EXPECT_TRUE(std::ranges::any_of(barrier.nodes(), [](const PhysicalNode& node) {
      const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&node.payload);
      return lookup != nullptr && lookup->source == BoundSourceId{1};
    }));
  }
}

TEST(PhysicalPlan, KeepsWhereAndSuffixOnAfterTheirRightNullExtensionBarriers) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a RIGHT JOIN Items b ON a.id=b.id "
      "JOIN Items c ON a.id>0 WHERE (a.id>1 OR a.id IS NULL) AND b.id>0",
      TestCatalog());
  std::size_t joins = 0;
  for (const PhysicalNode& node : plan.nodes()) {
    if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
        join != nullptr) {
      ASSERT_EQ(1U, join->predicates.size());
      EXPECT_EQ(std::optional{BoundSourceId{1}}, join->predicates[0].source);
      ++joins;
    } else if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload);
               filter != nullptr) {
      EXPECT_EQ((std::vector{BoundSourceId{1}, BoundSourceId{1}}), filter->predicate_sources);
    }
  }
  EXPECT_EQ(2U, joins);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("NESTED LOOP RIGHT JOIN"));
}

TEST(PhysicalPlan, PreservesEmptyAggregateAccessCoreIndex) {
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT count() UNION ALL SELECT count() FROM Items WHERE 0", TestCatalog());
  const auto scan = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalTableScanNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), scan);
  EXPECT_EQ(1U, std::get<PhysicalTableScanNode>(scan->payload).core_index);
}

TEST(PhysicalPlan, PreservesRowIdAggregateAccessCoreIndex) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT count() UNION ALL SELECT count() FROM Items WHERE rowid=?1", TestCatalog());
  const auto lookup = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalRowIdLookupNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), lookup);
  EXPECT_EQ(1U, std::get<PhysicalRowIdLookupNode>(lookup->payload).core_index);
}

TEST(PhysicalPlan, PreservesIndexedAggregateAccessCoreIndex) {
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT count() UNION ALL SELECT min(Score) FROM Items", IndexedCatalog());
  const auto scan = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), scan);
  EXPECT_EQ(1U, std::get<PhysicalIndexScanNode>(scan->payload).core_index);
}

TEST(PhysicalPlan, SelectsIndexedMinMaxDirectionsAndFallbacks) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  const PhysicalPlan minimum = OptimizeOrThrow("SELECT min(Score) FROM Items", catalog);
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(minimum.nodes().front().payload));
  const auto& minimum_scan =
      std::get<PhysicalIndexScanNode>(minimum.node(PhysicalNodeId{0}).payload);
  EXPECT_EQ(IndexId{1}, minimum_scan.index);
  EXPECT_TRUE(minimum_scan.covering);
  EXPECT_EQ(PhysicalScanDirection::Reverse, minimum_scan.direction);
  const PhysicalAggregateNode& minimum_aggregate = AggregateNode(minimum);
  EXPECT_EQ(PhysicalAggregateStrategy::IndexedMinMax, minimum_aggregate.strategy);
  ASSERT_TRUE(minimum_aggregate.min_max.has_value());
  EXPECT_EQ(PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback,
            minimum_aggregate.min_max->null_strategy);
  EXPECT_FALSE(minimum_aggregate.min_max->argument_fixed_by_equality);
  ASSERT_NE(nullptr, minimum.selected_candidate());
  EXPECT_EQ(std::optional<IndexId>{IndexId{1}}, minimum.selected_candidate()->index);
  EXPECT_EQ(
      "SCAN \"Items\" USING COVERING INDEX \"items_score_desc\" REVERSE\n"
      "AGGREGATE CORE 0 INDEXED MIN/MAX",
      ExplainPhysicalPlan(minimum));

  const PhysicalPlan maximum = OptimizeOrThrow("SELECT max(Score) FROM Items", catalog);
  EXPECT_EQ(PhysicalScanDirection::Forward,
            std::get<PhysicalIndexScanNode>(maximum.nodes().front().payload).direction);

  const PhysicalPlan noncovering = OptimizeOrThrow("SELECT min(Score),Payload FROM Items", catalog);
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(noncovering.nodes().front().payload).covering);
  EXPECT_EQ(PhysicalAggregateStrategy::IndexedMinMax, AggregateNode(noncovering).strategy);

  const PhysicalPlan fixed =
      OptimizeOrThrow("SELECT min(Score) FROM Items WHERE Score=?1", catalog);
  const PhysicalAggregateNode& fixed_aggregate = AggregateNode(fixed);
  ASSERT_TRUE(fixed_aggregate.min_max.has_value());
  EXPECT_TRUE(fixed_aggregate.min_max->argument_fixed_by_equality);

  const PhysicalPlan fixed_null =
      OptimizeOrThrow("SELECT min(Score) FROM Items WHERE Score IS NULL", catalog);
  const PhysicalAggregateNode& fixed_null_aggregate = AggregateNode(fixed_null);
  ASSERT_TRUE(fixed_null_aggregate.min_max.has_value());
  EXPECT_TRUE(fixed_null_aggregate.min_max->argument_fixed_by_equality);
  EXPECT_EQ(PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback,
            fixed_null_aggregate.min_max->null_strategy);

  const PhysicalPlan ranged =
      OptimizeOrThrow("SELECT min(Score) FROM Items WHERE Score>=?1 AND Score<?2", catalog);
  const auto& ranged_scan = std::get<PhysicalIndexScanNode>(ranged.node(PhysicalNodeId{0}).payload);
  EXPECT_EQ(PhysicalScanDirection::Reverse, ranged_scan.direction);
  ASSERT_TRUE(ranged_scan.range.has_value());
  EXPECT_TRUE(ranged_scan.range->lower.has_value());
  EXPECT_TRUE(ranged_scan.range->upper.has_value());

  for (const std::string_view sql : {
           "SELECT min(Score),max(Score) FROM Items",
           "SELECT min(Score) FILTER (WHERE Flag) FROM Items",
           "SELECT min(Score) FROM Items HAVING min(Score)>0",
           "SELECT min(Category COLLATE BINARY) FROM Items",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_EQ(PhysicalAggregateStrategy::Global,
              AggregateNode(OptimizeOrThrow(sql, catalog)).strategy);
  }

  const CatalogSnapshotPtr rowid_catalog = TestCatalog();
  const PhysicalPlan rowid_min = OptimizeOrThrow("SELECT min(id) FROM Items", rowid_catalog);
  EXPECT_EQ(PhysicalScanDirection::Forward,
            std::get<PhysicalTableScanNode>(rowid_min.nodes().front().payload).direction);
  const PhysicalAggregateNode& rowid_min_aggregate = AggregateNode(rowid_min);
  ASSERT_TRUE(rowid_min_aggregate.min_max.has_value());
  EXPECT_EQ(PhysicalMinMaxNullStrategy::None, rowid_min_aggregate.min_max->null_strategy);
  const PhysicalPlan rowid_max = OptimizeOrThrow("SELECT max(_rowid_) FROM Items", rowid_catalog);
  EXPECT_EQ(PhysicalScanDirection::Reverse,
            std::get<PhysicalTableScanNode>(rowid_max.nodes().front().payload).direction);
}

TEST(PhysicalPlan, SelectsOrderedGroupingAndPreservesDeliveredTermOrder) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan permuted =
      OptimizeOrThrow("SELECT Score,Category,count() FROM Items GROUP BY Score,Category", catalog);
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(permuted.nodes().front().payload));
  const auto& scan = std::get<PhysicalIndexScanNode>(permuted.node(PhysicalNodeId{0}).payload);
  EXPECT_EQ(IndexId{0}, scan.index);
  const PhysicalAggregateNode& aggregate = AggregateNode(permuted);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, aggregate.strategy);
  ASSERT_EQ(2U, aggregate.grouping_order.size());
  EXPECT_EQ(1U, aggregate.grouping_order[0].group_term_index);
  EXPECT_EQ(SortOrder::Ascending, aggregate.grouping_order[0].order);
  EXPECT_EQ(BoundNullPlacement::First, aggregate.grouping_order[0].null_placement);
  EXPECT_EQ(0U, aggregate.grouping_order[1].group_term_index);
  EXPECT_EQ(SortOrder::Descending, aggregate.grouping_order[1].order);
  EXPECT_EQ(BoundNullPlacement::Last, aggregate.grouping_order[1].null_placement);

  const PhysicalPlan equality_prefix =
      OptimizeOrThrow("SELECT Score,count() FROM Items WHERE Category=?1 GROUP BY Score", catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(equality_prefix).strategy);
  ASSERT_EQ(1U, AggregateNode(equality_prefix).grouping_order.size());
  EXPECT_EQ(SortOrder::Descending, AggregateNode(equality_prefix).grouping_order[0].order);

  const PhysicalPlan noncovering =
      OptimizeOrThrow("SELECT Category,Payload,count() FROM Items GROUP BY Category", catalog);
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(noncovering.nodes().front().payload).covering);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(noncovering).strategy);

  const PhysicalPlan mismatch = OptimizeOrThrow(
      "SELECT Category COLLATE BINARY,count() FROM Items "
      "GROUP BY Category COLLATE BINARY",
      catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(mismatch).strategy);

  const PhysicalPlan equality_mismatch = OptimizeOrThrow(
      "SELECT Category COLLATE BINARY,count() FROM Items WHERE Category=?1 "
      "GROUP BY Category COLLATE BINARY",
      catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(equality_mismatch).strategy);

  const PhysicalPlan unordered =
      OptimizeOrThrow("SELECT Code,count() FROM Items GROUP BY Code", catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(unordered).strategy);

  const PhysicalPlan expression = OptimizeOrThrow(
      "SELECT lower(Category),count() FROM Items GROUP BY lower(Category)", catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(expression).strategy);

  const PhysicalPlan unmatched_expression = OptimizeOrThrow(
      "SELECT upper(Category),count() FROM Items GROUP BY upper(Category)", catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(unmatched_expression).strategy);

  const PhysicalPlan volatile_group =
      OptimizeOrThrow("SELECT volatile_key(),count() FROM Items GROUP BY volatile_key()", catalog,
                      TestEnvironment());
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(volatile_group).strategy);
}

TEST(PhysicalPlan, EliminatesOnlyProvenAggregateOrdering) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  const PhysicalPlan global =
      OptimizeOrThrow("SELECT count() FROM Items ORDER BY abs(?) ASC NULLS LAST", catalog);
  EXPECT_TRUE(SortNode(global).input_order_satisfied());

  const CatalogSnapshotPtr unordered_catalog = TestCatalog();
  const PhysicalPlan hidden_order =
      OptimizeOrThrow("SELECT count() FROM Items GROUP BY ?1 ORDER BY volatile_key()",
                      unordered_catalog, TestEnvironment());
  EXPECT_TRUE(AggregateNode(hidden_order).at_most_one_row);
  EXPECT_FALSE(SortNode(hidden_order).input_order_satisfied());

  const PhysicalPlan fixed_group_order = OptimizeOrThrow(
      "SELECT abs(?1),count() FROM Items "
      "GROUP BY abs(?1) ORDER BY abs(?1) DESC",
      unordered_catalog);
  EXPECT_TRUE(AggregateNode(fixed_group_order).at_most_one_row);
  EXPECT_TRUE(SortNode(fixed_group_order).input_order_satisfied());

  const PhysicalPlan sorted = OptimizeOrThrow(
      "SELECT Name || '',count() FROM Items "
      "GROUP BY Name || '' ORDER BY Name || '' DESC",
      unordered_catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(sorted).strategy);
  ASSERT_EQ(1U, AggregateNode(sorted).grouping_order.size());
  EXPECT_EQ(SortOrder::Descending, AggregateNode(sorted).grouping_order[0].order);
  EXPECT_EQ(BoundNullPlacement::Last, AggregateNode(sorted).grouping_order[0].null_placement);
  EXPECT_TRUE(SortNode(sorted).input_order_satisfied());

  const PhysicalPlan nondefault_nulls = OptimizeOrThrow(
      "SELECT Name || '',count() FROM Items "
      "GROUP BY Name || '' ORDER BY Name || '' ASC NULLS LAST",
      unordered_catalog);
  EXPECT_FALSE(SortNode(nondefault_nulls).input_order_satisfied());

  const PhysicalPlan reversed = OptimizeOrThrow(
      "SELECT Category,count() FROM Items GROUP BY Category ORDER BY Category DESC", catalog);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(reversed).strategy);
  EXPECT_EQ(PhysicalScanDirection::Reverse,
            std::get<PhysicalIndexScanNode>(reversed.nodes().front().payload).direction);
  EXPECT_EQ(SortOrder::Descending, AggregateNode(reversed).grouping_order[0].order);
  EXPECT_EQ(BoundNullPlacement::Last, AggregateNode(reversed).grouping_order[0].null_placement);
  EXPECT_TRUE(SortNode(reversed).input_order_satisfied());

  const PhysicalPlan permutation = OptimizeOrThrow(
      "SELECT Score,Category,count() FROM Items "
      "GROUP BY Score,Category ORDER BY Score,Category",
      catalog);
  EXPECT_FALSE(SortNode(permutation).input_order_satisfied());

  const PhysicalPlan fixed_prefix = OptimizeOrThrow(
      "SELECT Category,Score,count() FROM Items WHERE Category=?1 "
      "GROUP BY Category,Score ORDER BY Category,Score DESC",
      catalog);
  EXPECT_TRUE(SortNode(fixed_prefix).input_order_satisfied());

  const CatalogSnapshotPtr rowid_catalog = TestCatalog();
  const PhysicalPlan rowid_alias = OptimizeOrThrow(
      "SELECT id,count() FROM Items GROUP BY _rowid_ ORDER BY id DESC", rowid_catalog);
  EXPECT_EQ(PhysicalScanDirection::Reverse,
            std::get<PhysicalTableScanNode>(rowid_alias.nodes().front().payload).direction);
  EXPECT_TRUE(SortNode(rowid_alias).input_order_satisfied());
}

TEST(PhysicalPlan, OptimizesDistinctValuesAndCompoundQueries) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  constexpr std::array<std::string_view, 3> cases{
      "SELECT DISTINCT Name FROM Items",
      "VALUES(1),(2)",
      "SELECT 1 UNION SELECT 2",
  };
  for (const std::string_view sql : cases) {
    SCOPED_TRACE(sql);
    BindSelectResult bound = BindSelectStatement(ParseTree(sql), catalog);
    ASSERT_TRUE(bound.has_value()) << bound.error().detail;
    BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
    ASSERT_TRUE(logical.has_value()) << logical.error().detail;
    OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical));
    ASSERT_TRUE(physical.has_value()) << physical.error().detail;
  }
}

TEST(PhysicalPlan, PublishesCanonicalAdvancedAccessAndMembership) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const PhysicalPlan values = OptimizeOrThrow("VALUES(1),(2)", catalog);
  ASSERT_EQ(1U, values.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalValuesNode>(values.nodes()[0].payload));
  EXPECT_TRUE(values.candidates().empty());
  EXPECT_FALSE(values.selected_candidate_index().has_value());
  EXPECT_EQ(nullptr, values.selected_candidate());
  EXPECT_EQ("VALUES CORE 0", ExplainPhysicalPlan(values));

  const PhysicalPlan distinct =
      OptimizeOrThrow("SELECT DISTINCT Name FROM Items WHERE id=1", catalog);
  ASSERT_EQ(4U, distinct.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(distinct.nodes()[0].payload));
  EXPECT_TRUE(std::holds_alternative<PhysicalFilterNode>(distinct.nodes()[1].payload));
  EXPECT_TRUE(std::holds_alternative<PhysicalProjectionNode>(distinct.nodes()[2].payload));
  const auto& node = std::get<PhysicalDistinctNode>(distinct.nodes()[3].payload);
  EXPECT_EQ(PhysicalDistinctStrategy::EphemeralMembership, node.strategy);
  ASSERT_EQ(1U, distinct.core_access_plans().size());
  EXPECT_EQ(0U, distinct.core_access_plans()[0].core_index);
  ASSERT_NE(nullptr, distinct.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, distinct.selected_candidate()->kind);
  EXPECT_EQ(
      "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid=?)\n"
      "DISTINCT CORE 0 USING EPHEMERAL RELATION",
      ExplainPhysicalPlan(distinct));

  const PhysicalPlan guarded = OptimizeOrThrow(
      "SELECT DISTINCT Name FROM Items WHERE id<0 AND abs(-9223372036854775808)", catalog);
  const auto filter = std::ranges::find_if(guarded.nodes(), [](const PhysicalNode& physical) {
    return std::holds_alternative<PhysicalFilterNode>(physical.payload);
  });
  ASSERT_NE(guarded.nodes().end(), filter);
  const auto& guarded_filter = std::get<PhysicalFilterNode>(filter->payload);
  EXPECT_TRUE(guarded_filter.predicates.empty());
  ASSERT_EQ(1U, guarded_filter.guards.size());
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdRangeNode>(guarded.nodes()[0].payload));
}

TEST(PhysicalPlan, SelectsOrderedStreamDistinctOnlyWhenInputOrderGroupsDuplicates) {
  const CatalogSnapshotPtr indexed = IndexedCatalog();
  const auto strategy_of = [&](std::string_view sql) {
    const PhysicalPlan plan = OptimizeOrThrow(sql, indexed);
    const auto distinct = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalDistinctNode>(node.payload);
    });
    if (distinct == plan.nodes().end()) {
      ADD_FAILURE() << "missing PhysicalDistinctNode for: " << sql;
      return PhysicalDistinctStrategy::EphemeralMembership;
    }
    return std::get<PhysicalDistinctNode>(distinct->payload).strategy;
  };

  // Ordered covering index, DESC index, reversed multi-column permutation, equality prefix,
  // duplicate projection column, range scan, and rowid scan all qualify for kOrderedStream.
  for (const std::string_view sql : {
           "SELECT DISTINCT Flag FROM Items",
           "SELECT DISTINCT Score FROM Items",
           "SELECT DISTINCT Score FROM Items WHERE Score>=10 AND Score<=100",
           "SELECT DISTINCT Category FROM Items",
           "SELECT DISTINCT Category, Score FROM Items",
           "SELECT DISTINCT Score, Category FROM Items",
           "SELECT DISTINCT Score FROM Items WHERE Category='a'",
           "SELECT DISTINCT Flag, Flag FROM Items",
           "SELECT DISTINCT 42, Flag FROM Items",
           "SELECT DISTINCT Flag FROM Items WHERE Flag=?",
           "SELECT DISTINCT id FROM Items",
           "SELECT DISTINCT id FROM Items WHERE id>=1",
           "SELECT DISTINCT Flag FROM Items ORDER BY Flag DESC LIMIT 10",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_EQ(PhysicalDistinctStrategy::OrderedStream, strategy_of(sql));
  }

  // Verify EXPLAIN text publishes INPUT ORDER for kOrderedStream.
  const PhysicalPlan explained = OptimizeOrThrow("SELECT DISTINCT Flag FROM Items", indexed);
  EXPECT_NE(std::string::npos,
            ExplainPhysicalPlan(explained).find("DISTINCT CORE 0 USING INPUT ORDER"));

  // Unindexed column, unordered-stat1 index, collation mismatch, non-leading index column,
  // arbitrary expression, single-row lookup, and constant-only table scan stay
  // kEphemeralMembership.
  for (const std::string_view sql : {
           "SELECT DISTINCT Payload FROM Items",
           "SELECT DISTINCT Code FROM Items WHERE Code=?",
           "SELECT DISTINCT Category COLLATE BINARY FROM Items",
           "SELECT DISTINCT Code COLLATE NOCASE FROM Items",
           "SELECT DISTINCT Flag+0 FROM Items",
           "SELECT DISTINCT abs(Score) FROM Items",
           "SELECT DISTINCT 1 FROM Items",
           "SELECT DISTINCT Payload FROM Items WHERE id=1",
           "SELECT DISTINCT Category, Payload FROM Items WHERE Category='a'",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_EQ(PhysicalDistinctStrategy::EphemeralMembership, strategy_of(sql));
  }
}

TEST(PhysicalPlan, SelectsUnorderedCompoundStrategies) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  struct Case {
    std::string_view sql;
    PhysicalCompoundStrategy strategy;
  };
  constexpr std::array cases{
      Case{.sql = "SELECT 1 UNION ALL SELECT 2", .strategy = PhysicalCompoundStrategy::Concatenate},
      Case{.sql = "SELECT 1 UNION SELECT 2", .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 EXCEPT SELECT 2", .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 INTERSECT SELECT 2",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT +1",
           .strategy = PhysicalCompoundStrategy::UnionLimitOne},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT (1)",
           .strategy = PhysicalCompoundStrategy::UnionLimitOne},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT -(-1)",
           .strategy = PhysicalCompoundStrategy::UnionLimitOne},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT 1+0",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT 1.0",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT ?1",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT TRUE",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT +TRUE",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
      Case{.sql = "SELECT 1 UNION SELECT 2 LIMIT -(-TRUE)",
           .strategy = PhysicalCompoundStrategy::OrderedMerge},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, catalog);
    const auto compound = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalCompoundNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), compound);
    EXPECT_EQ(test_case.strategy, std::get<PhysicalCompoundNode>(compound->payload).strategy);
    if (test_case.strategy == PhysicalCompoundStrategy::OrderedMerge) {
      ASSERT_EQ(2U, plan.core_order_plans().size());
      for (const auto& core : plan.core_order_plans()) {
        ASSERT_EQ(1U, core.terms.size());
        EXPECT_EQ(0U, core.terms[0].result_column);
        EXPECT_FALSE(core.syntax_limit.has_value());
      }
    }
  }

  const PhysicalPlan blocked =
      OptimizeOrThrow("SELECT 2 UNION SELECT 1 EXCEPT SELECT 2 LIMIT 1", catalog);
  std::vector<PhysicalCompoundStrategy> blocked_strategies;
  for (const PhysicalNode& physical : blocked.nodes()) {
    if (const auto* compound = std::get_if<PhysicalCompoundNode>(&physical.payload);
        compound != nullptr) {
      blocked_strategies.push_back(compound->strategy);
    }
  }
  EXPECT_EQ((std::vector{
                PhysicalCompoundStrategy::OrderedMerge,
                PhysicalCompoundStrategy::OrderedMerge,
            }),
            blocked_strategies);

  const PhysicalPlan resumed =
      OptimizeOrThrow("SELECT 2 EXCEPT SELECT 1 UNION SELECT 3 LIMIT 1", catalog);
  std::vector<PhysicalCompoundStrategy> resumed_strategies;
  for (const PhysicalNode& physical : resumed.nodes()) {
    if (const auto* compound = std::get_if<PhysicalCompoundNode>(&physical.payload);
        compound != nullptr) {
      resumed_strategies.push_back(compound->strategy);
    }
  }
  EXPECT_EQ((std::vector{
                PhysicalCompoundStrategy::OrderedMerge,
                PhysicalCompoundStrategy::UnionLimitOne,
            }),
            resumed_strategies);
}

TEST(PhysicalPlan, SelectsArmLocalOrderingAndSetThenOrder) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan mixed = OptimizeOrThrow(
      "SELECT DISTINCT id,abs(id) FROM Items "
      "UNION ALL SELECT id,abs(id+1) FROM Items ORDER BY 1 LIMIT 1",
      catalog);
  const auto mixed_order = std::ranges::find_if(mixed.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(mixed.nodes().end(), mixed_order);
  const auto mixed_plans = mixed.core_order_plans();
  ASSERT_EQ(2U, mixed_plans.size());
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, mixed_plans[0].strategy);
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, mixed_plans[1].strategy);

  const PhysicalPlan ordered_union =
      OptimizeOrThrow("SELECT 3 UNION SELECT 1 ORDER BY 1 LIMIT +1", catalog);
  const auto union_order =
      std::ranges::find_if(ordered_union.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
      });
  ASSERT_NE(ordered_union.nodes().end(), union_order);
  for (const PhysicalCoreOrderPlan& core : ordered_union.core_order_plans()) {
    EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, core.strategy);
  }

  const PhysicalPlan ordered_mixed = OptimizeOrThrow(
      "SELECT id FROM Items EXCEPT SELECT id FROM Items WHERE id=1 "
      "UNION SELECT 99 WHERE 0 ORDER BY 1 LIMIT 1",
      catalog);
  const auto ordered_mixed_order =
      std::ranges::find_if(ordered_mixed.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
      });
  ASSERT_NE(ordered_mixed.nodes().end(), ordered_mixed_order);
  const auto ordered_mixed_plans = ordered_mixed.core_order_plans();
  ASSERT_EQ(3U, ordered_mixed_plans.size());
  EXPECT_EQ(PhysicalSortStrategy::External, ordered_mixed_plans[0].strategy);
  EXPECT_EQ(PhysicalSortStrategy::External, ordered_mixed_plans[1].strategy);
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, ordered_mixed_plans[2].strategy);

  const PhysicalPlan collated = OptimizeOrThrow(
      "SELECT Name FROM Items UNION SELECT Name FROM Items "
      "ORDER BY 1 COLLATE binary LIMIT 1",
      catalog);
  const auto set_node = std::ranges::find_if(collated.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalCompoundNode>(node.payload);
  });
  const auto set_order = std::ranges::find_if(collated.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(collated.nodes().end(), set_node);
  ASSERT_NE(collated.nodes().end(), set_order);
  EXPECT_EQ(PhysicalCompoundStrategy::OrderedMerge,
            std::get<PhysicalCompoundNode>(set_node->payload).strategy);
  const auto& final_order = std::get<PhysicalAdvancedOrderNode>(set_order->payload);
  EXPECT_TRUE(final_order.set_then_order);
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, final_order.final_strategy);
  EXPECT_NE(final_order.terms[0].collation,
            std::get<PhysicalCompoundNode>(set_node->payload).order_by[0].collation);
  for (const auto& core : collated.core_order_plans()) {
    EXPECT_FALSE(core.syntax_limit.has_value());
    EXPECT_EQ(PhysicalSortStrategy::External, core.strategy);
  }
}

TEST(PhysicalPlan, BalancesNativeHomogeneousSuffixesWithoutRegroupingMixedPrefixes) {
  const auto catalog = TestCatalog();
  const PhysicalPlan homogeneous =
      OptimizeOrThrow("SELECT 1 UNION SELECT 2 UNION SELECT 3 UNION SELECT 4 ORDER BY 1", catalog);
  std::vector<const PhysicalCompoundNode*> nodes;
  for (const auto& node : homogeneous.nodes()) {
    if (const auto* compound = std::get_if<PhysicalCompoundNode>(&node.payload)) {
      nodes.push_back(compound);
    }
  }
  ASSERT_EQ(3U, nodes.size());
  EXPECT_TRUE(
      std::holds_alternative<PhysicalCompoundNode>(homogeneous.node(nodes.back()->left).payload));
  EXPECT_TRUE(
      std::holds_alternative<PhysicalCompoundNode>(homogeneous.node(nodes.back()->right).payload));
  const PhysicalPlan mixed = OptimizeOrThrow(
      "SELECT 1 EXCEPT SELECT 2 UNION SELECT 3 UNION SELECT 4 UNION SELECT 5 ORDER BY 1", catalog);
  nodes.clear();
  for (const auto& node : mixed.nodes()) {
    if (const auto* compound = std::get_if<PhysicalCompoundNode>(&node.payload)) {
      nodes.push_back(compound);
    }
  }
  ASSERT_EQ(4U, nodes.size());
  EXPECT_EQ(CompoundOperator::Except, nodes.front()->operation);
  const auto& left = std::get<PhysicalCompoundNode>(mixed.node(nodes.back()->left).payload);
  EXPECT_EQ(CompoundOperator::Union, left.operation);
  EXPECT_EQ(CompoundOperator::Except,
            std::get<PhysicalCompoundNode>(mixed.node(left.left).payload).operation);
  EXPECT_EQ(CompoundOperator::Union,
            std::get<PhysicalCompoundNode>(mixed.node(nodes.back()->right).payload).operation);
}

TEST(PhysicalMutationPlan, ChoosesDeterministicUpdateAndDeleteAccess) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  PhysicalStatementPlan exact_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  const auto& exact_update_plan = std::get<PhysicalMutationPlan>(exact_update_statement);
  const auto& exact_update = std::get<PhysicalUpdateMutation>(exact_update_plan.payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, exact_update.access.kind);
  EXPECT_TRUE(exact_update.access.key.has_value());
  EXPECT_TRUE(exact_update.access.residuals.empty());
  EXPECT_EQ(MutationAtomicity::StatementScope, exact_update.atomicity);
  EXPECT_FALSE(exact_update.collect_original_rowids);

  PhysicalStatementPlan exact_moving_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET id=id+1 WHERE id=?1", catalog);
  const auto& exact_moving_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(exact_moving_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, exact_moving_update.access.kind);
  EXPECT_EQ(MutationAtomicity::StatementScope, exact_moving_update.atomicity);
  EXPECT_FALSE(exact_moving_update.collect_original_rowids);

  PhysicalStatementPlan scan_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Name=?1 WHERE Name=?2", catalog);
  const auto& scan_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(scan_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, scan_update.access.kind);
  EXPECT_EQ(MutationAtomicity::StatementScope, scan_update.atomicity);
  EXPECT_FALSE(scan_update.collect_original_rowids);

  PhysicalStatementPlan moving_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET id=id+1 WHERE Name=?1", catalog);
  const auto& moving_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(moving_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, moving_update.access.kind);
  EXPECT_EQ(MutationAtomicity::StatementScope, moving_update.atomicity);
  EXPECT_TRUE(moving_update.collect_original_rowids);

  PhysicalStatementPlan exact_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE rowid=?1", catalog);
  const auto& exact_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(exact_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, exact_delete.access.kind);
  EXPECT_EQ(MutationAtomicity::StatementScope, exact_delete.atomicity);

  PhysicalStatementPlan scan_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE Name=?1", catalog);
  const auto& scan_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(scan_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, scan_delete.access.kind);
  EXPECT_EQ(MutationAtomicity::StatementScope, scan_delete.atomicity);
  EXPECT_FALSE(scan_delete.collect_original_rowids);
}

TEST(PhysicalMutationPlan, PreservesDeepScanMutationQueryChecksOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const bool query : {false, true}) {
    for (const bool update : {false, true}) {
      SCOPED_TRACE(::testing::Message() << query << ' ' << update);
      std::string predicate;
      for (std::size_t depth = 0; depth < 500U; ++depth) {
        predicate += "abs(";
      }
      predicate += query ? "id+((SELECT ?1) COLLATE BINARY)" : "id";
      for (std::size_t depth = 0; depth < 480U; ++depth) {
        predicate += "+0";
      }
      predicate.append(500U, ')');
      const auto statement = OptimizeStatementOrThrow(
          (update ? "UPDATE Items SET Name='x' WHERE " : "DELETE FROM Items WHERE ") + predicate,
          catalog);
      const auto& plan = std::get<PhysicalMutationPlan>(statement);
      if (update) {
        const auto& mutation = std::get<PhysicalUpdateMutation>(plan.payload());
        EXPECT_EQ(MutationAccessKind::TableScan, mutation.access.kind);
        EXPECT_EQ(query, mutation.collect_original_rowids);
      } else {
        const auto& mutation = std::get<PhysicalDeleteMutation>(plan.payload());
        EXPECT_EQ(MutationAccessKind::TableScan, mutation.access.kind);
        EXPECT_EQ(query, mutation.collect_original_rowids);
      }
    }
  }
}

TEST(PhysicalMutationPlan, CollectsIndexedTableScansBeforeMutation) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();

  PhysicalStatementPlan exact_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Name=?1 WHERE id=?2", catalog);
  const auto& exact_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(exact_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, exact_update.access.kind);
  EXPECT_FALSE(exact_update.collect_original_rowids);

  PhysicalStatementPlan scan_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Value=Value+1 WHERE Name>=?1", catalog);
  const auto& scan_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(scan_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, scan_update.access.kind);
  EXPECT_FALSE(scan_update.collect_original_rowids);

  PhysicalStatementPlan replace_update_statement =
      OptimizeStatementOrThrow("UPDATE OR REPLACE Items SET Value=Value+1 WHERE Name>=?1", catalog);
  const auto& replace_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(replace_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, replace_update.access.kind);
  EXPECT_TRUE(replace_update.collect_original_rowids);

  PhysicalStatementPlan range_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Value=Value+1 WHERE id<=?1", catalog);
  const auto& range_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(range_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdRange, range_update.access.kind);
  EXPECT_FALSE(range_update.access.lower_bound.has_value());
  ASSERT_TRUE(range_update.access.upper_bound.has_value());
  EXPECT_TRUE(range_update.access.upper_bound->inclusive);
  EXPECT_TRUE(range_update.access.residuals.empty());
  EXPECT_FALSE(range_update.collect_original_rowids);

  PhysicalStatementPlan exact_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE id=?1", catalog);
  const auto& exact_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(exact_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, exact_delete.access.kind);
  EXPECT_FALSE(exact_delete.collect_original_rowids);

  PhysicalStatementPlan scan_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE Name>=?1", catalog);
  const auto& scan_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(scan_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, scan_delete.access.kind);
  EXPECT_FALSE(scan_delete.collect_original_rowids);

  PhysicalStatementPlan range_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE id>?1 AND id<=?2", catalog);
  const auto& range_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(range_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdRange, range_delete.access.kind);
  ASSERT_TRUE(range_delete.access.lower_bound.has_value());
  EXPECT_FALSE(range_delete.access.lower_bound->inclusive);
  ASSERT_TRUE(range_delete.access.upper_bound.has_value());
  EXPECT_TRUE(range_delete.access.upper_bound->inclusive);
  EXPECT_TRUE(range_delete.access.residuals.empty());
  EXPECT_FALSE(range_delete.collect_original_rowids);
  const auto range_eqp =
      ExplainMutationQueryPlanRows(std::get<PhysicalMutationPlan>(range_delete_statement));
  ASSERT_EQ(1U, range_eqp.size());
  EXPECT_EQ("SEARCH Items USING INTEGER PRIMARY KEY (rowid>? AND rowid<=?)", range_eqp[0].detail);

  // BETWEEN pushes down both inclusive bounds; non-deterministic RHS stays a TableScan residual.
  PhysicalStatementPlan between_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE id BETWEEN ?1 AND ?2", catalog);
  const auto& between_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(between_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdRange, between_delete.access.kind);
  ASSERT_TRUE(between_delete.access.lower_bound.has_value());
  ASSERT_TRUE(between_delete.access.upper_bound.has_value());
  EXPECT_TRUE(between_delete.access.lower_bound->inclusive);
  EXPECT_TRUE(between_delete.access.upper_bound->inclusive);
  EXPECT_TRUE(between_delete.access.residuals.empty());

  PhysicalStatementPlan nondet_update_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Value=1 WHERE id<=random()", catalog);
  const auto& nondet_update = std::get<PhysicalUpdateMutation>(
      std::get<PhysicalMutationPlan>(nondet_update_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, nondet_update.access.kind);
  EXPECT_EQ(1U, nondet_update.access.residuals.size());
}

TEST(PhysicalMutationPlan, PreservesGuardsResidualsAndEmptyPredicates) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  PhysicalStatementPlan guarded_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE stable_guard(?1)=1 AND id=?2 AND Name=?3",
                               catalog, TestEnvironment());
  const auto& guarded =
      std::get<PhysicalDeleteMutation>(std::get<PhysicalMutationPlan>(guarded_statement).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, guarded.access.kind);
  ASSERT_EQ(1U, guarded.access.guards.size());
  ASSERT_EQ(1U, guarded.access.residuals.size());

  PhysicalStatementPlan empty_statement =
      OptimizeStatementOrThrow("UPDATE Items SET Name='x' WHERE 0", catalog);
  const auto& empty =
      std::get<PhysicalUpdateMutation>(std::get<PhysicalMutationPlan>(empty_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, empty.access.kind);
  EXPECT_EQ(1U, empty.access.guards.size());
  EXPECT_TRUE(empty.access.residuals.empty());
  EXPECT_FALSE(empty.collect_original_rowids);
  EXPECT_EQ(MutationAtomicity::StatementScope, empty.atomicity);

  PhysicalStatementPlan empty_delete_statement =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE 0", catalog);
  const auto& empty_delete = std::get<PhysicalDeleteMutation>(
      std::get<PhysicalMutationPlan>(empty_delete_statement).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, empty_delete.access.kind);
  EXPECT_EQ(1U, empty_delete.access.guards.size());
  EXPECT_TRUE(empty_delete.access.residuals.empty());
  EXPECT_FALSE(empty_delete.collect_original_rowids);
  EXPECT_EQ(MutationAtomicity::StatementScope, empty_delete.atomicity);
  const PhysicalStatementPlan guarded_point = OptimizeStatementOrThrow(
      "UPDATE Items SET id=id+1 WHERE NULL AND id=?1 AND Name=?2", catalog);
  const auto& point =
      std::get<PhysicalUpdateMutation>(std::get<PhysicalMutationPlan>(guarded_point).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, point.access.kind);
  EXPECT_EQ(1U, point.access.guards.size());
  EXPECT_EQ(1U, point.access.residuals.size());
  EXPECT_FALSE(point.collect_original_rowids);
  EXPECT_EQ(MutationAtomicity::StatementScope, PhysicalUpdateMutation{}.atomicity);
  EXPECT_EQ(MutationAtomicity::StatementScope, PhysicalDeleteMutation{}.atomicity);
}

TEST(PhysicalMutationPlan, PlansInsertCreateSelectAndTransactionStatements) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  PhysicalStatementPlan insert_statement =
      OptimizeStatementOrThrow("INSERT INTO Items(Name,id,Value) VALUES(?1,?2,?3)", catalog);
  const auto& insert =
      std::get<PhysicalInsertMutation>(std::get<PhysicalMutationPlan>(insert_statement).payload());
  EXPECT_EQ(MutationAtomicity::StatementScope, insert.atomicity);

  PhysicalStatementPlan create_statement =
      OptimizeStatementOrThrow("CREATE TABLE NewItems(id INTEGER PRIMARY KEY)", catalog);
  const auto& create = std::get<PhysicalCreateTableMutation>(
      std::get<PhysicalMutationPlan>(create_statement).payload());
  EXPECT_FALSE(create.no_op);
  EXPECT_EQ(MutationAtomicity::StatementScope, create.atomicity);

  PhysicalStatementPlan no_op_statement =
      OptimizeStatementOrThrow("CREATE TABLE IF NOT EXISTS Items(a UNIQUE)", catalog);
  const auto& no_op = std::get<PhysicalCreateTableMutation>(
      std::get<PhysicalMutationPlan>(no_op_statement).payload());
  EXPECT_TRUE(no_op.no_op);
  EXPECT_EQ(MutationAtomicity::StatementScope, no_op.atomicity);

  PhysicalStatementPlan create_index_statement =
      OptimizeStatementOrThrow("CREATE UNIQUE INDEX items_value ON Items(Value DESC)", catalog);
  const auto& create_index = std::get<PhysicalCreateIndexMutation>(
      std::get<PhysicalMutationPlan>(create_index_statement).payload());
  EXPECT_FALSE(create_index.no_op);
  EXPECT_EQ(MutationAtomicity::StatementScope, create_index.atomicity);

  const CatalogSnapshotPtr indexed = IndexedMutationCatalog();
  PhysicalStatementPlan no_op_index_statement =
      OptimizeStatementOrThrow("CREATE INDEX IF NOT EXISTS items_name ON Items(nope)", indexed);
  const auto& no_op_index = std::get<PhysicalCreateIndexMutation>(
      std::get<PhysicalMutationPlan>(no_op_index_statement).payload());
  EXPECT_TRUE(no_op_index.no_op);
  EXPECT_EQ(MutationAtomicity::StatementScope, no_op_index.atomicity);

  PhysicalStatementPlan analyze_statement = OptimizeStatementOrThrow("ANALYZE Items", catalog);
  const auto& analyze = std::get<PhysicalAnalyzeMutation>(
      std::get<PhysicalMutationPlan>(analyze_statement).payload());
  EXPECT_TRUE(analyze.creates_stat1);
  EXPECT_EQ(MutationAtomicity::StatementScope, analyze.atomicity);

  EXPECT_TRUE(std::holds_alternative<PhysicalPlan>(
      OptimizeStatementOrThrow("SELECT Name FROM Items", catalog)));
  EXPECT_TRUE(std::holds_alternative<BoundBeginTransaction>(
      OptimizeStatementOrThrow("BEGIN IMMEDIATE", catalog)));
}

TEST(PhysicalMutationPlan, RejectsMovedFromLogicalMutationAndMovesOwnership) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BindStatementResult bound = BindStatement(ParseTree("DELETE FROM Items WHERE id=?1"), catalog);
  ASSERT_TRUE(bound.has_value());
  BuildLogicalStatementPlanResult logical = BuildLogicalStatementPlan(std::move(*bound));
  ASSERT_TRUE(logical.has_value());

  LogicalStatementPlan retained = std::move(*logical);
  LogicalStatementPlan source = std::move(retained);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  OptimizeLogicalStatementPlanResult rejected = OptimizeLogicalStatementPlan(std::move(retained));
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(OptimizerErrorCode::InvalidInput, rejected.error().code);

  OptimizeLogicalStatementPlanResult built = OptimizeLogicalStatementPlan(std::move(source));
  ASSERT_TRUE(built.has_value());
  PhysicalMutationPlan plan = std::get<PhysicalMutationPlan>(std::move(*built));
  const PhysicalMutationPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(plan.valid());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_TRUE(moved.valid());
}

TEST(PhysicalPlan, BuildsConstantRowAndMovesRetainedLogicalPlan) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  LogicalPlan logical = *BuildLogicalPlan(BindOrThrow("SELECT 1 AS one, ? AS value", catalog));
  const CatalogSnapshot* identity = logical.bound_select().catalog();
  OptimizeLogicalPlanResult built = OptimizeLogicalPlan(std::move(logical));
  ASSERT_TRUE(built.has_value());
  PhysicalPlan plan = std::move(*built);

  ASSERT_TRUE(plan.valid());
  ASSERT_EQ(2U, plan.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalSingleRowNode>(plan.nodes()[0].payload));
  EXPECT_EQ(PhysicalNodeId{1}, plan.root());
  EXPECT_EQ(LogicalNodeId{1},
            std::get<PhysicalProjectionNode>(plan.nodes()[1].payload).logical_projection);
  ASSERT_EQ(1U, plan.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::SingleRow, plan.selected_candidate()->kind);
  EXPECT_EQ(AccessPathCost{}, plan.selected_candidate()->cost);
  EXPECT_EQ("SCAN CONSTANT ROW", ExplainPhysicalPlan(plan));
  EXPECT_EQ(identity, plan.logical_plan().bound_select().catalog());

  const PhysicalPlan moved = std::move(plan);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(plan.valid());
  EXPECT_TRUE(plan.nodes().empty());
  EXPECT_TRUE(plan.candidates().empty());
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_TRUE(moved.valid());
}

TEST(PhysicalPlan, ChoosesFullScanWithExplicitCostAndResidualFilter) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT Name FROM Items WHERE Name=?", catalog);

  ASSERT_EQ(3U, plan.nodes().size());
  const auto& scan = std::get<PhysicalTableScanNode>(plan.nodes()[0].payload);
  EXPECT_EQ(BoundSourceKind::CatalogTable, scan.source_kind);
  EXPECT_EQ(TableId{0}, scan.table);
  EXPECT_EQ(RootPageId{2}, scan.root_page);

  const auto& filter = std::get<PhysicalFilterNode>(plan.nodes()[1].payload);
  EXPECT_EQ(PhysicalNodeId{0}, filter.input);
  ASSERT_EQ(1U, filter.predicates.size());
  EXPECT_EQ(plan.logical_plan().bound_select().where_expression(), filter.predicates[0]);

  ASSERT_EQ(1U, plan.candidates().size());
  ASSERT_TRUE(plan.selected_candidate_index().has_value());
  EXPECT_EQ(0U, *plan.selected_candidate_index());
  ASSERT_NE(nullptr, plan.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::TableScan, plan.selected_candidate()->kind);
  EXPECT_EQ((AccessPathCost{.run_log_est = 82, .output_log_est = 66}),
            plan.selected_candidate()->cost);
  EXPECT_EQ("SCAN \"Items\"", ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, PublishesNativeRowIdShortcutWithoutDominatedScan) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT Name FROM Items WHERE rowid=?", catalog);

  ASSERT_EQ(2U, plan.nodes().size());
  const auto& lookup = std::get<PhysicalRowIdLookupNode>(plan.nodes()[0].payload);
  EXPECT_EQ(BoundSourceKind::CatalogTable, lookup.source_kind);
  EXPECT_EQ(TableId{0}, lookup.table);
  EXPECT_EQ(RootPageId{2}, lookup.root_page);
  EXPECT_TRUE(std::holds_alternative<BoundParameterExpression>(
      plan.logical_plan().bound_select().expression(lookup.key).payload));

  ASSERT_EQ(1U, plan.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, plan.candidates()[0].kind);
  EXPECT_EQ((AccessPathCost{.run_log_est = 33, .output_log_est = 1}), plan.candidates()[0].cost);
  ASSERT_TRUE(plan.selected_candidate_index().has_value());
  EXPECT_EQ(0U, *plan.selected_candidate_index());
  ASSERT_NE(nullptr, plan.selected_candidate());
  EXPECT_EQ(plan.candidates()[0], *plan.selected_candidate());
  EXPECT_EQ("SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid=?)", ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, RecognizesCompatibleRowIdSpellingsAndTieBreaksLookup) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::array<std::string_view, 7> queries{
      "SELECT Name FROM Items WHERE rowid IS ?",
      "SELECT Name FROM Items WHERE ?=rowid",
      "SELECT Name FROM Items WHERE id=?",
      "SELECT Name FROM Items WHERE likely(rowid=?)",
      "SELECT Name FROM Items WHERE rowid COLLATE NOCASE=?",
      "SELECT rowid AS key FROM Items WHERE key=?",
      "SELECT Name FROM Items WHERE rowid=NULL",
  };
  for (const std::string_view sql : queries) {
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(plan.nodes()[0].payload)) << sql;
  }

  const PhysicalPlan tiny = OptimizeOrThrow("SELECT id FROM Tiny WHERE rowid=?", catalog);
  ASSERT_EQ(1U, tiny.candidates().size());
  EXPECT_EQ(33, tiny.candidates()[0].cost.run_log_est);
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, tiny.selected_candidate()->kind);
}

TEST(PhysicalPlan, SelectsRowIdRangeBeforeResidualPredicates) {
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT Name FROM Items WHERE Name=?1 AND id<?2", TestCatalog());
  EXPECT_EQ("SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<?)", ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, NormalizesAndPublishesRowIdRangeBounds) {
  struct Case {
    std::string_view sql;
    bool lower;
    bool inclusive;
    std::string_view explain;
  };
  constexpr std::array cases{
      Case{.sql = "SELECT Name FROM Items WHERE id>?1",
           .lower = true,
           .inclusive = false,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>?)"},
      Case{.sql = "SELECT Name FROM Items WHERE ?1<id",
           .lower = true,
           .inclusive = false,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>?)"},
      Case{.sql = "SELECT Name FROM Items WHERE id>=?1",
           .lower = true,
           .inclusive = true,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>=?)"},
      Case{.sql = "SELECT Name FROM Items WHERE ?1<=id",
           .lower = true,
           .inclusive = true,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>=?)"},
      Case{.sql = "SELECT Name FROM Items WHERE id<?1",
           .lower = false,
           .inclusive = false,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<?)"},
      Case{.sql = "SELECT Name FROM Items WHERE ?1>id",
           .lower = false,
           .inclusive = false,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<?)"},
      Case{.sql = "SELECT Name FROM Items WHERE id<=?1",
           .lower = false,
           .inclusive = true,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<=?)"},
      Case{.sql = "SELECT Name FROM Items WHERE ?1>=id",
           .lower = false,
           .inclusive = true,
           .explain = "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<=?)"},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test.sql, TestCatalog());
    const auto& range = std::get<PhysicalRowIdRangeNode>(plan.nodes()[0].payload);
    const std::optional<PhysicalRangeBound>& bound = test.lower ? range.lower : range.upper;
    ASSERT_TRUE(bound.has_value());
    EXPECT_EQ(test.inclusive, bound->inclusive);
    EXPECT_EQ(test.lower, range.lower.has_value());
    EXPECT_EQ(!test.lower, range.upper.has_value());
    ASSERT_NE(nullptr, plan.selected_candidate());
    EXPECT_EQ(PhysicalAccessKind::RowIdRange, plan.selected_candidate()->kind);
    EXPECT_EQ(1U, plan.selected_candidate()->range_bound_count);
    EXPECT_EQ(test.explain, ExplainPhysicalPlan(plan));
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(plan.selected_candidate_index(),
              std::optional{plan.core_access_plans()[0].selected_candidate});
  }

  const PhysicalPlan bounded =
      OptimizeOrThrow("SELECT Name FROM Items WHERE id>?1 AND id<=?2", TestCatalog());
  const auto& range = std::get<PhysicalRowIdRangeNode>(bounded.nodes()[0].payload);
  ASSERT_TRUE(range.lower.has_value());
  ASSERT_TRUE(range.upper.has_value());
  EXPECT_FALSE(range.lower->inclusive);
  EXPECT_TRUE(range.upper->inclusive);
  EXPECT_EQ(2U, bounded.selected_candidate()->range_bound_count);
  EXPECT_EQ(10, bounded.selected_candidate()->cost.output_log_est);
  const PhysicalPlan scan = OptimizeOrThrow("SELECT Name FROM Items", TestCatalog());
  EXPECT_LT(bounded.selected_candidate()->cost.output_log_est,
            scan.selected_candidate()->cost.output_log_est);
  EXPECT_LT(bounded.selected_candidate()->cost.run_log_est,
            scan.selected_candidate()->cost.run_log_est);
  EXPECT_EQ("SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid>? AND rowid<=?)",
            ExplainPhysicalPlan(bounded));

  const PhysicalPlan zero_estimate =
      OptimizeOrThrow("SELECT Name FROM Items WHERE id<1", TestCatalog("Items", 0));
  ASSERT_EQ(2U, zero_estimate.candidates().size());
  EXPECT_EQ((AccessPathCost{.run_log_est = 16}), zero_estimate.candidates()[0].cost);
  EXPECT_EQ((AccessPathCost{.run_log_est = 19, .output_log_est = -1}),
            zero_estimate.candidates()[1].cost);
  ASSERT_NE(nullptr, zero_estimate.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::TableScan, zero_estimate.selected_candidate()->kind);
}

TEST(PhysicalPlan, PublishesJoinedRowIdDirectionsAndConsumesOnlySelectedBounds) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.Name FROM Items a CROSS JOIN Items b "
      "WHERE a.id<=2 AND b.id>=a.id AND b.id<=a.id+1 AND b.id<=a.id+2 "
      "AND a.id+b.id>0 ORDER BY a.id,b.id DESC",
      TestCatalog());
  std::size_t ranges = 0;
  const PhysicalFilterNode* filter = nullptr;
  for (const PhysicalNode& node : plan.nodes()) {
    if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&node.payload); range != nullptr) {
      EXPECT_EQ(BoundSourceId{static_cast<std::uint32_t>(ranges)}, range->source);
      ASSERT_TRUE(range->upper.has_value());
      EXPECT_EQ(PhysicalPredicateOrigin::Where, range->upper->origin);
      EXPECT_EQ(ranges == 1U, range->lower.has_value());
      EXPECT_EQ(ranges == 0U ? PhysicalScanDirection::Forward : PhysicalScanDirection::Reverse,
                range->direction);
      ++ranges;
    } else if (const auto* predicates = std::get_if<PhysicalFilterNode>(&node.payload);
               predicates != nullptr) {
      filter = predicates;
    }
  }
  EXPECT_EQ(2U, ranges);
  ASSERT_NE(nullptr, filter);
  EXPECT_EQ(2U, filter->predicates.size());
  EXPECT_EQ((std::vector{BoundSourceId{1}, BoundSourceId{1}}), filter->predicate_sources);
}
}  // namespace
}  // namespace modern_sqlite
