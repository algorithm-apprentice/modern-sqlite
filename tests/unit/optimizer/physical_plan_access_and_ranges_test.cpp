#include "tests/unit/optimizer/physical_plan_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace physical_plan_test_support;

TEST(PhysicalPlanApi, ExposesStableKindsErrorsAndOwnership) {
  EXPECT_EQ("single_row", PhysicalAccessKindName(PhysicalAccessKind::SingleRow));
  EXPECT_EQ("empty", PhysicalAccessKindName(PhysicalAccessKind::Empty));
  EXPECT_EQ("table_scan", PhysicalAccessKindName(PhysicalAccessKind::TableScan));
  EXPECT_EQ("rowid_lookup", PhysicalAccessKindName(PhysicalAccessKind::RowIdLookup));
  EXPECT_EQ("index_scan", PhysicalAccessKindName(PhysicalAccessKind::IndexScan));
  EXPECT_EQ("unknown",
            PhysicalAccessKindName(static_cast<PhysicalAccessKind>(255)));  // NOLINT
  EXPECT_EQ("empty", MutationAccessKindName(MutationAccessKind::Empty));
  EXPECT_EQ("rowid_lookup", MutationAccessKindName(MutationAccessKind::RowIdLookup));
  EXPECT_EQ("rowid_range", MutationAccessKindName(MutationAccessKind::RowIdRange));
  EXPECT_EQ("unknown",
            MutationAccessKindName(static_cast<MutationAccessKind>(255)));  // NOLINT
  EXPECT_EQ("statement", MutationAtomicityName(MutationAtomicity::StatementScope));
  EXPECT_EQ("unknown",
            MutationAtomicityName(static_cast<MutationAtomicity>(255)));  // NOLINT

  EXPECT_EQ("index_scan", PhysicalNodeKindName(PhysicalNodeKind::IndexScan));
  EXPECT_EQ("guard", PhysicalNodeKindName(PhysicalNodeKind::Guard));
  EXPECT_EQ("projection", PhysicalNodeKindName(PhysicalNodeKind::Projection));
  EXPECT_EQ("sort", PhysicalNodeKindName(PhysicalNodeKind::Sort));
  EXPECT_EQ("output", PhysicalNodeKindName(PhysicalNodeKind::Output));
  EXPECT_EQ("values", PhysicalNodeKindName(PhysicalNodeKind::Values));
  EXPECT_EQ("distinct", PhysicalNodeKindName(PhysicalNodeKind::Distinct));
  EXPECT_EQ("compound", PhysicalNodeKindName(PhysicalNodeKind::Compound));
  EXPECT_EQ("advanced_order", PhysicalNodeKindName(PhysicalNodeKind::AdvancedOrder));
  EXPECT_EQ("aggregate", PhysicalNodeKindName(PhysicalNodeKind::Aggregate));
  EXPECT_EQ("having", PhysicalNodeKindName(PhysicalNodeKind::Having));
  EXPECT_EQ("unknown",
            PhysicalNodeKindName(static_cast<PhysicalNodeKind>(255)));  // NOLINT

  EXPECT_EQ("invalid_input", OptimizerErrorCodeName(OptimizerErrorCode::InvalidInput));
  EXPECT_EQ("unsupported_feature", OptimizerErrorCodeName(OptimizerErrorCode::UnsupportedFeature));
  EXPECT_EQ("internal_invariant", OptimizerErrorCodeName(OptimizerErrorCode::InternalInvariant));
  EXPECT_EQ("unknown",
            OptimizerErrorCodeName(static_cast<OptimizerErrorCode>(255)));  // NOLINT
  EXPECT_EQ(ErrorCode::Misuse,
            OptimizerError{.code = OptimizerErrorCode::InvalidInput}.base_error_code());
  EXPECT_EQ(ErrorCode::Generic,
            OptimizerError{.code = OptimizerErrorCode::UnsupportedFeature}.base_error_code());
  EXPECT_EQ(ErrorCode::Internal,
            OptimizerError{.code = OptimizerErrorCode::InternalInvariant}.base_error_code());
}

TEST(PhysicalPlan, PlansAndExplainsLexicallyOwnedScalarAndExistsQueries) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT (SELECT id FROM Items WHERE id=2),EXISTS(SELECT Name FROM Items)", TestCatalog());
  const PhysicalQueryView scalar{plan, BoundQueryId{1}};
  const PhysicalQueryView exists{plan, BoundQueryId{2}};
  ASSERT_TRUE(scalar.valid());
  ASSERT_TRUE(exists.valid());
  EXPECT_EQ(BoundQueryId{1}, plan.query_plan(BoundQueryId{1}).query);
  EXPECT_EQ(BoundQueryId{2}, plan.query_plan(BoundQueryId{2}).query);
  EXPECT_EQ(plan.logical_plan().bound_select().expressions().data(),
            scalar.logical_plan().bound_select().expressions().data());
  EXPECT_TRUE(std::ranges::any_of(scalar.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalRowIdLookupNode>(node.payload);
  }));
  EXPECT_TRUE(std::ranges::any_of(exists.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalTableScanNode>(node.payload) ||
           std::holds_alternative<PhysicalIndexScanNode>(node.payload);
  }));
  const std::string explanation = ExplainPhysicalPlan(plan);
  EXPECT_NE(std::string::npos, explanation.find("SCALAR SUBQUERY 1"));
  EXPECT_NE(std::string::npos, explanation.find("EXISTS SUBQUERY 2"));
  EXPECT_NE(std::string::npos, explanation.find("USING INTEGER PRIMARY KEY"));
}

TEST(PhysicalPlan, AdmitsAncestorProbeKeysAndGuardsButNotTheProducersOwnRow) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT (SELECT i.Name FROM Items i WHERE o.Value>0 AND i.id=o.id) FROM Items o",
      TestCatalog());
  const PhysicalQueryView child{plan, BoundQueryId{1}};
  EXPECT_TRUE(std::ranges::any_of(child.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalRowIdLookupNode>(node.payload);
  }));
  const auto guard = std::ranges::find_if(child.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalGuardNode>(node.payload);
  });
  ASSERT_NE(child.nodes().end(), guard);
  EXPECT_EQ(1U, std::get<PhysicalGuardNode>(guard->payload).predicates.size());

  for (const std::string_view sql :
       {"SELECT o.id FROM Items o WHERE o.id=(SELECT o.id)",
        "SELECT o.id FROM Items o WHERE o.id=(SELECT i.id FROM Items i WHERE i.id=o.id)"}) {
    SCOPED_TRACE(sql);
    const PhysicalPlan self = OptimizeOrThrow(sql, TestCatalog());
    ASSERT_NE(nullptr, self.selected_candidate());
    EXPECT_EQ(PhysicalAccessKind::TableScan, self.selected_candidate()->kind);
  }
}

TEST(PhysicalPlan, PlacesTransitiveAndInactiveCapturePredicatesAfterTheirSources) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
      "WHERE (SELECT (SELECT b.Value))>a.Value AND EXISTS(SELECT b.Name)",
      TestCatalog());
  const auto filter = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), filter);
  const auto& predicates = std::get<PhysicalFilterNode>(filter->payload);
  EXPECT_TRUE(predicates.guards.empty());
  EXPECT_EQ((std::vector{BoundSourceId{1}, BoundSourceId{1}}), predicates.predicate_sources);
}

TEST(PhysicalPlan, DoesNotTreatAliasContextAsAnActualSourceDependency) {
  const auto catalog = TestCatalog();
  const PhysicalPlan point =
      OptimizeOrThrow("SELECT 1 AS x FROM Items WHERE id=(SELECT x)", catalog);
  EXPECT_TRUE(std::ranges::any_of(point.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalRowIdLookupNode>(node.payload);
  }));
  struct Case {
    std::string_view definition;
    BoundSourceId ready;
  };
  for (const Case& test_case : {Case{"1", BoundSourceId{0}}, Case{"b.Value", BoundSourceId{1}}}) {
    SCOPED_TRACE(test_case.definition);
    const PhysicalPlan plan =
        OptimizeOrThrow("SELECT " + std::string{test_case.definition} +
                            " AS x FROM Items a CROSS JOIN Items b WHERE (SELECT x)>0",
                        catalog);
    const auto filter = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalFilterNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), filter);
    const auto& predicates = std::get<PhysicalFilterNode>(filter->payload);
    EXPECT_TRUE(predicates.guards.empty());
    EXPECT_EQ(std::vector{test_case.ready}, predicates.predicate_sources);
  }
}

TEST(PhysicalPlan, DemandsOnlyExecutableAliasFieldsFromPrivateStoredIndexes) {
  const auto catalog = IndexedCatalog();
  for (const bool alias : {false, true}) {
    SCOPED_TRACE(alias);
    for (const bool live : {false, true}) {
      SCOPED_TRACE(live);
      const std::string value = alias ? "x" : "o.Payload";
      const std::string predicate =
          live ? "(SELECT length(" + value + "))>0" : "EXISTS(SELECT " + value + ")";
      const PhysicalPlan plan = OptimizeOrThrow(
          "SELECT EXISTS(SELECT o.Payload AS x FROM Items o "
          "WHERE o.Code=?1 AND " +
              predicate + ")",
          catalog);
      const PhysicalQueryView owner{plan, BoundQueryId{1}};
      const auto index = std::ranges::find_if(owner.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
      });
      ASSERT_NE(owner.nodes().end(), index);
      EXPECT_EQ(!live, std::get<PhysicalIndexScanNode>(index->payload).covering);
    }
  }
}

TEST(PhysicalPlan, RetainsOnlyExecutableCapturedFieldsInStoredIndexCoverage) {
  struct Case {
    std::string_view sql;
    bool parent_covering;
    bool indexed_child = false;
  };
  for (const Case& test_case :
       {Case{.sql = "SELECT (SELECT o.Payload) FROM Items o WHERE o.Code=?1",
             .parent_covering = false},
        Case{.sql = "SELECT EXISTS(SELECT o.Payload) FROM Items o WHERE o.Code=?1",
             .parent_covering = true},
        Case{.sql = "SELECT (SELECT i.Payload FROM Items i WHERE i.Code=o.Code) "
                    "FROM Items o WHERE o.Code=?1",
             .parent_covering = true,
             .indexed_child = true}}) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, IndexedCatalog());
    const auto index = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), index);
    EXPECT_EQ(test_case.parent_covering, std::get<PhysicalIndexScanNode>(index->payload).covering);
    if (test_case.indexed_child) {
      const PhysicalQueryView child{plan, BoundQueryId{1}};
      const auto child_index = std::ranges::find_if(child.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
      });
      ASSERT_NE(child.nodes().end(), child_index);
      const auto& access = std::get<PhysicalIndexScanNode>(child_index->payload);
      EXPECT_FALSE(access.covering);
      ASSERT_EQ(1U, access.equalities.size());
      EXPECT_EQ(ColumnId{4}, access.equalities.front().column);
    }
  }
}

TEST(PhysicalPlan, IncludesExecutableCapturesInAutomaticCoveringPayloads) {
  for (const bool inactive : {false, true}) {
    SCOPED_TRACE(inactive);
    const std::string sql =
        std::string{inactive ? "SELECT EXISTS(SELECT b.Value)" : "SELECT (SELECT b.Value)"} +
        " FROM Items a JOIN Items b ON b.Name=a.Name";
    const PhysicalPlan plan =
        OptimizeOrThrow(sql, TestCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    const auto automatic = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
    });
    ASSERT_NE(plan.nodes().end(), automatic);
    EXPECT_EQ(inactive ? std::vector<ColumnId>{} : std::vector{ColumnId{2}},
              std::get<PhysicalAutomaticIndexNode>(automatic->payload).covering_columns);
  }
}

TEST(PhysicalPlan, RetainsAggregateSnapshotsButSkipsInactiveGlobalInputsInIndexCoverage) {
  struct Case {
    std::string_view sql;
    bool covering;
  };
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  for (const Case& test_case :
       {Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 ORDER BY o.Payload",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 "
                    "ORDER BY (SELECT o.Payload)",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 "
                    "ORDER BY EXISTS(SELECT o.Payload)",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o CROSS JOIN Items i "
                    "WHERE o.Code=?1 AND i.Code=?1 ORDER BY (SELECT o.Payload)",
             .covering = false},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Payload)) FROM Items o WHERE o.Code=?1",
             .covering = true},
        Case{.sql = "SELECT count(*) FILTER(WHERE EXISTS(SELECT o.Payload)) "
                    "FROM Items o WHERE o.Code=?1",
             .covering = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 "
                    "ORDER BY sum(EXISTS(SELECT o.Payload))",
             .covering = true},
        Case{.sql = "SELECT (SELECT count(*) FROM Items i WHERE i.Code=?1 "
                    "ORDER BY o.Payload) FROM Items o WHERE o.Code=?1",
             .covering = true},
        Case{.sql = "SELECT count(*),EXISTS(SELECT o.Payload) FROM Items o WHERE o.Code=?1",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 "
                    "HAVING EXISTS(SELECT o.Payload)",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 ORDER BY sum(o.Payload)",
             .covering = false},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Payload)) FROM Items o WHERE o.Code=?1 "
                    "GROUP BY o.Code",
             .covering = false},
        Case{.sql = "SELECT (SELECT count(*) FROM Items i WHERE i.Code=?1 "
                    "GROUP BY i.Code ORDER BY o.Payload) FROM Items o WHERE o.Code=?1",
             .covering = false},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Code=?1 "
                    "GROUP BY o.Code ORDER BY (SELECT o.Payload)",
             .covering = false}}) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, catalog);
    const auto index = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
      const auto* access = std::get_if<PhysicalIndexScanNode>(&node.payload);
      return access != nullptr && access->source == BoundSourceId{0};
    });
    ASSERT_NE(plan.nodes().end(), index);
    EXPECT_EQ(test_case.covering, std::get<PhysicalIndexScanNode>(index->payload).covering);
  }
}

TEST(PhysicalPlan, PlansGlobalAggregate) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BuildLogicalPlanResult logical =
      BuildLogicalPlan(BindOrThrow("SELECT count() FROM Items", catalog));
  ASSERT_TRUE(logical.has_value()) << logical.error().detail;

  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical));
  ASSERT_TRUE(physical.has_value()) << physical.error().detail;
  ASSERT_EQ(3U, physical->nodes().size());
  EXPECT_EQ(PhysicalNodeKind::TableScan, PhysicalNodeKindOf(physical->nodes()[0]));
  EXPECT_EQ(PhysicalNodeKind::Aggregate, PhysicalNodeKindOf(physical->nodes()[1]));
  EXPECT_EQ(PhysicalNodeKind::Projection, PhysicalNodeKindOf(physical->nodes()[2]));
  const auto& aggregate = std::get<PhysicalAggregateNode>(physical->nodes()[1].payload);
  EXPECT_EQ(PhysicalNodeId{0}, aggregate.input);
  EXPECT_EQ(0U, aggregate.core_index);
  EXPECT_EQ(PhysicalAggregateStrategy::Global, aggregate.strategy);
  EXPECT_FALSE(aggregate.min_max.has_value());
  EXPECT_TRUE(aggregate.grouping_order.empty());
  EXPECT_TRUE(aggregate.at_most_one_row);
  ASSERT_EQ(1U, physical->candidates().size());
  EXPECT_EQ(PhysicalAccessKind::TableScan, physical->selected_candidate()->kind);
  EXPECT_EQ(
      "CORE 0 SCAN \"Items\"\n"
      "AGGREGATE CORE 0 GLOBAL",
      ExplainPhysicalPlan(*physical));

  const PhysicalPlan having =
      OptimizeOrThrow("SELECT count() FROM Items HAVING count()>0", catalog);
  const auto having_node = std::ranges::find_if(having.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalHavingNode>(node.payload);
  });
  ASSERT_NE(having.nodes().end(), having_node);
  EXPECT_EQ(0U, std::get<PhysicalHavingNode>(having_node->payload).core_index);
}

TEST(PhysicalPlan, PlansStableSortedGrouping) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BuildLogicalPlanResult logical = BuildLogicalPlan(
      BindOrThrow("SELECT Name || '',count() FROM Items GROUP BY Name || ''", catalog));
  ASSERT_TRUE(logical.has_value()) << logical.error().detail;

  OptimizeLogicalPlanResult physical = OptimizeLogicalPlan(std::move(*logical));
  ASSERT_TRUE(physical.has_value()) << physical.error().detail;
  ASSERT_EQ(3U, physical->nodes().size());
  const auto& aggregate = std::get<PhysicalAggregateNode>(physical->nodes()[1].payload);
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, aggregate.strategy);
  EXPECT_FALSE(aggregate.min_max.has_value());
  ASSERT_EQ(1U, aggregate.grouping_order.size());
  EXPECT_EQ(0U, aggregate.grouping_order[0].group_term_index);
  EXPECT_EQ(SortOrder::Ascending, aggregate.grouping_order[0].order);
  EXPECT_EQ(BoundNullPlacement::First, aggregate.grouping_order[0].null_placement);
  EXPECT_FALSE(aggregate.at_most_one_row);
  EXPECT_EQ(
      "CORE 0 SCAN \"Items\"\n"
      "AGGREGATE CORE 0 GROUPS USING TEMP SORTER",
      ExplainPhysicalPlan(*physical));
}

TEST(PhysicalPlan, PreservesEmptyAndSingleRowAggregateInputs) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const PhysicalPlan empty_global = OptimizeOrThrow("SELECT count() FROM Items WHERE 0", catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(empty_global.nodes().front().payload));
  EXPECT_EQ(PhysicalAggregateStrategy::Global, AggregateNode(empty_global).strategy);
  EXPECT_TRUE(AggregateNode(empty_global).at_most_one_row);

  const PhysicalPlan empty_group =
      OptimizeOrThrow("SELECT Name,count() FROM Items WHERE 0 GROUP BY Name", catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(empty_group.nodes().front().payload));
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(empty_group).strategy);
  EXPECT_FALSE(AggregateNode(empty_group).at_most_one_row);
  for (const PhysicalPlan* plan : {&empty_global, &empty_group}) {
    EXPECT_TRUE(std::ranges::any_of(plan->nodes(), [](const PhysicalNode& node) {
      const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload);
      return filter != nullptr && filter->guards.size() == 1U;
    }));
  }

  const PhysicalPlan single = OptimizeOrThrow("SELECT 1,count() GROUP BY 1", catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalSingleRowNode>(single.nodes().front().payload));
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(single).strategy);
  EXPECT_TRUE(AggregateNode(single).at_most_one_row);

  const PhysicalPlan ordered_single =
      OptimizeOrThrow("SELECT abs(?1),count() GROUP BY abs(?1) ORDER BY abs(?1) DESC", catalog);
  EXPECT_TRUE(AggregateNode(ordered_single).at_most_one_row);
  EXPECT_TRUE(SortNode(ordered_single).input_order_satisfied());
}

TEST(PhysicalPlan, PlansAggregateDistinctAndCompoundCores) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan compound = OptimizeOrThrow(
      "SELECT count() FROM Items "
      "UNION ALL SELECT count() FROM Items GROUP BY Name ORDER BY 1",
      catalog);
  std::vector<PhysicalAggregateStrategy> strategies;
  for (const PhysicalNode& node : compound.nodes()) {
    if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
        aggregate != nullptr) {
      strategies.push_back(aggregate->strategy);
    }
  }
  EXPECT_EQ((std::vector{
                PhysicalAggregateStrategy::Global,
                PhysicalAggregateStrategy::SortedGroup,
            }),
            strategies);

  const PhysicalPlan distinct =
      OptimizeOrThrow("SELECT DISTINCT count() FROM Items ORDER BY 1", catalog);
  const auto order = std::ranges::find_if(distinct.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(distinct.nodes().end(), order);
  EXPECT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const CatalogSnapshotPtr indexed = IndexedCatalog();
  const PhysicalPlan constrained = OptimizeOrThrow(
      "SELECT count() "
      "UNION ALL SELECT count() FROM Items WHERE Category=?1 GROUP BY Score",
      indexed);
  const auto index_scan = std::ranges::find_if(constrained.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
  });
  ASSERT_NE(constrained.nodes().end(), index_scan);
  EXPECT_EQ(1U, std::get<PhysicalIndexScanNode>(index_scan->payload).equalities.size());
  const auto second_aggregate =
      std::ranges::find_if(constrained.nodes(), [](const PhysicalNode& node) {
        const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
        return aggregate != nullptr && aggregate->core_index == 1U;
      });
  ASSERT_NE(constrained.nodes().end(), second_aggregate);
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup,
            std::get<PhysicalAggregateNode>(second_aggregate->payload).strategy);
}

TEST(PhysicalPlan, PreservesOccurrenceIdentityAcrossAllAccessKinds) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "VALUES(0) UNION ALL SELECT length(Payload) FROM Items "
      "UNION ALL SELECT count() FROM Items WHERE rowid=?1 "
      "UNION ALL SELECT min(Score) FROM Items",
      IndexedCatalog());
  const auto cores = plan.logical_plan().bound_select().query_cores();
  std::size_t logical_sources = 0;
  for (const LogicalNode& node : plan.logical_plan().nodes()) {
    if (const auto* scan = std::get_if<LogicalScanNode>(&node.payload); scan != nullptr) {
      const auto& core = std::get<BoundSelectCore>(cores[scan->core_index]);
      ASSERT_EQ(1U, core.table_sources.size());
      EXPECT_EQ(core.table_sources.front().id, scan->source);
      EXPECT_EQ(BoundSourceId{static_cast<std::uint32_t>(logical_sources++)}, scan->source);
    }
  }
  EXPECT_EQ(3U, logical_sources);
  std::size_t scans = 0;
  std::size_t lookups = 0;
  std::size_t indexes = 0;
  for (const PhysicalNode& node : plan.nodes()) {
    std::visit(
        [&](const auto& access) {
          using Access = std::decay_t<decltype(access)>;
          if constexpr (std::is_same_v<Access, PhysicalTableScanNode> ||
                        std::is_same_v<Access, PhysicalRowIdLookupNode> ||
                        std::is_same_v<Access, PhysicalIndexScanNode>) {
            const auto& core = std::get<BoundSelectCore>(cores[access.core_index]);
            ASSERT_EQ(1U, core.table_sources.size());
            EXPECT_EQ(core.table_sources.front().id, access.source);
            EXPECT_EQ(BoundSourceId{static_cast<std::uint32_t>(access.core_index - 1U)},
                      access.source);
            if constexpr (std::is_same_v<Access, PhysicalTableScanNode>) {
              ++scans;
            } else if constexpr (std::is_same_v<Access, PhysicalRowIdLookupNode>) {
              ++lookups;
            } else {
              ++indexes;
            }
          }
        },
        node.payload);
  }
  EXPECT_EQ(1U, scans);
  EXPECT_EQ(1U, lookups);
  EXPECT_EQ(1U, indexes);
}

TEST(PhysicalPlan, PublishesDeclaredJoinOrderAndEarliestReadyPredicateOwners) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
      "WHERE +a.id>1 AND +b.id>2 AND a.id+b.id>3",
      TestCatalog());
  std::size_t scans = 0;
  std::size_t joins = 0;
  const PhysicalFilterNode* filter = nullptr;
  for (const PhysicalNode& node : plan.nodes()) {
    if (const auto* scan = std::get_if<PhysicalTableScanNode>(&node.payload); scan != nullptr) {
      EXPECT_EQ(BoundSourceId{static_cast<std::uint32_t>(scans++)}, scan->source);
    } else if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
               join != nullptr) {
      EXPECT_EQ(SourceJoinKind::Cross, join->join);
      EXPECT_EQ(PhysicalNodeId{0}, join->left);
      EXPECT_EQ(PhysicalNodeId{1}, join->right);
      ++joins;
    } else if (const auto* predicates = std::get_if<PhysicalFilterNode>(&node.payload);
               predicates != nullptr) {
      filter = predicates;
    }
  }
  EXPECT_EQ(2U, scans);
  EXPECT_EQ(1U, joins);
  ASSERT_NE(nullptr, filter);
  EXPECT_EQ((std::vector{BoundSourceId{0}, BoundSourceId{1}, BoundSourceId{1}}),
            filter->predicate_sources);
  EXPECT_EQ(filter->predicates.size(), filter->predicate_sources.size());
  EXPECT_EQ("nested_loop_join", PhysicalNodeKindName(PhysicalNodeKind::NestedLoopJoin));
  EXPECT_EQ("join", LogicalNodeKindName(LogicalNodeKind::Join));
  EXPECT_EQ(
      "CORE 0 SCAN \"Items\" SOURCE 0\nCORE 0 SCAN \"Items\" SOURCE 1\n"
      "CORE 0 NESTED LOOP CROSS JOIN",
      ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, PlansJoinedAggregationWithoutClaimingFirstSourceAccessOrOrder) {
  const PhysicalPlan global = OptimizeOrThrow(
      "SELECT min(a.id),count() FROM Items a CROSS JOIN Items b ORDER BY 1", TestCatalog());
  EXPECT_EQ(PhysicalAggregateStrategy::Global, AggregateNode(global).strategy);
  EXPECT_TRUE(AggregateNode(global).at_most_one_row);
  EXPECT_FALSE(AggregateNode(global).min_max.has_value());
  EXPECT_TRUE(global.candidates().empty());
  const PhysicalPlan grouped = OptimizeOrThrow(
      "SELECT b.id,count() FROM Items a CROSS JOIN Items b GROUP BY b.id ORDER BY b.id",
      TestCatalog());
  EXPECT_EQ(PhysicalAggregateStrategy::SortedGroup, AggregateNode(grouped).strategy);
  EXPECT_FALSE(AggregateNode(grouped).at_most_one_row);
  EXPECT_TRUE(grouped.candidates().empty());
}

TEST(PhysicalPlan, SelectsSourceOwnedRowidSeeksForAlreadyPositionedJoinPrefixes) {
  for (const std::string_view operation : {"JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    SCOPED_TRACE(operation);
    const PhysicalPlan plan = OptimizeOrThrow(
        "SELECT a.id,b.id FROM Items a " + std::string{operation} + " Items b ON b.id=a.id",
        TestCatalog());
    ASSERT_GE(plan.nodes().size(), 2U);
    EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(plan.nodes()[0].payload));
    const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&plan.nodes()[1].payload);
    ASSERT_NE(nullptr, lookup);
    EXPECT_EQ(BoundSourceId{1}, lookup->source);
    EXPECT_EQ(TableId{0}, lookup->table);
    const BoundSelect& bound = plan.logical_plan().bound_select();
    const auto& key = std::get<BoundColumnExpression>(bound.expression(lookup->key).payload);
    EXPECT_EQ(BoundSourceId{0}, bound.source_columns()[key.column.value()].source);
  }
}

TEST(PhysicalPlan, UsesNativeTinyJoinScanAndSingleSourceRowidShortcut) {
  const auto catalog = TestCatalog();
  const PhysicalPlan joined =
      OptimizeOrThrow("SELECT a.id,b.id FROM Tiny a LEFT JOIN Tiny b ON b.id=a.id", catalog);
  ASSERT_GE(joined.nodes().size(), 2U);
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(joined.nodes()[1].payload));

  const PhysicalPlan single = OptimizeOrThrow("SELECT id FROM Tiny WHERE rowid=?", catalog);
  ASSERT_NE(nullptr, single.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, single.selected_candidate()->kind);
}

TEST(PhysicalPlan, PreservesNativeShortcutsAcrossAdvancedAndAggregatePlanning) {
  const PhysicalPlan distinct =
      OptimizeOrThrow("SELECT DISTINCT Code FROM Items WHERE Code=?", IndexedCatalog());
  ASSERT_NE(nullptr, distinct.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, distinct.selected_candidate()->kind);
  EXPECT_EQ(IndexId{3}, distinct.selected_candidate()->index);

  for (const std::string_view sql : {"SELECT min(id) FROM Tiny WHERE rowid=?",
                                     "SELECT id,count() FROM Tiny WHERE rowid=? GROUP BY id"}) {
    SCOPED_TRACE(sql);
    const PhysicalPlan aggregate = OptimizeOrThrow(sql, TestCatalog());
    ASSERT_NE(nullptr, aggregate.selected_candidate());
    EXPECT_EQ(PhysicalAccessKind::RowIdLookup, aggregate.selected_candidate()->kind);
  }
}

TEST(PhysicalPlan, AppliesNativeTableFloorForIndexesWithoutStatistics) {
  const auto catalog = IndexedMutationCatalog(1);
  const PhysicalPlan plan = OptimizeOrThrow("SELECT id,Name FROM Items WHERE Name=?", catalog);
  ASSERT_NE(nullptr, plan.selected_candidate());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, plan.selected_candidate()->index);
  const PhysicalPlan scan = OptimizeOrThrow("SELECT Value FROM Items", catalog);
  EXPECT_EQ((AccessPathCost{.run_log_est = 115, .output_log_est = 99}),
            scan.selected_candidate()->cost);
  EXPECT_EQ(
      std::optional<std::uint64_t>{1},
      plan.logical_plan().bound_select().catalog()->table(TableId{0}).statistics.estimated_rows);
}

TEST(PhysicalPlan, ReordersInnerSourcesAndUsesForwardDeclaredOnConstraints) {
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT a.id,b.id FROM Items a JOIN Tiny b ON a.id=b.id", TestCatalog());
  ASSERT_GE(plan.nodes().size(), 2U);
  const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&plan.nodes()[0].payload);
  ASSERT_NE(nullptr, lookup);
  EXPECT_EQ(BoundSourceId{0}, lookup->source);
  const auto& bound = plan.logical_plan().bound_select();
  const auto& key = std::get<BoundColumnExpression>(bound.expression(lookup->key).payload);
  EXPECT_EQ(BoundSourceId{1}, bound.source_columns()[key.column.value()].source);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("LOOP ORDER 1 0"));
}

TEST(PhysicalPlan, PreservesNativeCrossAndStarSourceSchedules) {
  struct Case {
    std::string_view sql;
    std::vector<BoundSourceId> order;
  };
  for (const Case& test : {
           Case{"SELECT a.id,b.Name,c.id FROM Items a CROSS JOIN Items b "
                "JOIN Tiny c ON c.id=a.id",
                {BoundSourceId{0}, BoundSourceId{2}, BoundSourceId{1}}},
           Case{"SELECT f.id,d1.Name,d2.Value,d3.id FROM Tiny f "
                "JOIN Items d1 ON d1.id=f.id JOIN Items d2 ON d2.id=f.id "
                "JOIN Items d3 ON d3.id=f.id",
                {BoundSourceId{0}, BoundSourceId{1}, BoundSourceId{2}, BoundSourceId{3}}},
       }) {
    SCOPED_TRACE(test.sql);
    const auto plan = OptimizeOrThrow(test.sql, TestCatalog());
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(test.order, plan.core_access_plans()[0].source_order);
    EXPECT_FALSE(plan.core_access_plans()[0].search_limited);
  }
}

TEST(PhysicalPlan, PublishesCompleteJoinedOrderAndMixedLoopDirections) {
  for (const std::string_view quantifier : {"", "ALL "}) {
    const PhysicalPlan plan = OptimizeOrThrow(
        "SELECT " + std::string{quantifier} +
            "a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY a.id DESC,b.id ASC LIMIT 2",
        TestCatalog());
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ((std::vector{BoundSourceId{0}, BoundSourceId{1}}),
              plan.core_access_plans()[0].source_order);
    ASSERT_TRUE(std::holds_alternative<PhysicalTableScanNode>(plan.nodes()[0].payload));
    ASSERT_TRUE(std::holds_alternative<PhysicalTableScanNode>(plan.nodes()[1].payload));
    EXPECT_EQ(PhysicalScanDirection::Reverse,
              std::get<PhysicalTableScanNode>(plan.nodes()[0].payload).direction);
    EXPECT_EQ(PhysicalScanDirection::Forward,
              std::get<PhysicalTableScanNode>(plan.nodes()[1].payload).direction);
    EXPECT_TRUE(AdvancedOrderNode(plan).input_order_satisfied());
    EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("ORDER USING INPUT ORDER"));
  }
}

TEST(PhysicalPlan, AppliesReverseBitsBySelectedDepthAfterJoinReordering) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a JOIN Tiny b ON a.id=b.id ORDER BY b.id DESC", TestCatalog());
  ASSERT_EQ(1U, plan.core_access_plans().size());
  EXPECT_EQ((std::vector{BoundSourceId{1}, BoundSourceId{0}}),
            plan.core_access_plans()[0].source_order);
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(plan.nodes()[0].payload));
  const auto* scan = std::get_if<PhysicalTableScanNode>(&plan.nodes()[1].payload);
  ASSERT_NE(nullptr, scan);
  EXPECT_EQ(BoundSourceId{1}, scan->source);
  EXPECT_EQ(PhysicalScanDirection::Reverse, scan->direction);
  EXPECT_TRUE(AdvancedOrderNode(plan).input_order_satisfied());
}

TEST(PhysicalPlan, UsesOnlyReadyCompatibleEqualityTermsForJoinedOrder) {
  struct Case {
    std::string_view sql;
    bool satisfied;
  };
  for (const Case& test : {
           Case{"SELECT a.id,b.Name FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name ORDER BY a.id,b.Name",
                true},
           Case{"SELECT a.id,b.Name FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name ORDER BY a.id,b.Name COLLATE BINARY",
                false},
           Case{"SELECT a.id,b.Name FROM Items a CROSS JOIN Items b "
                "WHERE b.Name IS NULL ORDER BY a.id,b.Name COLLATE BINARY",
                true},
           Case{"SELECT b.id FROM Items a CROSS JOIN Items b "
                "WHERE a.id=b.id ORDER BY b.id",
                false},
           Case{"SELECT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY a.id,b.Name,b.id",
                false},
           Case{"SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                "ORDER BY abs(-9223372036854775808),a.id,b.id",
                false},
           Case{"SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                "ORDER BY a.id,b.id,abs(-9223372036854775808)",
                true},
       }) {
    SCOPED_TRACE(test.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test.sql, TestCatalog());
    EXPECT_EQ(test.satisfied, AdvancedOrderNode(plan).input_order_satisfied());
  }
}

TEST(PhysicalPlan, RetainsSortingAcrossRightReplayAndDistinctBoundaries) {
  for (const std::string_view operation : {"LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    const PhysicalPlan plan =
        OptimizeOrThrow("SELECT a.id,b.id FROM Items a " + std::string{operation} +
                            " Items b ON b.id=a.id ORDER BY a.id,b.id",
                        TestCatalog());
    EXPECT_EQ(operation == "LEFT JOIN", AdvancedOrderNode(plan).input_order_satisfied());
  }
  const PhysicalPlan distinct = OptimizeOrThrow(
      "SELECT DISTINCT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY a.id,b.id",
      TestCatalog());
  EXPECT_FALSE(AdvancedOrderNode(distinct).input_order_satisfied());
}

TEST(PhysicalPlan, RecognizesOneRowJoinedUniqueLookupsWithoutShortcutOrIndexOrder) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
      "WHERE a.Code=?1 AND b.Code=?2 ORDER BY abs(-9223372036854775808)",
      IndexedCatalog());
  for (std::size_t source = 0; source < 2U; ++source) {
    const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[source].payload);
    ASSERT_NE(nullptr, index);
    EXPECT_EQ(IndexId{3}, index->index);
    EXPECT_EQ(1U, index->equalities.size());
  }
  EXPECT_TRUE(AdvancedOrderNode(plan).input_order_satisfied());
}

TEST(PhysicalPlan, PreservesStarSourceScheduleThroughBothOrderSolverPasses) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT f.id,d1.Name,d2.Value,d3.id FROM Tiny f "
      "JOIN Items d1 ON d1.id=f.id JOIN Items d2 ON d2.id=f.id "
      "JOIN Items d3 ON d3.id=f.id ORDER BY f.id DESC",
      TestCatalog());
  ASSERT_EQ(1U, plan.core_access_plans().size());
  EXPECT_EQ((std::vector{BoundSourceId{0}, BoundSourceId{1}, BoundSourceId{2}, BoundSourceId{3}}),
            plan.core_access_plans()[0].source_order);
  EXPECT_TRUE(AdvancedOrderNode(plan).input_order_satisfied());
  const auto* scan = std::get_if<PhysicalTableScanNode>(&plan.nodes()[0].payload);
  ASSERT_NE(nullptr, scan);
  EXPECT_EQ(PhysicalScanDirection::Reverse, scan->direction);
}

TEST(PhysicalPlan, ProvesOnlyTheInnermostOrderWithoutClaimingACompleteJoinedStream) {
  for (const std::string_view order : {"b.id", "b.id DESC"}) {
    const auto plan = OptimizeOrThrow("SELECT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY " +
                                          std::string{order} + " LIMIT 1",
                                      TestCatalog());
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_TRUE(plan.core_access_plans()[0].ordered_inner_loop);
    EXPECT_EQ(0U, AdvancedOrderNode(plan).ordered_prefix);
    EXPECT_FALSE(AdvancedOrderNode(plan).input_order_satisfied());
    const auto* scan = std::get_if<PhysicalTableScanNode>(&plan.nodes()[1].payload);
    ASSERT_NE(nullptr, scan);
    EXPECT_EQ(order == "b.id" ? PhysicalScanDirection::Forward : PhysicalScanDirection::Reverse,
              scan->direction);
    EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("ORDERED INNER LOOP"));
  }
  for (const std::string_view sql : {
           "SELECT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY b.id,a.id LIMIT 1",
           "SELECT a.id,b.id FROM Items a CROSS JOIN Items b WHERE b.id=a.id "
           "ORDER BY b.id LIMIT 1",
           "SELECT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY a.id,b.Name LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    const auto plan = OptimizeOrThrow(sql, TestCatalog());
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_FALSE(plan.core_access_plans()[0].ordered_inner_loop);
  }
}

TEST(PhysicalPlan, UsesSelectedInnerDepthAfterReorderingTheDeclaredSources) {
  const auto plan = OptimizeOrThrow(
      "SELECT a.id,b.id,c.id FROM Items a CROSS JOIN Items b JOIN Tiny c ON c.id=a.id "
      "ORDER BY b.id DESC LIMIT 1",
      TestCatalog());
  ASSERT_EQ(1U, plan.core_access_plans().size());
  EXPECT_EQ((std::vector{BoundSourceId{0}, BoundSourceId{2}, BoundSourceId{1}}),
            plan.core_access_plans()[0].source_order);
  EXPECT_TRUE(plan.core_access_plans()[0].ordered_inner_loop);
  const auto* scan = std::get_if<PhysicalTableScanNode>(&plan.nodes()[1].payload);
  ASSERT_NE(nullptr, scan);
  EXPECT_EQ(PhysicalScanDirection::Reverse, scan->direction);
  EXPECT_EQ(0U, AdvancedOrderNode(plan).ordered_prefix);
}

TEST(PhysicalPlan, AppliesTheOrderMaskBoundaryToTheOrderedInnerProbe) {
  constexpr std::size_t kNativeOrderMaskTerms = 63;
  for (const std::size_t terms : {kNativeOrderMaskTerms, kNativeOrderMaskTerms + 1U}) {
    std::string sql = "SELECT a.id,b.id FROM Items a CROSS JOIN Items b ORDER BY b.id";
    for (std::size_t term = 1; term < terms; ++term) {
      sql += ",b.id";
    }
    sql += " LIMIT 1";
    const auto plan = OptimizeOrThrow(sql, TestCatalog());
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(terms <= kNativeOrderMaskTerms, plan.core_access_plans()[0].ordered_inner_loop);
    EXPECT_EQ(0U, AdvancedOrderNode(plan).ordered_prefix);
  }
}

TEST(PhysicalPlan, MapsVisiblePrefixFieldsIntoTheCanonicalSortPayload) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Category,Score FROM Items ORDER BY Category,Score+0 LIMIT 2", IndexedCatalog());
  const auto& sort = SortNode(plan);
  EXPECT_EQ(1U, sort.ordered_prefix);
  EXPECT_FALSE(sort.input_order_satisfied());
  ASSERT_EQ(2U, sort.payload_expressions.size());
  const auto results = plan.logical_plan().bound_select().result_columns();
  EXPECT_EQ(results[0].expression, sort.payload_expressions[0]);
  EXPECT_EQ(results[1].expression, sort.payload_expressions[1]);
  EXPECT_EQ((std::vector{
                SortOutputField{.kind = SortOutputFieldKind::Payload, .field_index = 0},
                SortOutputField{.kind = SortOutputFieldKind::Payload, .field_index = 1},
            }),
            sort.output_fields);
}

TEST(PhysicalPlan, CostsOnlyNativeSyntacticIntegerLimitsAsFixed) {
  const auto catalog = IndexedCatalog();
  constexpr std::string_view kQuery =
      "SELECT id FROM Items WHERE likelihood(id+0>0,0.125) ORDER BY id LIMIT ";
  for (const std::string_view limit : {"?1", "TRUE", "+TRUE", "likely(2)", "2 COLLATE BINARY"}) {
    SCOPED_TRACE(limit);
    const PhysicalPlan plan = OptimizeOrThrow(std::string{kQuery} + std::string{limit}, catalog);
    EXPECT_TRUE(SortNode(plan).input_order_satisfied());
  }
  for (const std::string_view limit : {"1", "2", "+2", "-(-2)"}) {
    SCOPED_TRACE(limit);
    const PhysicalPlan plan = OptimizeOrThrow(std::string{kQuery} + std::string{limit}, catalog);
    EXPECT_FALSE(SortNode(plan).input_order_satisfied());
  }
}

TEST(PhysicalPlan, ClearsOrdinaryDistinctEstimateAtTheNativeOrderMaskBoundary) {
  constexpr std::size_t kNativeOrderMaskTerms = 63;
  for (const std::size_t terms : {kNativeOrderMaskTerms, kNativeOrderMaskTerms + 1U}) {
    SCOPED_TRACE(terms);
    std::string sql =
        "SELECT DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b WHERE b.Name=a.Name) "
        "FROM Items o ORDER BY o.id";
    for (std::size_t term = 1; term < terms; ++term) {
      sql += ",o.id";
    }
    const auto plan =
        OptimizeOrThrow(sql, TestCatalog("Items", 10), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    const PhysicalQueryView child{plan, BoundQueryId{1}};
    EXPECT_EQ(terms > kNativeOrderMaskTerms,
              std::ranges::any_of(child.nodes(), [](const PhysicalNode& node) {
                return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
              }));
  }
}

TEST(PhysicalPlan, PublishesBoundedSearchWithoutLosingItsSelectedConstraints) {
  constexpr std::size_t kAlternatives = 28;
  std::string sql = "SELECT Payload FROM Items WHERE 1";
  for (const std::string_view column : {"Category=", "Score>", "Score<"}) {
    for (std::size_t key = 0; key < kAlternatives; ++key) {
      sql.append(" AND ").append(column).append("?");
    }
  }
  const auto plan = OptimizeOrThrow(sql, IndexedCatalog());
  ASSERT_EQ(1U, plan.core_access_plans().size());
  EXPECT_TRUE(plan.core_access_plans()[0].search_limited);
  const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[0].payload);
  ASSERT_NE(nullptr, index);
  ASSERT_EQ(1U, index->equalities.size());
  ASSERT_TRUE(index->range.has_value());
  EXPECT_TRUE(index->range->lower.has_value());
  EXPECT_TRUE(index->range->upper.has_value());
  const auto filter = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), filter);
  EXPECT_EQ(3U * kAlternatives - 3U,
            std::get<PhysicalFilterNode>(filter->payload).predicates.size());
}

TEST(PhysicalPlan, SelectsAutomaticCoveringEqualityWithCompleteSourceMetadata) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT b.Name,b.Value,b.id FROM Items a JOIN Items b ON b.Name=a.Name", TestCatalog(),
      BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  ASSERT_GE(plan.nodes().size(), 2U);
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(plan.nodes()[0].payload));
  const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&plan.nodes()[1].payload);
  ASSERT_NE(nullptr, automatic);
  EXPECT_EQ(0U, automatic->core_index);
  EXPECT_EQ(BoundSourceId{1}, automatic->source);
  EXPECT_EQ(std::optional{TableId{0}}, automatic->table);
  EXPECT_EQ(RootPageId{2}, automatic->table_root_page);
  EXPECT_EQ(PhysicalScanDirection::Forward, automatic->direction);
  ASSERT_EQ(1U, automatic->equalities.size());
  const PhysicalIndexEquality& equality = automatic->equalities.front();
  EXPECT_EQ(ColumnId{1}, equality.column);
  EXPECT_EQ(TypeAffinity::Text, equality.affinity);
  EXPECT_EQ("NOCASE", equality.collation_name);
  EXPECT_EQ(SortOrder::Ascending, equality.order);
  EXPECT_TRUE(equality.reject_null);
  EXPECT_EQ((std::vector{ColumnId{2}}), automatic->covering_columns);
  EXPECT_EQ("automatic_index", PhysicalNodeKindName(PhysicalNodeKindOf(plan.nodes()[1])));
  EXPECT_EQ("automatic_index", PhysicalAccessKindName(PhysicalAccessKind::AutomaticIndex));
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("USING AUTOMATIC COVERING INDEX"));

  const PhysicalPlan rev_plan =
      OptimizeOrThrow("SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name", TestCatalog(),
                      BindEnvironment::Core(),
                      OptimizerOptions{
                          .allow_file_backed_automatic_indexes = true,
                          .reverse_unordered_selects = true,
                      });
  const auto* rev_auto = std::get_if<PhysicalAutomaticIndexNode>(&rev_plan.nodes()[1].payload);
  ASSERT_NE(nullptr, rev_auto);
  EXPECT_EQ(PhysicalScanDirection::Reverse, rev_auto->direction);
}

TEST(PhysicalPlan, ThreadsAutomaticBackendPermissionThroughEveryQueryAndStatementOwner) {
  for (const bool enabled : {false, true}) {
    const OptimizerOptions options{.allow_file_backed_automatic_indexes = enabled};
    for (const std::string_view sql :
         {"SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name",
          "SELECT (SELECT count(b.Value) FROM Items a JOIN Items b ON b.Name=a.Name)"}) {
      SCOPED_TRACE(sql);
      SCOPED_TRACE(enabled);
      const PhysicalPlan plan =
          OptimizeOrThrow(sql, TestCatalog(), BindEnvironment::Core(), options);
      EXPECT_EQ(options, plan.options());
      std::size_t automatic_sources = 0;
      for (std::size_t query = 0; query < plan.logical_plan().bound_select().query_count();
           ++query) {
        const PhysicalQueryView view{plan, BoundQueryId{static_cast<std::uint32_t>(query)}};
        EXPECT_EQ(options, view.options());
        automatic_sources += static_cast<std::size_t>(
            std::ranges::count_if(view.nodes(), [](const PhysicalNode& node) {
              return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
            }));
      }
      EXPECT_EQ(enabled ? 1U : 0U, automatic_sources);
      const PhysicalStatementPlan statement =
          OptimizeStatementOrThrow(sql, TestCatalog(), BindEnvironment::Core(), options);
      EXPECT_EQ(options, std::get<PhysicalPlan>(statement).options());
    }
  }
}

TEST(PhysicalPlan, DoesNotAssumeTemporaryStoragePermissionForDefaultOptimization) {
  constexpr std::string_view sql = "SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name";
  const PhysicalPlan plan = OptimizeOrThrow(sql, TestCatalog());
  EXPECT_FALSE(plan.options().allow_file_backed_automatic_indexes);
  EXPECT_FALSE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  }));
  const PhysicalStatementPlan statement = OptimizeStatementOrThrow(sql, TestCatalog());
  EXPECT_FALSE(std::get<PhysicalPlan>(statement).options().allow_file_backed_automatic_indexes);
}

TEST(PhysicalPlan, TerminatesBeforeReadingInvalidBorrowedQueryMetadata) {
  auto plan = OptimizeOrThrow("SELECT 1", TestCatalog());
  const auto retained = std::move(plan);
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  const PhysicalQueryView moved_owner{plan};
  const PhysicalQueryPlan query;
  const std::array views{
      moved_owner,
      PhysicalQueryView{retained, BoundQueryId{99}},
      PhysicalQueryView{LogicalQueryView{}, query, retained.options()},
  };
  using Accessor = void (*)(const PhysicalQueryView&);
  const std::array<Accessor, 11> accessors{
      [](const PhysicalQueryView& view) { static_cast<void>(view.logical_plan()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.options()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.nodes()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.node(PhysicalNodeId{0})); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.root()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.core_order_plans()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.core_order_plan(0)); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.candidates()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.selected_candidate_index()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.selected_candidate()); },
      [](const PhysicalQueryView& view) { static_cast<void>(view.core_access_plans()); },
  };
  constexpr int kInvariantTermination = 73;
  for (const auto& view : views) {
    ASSERT_FALSE(view.valid());
    for (std::size_t accessor = 0; accessor < accessors.size(); ++accessor) {
      SCOPED_TRACE(accessor);
      EXPECT_EXIT(
          {
            std::set_terminate([] { std::_Exit(kInvariantTermination); });
            accessors[accessor](view);
          },
          ::testing::ExitedWithCode(kInvariantTermination), "");
    }
  }
}

TEST(PhysicalPlan, ExplainPhysicalPlanReturnsEmptyForMovedFromPlanWithoutTerminating) {
  auto plan = OptimizeOrThrow("SELECT 1", TestCatalog());
  const auto retained = std::move(plan);
  ASSERT_TRUE(retained.valid());
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(plan.valid());
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_TRUE(ExplainPhysicalPlan(plan).empty());
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_TRUE(ExplainQueryPlanRows(plan).empty());
}

TEST(PhysicalMutationPlan, PreservesNativeClauseAndPassContextForSharedQueryPlanning) {
  struct Case {
    std::string_view sql;
    bool automatic;
    bool collect;
  };
  const std::array cases{
      Case{"UPDATE Items SET Value=(SELECT b.Value FROM Items a CROSS JOIN Items b "
           "WHERE b.Name=a.Name)",
           true, false},
      Case{"UPDATE Items SET Value=(SELECT b.Value FROM Items a CROSS JOIN Items b "
           "WHERE b.Name=a.Name) WHERE EXISTS(SELECT 1)",
           false, true},
      Case{"UPDATE Items SET Value=(SELECT b.Value FROM Items a CROSS JOIN Items b "
           "WHERE b.Name=a.Name) WHERE id=1",
           false, false},
      Case{"UPDATE Items SET Value=0 WHERE Value=(SELECT b.Value FROM Items a CROSS JOIN Items b "
           "WHERE b.Name=a.Name)",
           true, true},
      Case{"INSERT INTO Items(Value) VALUES((SELECT b.Value FROM Items a CROSS JOIN Items b "
           "WHERE b.Name=a.Name))",
           false, false},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    auto statement =
        OptimizeStatementOrThrow(test.sql, TestCatalog("Items", 10), BindEnvironment::Core(),
                                 OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    const auto& plan = std::get<PhysicalMutationPlan>(statement);
    const auto& logical = plan.logical_plan();
    const BoundSelect* owner = logical.query_owner();
    ASSERT_NE(nullptr, owner);
    const PhysicalQueryView child{LogicalQueryView{*owner, logical.query_plan(BoundQueryId{1})},
                                  plan.query_plan(BoundQueryId{1}), plan.options()};
    ASSERT_TRUE(child.valid());
    EXPECT_TRUE(child.options().allow_file_backed_automatic_indexes);
    EXPECT_EQ(test.automatic, std::ranges::any_of(child.nodes(), [](const PhysicalNode& node) {
                return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
              }));
    if (const auto* update = std::get_if<PhysicalUpdateMutation>(&plan.payload());
        update != nullptr) {
      EXPECT_EQ(test.collect, update->collect_original_rowids);
    }
  }
}

TEST(PhysicalMutationPlan, CollectsWhereQueriesButRetainsPointAndAssignmentOnlyAccess) {
  struct Case {
    std::string_view sql;
    bool collect;
  };
  const std::array cases{
      Case{"DELETE FROM Items WHERE EXISTS(SELECT 1)", true},
      Case{"DELETE FROM Items WHERE id=1 AND EXISTS(SELECT 1)", false},
      Case{"UPDATE Items SET Value=(SELECT 1)", false},
      Case{"UPDATE Items SET Value=1 WHERE coalesce((SELECT 1),0)>0", true},
      Case{"UPDATE Items SET Value=1 WHERE id=1 AND coalesce((SELECT 1),0)>0", false},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    auto statement = OptimizeStatementOrThrow(test.sql, TestCatalog());
    const auto& plan = std::get<PhysicalMutationPlan>(statement);
    if (const auto* update = std::get_if<PhysicalUpdateMutation>(&plan.payload());
        update != nullptr) {
      EXPECT_EQ(test.collect, update->collect_original_rowids);
    } else {
      EXPECT_EQ(test.collect,
                std::get<PhysicalDeleteMutation>(plan.payload()).collect_original_rowids);
    }
  }
}

TEST(PhysicalPlan, KeepsAutomaticSourcesBehindCostReadinessAndPreservationBarriers) {
  for (const std::string_view sql :
       {"SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name WHERE a.id=1",
        "SELECT b.Value FROM Tiny a JOIN Items b ON b.Name='x'",
        "SELECT b.Value FROM Items a JOIN Items b ON b.Name>a.Name",
        "SELECT b.Value FROM Items a JOIN Items b ON b.Name=b.Value",
        "SELECT b.Value FROM Items a LEFT JOIN Items b ON 1 "
        "WHERE b.Name=a.Name OR b.id IS NULL",
        "SELECT b.Value FROM Items a RIGHT JOIN Items b ON b.Name=a.Name",
        "SELECT b.Value FROM Items a FULL JOIN Items b ON b.Name=a.Name",
        "SELECT c.Value FROM Items a JOIN Items b ON b.id=a.id "
        "JOIN Items c ON c.Name=b.Name WHERE a.id=1"}) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan =
        OptimizeOrThrow(sql, TestCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    EXPECT_FALSE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
    }));
  }
  const PhysicalPlan reduced = OptimizeOrThrow(
      "SELECT b.Value FROM Items a LEFT JOIN Items b ON 1 WHERE b.Name=a.Name", TestCatalog(),
      BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  EXPECT_TRUE(std::ranges::any_of(reduced.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  }));
  ASSERT_EQ(1U, reduced.core_access_plans().size());
  EXPECT_EQ(0U, reduced.core_access_plans().front().outer_on_owners);
  for (const std::uint64_t rows : {std::uint64_t{10}, std::numeric_limits<std::uint64_t>::max()}) {
    SCOPED_TRACE(rows);
    const PhysicalPlan plan = OptimizeOrThrow(
        "SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name", TestCatalog("Items", rows),
        BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    EXPECT_EQ(rows == std::numeric_limits<std::uint64_t>::max(),
              std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
                return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
              }));
  }
}

TEST(PhysicalPlan, UsesNativeAutomaticDriversAcrossExpressionAndForwardDependencies) {
  struct Case {
    std::string_view sql;
    BoundSourceId indexed;
    std::vector<BoundSourceId> order;
  };
  for (const Case& test : {
           Case{"SELECT b.Value FROM Items a JOIN Items b ON b.Name=upper(a.Name)",
                BoundSourceId{1},
                {BoundSourceId{0}, BoundSourceId{1}}},
           Case{"SELECT b.Value FROM Items a JOIN Items b ON +b.Name=a.Name",
                BoundSourceId{0},
                {BoundSourceId{1}, BoundSourceId{0}}},
           Case{"SELECT b.Value FROM Items a JOIN Items b ON b.Name=c.Name CROSS JOIN Items c",
                BoundSourceId{2},
                {BoundSourceId{0}, BoundSourceId{1}, BoundSourceId{2}}},
       }) {
    SCOPED_TRACE(test.sql);
    const auto plan =
        OptimizeOrThrow(test.sql, TestCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    std::size_t automatic = 0;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* index = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
          index != nullptr) {
        EXPECT_EQ(test.indexed, index->source);
        ++automatic;
      }
    }
    EXPECT_EQ(1U, automatic);
    ASSERT_EQ(1U, plan.core_access_plans().size());
    EXPECT_EQ(test.order, plan.core_access_plans()[0].source_order);
  }
}

TEST(PhysicalPlan, PreservesOriginalThenCommutedAutomaticKeyOrder) {
  struct Case {
    std::string_view sql;
    BoundQueryId query;
    BoundSourceId source;
  };
  for (const Case& test : {
           Case{"SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE a.Name=b.Name AND b.Value=a.Value",
                BoundQueryId{0}, BoundSourceId{1}},
           Case{"SELECT (SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE o.Name=b.Name AND b.Value=a.Value) FROM Items o",
                BoundQueryId{1}, BoundSourceId{2}},
       }) {
    SCOPED_TRACE(test.sql);
    const auto plan =
        OptimizeOrThrow(test.sql, TestCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    const PhysicalQueryView query{plan, test.query};
    const auto selected = std::ranges::find_if(query.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
    });
    ASSERT_NE(query.nodes().end(), selected);
    const auto& automatic = std::get<PhysicalAutomaticIndexNode>(selected->payload);
    EXPECT_EQ(test.source, automatic.source);
    ASSERT_EQ(2U, automatic.equalities.size());
    EXPECT_EQ(ColumnId{2}, automatic.equalities[0].column);
    EXPECT_EQ(ColumnId{1}, automatic.equalities[1].column);
  }
}

TEST(PhysicalPlan, PreservesNativeSharedTopBitAndWideAutomaticCoveringTail) {
  constexpr std::size_t kColumnCount = 66;
  CatalogInput input{.schema_name = "main"};
  CatalogTableInput table{
      .name = "Wide",
      .root_page = RootPageId{2},
      .columns = {{.name = "id", .declared_type = "INTEGER", .primary_key = true}},
      .rowid_alias = ColumnId{0},
      .statistics = {.has_stat1 = true, .estimated_rows = 100},
  };
  std::string definition = "CREATE TABLE Wide(id INTEGER PRIMARY KEY";
  for (std::size_t column = 1; column < kColumnCount; ++column) {
    const std::string name = "c" + std::to_string(column);
    definition.append(",").append(name).append(" INT");
    table.columns.push_back(CatalogColumnInput{.name = name, .declared_type = "INT"});
  }
  definition.push_back(')');
  input.definitions.push_back(ParseTree(definition));
  input.tables.push_back(std::move(table));
  auto catalog = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(catalog.has_value());
  const auto plan = OptimizeOrThrow(
      "SELECT b.id FROM Wide a CROSS JOIN Wide b WHERE b.c63=a.c1 AND b.c64=a.c2", *catalog,
      BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  const auto selected = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), selected);
  const auto& automatic = std::get<PhysicalAutomaticIndexNode>(selected->payload);
  ASSERT_EQ(1U, automatic.equalities.size());
  EXPECT_EQ(ColumnId{63}, automatic.equalities[0].column);
  EXPECT_EQ((std::vector{ColumnId{63}, ColumnId{64}, ColumnId{65}}), automatic.covering_columns);
}

TEST(PhysicalPlan, CarriesNativeOuterLoopEstimatesOnlyAcrossActiveSourceScopes) {
  struct Case {
    std::string_view sql;
    bool automatic;
    BoundQueryId query{1};
  };
  for (const Case& test : {
           Case{"SELECT (SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name) FROM Items o",
                true},
           Case{"SELECT (SELECT b.Value FROM Items a CROSS JOIN Items b WHERE b.Name=a.Name)",
                false},
           Case{"SELECT (VALUES(8),((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name))) FROM Items o",
                false, BoundQueryId{2}},
           Case{"SELECT (VALUES((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)),(8)) FROM Items o",
                true, BoundQueryId{2}},
           Case{"SELECT EXISTS(VALUES((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)),(8)) FROM Items o",
                false, BoundQueryId{2}},
           Case{"SELECT count(),(SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name) FROM Items o",
                false},
           Case{"SELECT sum((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)) FROM Items o",
                true},
           Case{"SELECT sum((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)) FROM Items o GROUP BY o.Name",
                false},
           Case{"SELECT sum((SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)) FROM Items o GROUP BY o.id",
                true},
           Case{"SELECT o.id FROM Items o WHERE o.Value>(SELECT b.Value FROM Items a "
                "CROSS JOIN Items b WHERE b.Name=a.Name)",
                true},
           Case{"SELECT o.id FROM Items o WHERE EXISTS(SELECT b.Value FROM Items a "
                "CROSS JOIN Items b WHERE b.Name=a.Name)",
                true},
           Case{"SELECT DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name) FROM Items o",
                false},
           Case{"SELECT DISTINCT o.Value,(SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name) FROM Items o ORDER BY o.id",
                false},
           Case{"SELECT sum(DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)) FROM Items o",
                false},
           Case{"SELECT sum(DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b "
                "WHERE b.Name=a.Name)) FROM Items o GROUP BY o.id",
                false},
       }) {
    SCOPED_TRACE(test.sql);
    const auto plan =
        OptimizeOrThrow(test.sql, TestCatalog("Items", 10), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    const PhysicalQueryView child{plan, test.query};
    EXPECT_EQ(test.automatic, std::ranges::any_of(child.nodes(), [](const PhysicalNode& node) {
                return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
              }));
  }
  const auto shortcut = OptimizeOrThrow(
      "SELECT DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b WHERE b.Name=a.Name) "
      "FROM Items o WHERE o.id=1",
      TestCatalog(), BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  const PhysicalQueryView child{shortcut, BoundQueryId{1}};
  EXPECT_TRUE(std::ranges::any_of(child.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  }));
  const auto source_free = OptimizeOrThrow(
      "SELECT DISTINCT (SELECT b.Value FROM Items a CROSS JOIN Items b WHERE b.Name=a.Name)",
      TestCatalog(), BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  const PhysicalQueryView source_free_child{source_free, BoundQueryId{1}};
  EXPECT_FALSE(std::ranges::any_of(source_free_child.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  }));
}

TEST(PhysicalPlan, ExplainsNativePartialAutomaticConstruction) {
  const auto plan = OptimizeOrThrow(
      "SELECT b.Value FROM Items a CROSS JOIN Items b WHERE a.Name=b.Name AND b.Value>0",
      TestCatalog(), BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  EXPECT_NE(std::string::npos,
            ExplainPhysicalPlan(plan).find("USING AUTOMATIC PARTIAL COVERING INDEX"));
}

TEST(PhysicalPlan, DiscoversAutomaticCoveringValuesInTheirActualCompoundCore) {
  struct Case {
    std::string_view sql;
    std::vector<ColumnId> covering;
    BoundSourceId source{2};
  };
  for (const Case& test_case : {
           Case{.sql = "SELECT Value FROM Items WHERE id=1 UNION ALL "
                       "SELECT b.Name FROM Items a JOIN Items b ON b.Name=a.Name",
                .covering = {}},
           Case{.sql = "SELECT Name FROM Items WHERE id=1 UNION ALL "
                       "SELECT b.Value FROM Items a JOIN Items b ON b.Name=a.Name",
                .covering = {ColumnId{2}}},
           Case{.sql = "SELECT Value FROM Items WHERE id=1 UNION ALL "
                       "SELECT b.id FROM Items a JOIN Items b "
                       "ON b.Name=a.Name AND b.Value>0",
                .covering = {},
                .source = BoundSourceId{1}},
       }) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan =
        OptimizeOrThrow(test_case.sql, TestCatalog(), BindEnvironment::Core(),
                        OptimizerOptions{.allow_file_backed_automatic_indexes = true});
    std::size_t count = 0;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
          automatic != nullptr) {
        EXPECT_EQ(1U, automatic->core_index);
        EXPECT_EQ(test_case.source, automatic->source);
        EXPECT_EQ(test_case.covering, automatic->covering_columns);
        ++count;
      }
    }
    EXPECT_EQ(1U, count);
  }
}

TEST(PhysicalPlan, PreservesStoredAndRowidPriorityOverAutomaticSources) {
  const PhysicalPlan indexed = OptimizeOrThrow(
      "SELECT a.id,b.Payload FROM Items a JOIN Items b ON b.Category=a.Category", IndexedCatalog(),
      BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(indexed.nodes()[0].payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(indexed.nodes()[0].payload).covering);
  EXPECT_FALSE(std::ranges::any_of(indexed.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
  }));
  ASSERT_EQ(1U, indexed.core_access_plans().size());
  EXPECT_EQ((std::vector{BoundSourceId{1}, BoundSourceId{0}}),
            indexed.core_access_plans()[0].source_order);
  const PhysicalPlan rowid = OptimizeOrThrow(
      "SELECT a.id,b.Value FROM Items a JOIN Items b ON b.id=a.id AND b.Name=a.Name", TestCatalog(),
      BindEnvironment::Core(), OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(rowid.nodes()[1].payload));
}

TEST(PhysicalPlan, SelectsCoveringStoredIndexPrefixesForJoinedSources) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id,b.Category,b.Score FROM Items a JOIN Items b "
      "ON b.Category=a.Category AND b.Score=a.Score WHERE a.id=?1",
      IndexedCatalog());
  ASSERT_GE(plan.nodes().size(), 2U);
  const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[1].payload);
  ASSERT_NE(nullptr, index);
  EXPECT_EQ(0U, index->core_index);
  EXPECT_EQ(BoundSourceId{1}, index->source);
  EXPECT_EQ(TableId{0}, index->table);
  EXPECT_EQ(IndexId{0}, index->index);
  EXPECT_EQ(RootPageId{10}, index->index_root_page);
  EXPECT_TRUE(index->covering);
  EXPECT_FALSE(index->range.has_value());
  ASSERT_EQ(2U, index->equalities.size());
  EXPECT_EQ(ColumnId{1}, index->equalities[0].column);
  EXPECT_EQ(ColumnId{2}, index->equalities[1].column);
  EXPECT_EQ(SortOrder::Descending, index->equalities[1].order);
  const BoundSelect& bound = plan.logical_plan().bound_select();
  for (const PhysicalIndexEquality& equality : index->equalities) {
    const auto& key = std::get<BoundColumnExpression>(bound.expression(equality.key).payload);
    EXPECT_EQ(BoundSourceId{0}, bound.source_columns()[key.column.value()].source);
    EXPECT_TRUE(equality.reject_null);
  }
  EXPECT_NE(std::string::npos,
            ExplainPhysicalPlan(plan).find("SEARCH \"Items\" USING COVERING INDEX "
                                           "\"items_category_score\""));
}

TEST(PhysicalPlan, DoesNotConstrainTextIndexesWithNumericComparisonAffinity) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT id,Category FROM Items "
      "WHERE Category=(SELECT Score FROM Items WHERE id=1)",
      IndexedCatalog());
  ASSERT_FALSE(plan.candidates().empty());
  for (const AccessPathCandidate& candidate : plan.candidates()) {
    EXPECT_EQ(0U, candidate.equality_term_count);
    EXPECT_EQ(0U, candidate.range_bound_count);
  }
}

TEST(PhysicalPlan, SelectsNoncoveringStoredIndexPrefixesForJoinedSources) {
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT a.id,b.id,b.Payload FROM Items a JOIN Items b "
      "ON b.Category=a.Category AND b.Score=a.Score WHERE a.id=?1",
      IndexedCatalog());
  ASSERT_GE(plan.nodes().size(), 2U);
  const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[1].payload);
  ASSERT_NE(nullptr, index);
  EXPECT_EQ(0U, index->core_index);
  EXPECT_EQ(BoundSourceId{1}, index->source);
  EXPECT_EQ(TableId{0}, index->table);
  EXPECT_EQ(IndexId{0}, index->index);
  EXPECT_EQ(RootPageId{10}, index->index_root_page);
  EXPECT_FALSE(index->covering);
  EXPECT_FALSE(index->range.has_value());
  ASSERT_EQ(2U, index->equalities.size());
  EXPECT_EQ(ColumnId{1}, index->equalities[0].column);
  EXPECT_EQ(ColumnId{2}, index->equalities[1].column);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("SEARCH \"Items\" USING INDEX "
                                                              "\"items_category_score\""));
}

TEST(PhysicalPlan, SelectsParameterizedJoinedRangesWithAndWithoutEqualityPrefixes) {
  struct Case {
    std::string_view predicate;
    IndexId index;
    ColumnId column;
    std::size_t equalities;
    SortOrder order;
    std::optional<bool> lower;
    std::optional<bool> upper;
  };
  const std::array cases{
      Case{.predicate = "b.Category>=a.Category AND b.Category<=a.Category",
           .index = IndexId{0},
           .column = ColumnId{1},
           .equalities = 0,
           .order = SortOrder::Ascending,
           .lower = true,
           .upper = true},
      Case{.predicate = "a.Score<b.Score",
           .index = IndexId{1},
           .column = ColumnId{2},
           .equalities = 0,
           .order = SortOrder::Descending,
           .lower = false,
           .upper = std::nullopt},
      Case{.predicate = "b.Score<=a.Score",
           .index = IndexId{1},
           .column = ColumnId{2},
           .equalities = 0,
           .order = SortOrder::Descending,
           .lower = std::nullopt,
           .upper = true},
      Case{.predicate = "b.Category IS a.Category AND a.Score<b.Score AND b.Score<=?2",
           .index = IndexId{0},
           .column = ColumnId{2},
           .equalities = 1,
           .order = SortOrder::Descending,
           .lower = false,
           .upper = true},
      Case{.predicate = "b.Category IS a.Category AND b.Score<?2",
           .index = IndexId{0},
           .column = ColumnId{2},
           .equalities = 1,
           .order = SortOrder::Descending,
           .lower = std::nullopt,
           .upper = false},
  };
  for (const bool covering : {true, false}) {
    for (const std::string_view join : {"JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
      for (const Case& test_case : cases) {
        SCOPED_TRACE(::testing::Message()
                     << join << " covering=" << covering << " " << test_case.predicate);
        const PhysicalPlan plan =
            OptimizeOrThrow("SELECT a.id,b.id" + std::string{covering ? "" : ",b.Payload"} +
                                " FROM Items a " + std::string{join} + " Items b ON " +
                                std::string{test_case.predicate} + " WHERE a.id=?1",
                            IndexedCatalog());
        ASSERT_GE(plan.nodes().size(), 2U);
        const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes()[1].payload);
        ASSERT_NE(nullptr, index);
        EXPECT_EQ(BoundSourceId{1}, index->source);
        EXPECT_EQ(test_case.index, index->index);
        EXPECT_EQ(covering, index->covering);
        EXPECT_EQ(PhysicalScanDirection::Forward, index->direction);
        EXPECT_EQ(test_case.equalities, index->equalities.size());
        ASSERT_TRUE(index->range.has_value());
        const PhysicalIndexRange& range = *index->range;
        EXPECT_EQ(test_case.column, range.column);
        EXPECT_EQ(test_case.order, range.order);
        ASSERT_EQ(test_case.lower.has_value(), range.lower.has_value());
        ASSERT_EQ(test_case.upper.has_value(), range.upper.has_value());
        if (range.lower.has_value()) {
          EXPECT_EQ(test_case.lower, range.lower->inclusive);
        }
        if (range.upper.has_value()) {
          EXPECT_EQ(test_case.upper, range.upper->inclusive);
        }
      }
    }
  }
}

TEST(PhysicalPlan, KeepsJoinedEqualityAccessWithinSourceAndPreservationBarriers) {
  struct Case {
    std::string_view sql;
    std::vector<BoundSourceId> indexes;
    std::vector<BoundSourceId> noncovering{};
    std::vector<BoundSourceId> ranges{};
  };
  const std::array cases{
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category IS a.Category",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON a.Category=b.Category COLLATE NOCASE",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b ON b.Category=?1",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a RIGHT JOIN Items b ON b.Category='alpha'",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b "
                  "ON b.Category=coalesce(a.Category,?1)",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                  "WHERE a.Category=?1 AND b.Category=a.Category",
           .indexes = {BoundSourceId{0}, BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b "
                  "ON 1 WHERE b.Category=?1",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b "
                  "ON 1 WHERE b.Category=?1 OR b.id IS NULL",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a RIGHT JOIN Items b "
                  "ON 1 WHERE b.Category=?1",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b "
                  "ON 1 WHERE a.Category=?1",
           .indexes = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b "
                  "ON 1 WHERE a.Category=?1 OR a.id IS NULL",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.Category=c.Category "
                  "LEFT JOIN Items c ON c.Category=a.Category",
           .indexes = {BoundSourceId{0}, BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category=b.Code", .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON +b.Category=a.Category",
           .indexes = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Category=abs(a.Score)",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Category COLLATE BINARY=a.Category",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category=a.Score",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.Payload FROM Items a JOIN Items b "
                  "ON b.Category=a.Category",
           .indexes = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category=a.Category "
                  "ORDER BY b.Payload",
           .indexes = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.Category=a.Category "
                  "JOIN Items c ON c.Code=b.Payload",
           .indexes = {BoundSourceId{0}, BoundSourceId{2}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Category=a.Category AND b.Score>a.Score",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id AND b.Category=a.Category",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Code=a.Code",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Flag=a.Flag",
           .indexes = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.Payload FROM Items a JOIN Items b ON b.Flag=a.Flag",
           .indexes = {BoundSourceId{0}}},
  };
  const auto catalog = IndexedCatalog();
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, catalog);
    std::vector<BoundSourceId> indexes;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* index = std::get_if<PhysicalIndexScanNode>(&node.payload); index != nullptr) {
        if (index->equalities.empty() && !index->range.has_value()) {
          EXPECT_TRUE(index->covering);
          continue;
        }
        EXPECT_EQ(!std::ranges::contains(test_case.noncovering, index->source), index->covering);
        EXPECT_EQ(std::ranges::contains(test_case.ranges, index->source), index->range.has_value());
        EXPECT_TRUE(!index->equalities.empty() || index->range.has_value());
        indexes.push_back(index->source);
      }
    }
    EXPECT_EQ(test_case.indexes, indexes);
  }
}

TEST(PhysicalPlan, KeepsJoinedRangesWithinCanonicalAdmissionBarriers) {
  struct Case {
    std::string_view sql;
    std::vector<BoundSourceId> indexes;
    std::vector<BoundSourceId> ranges{};
  };
  const std::array cases{
      Case{.sql = "SELECT a.id,b.id FROM Items a CROSS JOIN Items b "
                  "WHERE a.Score>?1 AND b.Score>=a.Score AND b.Score<=?2",
           .indexes = {BoundSourceId{0}, BoundSourceId{1}},
           .ranges = {BoundSourceId{0}, BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category>a.Category",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a LEFT JOIN Items b ON 1 WHERE b.Score>?1",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a RIGHT JOIN Items b ON 1 WHERE b.Score>?1",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a FULL JOIN Items b ON 1 WHERE a.Score>?1",
           .indexes = {BoundSourceId{0}},
           .ranges = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id,c.id FROM Items a JOIN Items b ON b.Score>c.Score "
                  "LEFT JOIN Items c ON c.Score>=a.Score",
           .indexes = {BoundSourceId{2}},
           .ranges = {BoundSourceId{2}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Score>b.Flag", .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON +b.Score>a.Score",
           .indexes = {BoundSourceId{0}},
           .ranges = {BoundSourceId{0}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Score>abs(a.Score)",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Category>a.Score",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Category COLLATE BINARY>a.Category",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Code>a.Code", .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.id=a.id AND b.Score>a.Score",
           .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON 1", .indexes = {}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Score>coalesce(a.Score,?1)",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b ON b.Score>a.rowid",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
      Case{.sql = "SELECT a.id,b.id FROM Items a JOIN Items b "
                  "ON b.Category=a.Category AND b.Score>abs(a.Score)",
           .indexes = {BoundSourceId{1}},
           .ranges = {BoundSourceId{1}}},
  };
  const auto catalog = IndexedCatalog();
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const PhysicalPlan plan = OptimizeOrThrow(test_case.sql, catalog);
    std::vector<BoundSourceId> indexes;
    for (const PhysicalNode& node : plan.nodes()) {
      if (const auto* index = std::get_if<PhysicalIndexScanNode>(&node.payload); index != nullptr) {
        if (index->equalities.empty() && !index->range.has_value()) {
          EXPECT_TRUE(index->covering);
          continue;
        }
        EXPECT_EQ(std::ranges::contains(test_case.ranges, index->source), index->range.has_value());
        EXPECT_TRUE(!index->equalities.empty() || index->range.has_value());
        indexes.push_back(index->source);
      }
    }
    EXPECT_EQ(test_case.indexes, indexes);
  }
}
}  // namespace
}  // namespace modern_sqlite
