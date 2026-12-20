#include "tests/unit/optimizer/physical_plan_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace physical_plan_test_support;

TEST(PhysicalPlan, KeepsLaterRowIdBoundsResidualAndRejectsAccessBarriers) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan repeated =
      OptimizeOrThrow("SELECT Name FROM Items WHERE id>?1 AND id>=?2", catalog);
  const auto& range = std::get<PhysicalRowIdRangeNode>(repeated.nodes()[0].payload);
  ASSERT_TRUE(range.lower.has_value());
  const auto& first = std::get<BoundParameterExpression>(
      repeated.logical_plan().bound_select().expression(range.lower->key).payload);
  EXPECT_EQ(0U, first.parameter.value());
  const auto& filter = std::get<PhysicalFilterNode>(repeated.nodes()[1].payload);
  ASSERT_EQ(1U, filter.predicates.size());
  const auto& residual = std::get<BoundComparisonExpression>(
      repeated.logical_plan().bound_select().expression(filter.predicates[0]).payload);
  const auto& second = std::get<BoundParameterExpression>(
      repeated.logical_plan().bound_select().expression(residual.right).payload);
  EXPECT_EQ(1U, second.parameter.value());

  constexpr std::array<std::string_view, 3> barriers{
      "SELECT Name FROM Items WHERE +id>?1",
      "SELECT Name FROM Items WHERE id>Name",
      "SELECT key FROM wr WHERE key>'a'",
  };
  for (const std::string_view sql : barriers) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_FALSE(std::holds_alternative<PhysicalRowIdRangeNode>(plan.nodes()[0].payload));
  }
}

TEST(PhysicalPlan, PublishesRowIdRangesForEveryNonjoinedCoreAndAggregateDirection) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan compound = OptimizeOrThrow(
      "SELECT id FROM Items WHERE id<2 UNION ALL SELECT id FROM Items WHERE id>=2", catalog);
  ASSERT_EQ(2U, compound.core_access_plans().size());
  for (std::size_t core = 0; core < compound.core_access_plans().size(); ++core) {
    EXPECT_EQ(core, compound.core_access_plans()[core].core_index);
    const auto& selected = compound.core_access_plans()[core];
    ASSERT_LT(selected.selected_candidate, selected.candidates.size());
    EXPECT_EQ(PhysicalAccessKind::RowIdRange,
              selected.candidates[selected.selected_candidate].kind);
  }
  EXPECT_TRUE(
      std::ranges::equal(compound.core_access_plans()[0].candidates, compound.candidates()));

  const PhysicalPlan maximum = OptimizeOrThrow("SELECT max(id) FROM Items WHERE id<3", catalog);
  const auto& reverse = std::get<PhysicalRowIdRangeNode>(maximum.nodes()[0].payload);
  EXPECT_EQ(PhysicalScanDirection::Reverse, reverse.direction);
  EXPECT_EQ(
      "SEARCH \"Items\" USING INTEGER PRIMARY KEY (rowid<?) REVERSE\n"
      "AGGREGATE CORE 0 INDEXED MIN/MAX",
      ExplainPhysicalPlan(maximum));

  const PhysicalPlan grouped = OptimizeOrThrow(
      "SELECT id,count() FROM Items "
      "WHERE (NULL OR abs(id-id-9223372036854775807-1)) AND id<0 "
      "GROUP BY id ORDER BY id",
      catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdRangeNode>(grouped.nodes()[0].payload));
  EXPECT_EQ(PhysicalAggregateStrategy::OrderedGroup, AggregateNode(grouped).strategy);

  const PhysicalPlan schema =
      OptimizeOrThrow("SELECT name FROM main.sqlite_schema WHERE rowid<3", catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdRangeNode>(schema.nodes()[0].payload));
}

TEST(PhysicalPlan, PreservesFirstOriginalRowIdKeyAndResidualOccurrences) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan collated =
      OptimizeOrThrow("SELECT Name FROM Items WHERE rowid=(? COLLATE NOCASE)", catalog);
  const auto& collated_lookup = std::get<PhysicalRowIdLookupNode>(collated.nodes()[0].payload);
  const BoundSelect& collated_bound = collated.logical_plan().bound_select();
  const auto& collated_key =
      std::get<BoundCollateExpression>(collated_bound.expression(collated_lookup.key).payload);
  EXPECT_TRUE(std::holds_alternative<BoundParameterExpression>(
      collated_bound.expression(collated_key.operand).payload));

  const PhysicalPlan repeated =
      OptimizeOrThrow("SELECT Name FROM Items WHERE rowid=?1 AND rowid=?2", catalog);
  const auto& repeated_lookup = std::get<PhysicalRowIdLookupNode>(repeated.nodes()[0].payload);
  const BoundSelect& repeated_bound = repeated.logical_plan().bound_select();
  EXPECT_EQ(
      0U, std::get<BoundParameterExpression>(repeated_bound.expression(repeated_lookup.key).payload)
              .parameter.value());

  const auto& filter = std::get<PhysicalFilterNode>(repeated.nodes()[1].payload);
  ASSERT_EQ(1U, filter.predicates.size());
  const auto& residual =
      std::get<BoundComparisonExpression>(repeated_bound.expression(filter.predicates[0]).payload);
  EXPECT_EQ(1U,
            std::get<BoundParameterExpression>(repeated_bound.expression(residual.right).payload)
                .parameter.value());
}

TEST(PhysicalPlan, RejectsAffinityBarriersAndSourceDependentKeys) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::array<std::string_view, 4> queries{
      "SELECT Name FROM Items WHERE +rowid=?",
      "SELECT Name FROM Items WHERE likely(rowid)='1'",
      "SELECT Name FROM Items WHERE rowid=Name",
      "SELECT key FROM wr WHERE +key=?",
  };
  for (const std::string_view sql : queries) {
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(plan.nodes()[0].payload)) << sql;
  }
  const PhysicalPlan wr_pk = OptimizeOrThrow("SELECT key FROM wr WHERE key=?", catalog);
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(wr_pk.nodes()[0].payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(wr_pk.nodes()[0].payload).covering);
}

TEST(PhysicalPlan, OrdersGuardLookupResidualLimitAndProjection) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Name FROM Items "
      "WHERE stable_guard(?)=1 AND rowid=volatile_key() AND Name=? "
      "LIMIT 1 OFFSET 1",
      catalog, TestEnvironment());

  ASSERT_EQ(5U, plan.nodes().size());
  const auto& lookup = std::get<PhysicalRowIdLookupNode>(plan.nodes()[0].payload);
  const auto& key_call = std::get<BoundScalarCallExpression>(
      plan.logical_plan().bound_select().expression(lookup.key).payload);
  EXPECT_EQ("volatile_key",
            plan.logical_plan().bound_select().functions()[key_call.function.value()].name);

  const auto& guard = std::get<PhysicalGuardNode>(plan.nodes()[1].payload);
  EXPECT_EQ(PhysicalNodeId{0}, guard.input);
  ASSERT_EQ(1U, guard.predicates.size());
  const auto& guard_comparison = std::get<BoundComparisonExpression>(
      plan.logical_plan().bound_select().expression(guard.predicates[0]).payload);
  const auto& guard_call = std::get<BoundScalarCallExpression>(
      plan.logical_plan().bound_select().expression(guard_comparison.left).payload);
  EXPECT_EQ("stable_guard",
            plan.logical_plan().bound_select().functions()[guard_call.function.value()].name);

  const auto& filter = std::get<PhysicalFilterNode>(plan.nodes()[2].payload);
  EXPECT_EQ(PhysicalNodeId{1}, filter.input);
  ASSERT_EQ(1U, filter.predicates.size());

  const auto& limit = std::get<PhysicalLimitNode>(plan.nodes()[3].payload);
  EXPECT_EQ(PhysicalNodeId{2}, limit.input);
  ASSERT_NE(nullptr, plan.logical_plan().bound_select().limit());
  EXPECT_EQ(plan.logical_plan().bound_select().limit()->limit, limit.limit);
  EXPECT_EQ(plan.logical_plan().bound_select().limit()->offset, limit.offset);

  const auto& projection = std::get<PhysicalProjectionNode>(plan.nodes()[4].payload);
  EXPECT_EQ(PhysicalNodeId{3}, projection.input);
  EXPECT_EQ(plan.logical_plan().root(), projection.logical_projection);
}

TEST(PhysicalPlan, MapsOrderedLogicalMetadataAndRuntimeLimitStrategy) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Name, abs(?) FROM Items WHERE id > ? "
      "ORDER BY Name DESC NULLS FIRST LIMIT ? OFFSET ?",
      catalog);

  ASSERT_EQ(4U, plan.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdRangeNode>(plan.nodes()[0].payload));

  const auto& sort = std::get<PhysicalSortNode>(plan.nodes()[1].payload);
  EXPECT_EQ(PhysicalNodeId{0}, sort.input);
  EXPECT_EQ(OrderEvaluationSchedule::KeysThenAdmissionThenPayload, sort.schedule);
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, sort.strategy);
  EXPECT_FALSE(sort.input_order_satisfied());
  ASSERT_EQ(1U, sort.terms.size());
  EXPECT_EQ(SortOrder::Descending, sort.terms[0].order);
  EXPECT_EQ(BoundNullPlacement::First, sort.terms[0].null_placement);
  ASSERT_EQ(1U, sort.payload_expressions.size());
  ASSERT_EQ(2U, sort.output_fields.size());
  EXPECT_EQ((SortOutputField{.kind = SortOutputFieldKind::Key, .field_index = 0}),
            sort.output_fields[0]);
  EXPECT_EQ((SortOutputField{.kind = SortOutputFieldKind::Payload, .field_index = 0}),
            sort.output_fields[1]);

  const auto& logical_order = std::get<LogicalOrderNode>(plan.logical_plan().nodes()[2].payload);
  EXPECT_EQ(logical_order.terms[0].expression, sort.terms[0].expression);
  EXPECT_EQ(logical_order.payload_expressions, sort.payload_expressions);
  EXPECT_EQ(logical_order.output_fields, sort.output_fields);

  const auto& limit = std::get<PhysicalLimitNode>(plan.nodes()[2].payload);
  EXPECT_EQ(PhysicalNodeId{1}, limit.input);
  const auto& output = std::get<PhysicalOutputNode>(plan.nodes()[3].payload);
  EXPECT_EQ(PhysicalNodeId{2}, output.input);
  EXPECT_EQ(plan.logical_plan().root(), output.logical_output);
}

TEST(PhysicalPlan, UsesMatchingIndexOrderAndExplainsTerms) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Category, Score FROM Items WHERE Category=?1 "
      "ORDER BY Score DESC LIMIT ?2",
      catalog);

  EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.selected_candidate()->kind);
  ASSERT_EQ(4U, plan.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes()[0].payload));
  const auto& sort = std::get<PhysicalSortNode>(plan.nodes()[1].payload);
  EXPECT_EQ(PhysicalNodeId{0}, sort.input);
  EXPECT_EQ(PhysicalSortStrategy::RuntimeLimit, sort.strategy);
  EXPECT_TRUE(sort.input_order_satisfied());
  EXPECT_EQ(
      "SEARCH \"Items\" USING COVERING INDEX \"items_category_score\" (\"Category\"=?)\n"
      "SORT 1 TERM (COLLATE \"BINARY\" DESC NULLS LAST) USING INPUT ORDER",
      ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, PublishesNativeTwoPassNullIndexOrdering) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const bool reverse : {false, true}) {
    const PhysicalPlan plan =
        OptimizeOrThrow(reverse ? "SELECT Name FROM Items ORDER BY Name DESC NULLS FIRST"
                                : "SELECT Name FROM Items ORDER BY Name NULLS LAST",
                        catalog);
    const auto& scan = std::get<PhysicalIndexScanNode>(plan.nodes()[0].payload);
    EXPECT_TRUE(scan.two_pass_null_order);
    EXPECT_EQ(reverse ? PhysicalScanDirection::Reverse : PhysicalScanDirection::Forward,
              scan.direction);
    EXPECT_TRUE(std::get<PhysicalSortNode>(plan.nodes()[1].payload).input_order_satisfied());
    EXPECT_NE(std::string::npos, ExplainPhysicalPlan(plan).find("TWO-PASS NULL ORDER"));
  }
  const PhysicalPlan ranged =
      OptimizeOrThrow("SELECT Name FROM Items WHERE Name>?1 ORDER BY Name NULLS LAST", catalog);
  const auto& scan = std::get<PhysicalIndexScanNode>(ranged.nodes()[0].payload);
  EXPECT_TRUE(scan.range.has_value());
  EXPECT_FALSE(scan.two_pass_null_order);
  EXPECT_TRUE(std::get<PhysicalSortNode>(ranged.nodes()[1].payload).input_order_satisfied());
}

TEST(PhysicalPlan, RestrictsNondefaultNullOrderingToTheFirstUnconstrainedIndexKey) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan suffix = OptimizeOrThrow(
      "SELECT Category,Score FROM Items ORDER BY Category,Score DESC NULLS FIRST", catalog);
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(suffix.nodes()[0].payload).two_pass_null_order);
  EXPECT_EQ(1U, std::get<PhysicalSortNode>(suffix.nodes()[1].payload).ordered_prefix);

  const PhysicalPlan constrained = OptimizeOrThrow(
      "SELECT Category,Score FROM Items WHERE Category=?1 "
      "ORDER BY Score DESC NULLS FIRST",
      catalog);
  const auto& scan = std::get<PhysicalIndexScanNode>(constrained.nodes()[0].payload);
  EXPECT_EQ(1U, scan.equalities.size());
  EXPECT_TRUE(scan.two_pass_null_order);
  EXPECT_TRUE(std::get<PhysicalSortNode>(constrained.nodes()[1].payload).input_order_satisfied());
}

TEST(PhysicalPlan, UsesExternalStrategyWithoutSyntacticLimit) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Name, id FROM Items "
      "ORDER BY Name COLLATE NOCASE DESC NULLS FIRST, id",
      catalog);

  ASSERT_EQ(3U, plan.nodes().size());
  const auto& sort = std::get<PhysicalSortNode>(plan.nodes()[1].payload);
  EXPECT_EQ(PhysicalSortStrategy::External, sort.strategy);
  EXPECT_EQ(OrderEvaluationSchedule::PayloadThenKeys, sort.schedule);
  EXPECT_FALSE(sort.input_order_satisfied());
  EXPECT_TRUE(std::holds_alternative<PhysicalOutputNode>(plan.nodes()[2].payload));
  EXPECT_EQ(
      "SCAN \"Items\"\n"
      "SORT 2 TERMS (COLLATE \"NOCASE\" DESC NULLS FIRST, "
      "COLLATE \"BINARY\" ASC NULLS FIRST) USING SORTER",
      ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, IncludesOrderingExpressionsInCoveringIndexRequirements) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT id,Score FROM Items ORDER BY Category,id", catalog);

  ASSERT_EQ(5U, plan.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, plan.selected_candidate()->index);
  EXPECT_TRUE(plan.selected_candidate()->covering);
  EXPECT_EQ(
      "SCAN \"Items\" USING COVERING INDEX \"items_category_score\"\n"
      "SORT 2 TERMS (COLLATE \"NOCASE\" ASC NULLS FIRST, "
      "COLLATE \"BINARY\" ASC NULLS FIRST) USING INPUT PREFIX 1",
      ExplainPhysicalPlan(plan));
}

TEST(PhysicalPlan, SelectsCoveringIndexRangesWithStat1Costs) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan plan = OptimizeOrThrow(
      "SELECT Category, Score FROM Items "
      "WHERE Category=?1 AND Score>=?2 AND Score<?3",
      catalog);

  ASSERT_EQ(1U, plan.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.candidates()[0].kind);
  EXPECT_EQ(IndexId{0}, plan.candidates()[0].index);
  EXPECT_TRUE(plan.candidates()[0].covering);
  EXPECT_EQ(1U, plan.candidates()[0].equality_term_count);
  EXPECT_EQ(2U, plan.candidates()[0].range_bound_count);
  EXPECT_EQ((AccessPathCost{.run_log_est = 40, .output_log_est = 10}), plan.candidates()[0].cost);
  ASSERT_TRUE(plan.selected_candidate_index().has_value());
  EXPECT_EQ(0U, *plan.selected_candidate_index());

  const auto& index = std::get<PhysicalIndexScanNode>(plan.nodes()[0].payload);
  EXPECT_EQ(TableId{0}, index.table);
  EXPECT_EQ(RootPageId{2}, index.table_root_page);
  EXPECT_EQ(IndexId{0}, index.index);
  EXPECT_EQ(RootPageId{10}, index.index_root_page);
  EXPECT_TRUE(index.covering);
  ASSERT_EQ(1U, index.equalities.size());
  EXPECT_EQ(ColumnId{1}, index.equalities[0].column);
  EXPECT_TRUE(index.equalities[0].reject_null);
  EXPECT_EQ(SortOrder::Ascending, index.equalities[0].order);
  ASSERT_TRUE(index.range.has_value());
  EXPECT_EQ(ColumnId{2}, index.range->column);
  EXPECT_EQ(SortOrder::Descending, index.range->order);
  ASSERT_TRUE(index.range->lower.has_value());
  EXPECT_TRUE(index.range->lower->inclusive);
  ASSERT_TRUE(index.range->upper.has_value());
  EXPECT_FALSE(index.range->upper->inclusive);
  EXPECT_FALSE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));
  EXPECT_EQ(
      "SEARCH \"Items\" USING COVERING INDEX \"items_category_score\" "
      "(\"Category\"=? AND \"Score\">=? AND \"Score\"<?)",
      ExplainPhysicalPlan(plan));

  const PhysicalPlan reversed =
      OptimizeOrThrow("SELECT id, Score FROM Items WHERE ?1<Score AND ?2>=Score", catalog);
  const auto& reversed_index = std::get<PhysicalIndexScanNode>(reversed.nodes()[0].payload);
  ASSERT_TRUE(reversed_index.range.has_value());
  ASSERT_TRUE(reversed_index.range->lower.has_value());
  EXPECT_FALSE(reversed_index.range->lower->inclusive);
  ASSERT_TRUE(reversed_index.range->upper.has_value());
  EXPECT_TRUE(reversed_index.range->upper->inclusive);
  EXPECT_EQ(
      "SEARCH \"Items\" USING COVERING INDEX \"items_score_desc\" "
      "(\"Score\">? AND \"Score\"<=?)",
      ExplainPhysicalPlan(reversed));
}

TEST(PhysicalPlan, CostsCoveringAndNoncoveringIndexes) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  const PhysicalPlan full = OptimizeOrThrow("SELECT Category, Score FROM Items", catalog);
  ASSERT_EQ(1U, full.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, full.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, full.selected_candidate()->index);
  EXPECT_EQ((AccessPathCost{.run_log_est = 129, .output_log_est = 120}),
            full.selected_candidate()->cost);
  EXPECT_EQ("SCAN \"Items\" USING COVERING INDEX \"items_category_score\"",
            ExplainPhysicalPlan(full));

  const PhysicalPlan unique = OptimizeOrThrow("SELECT Code FROM Items WHERE Code IS ?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, unique.selected_candidate()->kind);
  EXPECT_EQ(IndexId{3}, unique.selected_candidate()->index);
  EXPECT_EQ(1, unique.selected_candidate()->cost.output_log_est);
  EXPECT_EQ(39, unique.selected_candidate()->cost.run_log_est);
  const auto& unique_node = std::get<PhysicalIndexScanNode>(unique.nodes()[0].payload);
  ASSERT_EQ(1U, unique_node.equalities.size());
  EXPECT_FALSE(unique_node.equalities[0].reject_null);
  EXPECT_EQ("SEARCH \"Items\" USING COVERING INDEX \"items_code_unique\" (\"Code\" IS ?)",
            ExplainPhysicalPlan(unique));

  const PhysicalPlan unordered_full = OptimizeOrThrow("SELECT Code FROM Items", catalog);
  EXPECT_EQ(PhysicalAccessKind::TableScan, unordered_full.selected_candidate()->kind);

  const PhysicalPlan unselective = OptimizeOrThrow("SELECT id FROM Items WHERE Flag=?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, unselective.selected_candidate()->kind);
  EXPECT_EQ(IndexId{2}, unselective.selected_candidate()->index);
  EXPECT_EQ(119, unselective.selected_candidate()->cost.output_log_est);
  EXPECT_EQ(126, unselective.selected_candidate()->cost.run_log_est);

  const PhysicalPlan selective_noncovering =
      OptimizeOrThrow("SELECT Payload FROM Items WHERE Category=?1", catalog);
  ASSERT_EQ(1U, selective_noncovering.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, selective_noncovering.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, selective_noncovering.selected_candidate()->index);
  EXPECT_FALSE(selective_noncovering.selected_candidate()->covering);
  EXPECT_EQ((AccessPathCost{.run_log_est = 65, .output_log_est = 40}),
            selective_noncovering.selected_candidate()->cost);
  const auto& selective_node =
      std::get<PhysicalIndexScanNode>(selective_noncovering.nodes()[0].payload);
  EXPECT_FALSE(selective_node.covering);
  EXPECT_EQ("SEARCH \"Items\" USING INDEX \"items_category_score\" (\"Category\"=?)",
            ExplainPhysicalPlan(selective_noncovering));

  const PhysicalPlan unselective_noncovering =
      OptimizeOrThrow("SELECT Payload FROM Items WHERE Flag=?1", catalog);
  ASSERT_EQ(1U, unselective_noncovering.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::TableScan, unselective_noncovering.selected_candidate()->kind);
  const auto flag_index = std::ranges::find(unselective_noncovering.candidates(),
                                            std::optional{IndexId{2}}, &AccessPathCandidate::index);
  EXPECT_EQ(unselective_noncovering.candidates().end(), flag_index);
}

TEST(PhysicalPlan, GivesNativeRowidShortcutPriorityBeforeLoopEnumeration) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan plan =
      OptimizeOrThrow("SELECT id, Score FROM Items WHERE id=?1 AND Category=?2", catalog);

  ASSERT_EQ(1U, plan.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, plan.candidates()[0].kind);
  ASSERT_TRUE(plan.selected_candidate_index().has_value());
  EXPECT_EQ(0U, *plan.selected_candidate_index());
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, plan.selected_candidate()->kind);
}

TEST(PhysicalPlan, AppliesDefaultNullAndRangeEstimates) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  const PhysicalPlan collated_null =
      OptimizeOrThrow("SELECT id, Category FROM Items WHERE Category IS NULL", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, collated_null.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, collated_null.selected_candidate()->index);
  EXPECT_EQ(50, collated_null.selected_candidate()->cost.output_log_est);

  const PhysicalPlan null_equality =
      OptimizeOrThrow("SELECT id, Score FROM Items WHERE Score IS NULL", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, null_equality.selected_candidate()->kind);
  EXPECT_EQ(IndexId{1}, null_equality.selected_candidate()->index);
  EXPECT_EQ(43, null_equality.selected_candidate()->cost.output_log_est);
  EXPECT_EQ(54, null_equality.selected_candidate()->cost.run_log_est);

  const PhysicalPlan two_sided_range =
      OptimizeOrThrow("SELECT id, Score FROM Items WHERE Score>=?1 AND Score<?2", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, two_sided_range.selected_candidate()->kind);
  EXPECT_EQ(IndexId{1}, two_sided_range.selected_candidate()->index);
  EXPECT_EQ(60, two_sided_range.selected_candidate()->cost.output_log_est);
  EXPECT_EQ(68, two_sided_range.selected_candidate()->cost.run_log_est);
}

TEST(PhysicalPlan, KeepsIneligibleConstraintsAsCoveringScanResiduals) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const PhysicalPlan alternate =
      OptimizeOrThrow("SELECT Category, Score FROM Items WHERE Score=?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, alternate.selected_candidate()->kind);
  EXPECT_EQ(IndexId{1}, alternate.selected_candidate()->index);
  EXPECT_FALSE(alternate.selected_candidate()->covering);
  EXPECT_EQ(1U, alternate.selected_candidate()->equality_term_count);
  EXPECT_FALSE(std::ranges::any_of(alternate.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  }));
  EXPECT_EQ("SEARCH \"Items\" USING INDEX \"items_score_desc\" (\"Score\"=?)",
            ExplainPhysicalPlan(alternate));

  const std::array<std::string_view, 2> queries{
      "SELECT Category, Score FROM Items WHERE Category COLLATE BINARY=?1",
      "SELECT Category, Score FROM Items WHERE +Category=?1",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.selected_candidate()->kind);
    EXPECT_EQ(IndexId{0}, plan.selected_candidate()->index);
    EXPECT_EQ(0U, plan.selected_candidate()->equality_term_count);
    EXPECT_EQ(0U, plan.selected_candidate()->range_bound_count);
    EXPECT_TRUE(std::holds_alternative<PhysicalFilterNode>(plan.nodes()[1].payload));
    EXPECT_EQ("SCAN \"Items\" USING COVERING INDEX \"items_category_score\"",
              ExplainPhysicalPlan(plan));
  }
}

TEST(PhysicalPlan, FollowsTransparentIndexPredicateWrappers) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  const std::array<std::string_view, 3> queries{
      "SELECT Category FROM Items WHERE likely(Category=?1)",
      "SELECT Category FROM Items WHERE (Category=?1) COLLATE NOCASE",
      "SELECT Category AS selected FROM Items WHERE selected=?1",
  };
  for (const std::string_view sql : queries) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_EQ(PhysicalAccessKind::IndexScan, plan.selected_candidate()->kind);
    EXPECT_EQ(IndexId{0}, plan.selected_candidate()->index);
    EXPECT_EQ(1U, plan.selected_candidate()->equality_term_count);
    EXPECT_FALSE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
      return std::holds_alternative<PhysicalFilterNode>(node.payload);
    }));
  }
}

TEST(PhysicalPlan, SelectsOnlyIndexesWhoseCollationsAreRegistered) {
  const CatalogSnapshotPtr catalog = CustomCollationCatalog();

  const PhysicalPlan unavailable = OptimizeOrThrow("SELECT id, Value FROM Custom", catalog);
  ASSERT_EQ(1U, unavailable.candidates().size());
  EXPECT_EQ(PhysicalAccessKind::TableScan, unavailable.selected_candidate()->kind);

  const PhysicalPlan full =
      OptimizeOrThrow("SELECT id, Value FROM Custom", catalog, CustomCollationEnvironment());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, full.selected_candidate()->kind);
  EXPECT_EQ(IndexId{0}, full.selected_candidate()->index);

  const PhysicalPlan constrained = OptimizeOrThrow("SELECT id FROM Custom WHERE Value=?1", catalog,
                                                   CustomCollationEnvironment());
  EXPECT_EQ(PhysicalAccessKind::IndexScan, constrained.selected_candidate()->kind);
  EXPECT_EQ(31, constrained.selected_candidate()->cost.run_log_est);
}

TEST(PhysicalPlan, HonorsIndexedByAndNotIndexedHints) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  // Baseline query uses items_category_score (IndexId{0}); NOT INDEXED forces a full table scan.
  const PhysicalPlan natural =
      OptimizeOrThrow("SELECT Category FROM Items WHERE Category=?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, natural.selected_candidate()->kind);

  const PhysicalPlan unindexed =
      OptimizeOrThrow("SELECT Category FROM Items NOT INDEXED WHERE Category=?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::TableScan, unindexed.selected_candidate()->kind);

  // NOT INDEXED still permits INTEGER PRIMARY KEY rowid lookup (matching SQLite).
  const PhysicalPlan unindexed_pk =
      OptimizeOrThrow("SELECT Category FROM Items NOT INDEXED WHERE id=?1", catalog);
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, unindexed_pk.selected_candidate()->kind);

  // INDEXED BY forces the named index even when no WHERE predicate targets it.
  const PhysicalPlan forced =
      OptimizeOrThrow("SELECT id, Flag FROM Items INDEXED BY items_flag", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, forced.selected_candidate()->kind);
  EXPECT_EQ(IndexId{2}, forced.selected_candidate()->index);

  // INDEXED BY targeting a partial index succeeds when WHERE implies the partial predicate,
  // and fails cleanly when WHERE does not imply it.
  const PhysicalPlan partial_ok =
      OptimizeOrThrow("SELECT Category FROM Items INDEXED BY items_partial WHERE Flag=1", catalog);
  EXPECT_EQ(PhysicalAccessKind::IndexScan, partial_ok.selected_candidate()->kind);
  ASSERT_TRUE(partial_ok.selected_candidate()->index.has_value());
  EXPECT_EQ("items_partial", catalog->index(*partial_ok.selected_candidate()->index).name);

  BindSelectResult partial_bound_miss = BindSelectStatement(
      ParseTree("SELECT Category FROM Items INDEXED BY items_partial WHERE Flag=2"), catalog);
  ASSERT_TRUE(partial_bound_miss.has_value());
  BuildLogicalPlanResult partial_logical_miss = BuildLogicalPlan(std::move(*partial_bound_miss));
  ASSERT_TRUE(partial_logical_miss.has_value());
  OptimizeLogicalPlanResult partial_physical_miss =
      OptimizeLogicalPlan(std::move(*partial_logical_miss));
  EXPECT_FALSE(partial_physical_miss.has_value());

  BindSelectResult partial_bound_none = BindSelectStatement(
      ParseTree("SELECT Category FROM Items INDEXED BY items_partial"), catalog);
  ASSERT_TRUE(partial_bound_none.has_value());
  BuildLogicalPlanResult partial_logical_none = BuildLogicalPlan(std::move(*partial_bound_none));
  ASSERT_TRUE(partial_logical_none.has_value());
  OptimizeLogicalPlanResult partial_physical_none =
      OptimizeLogicalPlan(std::move(*partial_logical_none));
  EXPECT_FALSE(partial_physical_none.has_value());
}

TEST(PhysicalPlan, PreservesPriorGuardsWhenPredicateBecomesEmpty) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan guarded_empty = OptimizeOrThrow(
      "SELECT Name FROM Items "
      "WHERE stable_guard(?)=1 AND 0 AND rowid=volatile_key()",
      catalog, TestEnvironment());

  ASSERT_EQ(3U, guarded_empty.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(guarded_empty.nodes()[0].payload));
  const auto& guard = std::get<PhysicalGuardNode>(guarded_empty.nodes()[1].payload);
  ASSERT_EQ(2U, guard.predicates.size());
  const auto& false_term =
      guarded_empty.logical_plan().bound_select().expression(guard.predicates[1]);
  EXPECT_EQ(0, std::get<BoundLiteralExpression>(false_term.payload).value.integer_value());
  EXPECT_TRUE(std::holds_alternative<PhysicalProjectionNode>(guarded_empty.nodes()[2].payload));
  EXPECT_EQ(PhysicalAccessKind::RowIdLookup, guarded_empty.selected_candidate()->kind);
  const PhysicalPlan ordinary =
      OptimizeOrThrow("SELECT Name FROM Items WHERE stable_guard(?)=1 AND rowid=volatile_key()",
                      catalog, TestEnvironment());
  EXPECT_EQ(ordinary.selected_candidate()->cost, guarded_empty.selected_candidate()->cost);
  EXPECT_EQ(ExplainPhysicalPlan(ordinary), ExplainPhysicalPlan(guarded_empty));

  const PhysicalPlan immediate_empty = OptimizeOrThrow(
      "SELECT Name FROM Items WHERE 0 AND stable_guard(?)=1", catalog, TestEnvironment());
  ASSERT_EQ(3U, immediate_empty.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(immediate_empty.nodes()[0].payload));
  const auto& immediate_guard = std::get<PhysicalGuardNode>(immediate_empty.nodes()[1].payload);
  ASSERT_EQ(2U, immediate_guard.predicates.size());
  const auto& first =
      immediate_empty.logical_plan().bound_select().expression(immediate_guard.predicates[0]);
  EXPECT_EQ(0, std::get<BoundLiteralExpression>(first.payload).value.integer_value());

  const PhysicalPlan null_empty = OptimizeOrThrow("SELECT Name FROM Items WHERE NULL", catalog);
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(null_empty.nodes()[0].payload));
  const auto& null_guard = std::get<PhysicalGuardNode>(null_empty.nodes()[1].payload);
  ASSERT_EQ(1U, null_guard.predicates.size());
  const auto& null_term =
      null_empty.logical_plan().bound_select().expression(null_guard.predicates[0]);
  EXPECT_EQ(SqlValueType::Null, std::get<BoundLiteralExpression>(null_term.payload).value.type());

  const PhysicalPlan true_scan = OptimizeOrThrow("SELECT Name FROM Items WHERE 1", catalog);
  ASSERT_EQ(2U, true_scan.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalTableScanNode>(true_scan.nodes()[0].payload));
}

TEST(PhysicalPlan, PreservesNoFromPredicateOrderAndNondeterministicEffects) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const PhysicalPlan guarded_empty = OptimizeOrThrow(
      "SELECT 1 WHERE volatile_key() AND stable_guard(?) AND 0", catalog, TestEnvironment());
  ASSERT_EQ(3U, guarded_empty.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalSingleRowNode>(guarded_empty.nodes()[0].payload));
  const auto& guard = std::get<PhysicalGuardNode>(guarded_empty.nodes()[1].payload);
  ASSERT_EQ(3U, guard.predicates.size());
  const BoundSelect& bound = guarded_empty.logical_plan().bound_select();
  const auto& volatile_call =
      std::get<BoundScalarCallExpression>(bound.expression(guard.predicates[0]).payload);
  const auto& stable_call =
      std::get<BoundScalarCallExpression>(bound.expression(guard.predicates[1]).payload);
  EXPECT_EQ("volatile_key", bound.functions()[volatile_call.function.value()].name);
  EXPECT_EQ("stable_guard", bound.functions()[stable_call.function.value()].name);
  EXPECT_EQ(0, std::get<BoundLiteralExpression>(bound.expression(guard.predicates[2]).payload)
                   .value.integer_value());

  const PhysicalPlan immediate_empty =
      OptimizeOrThrow("SELECT 1 WHERE 0 AND volatile_key()", catalog, TestEnvironment());
  ASSERT_EQ(3U, immediate_empty.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalSingleRowNode>(immediate_empty.nodes()[0].payload));
  EXPECT_EQ(2U, std::get<PhysicalGuardNode>(immediate_empty.nodes()[1].payload).predicates.size());

  const PhysicalPlan guarded_row =
      OptimizeOrThrow("SELECT 1 WHERE volatile_key()", catalog, TestEnvironment());
  ASSERT_EQ(3U, guarded_row.nodes().size());
  EXPECT_TRUE(std::holds_alternative<PhysicalSingleRowNode>(guarded_row.nodes()[0].payload));
  EXPECT_TRUE(std::holds_alternative<PhysicalGuardNode>(guarded_row.nodes()[1].payload));
  EXPECT_TRUE(std::holds_alternative<PhysicalProjectionNode>(guarded_row.nodes()[2].payload));
}

TEST(PhysicalPlan, SplitsWrappedConjunctionsAndKeepsResidualOrder) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const std::array<std::string_view, 3> queries{
      "SELECT Name FROM Items WHERE likely(rowid=? AND Name=?)",
      "SELECT Name FROM Items WHERE (rowid=? AND Name=?) COLLATE NOCASE",
      "SELECT (rowid=?1 AND Name=?2) AS keep FROM Items WHERE keep",
  };
  for (const std::string_view sql : queries) {
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog);
    EXPECT_TRUE(std::holds_alternative<PhysicalRowIdLookupNode>(plan.nodes()[0].payload)) << sql;
    ASSERT_TRUE(std::holds_alternative<PhysicalFilterNode>(plan.nodes()[1].payload)) << sql;
    const auto& filter = std::get<PhysicalFilterNode>(plan.nodes()[1].payload);
    EXPECT_EQ(1U, filter.predicates.size()) << sql;
  }

  const PhysicalPlan ordered =
      OptimizeOrThrow("SELECT Name FROM Items WHERE Value>? AND rowid=? AND Name=?", catalog);
  const auto& filter = std::get<PhysicalFilterNode>(ordered.nodes()[1].payload);
  ASSERT_EQ(2U, filter.predicates.size());
  const BoundSelect& bound = ordered.logical_plan().bound_select();
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      bound.expression(filter.predicates[0]).payload));
  EXPECT_TRUE(std::holds_alternative<BoundComparisonExpression>(
      bound.expression(filter.predicates[1]).payload));
  EXPECT_LT(filter.predicates[0].value(), filter.predicates[1].value());
}

TEST(PhysicalPlan, SupportsSchemaRowIdAndCanonicalExplainEscaping) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan schema =
      OptimizeOrThrow("SELECT name FROM main.sqlite_schema WHERE rowid=?", catalog);
  const auto& lookup = std::get<PhysicalRowIdLookupNode>(schema.nodes()[0].payload);
  EXPECT_EQ(BoundSourceKind::SchemaTable, lookup.source_kind);
  EXPECT_FALSE(lookup.table.has_value());
  EXPECT_EQ(RootPageId{1}, lookup.root_page);
  EXPECT_EQ((AccessPathCost{.run_log_est = 33, .output_log_est = 1}),
            schema.selected_candidate()->cost);
  EXPECT_EQ("SEARCH \"sqlite_schema\" USING INTEGER PRIMARY KEY (rowid=?)",
            ExplainPhysicalPlan(schema));

  std::string unusual{"A\"\\\n"};
  unusual.push_back(static_cast<char>(0xC0));
  unusual.append("\xC3\xA9");
  const CatalogSnapshotPtr unusual_catalog = TestCatalog(unusual);
  const std::string unusual_sql = "SELECT Name FROM " + QuoteSqlIdentifier(unusual);
  const PhysicalPlan unusual_plan = OptimizeOrThrow(unusual_sql, unusual_catalog);
  EXPECT_EQ("SCAN \"A\\\"\\\\\\x0A\\xC0\\xC3\\xA9\"", ExplainPhysicalPlan(unusual_plan));

  const CatalogSnapshotPtr empty_catalog = TestCatalog("");
  const PhysicalPlan empty_name = OptimizeOrThrow("SELECT Name FROM \"\"", empty_catalog);
  EXPECT_EQ("SCAN \"\"", ExplainPhysicalPlan(empty_name));
}

TEST(PhysicalPlan, RejectsMovedFromLogicalInput) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  BuildLogicalPlanResult built = BuildLogicalPlan(BindOrThrow("SELECT Name FROM Items", catalog));
  ASSERT_TRUE(built.has_value());
  LogicalPlan source = std::move(*built);
  LogicalPlan retained = std::move(source);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  OptimizeLogicalPlanResult rejected = OptimizeLogicalPlan(std::move(source));
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(OptimizerErrorCode::InvalidInput, rejected.error().code);
  EXPECT_EQ(ErrorCode::Misuse, rejected.error().base_error_code());
  EXPECT_EQ("logical plan is invalid", rejected.error().detail);

  const OptimizeLogicalPlanResult recovered = OptimizeLogicalPlan(std::move(retained));
  EXPECT_TRUE(recovered.has_value());
}

TEST(PhysicalPlan, PartialIndexImplicationAndOuterJoinSafety) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  // Range search on Category with Flag=1 implied: optimizer picks items_partial.
  const PhysicalPlan implied_range =
      OptimizeOrThrow("SELECT Category FROM Items WHERE Flag=1 AND Category>'a'", catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(implied_range).find("items_partial"))
      << ExplainPhysicalPlan(implied_range);

  // Conjunction implying Flag=1: optimizer picks items_partial with key search on Category.
  const PhysicalPlan implied_and =
      OptimizeOrThrow("SELECT id FROM Items WHERE Flag=1 AND Category='books'", catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(implied_and).find("items_partial"))
      << ExplainPhysicalPlan(implied_and);

  // Disjunction where BOTH branches imply Flag=1: INDEXED BY items_partial succeeds.
  const PhysicalPlan implied_or = OptimizeOrThrow(
      "SELECT Category FROM Items INDEXED BY items_partial "
      "WHERE (Flag=1 AND Category='a') OR (Flag=1 AND Category='b')",
      catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(implied_or).find("items_partial"))
      << ExplainPhysicalPlan(implied_or);

  // Non-implied predicates MUST NOT use items_partial (and reject INDEXED BY items_partial).
  for (const std::string_view bad_sql : {
           "SELECT Category FROM Items INDEXED BY items_partial WHERE Flag=2",
           "SELECT Category FROM Items INDEXED BY items_partial WHERE Flag=1 OR Flag=2",
           "SELECT Category FROM Items INDEXED BY items_partial WHERE Flag IS NULL",
           "SELECT a.id, b.id FROM Items AS a INDEXED BY items_partial "
           "LEFT JOIN Items AS b ON a.id = b.id AND a.Flag = 1",
       }) {
    BindSelectResult bound = BindSelectStatement(ParseTree(bad_sql), catalog);
    ASSERT_TRUE(bound.has_value()) << bad_sql;
    BuildLogicalPlanResult logical = BuildLogicalPlan(std::move(*bound));
    ASSERT_TRUE(logical.has_value()) << bad_sql;
    EXPECT_FALSE(OptimizeLogicalPlan(std::move(*logical)).has_value()) << bad_sql;
  }

  // Self LEFT JOIN on Category: ON b.Flag=1 CAN use items_partial on the right side!
  const PhysicalPlan left_join_on_right = OptimizeOrThrow(
      "SELECT a.id, b.Category FROM Items AS a LEFT JOIN Items AS b "
      "ON a.Category = b.Category AND b.Flag = 1",
      catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(left_join_on_right).find("items_partial"))
      << ExplainPhysicalPlan(left_join_on_right);
}

TEST(PhysicalPlan, ExpressionIndexMatchingCoveringOrderingAndMinMax) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  // Equality search + covering expression substitution on items_expression (lower(Category)).
  const PhysicalPlan eq_covering = OptimizeOrThrow(
      "SELECT id, lower(Category) FROM Items WHERE lower(Category) = 'books'", catalog);
  const std::string eq_explain = ExplainPhysicalPlan(eq_covering);
  EXPECT_NE(std::string::npos, eq_explain.find("USING COVERING INDEX \"items_expression\""))
      << eq_explain;
  EXPECT_NE(std::string::npos, eq_explain.find("<expr>=?")) << eq_explain;

  // Non-covering when unindexed table column is requested.
  const PhysicalPlan eq_noncovering =
      OptimizeOrThrow("SELECT Category, Score FROM Items WHERE lower(Category) = 'books'", catalog);
  const std::string nc_explain = ExplainPhysicalPlan(eq_noncovering);
  EXPECT_NE(std::string::npos, nc_explain.find("USING INDEX \"items_expression\"")) << nc_explain;
  EXPECT_EQ(std::string::npos, nc_explain.find("COVERING INDEX")) << nc_explain;

  // Range & BETWEEN & IN & IS NULL on expression index.
  const PhysicalPlan range_plan = OptimizeOrThrow(
      "SELECT lower(Category) FROM Items WHERE lower(Category) > 'a' AND "
      "lower(Category) < 'z'",
      catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(range_plan).find("<expr>>? AND <expr><?"))
      << ExplainPhysicalPlan(range_plan);

  const PhysicalPlan between_plan = OptimizeOrThrow(
      "SELECT lower(Category) FROM Items WHERE lower(Category) BETWEEN 'a' AND 'm'", catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(between_plan).find("items_expression"))
      << ExplainPhysicalPlan(between_plan);

  const PhysicalPlan in_plan =
      OptimizeOrThrow("SELECT id FROM Items WHERE lower(Category) IN ('a', 'b', 'c')", catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(in_plan).find("items_expression"))
      << ExplainPhysicalPlan(in_plan);

  const PhysicalPlan is_null_plan =
      OptimizeOrThrow("SELECT id FROM Items WHERE lower(Category) IS NULL", catalog);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(is_null_plan).find("<expr> IS ?"))
      << ExplainPhysicalPlan(is_null_plan);

  // Collation mismatch: NOCASE comparison must NOT seek BINARY expression index.
  const PhysicalPlan coll_mismatch = OptimizeOrThrow(
      "SELECT id FROM Items WHERE lower(Category) COLLATE NOCASE = 'BOOKS'", catalog);
  EXPECT_EQ(std::string::npos, ExplainPhysicalPlan(coll_mismatch).find("<expr>=?"))
      << ExplainPhysicalPlan(coll_mismatch);

  // ORDER BY satisfaction (forward & reverse) on expression index.
  const PhysicalPlan order_asc =
      OptimizeOrThrow("SELECT lower(Category) FROM Items ORDER BY lower(Category)", catalog);
  EXPECT_TRUE(SortNode(order_asc).input_order_satisfied()) << ExplainPhysicalPlan(order_asc);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(order_asc).find("items_expression"))
      << ExplainPhysicalPlan(order_asc);

  const PhysicalPlan order_desc =
      OptimizeOrThrow("SELECT lower(Category) FROM Items ORDER BY lower(Category) DESC", catalog);
  EXPECT_TRUE(SortNode(order_desc).input_order_satisfied()) << ExplainPhysicalPlan(order_desc);

  // MIN / MAX on expression index uses covering index + MinMax strategy.
  const PhysicalPlan min_plan = OptimizeOrThrow("SELECT min(lower(Category)) FROM Items", catalog);
  EXPECT_TRUE(AggregateNode(min_plan).min_max.has_value()) << ExplainPhysicalPlan(min_plan);
  EXPECT_NE(std::string::npos,
            ExplainPhysicalPlan(min_plan).find("USING COVERING INDEX \"items_expression\""))
      << ExplainPhysicalPlan(min_plan);

  // LEFT JOIN nullable side MUST NOT use covering expression substitution (NullRow safety).
  const PhysicalPlan left_join = OptimizeOrThrow(
      "SELECT a.id, lower(b.Category) FROM Items AS a LEFT JOIN Items AS b "
      "ON lower(b.Category) = a.Category",
      catalog);
  const auto& join_nodes = left_join.nodes();
  for (const PhysicalNode& node : join_nodes) {
    if (const auto* scan = std::get_if<PhysicalIndexScanNode>(&node.payload);
        scan != nullptr && scan->source == BoundSourceId{1}) {
      EXPECT_TRUE(scan->covering_expressions.empty());
    }
  }
}

TEST(PhysicalPlan, SelectsAutomaticRangeIndexAndEphemeralSetCompound) {
  const CatalogSnapshotPtr catalog = TestCatalog("Items", 10000);
  const OptimizerOptions auto_opts{.allow_file_backed_automatic_indexes = true};
  // Two-sided range join selects an Automatic Ordered Covering Index with range metadata.
  const PhysicalPlan range_join = OptimizeOrThrow(
      "SELECT COUNT(*) FROM Items AS a JOIN Items AS b "
      "ON b.Value >= a.Value AND b.Value < a.Value + 10",
      catalog, BindEnvironment::Core(), auto_opts);
  const auto range_auto = std::ranges::find_if(range_join.nodes(), [](const PhysicalNode& node) {
    const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
    return automatic != nullptr && automatic->range.has_value();
  });
  ASSERT_NE(range_join.nodes().end(), range_auto) << ExplainPhysicalPlan(range_join);
  const auto& range_node = std::get<PhysicalAutomaticIndexNode>(range_auto->payload);
  EXPECT_TRUE(range_node.equalities.empty());
  EXPECT_TRUE(range_node.range->lower_bound.inclusive);
  EXPECT_FALSE(range_node.range->upper_bound.inclusive);

  // BETWEEN range join also selects Automatic Ordered Covering Index.
  const PhysicalPlan between_join = OptimizeOrThrow(
      "SELECT COUNT(*) FROM Items AS a JOIN Items AS b "
      "ON b.Value BETWEEN a.Value AND a.Value + 10",
      catalog, BindEnvironment::Core(), auto_opts);
  const auto between_auto =
      std::ranges::find_if(between_join.nodes(), [](const PhysicalNode& node) {
        const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&node.payload);
        return automatic != nullptr && automatic->range.has_value();
      });
  ASSERT_NE(between_join.nodes().end(), between_auto) << ExplainPhysicalPlan(between_join);

  // Two-table unordered EXCEPT / INTERSECT / UNION select EphemeralSet; ORDER BY keeps
  // OrderedMerge and UNION ... LIMIT N keeps OrderedMerge.
  const PhysicalPlan except_plan = OptimizeOrThrow(
      "SELECT Value FROM Items WHERE id > 1 EXCEPT SELECT Value FROM Items WHERE id < 5", catalog);
  const auto except_node = std::ranges::find_if(except_plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalCompoundNode>(node.payload);
  });
  ASSERT_NE(except_plan.nodes().end(), except_node);
  EXPECT_EQ(PhysicalCompoundStrategy::EphemeralSet,
            std::get<PhysicalCompoundNode>(except_node->payload).strategy);
  EXPECT_NE(std::string::npos, ExplainPhysicalPlan(except_plan).find("EPHEMERAL SET"));

  const PhysicalPlan ordered_except = OptimizeOrThrow(
      "SELECT Value FROM Items EXCEPT SELECT Value FROM Items ORDER BY Value DESC", catalog);
  const auto ord_node = std::ranges::find_if(ordered_except.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalCompoundNode>(node.payload);
  });
  ASSERT_NE(ordered_except.nodes().end(), ord_node);
  EXPECT_EQ(PhysicalCompoundStrategy::OrderedMerge,
            std::get<PhysicalCompoundNode>(ord_node->payload).strategy);
}

TEST(PhysicalPlan, BatchRequiredDiscoveryAndTermFlagsPreserveCoveringJoinAndViewContracts) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  // Multi-table join with covering secondary index, BETWEEN, LIKE prefix, IN list, and ORDER BY.
  const PhysicalPlan join_plan = OptimizeOrThrow(
      "SELECT a.id, b.Category FROM Items a JOIN Items b ON b.Category = a.Category "
      "WHERE a.Score BETWEEN 1 AND 10 AND b.Category IN ('x', 'y') ORDER BY a.Category DESC",
      catalog);
  ASSERT_TRUE(join_plan.valid());
  const PhysicalQueryView root_view{join_plan};
  ASSERT_TRUE(root_view.valid());
  EXPECT_FALSE(root_view.nodes().empty());

  const PhysicalQueryView bad_view{join_plan, BoundQueryId{99U}};
  EXPECT_FALSE(bad_view.valid());

  const PhysicalPlan like_plan = OptimizeOrThrow(
      "SELECT Category FROM Items WHERE Category LIKE 'ab%' ORDER BY Category", catalog);
  ASSERT_TRUE(like_plan.valid());
  const bool has_covering_index =
      std::ranges::any_of(like_plan.nodes(), [](const PhysicalNode& node) {
        const auto* scan = std::get_if<PhysicalIndexScanNode>(&node.payload);
        return scan != nullptr && scan->covering;
      });
  EXPECT_TRUE(has_covering_index);
}

TEST(PhysicalPlan, EndToEndCompilerPoolsMatchFreshAndRecoverFromErrors) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();
  SyntaxTree::RecycledStorage syn_pool;
  BoundSelect::RecycledStorage bind_pool;
  LogicalPlan::RecycledStorage log_pool;
  PhysicalPlan::RecycledStorage phys_pool;
  EXPECT_TRUE(syn_pool.empty());
  EXPECT_TRUE(bind_pool.empty());
  EXPECT_TRUE(log_pool.empty());
  EXPECT_TRUE(phys_pool.empty());

  const OptimizerOptions opts{.publish_access_candidates = false};
  for (int pass = 0; pass < 2; ++pass) {
    for (const std::string_view sql : {
             "SELECT Category, Score FROM Items WHERE id = 2",
             "SELECT a.id, b.Category FROM Items a JOIN Items b ON b.Category = a.Category "
             "WHERE a.Score > 1 ORDER BY a.Category DESC LIMIT 5",
             "WITH sub AS (SELECT Category, Score FROM Items WHERE Score > 0) "
             "SELECT Category, sum(Score), count(*) FROM sub GROUP BY Category "
             "HAVING count(*) > 0",
         }) {
      SCOPED_TRACE(sql);
      const PhysicalPlan fresh = OptimizeOrThrow(sql, catalog, BindEnvironment::Core(), opts);

      auto parsed = ParseOneReusing(syn_pool, Utf8View{sql});
      ASSERT_TRUE(parsed.has_value());
      ASSERT_TRUE(parsed->tree.has_value());
      auto bound = BindSelectStatementReusing(bind_pool, std::move(*parsed->tree), catalog);
      ASSERT_TRUE(bound.has_value()) << bound.error().detail;
      auto logical = BuildLogicalPlanReusing(log_pool, std::move(*bound));
      ASSERT_TRUE(logical.has_value()) << logical.error().detail;
      auto physical = OptimizeLogicalPlanReusing(phys_pool, std::move(*logical), opts);
      ASSERT_TRUE(physical.has_value()) << physical.error().detail;

      EXPECT_EQ(ExplainPhysicalPlan(fresh), ExplainPhysicalPlan(*physical));
      EXPECT_EQ(fresh.nodes().size(), physical->nodes().size());

      std::move(*physical).ReleaseForReuse(phys_pool, log_pool, bind_pool, &syn_pool);
      EXPECT_FALSE(syn_pool.empty());
      EXPECT_FALSE(bind_pool.empty());
      EXPECT_FALSE(log_pool.empty());
      EXPECT_FALSE(phys_pool.empty());
    }
  }

  // Bind error must not corrupt recycled pools.
  auto bad_parse = ParseOneReusing(syn_pool, Utf8View{"SELECT missing_col FROM Items"});
  ASSERT_TRUE(bad_parse.has_value());
  ASSERT_TRUE(bad_parse->tree.has_value());
  auto bad_bind = BindSelectStatementReusing(bind_pool, std::move(*bad_parse->tree), catalog);
  EXPECT_FALSE(bad_bind.has_value());

  // Subsequent reused compile after error must still match fresh compilation.
  auto ok_parse = ParseOneReusing(syn_pool, Utf8View{"SELECT Category FROM Items WHERE id = 1"});
  ASSERT_TRUE(ok_parse.has_value());
  ASSERT_TRUE(ok_parse->tree.has_value());
  auto ok_bound = BindSelectStatementReusing(bind_pool, std::move(*ok_parse->tree), catalog);
  ASSERT_TRUE(ok_bound.has_value());
  auto ok_logical = BuildLogicalPlanReusing(log_pool, std::move(*ok_bound));
  ASSERT_TRUE(ok_logical.has_value());
  auto ok_physical = OptimizeLogicalPlanReusing(phys_pool, std::move(*ok_logical), opts);
  ASSERT_TRUE(ok_physical.has_value());
  EXPECT_EQ(ExplainPhysicalPlan(OptimizeOrThrow("SELECT Category FROM Items WHERE id = 1", catalog,
                                                BindEnvironment::Core(), opts)),
            ExplainPhysicalPlan(*ok_physical));
  std::move(*ok_physical).ReleaseForReuse(phys_pool, log_pool, bind_pool, &syn_pool);

  phys_pool.Reset();
  log_pool.Reset();
  bind_pool.Reset();
  syn_pool.Reset();
  EXPECT_TRUE(phys_pool.empty());
  EXPECT_TRUE(log_pool.empty());
  EXPECT_TRUE(bind_pool.empty());
  EXPECT_TRUE(syn_pool.empty());
}

TEST(PhysicalPlan, StatementOptimizerRejectsInvalidLogicalAndDdlAlternatives) {
  {
    const auto res =
        OptimizeLogicalStatementPlan(LogicalStatementPlan{LogicalCreateTableAsSelectPlan{}});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(OptimizerErrorCode::InvalidInput, res.error().code);
  }
  {
    const auto res = OptimizeLogicalStatementPlan(LogicalStatementPlan{BoundCreateVirtualTable{}});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(OptimizerErrorCode::InvalidInput, res.error().code);
  }
  {
    const auto res = OptimizeLogicalStatementPlan(LogicalStatementPlan{BoundDropObject{}});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(OptimizerErrorCode::InvalidInput, res.error().code);
  }
  {
    const auto res = OptimizeLogicalStatementPlan(LogicalStatementPlan{BoundReindex{}});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(OptimizerErrorCode::InvalidInput, res.error().code);
  }
}

TEST(PhysicalPlan, HandlesDeepExpressionWalkersGuardsCorrelatedCapturesAndCteFlattening) {
  const CatalogSnapshotPtr catalog = IndexedCatalog();

  // Deterministic constant predicate -> statement guard; non-deterministic random() -> filter.
  const PhysicalPlan guard_plan =
      OptimizeOrThrow("SELECT id FROM Items WHERE (1 + 2 = 3) AND (random() != 0)", catalog);
  ASSERT_TRUE(guard_plan.valid());
  const bool has_guard = std::ranges::any_of(guard_plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalGuardNode>(node.payload);
  });
  const bool has_filter = std::ranges::any_of(guard_plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalFilterNode>(node.payload);
  });
  EXPECT_TRUE(has_guard);
  EXPECT_TRUE(has_filter);

  // Correlated subquery captures outer source -> ExpressionDependsOnSource & ExpressionSourceMask
  // must treat outer captured column as invariant inside the inner query.
  const PhysicalPlan corr_plan = OptimizeOrThrow(
      "SELECT a.id FROM Items a WHERE EXISTS ("
      "SELECT 1 FROM Items b WHERE b.Category = a.Category AND b.Score > 0)",
      catalog);
  ASSERT_TRUE(corr_plan.valid());
  EXPECT_GE(corr_plan.logical_plan().bound_select().query_count(), 2U);

  // Complex CTE flattening with CASE / BETWEEN / IN / COALESCE and > 64 expressions (exercises
  // both depth-precheck active path and switch-based SubqueryRewriter payload cloning).
  std::string wide_pred = "s.Score BETWEEN 1 AND 100";
  for (int i = 0; i < 18; ++i) {
    wide_pred += " AND (s.Score + " + std::to_string(i) + " > -1)";
  }
  const std::string cte_sql =
      "WITH s AS (SELECT id, Category, Score FROM Items WHERE Category = 'books') "
      "SELECT s.id, CASE WHEN s.Score IN (1, 2, 3) THEN coalesce(s.Category, 'x') ELSE 'y' END "
      "FROM s WHERE " +
      wide_pred;
  const PhysicalPlan cte_plan = OptimizeOrThrow(cte_sql, catalog);
  ASSERT_TRUE(cte_plan.valid());
  const bool uses_index = std::ranges::any_of(cte_plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalIndexScanNode>(node.payload);
  });
  EXPECT_TRUE(uses_index);
}

TEST(PhysicalMutationPlan, ChoosesRowIdAccessForUncorrelatedScalarSubqueryPredicates) {
  const CatalogSnapshotPtr catalog = TestCatalog();

  const PhysicalStatementPlan upd_eq = OptimizeStatementOrThrow(
      "UPDATE Items SET Name='x' WHERE id=(SELECT max(id) FROM Items)", catalog);
  const auto& upd_eq_mut =
      std::get<PhysicalUpdateMutation>(std::get<PhysicalMutationPlan>(upd_eq).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, upd_eq_mut.access.kind);
  EXPECT_FALSE(upd_eq_mut.collect_original_rowids);

  const PhysicalStatementPlan del_eq =
      OptimizeStatementOrThrow("DELETE FROM Items WHERE id=(SELECT max(id) FROM Items)", catalog);
  const auto& del_eq_mut =
      std::get<PhysicalDeleteMutation>(std::get<PhysicalMutationPlan>(del_eq).payload());
  EXPECT_EQ(MutationAccessKind::RowIdLookup, del_eq_mut.access.kind);

  const PhysicalStatementPlan upd_dep = OptimizeStatementOrThrow(
      "UPDATE Items SET Name='x' WHERE id=(SELECT max(id) FROM Items) + id", catalog);
  const auto& upd_dep_mut =
      std::get<PhysicalUpdateMutation>(std::get<PhysicalMutationPlan>(upd_dep).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, upd_dep_mut.access.kind);

  const PhysicalStatementPlan del_dep = OptimizeStatementOrThrow(
      "DELETE FROM Items WHERE id=(SELECT max(id) FROM Items) + id", catalog);
  const auto& del_dep_mut =
      std::get<PhysicalDeleteMutation>(std::get<PhysicalMutationPlan>(del_dep).payload());
  EXPECT_EQ(MutationAccessKind::TableScan, del_dep_mut.access.kind);

  const PhysicalStatementPlan upd_range =
      OptimizeStatementOrThrow("UPDATE Items SET Name='x' WHERE id <= (1 + 2)", catalog);
  const auto& upd_range_mut =
      std::get<PhysicalUpdateMutation>(std::get<PhysicalMutationPlan>(upd_range).payload());
  EXPECT_EQ(MutationAccessKind::RowIdRange, upd_range_mut.access.kind);
}
}  // namespace
}  // namespace modern_sqlite
