#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST_F(ReadLoweringAggregateIntegration, ResolvesCompoundNamesThroughTheirNativeOutputTerms) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1", {{7, 3}, {2, 9}}},
      Case{R"(VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY "COLUMN1")", {{7, 3}, {2, 9}}},
      Case{"VALUES(7,3) UNION ALL SELECT 2,9 AS column1 ORDER BY column1 COLLATE NOCASE DESC",
           {{2, 9}, {7, 3}}},
      Case{R"(SELECT 7,3 UNION ALL SELECT 2,9 AS "7" ORDER BY "7")", {{7, 3}, {2, 9}}},
      Case{R"(SELECT 5+2,3 UNION ALL SELECT 2,9 AS "5+2" ORDER BY "5+2")", {{7, 3}, {2, 9}}},
      Case{"SELECT 7 AS column1,3 UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{2, 9}, {7, 3}}},
      Case{"VALUES(7,3),(8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{2, 9}, {7, 3}, {8, 4}}},
      Case{"VALUES(7,3),(8 IS 8,4) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{7, 3}, {1, 4}, {2, 9}}},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{1, 4}, {2, 9}, {7, 3}, {9, 5}}},
      Case{"VALUES(7,3),(8,4),(9 IS 9,5),(10,6) "
           "UNION ALL SELECT 2,9 AS column1 ORDER BY column1",
           {{1, 5}, {2, 9}, {7, 3}, {8, 4}, {10, 6}}},
      Case{"VALUES(7),(8 IS 8) UNION ALL SELECT 9 ORDER BY (8 IS 8)", {{1}, {7}, {9}}},
      Case{"VALUES(1),(2) UNION ALL SELECT abs(7) ORDER BY abs(7)", {{1}, {2}, {7}}},
      Case{"VALUES(7,3) UNION SELECT 2,9 AS column1 ORDER BY column1", {{7, 3}, {2, 9}}},
      Case{"SELECT (SELECT o.id AS x UNION ALL SELECT 0 ORDER BY x) FROM items o", {{0}, {0}, {0}}},
      Case{"SELECT (SELECT o.id UNION ALL SELECT 0 AS id ORDER BY id) FROM items o",
           {{0}, {0}, {0}}},
      Case{"SELECT id,9 FROM items UNION ALL SELECT 8,0 AS id ORDER BY id",
           {{1, 9}, {2, 9}, {3, 9}, {8, 0}}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), rows[row].size());
      for (std::size_t column = 0; column < rows[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, rows[row][column].type());
        EXPECT_EQ(test.expected[row][column], rows[row][column].integer_value());
      }
    }
  }

  const auto mixed = Execute(R"(VALUES(7,'column1'),(8 IS 8,'z'),(9,'a') )"
                             R"(UNION ALL SELECT 2,'b' AS column1 ORDER BY "column1")");
  const std::array<std::int64_t, 4> expected_ids{9, 2, 7, 1};
  const std::array expected_text{"a", "b", "column1", "z"};
  ASSERT_EQ(expected_ids.size(), mixed.size());
  for (std::size_t index = 0; index < mixed.size(); ++index) {
    ASSERT_EQ(2U, mixed[index].size());
    EXPECT_EQ(expected_ids[index], mixed[index][0].integer_value());
    EXPECT_EQ(expected_text[index], TextBytes(mixed[index][1]));
  }

  const auto strings = Execute(R"(SELECT "y",3 UNION ALL SELECT "x",9 AS y ORDER BY y)");
  ASSERT_EQ(2U, strings.size());
  ASSERT_EQ(2U, strings[0].size());
  ASSERT_EQ(2U, strings[1].size());
  EXPECT_EQ("y", TextBytes(strings[0][0]));
  EXPECT_EQ(3, strings[0][1].integer_value());
  EXPECT_EQ("x", TextBytes(strings[1][0]));
  EXPECT_EQ(9, strings[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersDistinctGroupedRows) {
  const auto rows = Execute("SELECT DISTINCT count() FROM items GROUP BY score IS NULL ORDER BY 1");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesIndexedMinMaxCompoundArms) {
  const auto rows = Execute("SELECT min(name) FROM items UNION ALL SELECT max(name) FROM items");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ("gamma", TextBytes(rows[1][0]));
}

TEST_F(ReadLoweringAggregateIntegration, CompletesNoncoveringGroupedIndexArms) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name='alpha' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ("fallback", TextBytes(rows[1][0]));
  EXPECT_EQ(0, rows[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ClosesGroupedIndexOnMissingSeekWithoutOpeningTable) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name='missing' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ClosesGroupedIndexOnRangeEndWithoutOpeningTable) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name<'a' GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, CompletesNullGroupedIndexKeysBeforeOpeningCursors) {
  constexpr std::string_view kSql =
      "SELECT name,count(score) FROM items WHERE name=?1 GROUP BY name "
      "UNION ALL SELECT 'fallback',0";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_FALSE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const std::array parameters{SqlValue{}};
  const auto rows = Execute(kSql, BindEnvironment::Core(), VmEnvironment::Core(), parameters);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("fallback", TextBytes(rows[0][0]));
  EXPECT_EQ(0, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsCoveringGroupedIndexUnionAfterOneRow) {
  constexpr std::string_view kSql =
      "SELECT count() FROM items GROUP BY name UNION SELECT 0 LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsCoveringGroupedIndexUnionAllAfterOneRow) {
  constexpr std::string_view kSql =
      "SELECT count() FROM items GROUP BY name UNION ALL SELECT 0 LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  ASSERT_TRUE(std::holds_alternative<PhysicalIndexScanNode>(plan.nodes().front().payload));
  EXPECT_TRUE(std::get<PhysicalIndexScanNode>(plan.nodes().front().payload).covering);

  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsSatisfiedGlobalDistinctOrderOnlyExpressions) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT count() FROM items ORDER BY abs(-9223372036854775808)";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, CoalescesSatisfiedGroupedDistinctOrdering) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT name,count() FROM items GROUP BY name ORDER BY name LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StopsSatisfiedSortedDistinctOrderBeforeLaterArguments) {
  const CustomEnvironment custom;
  constexpr std::string_view kSql =
      "SELECT DISTINCT score IS NULL,count(fail_after_one(name)) FROM items "
      "GROUP BY score IS NULL ORDER BY score IS NULL DESC LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog(), custom.Binder());
  const auto order = std::ranges::find_if(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAdvancedOrderNode>(node.payload);
  });
  ASSERT_NE(plan.nodes().end(), order);
  ASSERT_TRUE(std::get<PhysicalAdvancedOrderNode>(order->payload).input_order_satisfied());

  const BytecodeProgram program = LowerOrThrow(kSql, catalog(), custom.Binder());
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0, std::ranges::count(kinds, InstructionKind::OpenTopN));
  const auto rows = Execute(kSql, custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, OrdersSingletonDistinctAggregatePayloadColumns) {
  constexpr std::string_view kSql =
      "SELECT DISTINCT name,count() FROM items GROUP BY name ORDER BY count()";
  const auto rows = Execute(kSql);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ("alpha", TextBytes(rows[0][0]));
  EXPECT_EQ("beta", TextBytes(rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(rows[2][0]));
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[1].integer_value());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesGroupedModifierCompoundArms) {
  const auto rows = Execute(
      "SELECT score IS NULL,count(DISTINCT category) FROM items GROUP BY score IS NULL "
      "UNION ALL SELECT 2,count() FROM items ORDER BY 1");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(0, rows[1][1].integer_value());
  EXPECT_EQ(2, rows[2][0].integer_value());
  EXPECT_EQ(3, rows[2][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, PreservesMixedSetBarriers) {
  const auto rows = Execute(
      "SELECT count() FROM items EXCEPT SELECT sum(id) FROM items "
      "UNION SELECT count() FROM items INTERSECT SELECT 3");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, ContinuesAfterSuppressedAggregateArm) {
  const auto rows =
      Execute("SELECT count() FROM items HAVING 0 UNION ALL SELECT id FROM items WHERE rowid=2");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsEmptyGroupedCompoundArms) {
  const auto rows =
      Execute("SELECT count() FROM items WHERE 0 GROUP BY id UNION ALL SELECT count() FROM items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsSourceFreeGroupedCompoundArms) {
  const auto rows = Execute("SELECT 1,count() GROUP BY 1 UNION ALL SELECT 2,count() FROM items");
  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  ASSERT_EQ(2U, rows[1].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[1][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, AcceptsRowIdGroupedCompoundArms) {
  const auto rows = Execute(
      "SELECT count() FROM items WHERE rowid=2 GROUP BY id "
      "UNION ALL SELECT count() FROM items WHERE rowid=3 GROUP BY id");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesSourceFreeGroupedRows) {
  const auto rows = Execute("SELECT DISTINCT 1,count() GROUP BY 1");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, EmitsEmptyGlobalAndSourceFreeAggregateRows) {
  const auto rows = Execute("SELECT count() FROM items WHERE 0 UNION ALL SELECT count()");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsGlobalProjectionBeforeOffset) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT failing()+count() FROM items "
      "UNION ALL SELECT sum(id) FROM items LIMIT 1 OFFSET 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(6, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsGroupedProjectionBeforeOffset) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT failing()+count() FROM items GROUP BY id "
      "UNION ALL SELECT sum(id) FROM items LIMIT 1 OFFSET 3",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(6, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGlobalUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT count() FROM items UNION SELECT failing() LIMIT 1",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGroupedUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsSortedGroupedUnionAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id+0 "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsHavingRejectedGroupsBeforeDemandOneOutput) {
  const CustomEnvironment custom;
  constexpr std::string_view kSql =
      "SELECT volatile_counter()+count() FROM items GROUP BY id HAVING count()+id>2 "
      "UNION SELECT failing() LIMIT 1";
  const PhysicalPlan plan = OptimizeOrThrow(kSql, catalog(), custom.Binder());
  ASSERT_TRUE(std::ranges::any_of(plan.nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalHavingNode>(node.payload);
  }));
  const auto rows = Execute(kSql, custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsGroupedUnionAllAfterOneRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items GROUP BY id "
      "UNION ALL SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsAfterFinalGroupedUnionRow) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(fail_after_one(name)) FROM items WHERE rowid=2 GROUP BY id "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, StopsAfterFinalGroupedUnionAllRow) {
  const CustomEnvironment custom;
  const auto rows =
      Execute("SELECT count() FROM items GROUP BY id UNION ALL SELECT failing() LIMIT 3",
              custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SharesOffsetAcrossAggregateArms) {
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT sum(id) FROM items "
      "UNION ALL SELECT max(id)+100 FROM items LIMIT 1 OFFSET 2");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(103, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, EvaluatesCompoundLimitOnce) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT sum(id) FROM items LIMIT volatile_counter()",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, BypassesEveryAggregateArmAndOffsetForLimitZero) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT count(failing()) FROM items GROUP BY id "
                      "UNION ALL SELECT count(failing()) FROM items LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ContinuesDemandOneAfterSuppressedAggregateArm) {
  const auto rows =
      Execute("SELECT count() FROM items HAVING 0 UNION SELECT count() FROM items LIMIT 1");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, SkipsAggregateRightArmOfEmptyExcept) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT 1 WHERE 0 EXCEPT SELECT count(failing()) FROM items", custom.Binder(),
                      custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SkipsAggregateRightArmOfEmptyIntersect) {
  const CustomEnvironment custom;
  EXPECT_TRUE(Execute("SELECT 1 WHERE 0 INTERSECT SELECT count(failing()) FROM items",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST(ReadLowering, BuildsCanonicalLookupAndRetainedProbeForEachAutomaticJoinedSource) {
  const auto catalog = TestCatalog();
  const PhysicalPlan physical = OptimizeOrThrow(
      "SELECT a.id,b.id,c.id,b.score,c.score FROM items a JOIN items b ON b.name=a.name "
      "JOIN items c ON c.name=b.name",
      catalog, BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  ASSERT_EQ(2, std::ranges::count_if(physical.nodes(), [](const PhysicalNode& node) {
              return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
            }));
  auto lowered = LowerPlan(physical);
  ASSERT_TRUE(lowered.has_value());
  const BytecodeProgram& program = *lowered;
  ASSERT_TRUE(program.relations().empty());
  ASSERT_EQ(2U, program.hash_joins().size());
  ASSERT_EQ(3U, program.cursors().size());
  const auto kinds = InstructionKinds(program);
  for (const InstructionKind kind : {InstructionKind::CheckHashJoin, InstructionKind::BuildHashJoin,
                                     InstructionKind::SealHashJoin, InstructionKind::ProbeHashJoin,
                                     InstructionKind::NextHashJoin}) {
    EXPECT_EQ(2, std::ranges::count(kinds, kind));
  }
  std::vector<const ProbeHashJoinInstruction*> probes;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* probe = std::get_if<ProbeHashJoinInstruction>(&instruction); probe != nullptr) {
      probes.push_back(probe);
    }
    if (const auto* rowid = std::get_if<ReadRowIdInstruction>(&instruction); rowid != nullptr) {
      EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursor(rowid->cursor).storage);
    }
  }

  ASSERT_EQ(2U, probes.size());
  EXPECT_LE(probes[0]->first_key.value() + probes[0]->key_count, probes[1]->first_key.value());
  for (const ProbeHashJoinInstruction* probe : probes) {
    EXPECT_EQ(1U, probe->key_count);
    const HashJoinDescriptor& desc = program.hash_join(probe->hash_join);
    EXPECT_EQ(1U, desc.key_columns.size());
    EXPECT_EQ(1U, desc.key_reject_null.size());
    EXPECT_EQ(3U, desc.total_field_count());
    const auto next =
        std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
          const auto* operation = std::get_if<NextHashJoinInstruction>(&instruction);
          return operation != nullptr && operation->hash_join == probe->hash_join;
        });
    ASSERT_NE(program.instructions().end(), next);
  }
}

TEST(ReadLowering, PreservesLiveOuterAutomaticRecordsWithOneSharedCachePage) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::Open(
      vfs, ReadCompatibilityFixturePath().string(), PagerOptions{.cache_capacity_pages = 1}));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 142}));
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{1024}}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.name,c.name,b.score,c.score,b.name FROM items a "
      "JOIN items b ON b.score IS a.score JOIN items c ON c.score IS b.score "
      "WHERE a.id<=3 ORDER BY a.id",
      catalog, BindEnvironment::Core(),
      OptimizerOptions{.allow_file_backed_automatic_indexes = factory.file_spill_enabled()});
  ASSERT_EQ(2U, program.hash_joins().size());
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &factory);
  ASSERT_EQ(3U, rows.size());
  const std::array<std::string_view, 3> names{"alpha", "beta", "gamma"};
  for (std::size_t row = 0; row < rows.size(); ++row) {
    EXPECT_EQ(static_cast<std::int64_t>(row + 1U), rows[row][0].integer_value());
    for (const std::size_t field : {1U, 2U, 5U}) {
      EXPECT_EQ(names[row], TextBytes(rows[row][field]));
    }
    for (const std::size_t field : {3U, 4U}) {
      EXPECT_EQ(row == 2U ? SqlValueType::Null : SqlValueType::Real, rows[row][field].type());
    }
  }
}

TEST(ReadLowering, CompilesSixtyFourDeclaredSourcesWithBoundedAutomaticAdmission) {
  std::string sql = "SELECT t0.id,t63.name FROM items t0";
  for (std::size_t source = 1; source < 64U; ++source) {
    sql += " JOIN items t" + std::to_string(source) + " ON t" + std::to_string(source) + ".name=t" +
           std::to_string(source - 1U) + ".name";
  }
  sql += " LIMIT 1";
  const PhysicalPlan physical =
      OptimizeOrThrow(sql, TestCatalog(), BindEnvironment::Core(),
                      OptimizerOptions{.allow_file_backed_automatic_indexes = true});
  const auto automatic = static_cast<std::size_t>(
      std::ranges::count_if(physical.nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalAutomaticIndexNode>(node.payload);
      }));
  ASSERT_GT(automatic, 0U);
  const auto lowered = LowerPlan(physical);
  ASSERT_TRUE(lowered.has_value());
  EXPECT_EQ(automatic, lowered->hash_joins().size());
  EXPECT_EQ(64U, lowered->cursors().size());
}

TEST(ReadLowering, KeepsNestedJoinedIndexPrefixesInDisjointRegisterBlocks) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 149}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.id,c.id FROM items a JOIN items b ON b.category=a.category "
      "JOIN items c ON c.category=b.category AND c.score=b.score WHERE a.id=1",
      catalog);
  std::vector<const SeekIndexInstruction*> seeks;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      seeks.push_back(seek);
    }
  }
  ASSERT_EQ(2U, seeks.size());
  EXPECT_NE(seeks[0]->cursor, seeks[1]->cursor);
  EXPECT_EQ(1U, seeks[0]->key_count);
  EXPECT_EQ(2U, seeks[1]->key_count);
  EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
  ASSERT_EQ(3U, program.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[2].storage);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  for (const SqlValue& value : rows[0]) {
    EXPECT_EQ(1, value.integer_value());
  }
}

TEST(ReadLowering, RetiresOrderedInnerCursorsBeforeTheNextOuterIteration) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 181}));
  const auto program = LowerOrThrow(
      "SELECT a.id,b.id FROM items a CROSS JOIN items b "
      "WHERE a.id<=2 AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.id LIMIT 1",
      catalog);
  const auto check =
      std::ranges::find_if(program.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<CheckTopNInstruction>(instruction);
      });
  ASSERT_NE(program.instructions().end(), check);
  const auto rejected = std::get<CheckTopNInstruction>(*check).rejected_target.value();
  ASSERT_LT(rejected + 1U, program.instructions().size());
  const auto* retired = std::get_if<NullRowInstruction>(&program.instructions()[rejected]);
  ASSERT_NE(nullptr, retired);
  EXPECT_FALSE(retired->enabled);
  EXPECT_TRUE(std::holds_alternative<JumpInstruction>(program.instructions()[rejected + 1U]));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[0][1].integer_value());
}

TEST(ReadLowering, RetiresBothCursorsOnOrderedInnerNoncoveringRangeRejection) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 183}));
  const auto program = LowerOrThrow(
      "SELECT a.id,b.id,b.payload FROM items a CROSS JOIN items b "
      "WHERE a.id<=2 AND b.score>=a.id AND b.score<=4 "
      "AND iif(b.id=3,abs(-9223372036854775808),1) ORDER BY b.score ASC LIMIT 1",
      catalog);
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(3841, rows[0][1].integer_value());
}

TEST(ReadLowering, RejectsOversizedLookaheadRecordsBeforePublishingPriorBlocks) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 179}));
  const auto program = LowerOrThrow(
      "SELECT category,iif(id=2,'0123456789abcdef',''),iif(id=2,'abcdefghijklmnop','') "
      "FROM items WHERE category<='category-0002' ORDER BY category,score+0 LIMIT 1",
      catalog);
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, database->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  Vm vm =
      TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 32}));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*database, catalog->version().generation, temporary}));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());
  EXPECT_TRUE(vm.row().empty());
}

TEST(ReadLowering, RetainsNestedRangeEndsBeforeBackedgesInDisjointSourceBlocks) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 173}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const bool implicit_end : {false, true}) {
    SCOPED_TRACE(implicit_end);
    // Unary plus keeps the lower predicate but excludes it from index matching.
    const std::string barrier = implicit_end ? "+" : "";
    const BytecodeProgram program = LowerOrThrow(
        "SELECT p.id,b.id,c.id,b.payload,c.payload FROM probe_rows p JOIN key_rows b ON " +
            barrier +
            "b.numeric_key>=p.numeric_key AND b.numeric_key<=3 "
            "JOIN key_rows c ON " +
            barrier +
            "c.numeric_key>b.numeric_key AND c.numeric_key<=4 "
            "ORDER BY p.id+0,b.id,c.id",
        catalog);
    std::vector<const SeekIndexInstruction*> seeks;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
        seeks.push_back(seek);
      }
    }
    ASSERT_EQ(2U, seeks.size());
    ASSERT_EQ(5U, program.cursors().size());
    EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
    for (const SeekIndexInstruction* seek : seeks) {
      ASSERT_EQ(1U, seek->key_count);
      const auto start =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<SeekIndexInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      const auto end =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<CheckIndexRangeInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      ASSERT_NE(program.instructions().end(), end);
      const auto& check = std::get<CheckIndexRangeInstruction>(*end);
      EXPECT_EQ(seek->first_key, check.first_key);
      EXPECT_EQ(1U, check.key_count);
      if (implicit_end) {
        EXPECT_EQ(IndexRangeEndMode::Exclusive, check.mode);
      }
      const auto start_position =
          static_cast<std::size_t>(std::ranges::distance(program.instructions().begin(), start));
      const auto end_position =
          static_cast<std::size_t>(std::ranges::distance(program.instructions().begin(), end));
      ASSERT_LT(start_position, end_position);
      EXPECT_TRUE(std::ranges::any_of(
          program.instructions().subspan(start_position + 1U, end_position - start_position - 1U),
          [&](const Instruction& instruction) {
            if (implicit_end) {
              const auto* load = std::get_if<LoadConstantInstruction>(&instruction);
              return load != nullptr && load->output == seek->first_key &&
                     program.constant(load->constant).type() == SqlValueType::Null;
            }
            const auto* copy = std::get_if<CopyInstruction>(&instruction);
            return copy != nullptr && copy->output == seek->first_key;
          }));
      if (implicit_end) {
        EXPECT_FALSE(std::ranges::any_of(
            program.instructions().subspan(start_position + 1U, end_position - start_position - 1U),
            [&](const Instruction& instruction) {
              const auto* affinity = std::get_if<ApplyAffinityInstruction>(&instruction);
              return affinity != nullptr &&
                     (affinity->input == seek->first_key || affinity->output == seek->first_key);
            }));
      }
      const auto next =
          std::ranges::find_if(program.instructions(), [&](const Instruction& instruction) {
            const auto* candidate = std::get_if<NextInstruction>(&instruction);
            return candidate != nullptr && candidate->cursor == seek->cursor;
          });
      ASSERT_NE(program.instructions().end(), next);
      EXPECT_EQ(end_position, std::get<NextInstruction>(*next).next_target.value());
    }
    constexpr std::array<std::array<std::int64_t, 3>, 15> kExpected{{
        {1, 1, 4},
        {1, 1, 5},
        {1, 1, 7},
        {1, 2, 4},
        {1, 2, 5},
        {1, 2, 7},
        {1, 3, 4},
        {1, 3, 5},
        {1, 3, 7},
        {1, 4, 5},
        {1, 4, 7},
        {1, 5, 7},
        {2, 4, 5},
        {2, 4, 7},
        {2, 5, 7},
    }};
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(kExpected.size(), rows.size());
    for (std::size_t row = 0; row < rows.size(); ++row) {
      ASSERT_EQ(5U, rows[row].size());
      for (std::size_t column = 0; column < kExpected[row].size(); ++column) {
        EXPECT_EQ(kExpected[row][column], rows[row][column].integer_value());
      }
      EXPECT_EQ(SqlValueType::Text, rows[row][3].type());
      EXPECT_EQ(SqlValueType::Text, rows[row][4].type());
    }
  }
}

TEST(ReadLowering, ExecutesJoinedCoveringPrefixesAndCompletePreservedReplay) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 151}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view join;
    std::int64_t rows;
    std::int64_t left;
    std::int64_t right;
  };
  const std::array cases{
      Case{.join = "JOIN", .rows = 5, .left = 5, .right = 5},
      Case{.join = "LEFT JOIN", .rows = 8, .left = 8, .right = 5},
      Case{.join = "RIGHT JOIN", .rows = 12, .left = 5, .right = 12},
      Case{.join = "FULL JOIN", .rows = 15, .left = 8, .right = 12},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.join);
    const BytecodeProgram program =
        LowerOrThrow("SELECT count(),count(p.rowid),count(b.rowid) FROM probe_rows p " +
                         std::string{test_case.join} + " key_rows b ON b.text_key=p.text_key",
                     catalog);
    ASSERT_EQ(2U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].size());
    EXPECT_EQ(test_case.rows, rows[0][0].integer_value());
    EXPECT_EQ(test_case.left, rows[0][1].integer_value());
    EXPECT_EQ(test_case.right, rows[0][2].integer_value());
  }
}

TEST(ReadLowering, KeepsNestedNoncoveringSourcesAndTheirRetainedPrefixesDistinct) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 157}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.payload,c.payload FROM items a JOIN items b ON b.category=a.category "
      "JOIN items c ON c.category=b.category AND c.score=b.score WHERE a.id=1",
      catalog);
  std::vector<const SeekIndexInstruction*> seeks;
  std::vector<const SeekTableRowIdInstruction*> lookups;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* seek = std::get_if<SeekIndexInstruction>(&instruction); seek != nullptr) {
      seeks.push_back(seek);
    } else if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
               lookup != nullptr) {
      lookups.push_back(lookup);
    }
  }
  ASSERT_EQ(2U, seeks.size());
  EXPECT_EQ(1U, seeks[0]->key_count);
  EXPECT_EQ(2U, seeks[1]->key_count);
  EXPECT_LE(seeks[0]->first_key.value() + seeks[0]->key_count, seeks[1]->first_key.value());
  ASSERT_EQ(2U, lookups.size());
  EXPECT_NE(lookups[0]->cursor, lookups[1]->cursor);
  EXPECT_EQ(lookups[0]->key, lookups[1]->key);
  ASSERT_EQ(5U, program.cursors().size());
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
  EXPECT_EQ(CursorStorageKind::Index, program.cursors()[3].storage);
  EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[4].storage);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(128U, BlobBytes(rows[0][1]).size());
  EXPECT_EQ(128U, BlobBytes(rows[0][2]).size());
}

TEST(ReadLowering, ExecutesJoinedNoncoveringPrefixesAndCompleteTableReplay) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 159}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  struct Case {
    std::string_view join;
    std::int64_t rows;
    std::int64_t left;
    std::int64_t right;
    bool replay = false;
  };
  const std::array cases{
      Case{.join = "JOIN", .rows = 5, .left = 5, .right = 5},
      Case{.join = "LEFT JOIN", .rows = 8, .left = 8, .right = 5},
      Case{.join = "RIGHT JOIN", .rows = 12, .left = 5, .right = 12, .replay = true},
      Case{.join = "FULL JOIN", .rows = 15, .left = 8, .right = 12, .replay = true},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.join);
    const BytecodeProgram program = LowerOrThrow(
        "SELECT count(),count(p.rowid),count(b.rowid),count(b.payload) "
        "FROM probe_rows p " +
            std::string{test_case.join} + " key_rows b ON b.text_key=p.text_key",
        catalog);
    ASSERT_EQ(3U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
    EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
    const auto table_rewinds =
        std::ranges::count_if(program.instructions(), [](const Instruction& instruction) {
          const auto* rewind = std::get_if<RewindInstruction>(&instruction);
          return rewind != nullptr && rewind->cursor == CursorId{2};
        });
    EXPECT_EQ(test_case.replay ? 1 : 0, table_rewinds);
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(4U, rows[0].size());
    EXPECT_EQ(test_case.rows, rows[0][0].integer_value());
    EXPECT_EQ(test_case.left, rows[0][1].integer_value());
    EXPECT_EQ(test_case.right, rows[0][2].integer_value());
    EXPECT_EQ(test_case.right, rows[0][3].integer_value());
  }
}

TEST(ReadLowering, ExecutesEmptyJoinedNoncoveringSourcesAndReplay) {
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog = IndexedMutationCatalog();
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view join : {"CROSS JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"}) {
    for (const std::string_view operation : {"=", ">", "<"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << operation);
      const BytecodeProgram program =
          LowerOrThrow("SELECT a.Name,b.Score FROM Items a " + std::string{join} +
                           " Items b ON b.Name" + std::string{operation} + "a.Name",
                       catalog);
      ASSERT_EQ(3U, program.cursors().size());
      EXPECT_EQ(CursorStorageKind::Index, program.cursors()[1].storage);
      EXPECT_EQ(CursorStorageKind::RowIdTable, program.cursors()[2].storage);
      EXPECT_TRUE(ExecuteRows(program, *pager_database, catalog->version().generation,
                              VmEnvironment::Core(), &memory)
                      .empty());
    }
  }
}

TEST(ReadLowering, ReplaysNoncoveringTablesInNativeOrderForPrivateAndAggregateConsumers) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 161}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view predicate : {"b.text_key=p.text_key", "b.numeric_key>p.id"}) {
    for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
      SCOPED_TRACE(::testing::Message() << join << " " << predicate);
      const std::string source = " FROM empty_probe_rows p " + std::string{join} +
                                 " key_rows b ON " + std::string{predicate};
      const BytecodeProgram aggregate =
          LowerOrThrow("SELECT group_concat(b.payload)" + source, catalog);
      const auto rows = ExecuteRows(aggregate, *pager_database, catalog->version().generation,
                                    VmEnvironment::Core(), &memory);
      ASSERT_EQ(1U, rows.size());
      EXPECT_EQ(
          "one,zero-one,zeros-one,alpha,upper-alpha,null-one,null-two,"
          "beta-null,beta-five,same-one,same-two,null-three",
          TextBytes(rows[0][0]));
      const BytecodeProgram scalar =
          LowerOrThrow("SELECT (SELECT b.payload" + source + ")", catalog);
      const auto first = ExecuteRows(scalar, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &memory);
      ASSERT_EQ(1U, first.size());
      EXPECT_EQ("one", TextBytes(first[0][0]));
    }
  }
}

TEST(ReadLowering, ReplaysUnboundedCoveringRangeInputForPrivateAndAggregateConsumers) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 175}));
  const auto memory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  for (const std::string_view join : {"RIGHT JOIN", "FULL JOIN"}) {
    const std::string source =
        " FROM empty_probe_rows p " + std::string{join} + " key_rows b ON b.numeric_key>p.id";
    const BytecodeProgram aggregate = LowerOrThrow("SELECT group_concat(b.id)" + source, catalog);
    ASSERT_EQ(2U, aggregate.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, aggregate.cursors()[1].storage);
    const auto rows = ExecuteRows(aggregate, *pager_database, catalog->version().generation,
                                  VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("10,11,9,7,5,4,1,2,3,12,6,8", TextBytes(rows[0][0]));
    const BytecodeProgram scalar = LowerOrThrow("SELECT (SELECT b.id" + source + ")", catalog);
    const auto first = ExecuteRows(scalar, *pager_database, catalog->version().generation,
                                   VmEnvironment::Core(), &memory);
    ASSERT_EQ(1U, first.size());
    EXPECT_EQ(10, first[0][0].integer_value());
  }
}

TEST(ReadLowering, ReusesOneRowidScratchAcrossJoinedAndOrdinaryNoncoveringAggregateCores) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 163}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(b.payload) FROM probe_rows p JOIN key_rows b ON b.text_key=p.text_key "
      "UNION ALL SELECT count(payload) FROM key_rows WHERE text_key='alpha'",
      catalog);
  std::optional<RegisterId> rowid;
  std::size_t lookups = 0;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
        lookup != nullptr) {
      if (rowid.has_value()) {
        EXPECT_EQ(*rowid, lookup->key);
      } else {
        rowid = lookup->key;
      }
      ++lookups;
    }
  }
  EXPECT_EQ(3U, lookups);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(5, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
}

TEST(ReadLowering, SharesRowidScratchAcrossJoinedRangeOrdinaryRangeAndIndexedMinMax) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, JoinedIndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 177}));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(b.payload) FROM probe_rows p JOIN key_rows b "
      "ON b.numeric_key>=p.numeric_key AND b.numeric_key<=5 "
      "UNION ALL SELECT count(payload) FROM key_rows WHERE text_key>'alpha' "
      "UNION ALL SELECT max(real_key) FROM key_rows WHERE numeric_key=1 AND payload!='none'",
      catalog);
  std::optional<RegisterId> rowid;
  std::size_t lookups = 0;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
        lookup != nullptr) {
      if (rowid.has_value()) {
        EXPECT_EQ(*rowid, lookup->key);
      } else {
        rowid = lookup->key;
      }
      ++lookups;
    }
  }
  EXPECT_EQ(7U, lookups);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(12, rows[0][0].integer_value());
  EXPECT_EQ(4, rows[1][0].integer_value());
  EXPECT_EQ(SqlValueType::Real, rows[2][0].type());
  EXPECT_EQ(1.0, rows[2][0].real_value());
}

TEST(ReadLowering, RetainsEachJoinedRowIdEndWhileSharingHeadComparisonScratch) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT a.id,b.id,c.id FROM items a CROSS JOIN items b CROSS JOIN items c "
      "WHERE a.id<=2 AND b.id>=a.id AND b.id<=a.id+1 AND c.id>=b.id AND c.id<=b.id+1 "
      "ORDER BY a.id,b.id,c.id",
      catalog);
  std::optional<RegisterId> rowid;
  std::optional<RegisterId> comparison;
  std::vector<RegisterId> ends;
  const auto instructions = program.instructions();
  for (std::size_t index = 1; index < instructions.size(); ++index) {
    const auto* compared = std::get_if<CompareInstruction>(&instructions[index]);
    const auto* read = std::get_if<ReadRowIdInstruction>(&instructions[index - 1U]);
    if (compared == nullptr || read == nullptr || compared->left != read->output) {
      continue;
    }
    EXPECT_EQ(TypeAffinity::Numeric, compared->affinity);
    if (rowid.has_value()) {
      EXPECT_EQ(*rowid, read->output);
      EXPECT_EQ(*comparison, compared->output);
    } else {
      rowid = read->output;
      comparison = compared->output;
    }
    EXPECT_FALSE(std::ranges::contains(ends, compared->right));
    ends.push_back(compared->right);
  }
  EXPECT_EQ(3U, ends.size());
  const auto rows = ExecuteRows(program, *database, catalog->version().generation);
  ASSERT_EQ(8U, rows.size());
  std::size_t index = 0;
  for (std::int64_t first = 1; first <= 2; ++first) {
    for (std::int64_t second = first; second <= first + 1; ++second) {
      for (std::int64_t third = second; third <= second + 1; ++third) {
        EXPECT_EQ(first, rows[index][0].integer_value());
        EXPECT_EQ(second, rows[index][1].integer_value());
        EXPECT_EQ(third, rows[index][2].integer_value());
        ++index;
      }
    }
  }
}

TEST(ReadLowering, ExecutesSixtyFourNoncoveringSourcesWithOneConsumerAndRowidScratch) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 165}));
  constexpr std::size_t kSources = 64;
  for (const bool range : {false, true}) {
    SCOPED_TRACE(range);
    std::string sql = "SELECT t0.id,t63.id,t63.payload FROM items t0";
    for (std::size_t source = 1; source < kSources; ++source) {
      const std::string current = "t" + std::to_string(source);
      const std::string previous = "t" + std::to_string(source - 1U);
      sql += " JOIN items " + current + " ON " + current + ".category" + (range ? ">=" : "=") +
             previous + ".category";
      if (range) {
        sql += " AND " + current + ".category<=" + previous + ".category";
      }
      sql += " AND " + current + ".payload=" + previous + ".payload";
    }
    sql += " WHERE t0.id=1";
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(kSources * 2U - 1U, program.cursors().size());
    EXPECT_EQ(kSources - 1U, std::ranges::count(kinds, InstructionKind::SeekIndex));
    EXPECT_EQ(kSources - 1U, std::ranges::count(kinds, InstructionKind::SeekTableRowId));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), kSources * 32U + 128U);
    std::optional<RegisterId> rowid;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* lookup = std::get_if<SeekTableRowIdInstruction>(&instruction);
          lookup != nullptr) {
        if (rowid.has_value()) {
          EXPECT_EQ(*rowid, lookup->key);
        } else {
          rowid = lookup->key;
        }
      }
    }
    const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1, rows[0][1].integer_value());
    EXPECT_EQ(128U, BlobBytes(rows[0][2]).size());
  }
}

TEST(ReadLowering, RejectsDanglingNonintegerAndMalformedJoinedIndexSuffixes) {
  for (const std::string_view predicate :
       {"b.text_key=p.text_key", "b.text_key>=p.text_key AND b.text_key<=p.text_key",
        "b.text_key<=p.text_key AND +b.id>=4 AND +b.id<=5"}) {
    SCOPED_TRACE(predicate);
    ExerciseJoinedIndexSuffixFailures(predicate);
  }
}

TEST(ReadLowering, SharesOneConsumerAcrossSixtyFourIndexedFullSources) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 153}));
  constexpr std::size_t kSources = 64;
  std::string sql = "SELECT 1 FROM items t0";
  for (std::size_t source = 1; source < kSources; ++source) {
    sql += " FULL JOIN items t" + std::to_string(source) + " ON t" + std::to_string(source) +
           ".category=t" + std::to_string(source - 1U) + ".category";
  }
  sql += " LIMIT 0";
  const BytecodeProgram program = LowerOrThrow(sql, catalog);
  const auto kinds = InstructionKinds(program);
  EXPECT_EQ(kSources - 1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::SeekIndex)));
  EXPECT_EQ(kSources - 1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
  EXPECT_LE(program.instructions().size(), kSources * kSources * 2U + kSources * 96U + 128U);
}

TEST(ReadLowering, ExecutesStableSortedGroupedAggregates) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT score IS NULL,count(),min(id) FROM items "
      "GROUP BY score IS NULL ORDER BY 1",
      catalog);
  const std::vector<std::vector<SqlValue>> rows = ExecuteRows(
      program, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);

  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[0][2].integer_value());
  ASSERT_EQ(3U, rows[1].size());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(1, rows[1][1].integer_value());
  EXPECT_EQ(3, rows[1][2].integer_value());

  const BytecodeProgram keys_only =
      LowerOrThrow("SELECT score IS NULL FROM items GROUP BY score IS NULL ORDER BY 1", catalog);
  const auto key_rows = ExecuteRows(keys_only, *pager_database, catalog->version().generation,
                                    VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, key_rows.size());
  EXPECT_EQ(0, key_rows[0][0].integer_value());
  EXPECT_EQ(1, key_rows[1][0].integer_value());
}

TEST(ReadLowering, ExecutesOrderedGroupedAggregatesAndStopsAfterLimit) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag,count(volatile_counter()) FROM items "
      "GROUP BY flag ORDER BY flag LIMIT 1",
      catalog, custom.Binder());
  const std::vector<std::vector<SqlValue>> rows =
      ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());

  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2048, rows[0][1].integer_value());
  EXPECT_EQ(2048U, callback_count);
}

TEST(ReadLowering, ClosesPrivateOrderedGroupIndexesOnEarlyOutput) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const CustomEnvironment custom;
  callback_count = 0;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT (SELECT count(volatile_counter()) FROM items GROUP BY flag ORDER BY flag LIMIT 1)",
      catalog, custom.Binder());
  const auto rows =
      ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(1U, rows[0].size());
  EXPECT_EQ(2048, rows[0][0].integer_value());
  EXPECT_EQ(2048U, callback_count);
}

TEST(ReadLowering, PreservesGroupedRepresentativesAndSelectedKeys) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, SqlValue score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        std::move(score),
    };
    const MutationOutcome outcome = TakeValue(ExecuteMutationProgram(insert, vfs, parameters));
    EXPECT_EQ(1U, outcome.changes);
  };
  add_row(1, "g", SqlValue::Integer(1));
  add_row(2, "g", SqlValue::Integer(0));
  add_row(3, "n", SqlValue{});
  add_row(4, "n", SqlValue{});
  add_row(5, "t", SqlValue::Integer(5));
  add_row(6, "t", SqlValue::Integer(5));
  add_row(7, "A", SqlValue::Integer(2));
  add_row(8, "a", SqlValue::Integer(1));

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram ordinary = LowerOrThrow(
      "SELECT Name,id,count() FROM Items WHERE id<=6 GROUP BY Name ORDER BY Name", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, ordinary_rows.size());
  EXPECT_EQ("g", TextBytes(ordinary_rows[0][0]));
  EXPECT_EQ(1, ordinary_rows[0][1].integer_value());
  EXPECT_EQ("n", TextBytes(ordinary_rows[1][0]));
  EXPECT_EQ(3, ordinary_rows[1][1].integer_value());
  EXPECT_EQ("t", TextBytes(ordinary_rows[2][0]));
  EXPECT_EQ(5, ordinary_rows[2][1].integer_value());

  const BytecodeProgram minimum_then_maximum = LowerOrThrow(
      "SELECT Name,id,min(Score),max(Score) FROM Items "
      "WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto minimum_then_maximum_rows =
      ExecuteRows(minimum_then_maximum, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, minimum_then_maximum_rows.size());
  EXPECT_EQ(1, minimum_then_maximum_rows[0][1].integer_value());
  EXPECT_EQ(4, minimum_then_maximum_rows[1][1].integer_value());
  EXPECT_EQ(5, minimum_then_maximum_rows[2][1].integer_value());

  const BytecodeProgram maximum_then_minimum = LowerOrThrow(
      "SELECT Name,id,max(Score),min(Score) FROM Items "
      "WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto maximum_then_minimum_rows =
      ExecuteRows(maximum_then_minimum, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, maximum_then_minimum_rows.size());
  EXPECT_EQ(2, maximum_then_minimum_rows[0][1].integer_value());
  EXPECT_EQ(4, maximum_then_minimum_rows[1][1].integer_value());
  EXPECT_EQ(5, maximum_then_minimum_rows[2][1].integer_value());

  const BytecodeProgram selected_key = LowerOrThrow(
      "SELECT Name,(Name||'') COLLATE NOCASE,id,min(Score) FROM Items "
      "WHERE id>=7 GROUP BY (Name||'') COLLATE NOCASE",
      catalog);
  const auto selected_key_rows = ExecuteRows(
      selected_key, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, selected_key_rows.size());
  ASSERT_EQ(4U, selected_key_rows[0].size());
  EXPECT_EQ("a", TextBytes(selected_key_rows[0][0]));
  EXPECT_EQ("A", TextBytes(selected_key_rows[0][1]));
  EXPECT_EQ(8, selected_key_rows[0][2].integer_value());
  EXPECT_EQ(1.0, selected_key_rows[0][3].real_value());

  const BytecodeProgram ordinary_having =
      LowerOrThrow("SELECT Name,count() FROM Items WHERE id<=2 GROUP BY Name HAVING id=2", catalog);
  EXPECT_TRUE(ExecuteRows(ordinary_having, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &memory)
                  .empty());

  const BytecodeProgram minimum_having = LowerOrThrow(
      "SELECT Name,min(Score) FROM Items WHERE id<=2 GROUP BY Name HAVING id=2", catalog);
  const auto minimum_having_rows =
      ExecuteRows(minimum_having, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, minimum_having_rows.size());
  EXPECT_EQ("g", TextBytes(minimum_having_rows[0][0]));
  EXPECT_EQ(0.0, minimum_having_rows[0][1].real_value());
}

TEST(ReadLowering, PreservesGroupedHavingOffsetAndTopNSkipping) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 113}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT volatile_counter(),count(volatile_counter()) FROM items "
      "GROUP BY score IS NULL LIMIT 0",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram numeric = LowerOrThrow(
      "SELECT count() FROM items GROUP BY numeric_representative()", catalog, custom.Binder());
  const auto numeric_rows =
      ExecuteRows(numeric, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, numeric_rows.size());
  EXPECT_EQ(3, numeric_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram offset = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL ORDER BY 2 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  const auto offset_rows =
      ExecuteRows(offset, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, offset_rows.size());
  EXPECT_EQ(1, offset_rows[0][0].integer_value());
  EXPECT_EQ(1, offset_rows[0][1].integer_value());
  EXPECT_EQ(1, offset_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram having = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL HAVING count()>1 ORDER BY 2",
      catalog, custom.Binder());
  const auto having_rows =
      ExecuteRows(having, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, having_rows.size());
  EXPECT_EQ(1, having_rows[0][0].integer_value());
  EXPECT_EQ(0, having_rows[0][1].integer_value());
  EXPECT_EQ(2, having_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram sorted_limit =
      LowerOrThrow("SELECT count(fail_after_one(name)) FROM items GROUP BY id+0 LIMIT 1", catalog,
                   custom.Binder());
  const auto sorted_limit_rows = ExecuteRows(sorted_limit, *pager_database,
                                             catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, sorted_limit_rows.size());
  EXPECT_EQ(1, sorted_limit_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram top_n = LowerOrThrow(
      "SELECT volatile_counter(),score IS NULL,count() FROM items "
      "GROUP BY score IS NULL ORDER BY count() DESC LIMIT 1",
      catalog, custom.Binder());
  const auto top_n_rows =
      ExecuteRows(top_n, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, top_n_rows.size());
  EXPECT_EQ(1, top_n_rows[0][0].integer_value());
  EXPECT_EQ(0, top_n_rows[0][1].integer_value());
  EXPECT_EQ(2, top_n_rows[0][2].integer_value());
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ExecutesGroupedEmptySingleLookupAndIndexAccess) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 127}));

  const BytecodeProgram empty =
      LowerOrThrow("SELECT count() FROM items WHERE 0 GROUP BY score IS NULL", catalog);
  {
    const TemporaryStorageFactory memory = TakeValue(TemporaryStorageFactory::Create(
        vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
    EXPECT_TRUE(ExecuteRows(empty, *pager_database, catalog->version().generation,
                            VmEnvironment::Core(), &memory)
                    .empty());
  }

  const BytecodeProgram single = LowerOrThrow("SELECT 1,count() GROUP BY 1", catalog);
  const auto single_rows = ExecuteRows(single, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, single_rows.size());
  EXPECT_EQ(1, single_rows[0][0].integer_value());
  EXPECT_EQ(1, single_rows[0][1].integer_value());

  const BytecodeProgram lookup =
      LowerOrThrow("SELECT name,count() FROM items WHERE id=2 GROUP BY name", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][0]));
  EXPECT_EQ(1, lookup_rows[0][1].integer_value());

  RequireStatus(pager->EndRead());
  pager_database = TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr indexed =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 131}));

  const BytecodeProgram reverse = LowerOrThrow(
      "SELECT flag,count() FROM items GROUP BY flag ORDER BY flag DESC LIMIT 1", indexed);
  const auto reverse_rows = ExecuteRows(reverse, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, reverse_rows.size());
  EXPECT_EQ(1, reverse_rows[0][0].integer_value());
  EXPECT_EQ(2048, reverse_rows[0][1].integer_value());

  const BytecodeProgram ranged = LowerOrThrow(
      "SELECT score,count() FROM items WHERE score>=10 AND score<13 "
      "GROUP BY score ORDER BY score DESC",
      indexed);
  const auto ranged_rows = ExecuteRows(ranged, *pager_database, indexed->version().generation);
  ASSERT_EQ(3U, ranged_rows.size());
  EXPECT_EQ(12, ranged_rows[0][0].integer_value());
  EXPECT_EQ(11, ranged_rows[1][0].integer_value());
  EXPECT_EQ(10, ranged_rows[2][0].integer_value());

  const BytecodeProgram noncovering = LowerOrThrow(
      "SELECT category,payload,count() FROM items "
      "GROUP BY category ORDER BY category LIMIT 1",
      indexed);
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, noncovering_rows.size());
  EXPECT_EQ("category-0001", TextBytes(noncovering_rows[0][0]));
  EXPECT_FALSE(BlobBytes(noncovering_rows[0][1]).empty());
  EXPECT_EQ(1, noncovering_rows[0][2].integer_value());
}

TEST(ReadLowering, ExecutesSpilledSortedGroupingWithOuterOrder) {
  constexpr ByteCount kGroupedSpillThreshold{64U * 1024U};
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 137}));
  const TemporaryStorageFactory temporary_storage = TakeValue(
      TemporaryStorageFactory::Create(vfs, *pager,
                                      TemporaryStorageOptions{
                                          .mode = TemporaryStoreMode::File,
                                          .sorter_memory_threshold = kGroupedSpillThreshold,
                                      }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag+0,count() FROM items "
      "GROUP BY flag+0 ORDER BY count() DESC,1",
      catalog);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary_storage);

  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  EXPECT_EQ(2048, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(2048, rows[1][1].integer_value());
}

TEST(ReadLowering, LowersAndExecutesValuesAndStreamingUnionAll) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;

  const BytecodeProgram values = LowerOrThrow("VALUES(1,'a'),(2,'b')", catalog);
  EXPECT_TRUE(values.cursors().empty());
  const auto value_rows = ExecuteRows(values, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, value_rows.size());
  EXPECT_EQ(1, value_rows[0][0].integer_value());
  EXPECT_EQ("a", TextBytes(value_rows[0][1]));
  EXPECT_EQ(2, value_rows[1][0].integer_value());
  EXPECT_EQ("b", TextBytes(value_rows[1][1]));

  const BytecodeProgram cohorts =
      LowerOrThrow("VALUES(7),(8),(9 IS 9),(10) UNION ALL SELECT 99 LIMIT 2 OFFSET 2", catalog);
  const auto cohort_rows = ExecuteRows(cohorts, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, cohort_rows.size());
  EXPECT_EQ(1, cohort_rows[0][0].integer_value());
  EXPECT_EQ(10, cohort_rows[1][0].integer_value());

  const BytecodeProgram table_values =
      LowerOrThrow("SELECT name FROM items UNION ALL VALUES('tail')", catalog);
  const auto table_value_rows =
      ExecuteRows(table_values, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, table_value_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_value_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_value_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(table_value_rows[2][0]));
  EXPECT_EQ("tail", TextBytes(table_value_rows[3][0]));

  const BytecodeProgram two_tables =
      LowerOrThrow("SELECT name FROM items UNION ALL SELECT name FROM items WHERE id=2", catalog);
  ASSERT_EQ(2U, two_tables.cursors().size());
  const auto two_table_rows =
      ExecuteRows(two_tables, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, two_table_rows.size());
  EXPECT_EQ("alpha", TextBytes(two_table_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(two_table_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(two_table_rows[2][0]));
  EXPECT_EQ("beta", TextBytes(two_table_rows[3][0]));

  const BytecodeProgram without_rowid =
      LowerOrThrow("SELECT a FROM wr UNION ALL SELECT a FROM wr", catalog);
  const auto without_rowid_rows =
      ExecuteRows(without_rowid, *pager_database, catalog->version().generation);
  ASSERT_EQ(4U, without_rowid_rows.size());
  EXPECT_EQ("right", TextBytes(without_rowid_rows[0][0]));
  EXPECT_EQ("left", TextBytes(without_rowid_rows[1][0]));
  EXPECT_EQ("right", TextBytes(without_rowid_rows[2][0]));
  EXPECT_EQ("left", TextBytes(without_rowid_rows[3][0]));

  callback_count = 0;
  const BytecodeProgram row_major = LowerOrThrow(
      "VALUES(volatile_counter(),volatile_counter()),"
      "(volatile_counter(),volatile_counter())",
      catalog, custom.Binder());
  const auto row_major_rows =
      ExecuteRows(row_major, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(2U, row_major_rows.size());
  EXPECT_EQ(1, row_major_rows[0][0].integer_value());
  EXPECT_EQ(2, row_major_rows[0][1].integer_value());
  EXPECT_EQ(3, row_major_rows[1][0].integer_value());
  EXPECT_EQ(4, row_major_rows[1][1].integer_value());
  EXPECT_EQ(4U, callback_count);

  callback_count = 0;
  const BytecodeProgram limited = LowerOrThrow(
      "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT failing() LIMIT 1", catalog, custom.Binder());
  const auto limited_rows =
      ExecuteRows(limited, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, limited_rows.size());
  EXPECT_EQ(1, limited_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram table_limited =
      LowerOrThrow("SELECT name FROM items UNION ALL SELECT 'tail' LIMIT 2", catalog);
  const auto table_limited_rows =
      ExecuteRows(table_limited, *pager_database, catalog->version().generation);
  ASSERT_EQ(2U, table_limited_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_limited_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_limited_rows[1][0]));

  const BytecodeProgram source_free_offset = LowerOrThrow(
      "SELECT abs(-9223372036854775808) "
      "UNION ALL SELECT 2 LIMIT 1 OFFSET 1",
      catalog);
  const auto source_free_offset_rows =
      ExecuteRows(source_free_offset, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, source_free_offset_rows.size());
  EXPECT_EQ(2, source_free_offset_rows[0][0].integer_value());

  const BytecodeProgram table_offset = LowerOrThrow(
      "SELECT abs(-9223372036854775808) FROM items WHERE id=1 "
      "UNION ALL SELECT 2 LIMIT 1 OFFSET 1",
      catalog);
  const auto table_offset_rows =
      ExecuteRows(table_offset, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, table_offset_rows.size());
  EXPECT_EQ(2, table_offset_rows[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram eager = LowerOrThrow(
      "VALUES(deterministic_failing()),(2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  Vm eager_vm = TakeValue(Vm::Create(eager, custom.Vm()));
  RequireStatus(eager_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto eager_failure = eager_vm.Step();
  ASSERT_FALSE(eager_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, eager_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram null_test_eager = LowerOrThrow(
      "VALUES(deterministic_failing() IS NULL),(2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  Vm null_test_vm = TakeValue(Vm::Create(null_test_eager, custom.Vm()));
  RequireStatus(null_test_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto null_test_failure = null_test_vm.Step();
  ASSERT_FALSE(null_test_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, null_test_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram restarted_eager = LowerOrThrow(
      "VALUES(1),(2),(deterministic_failing() IS NULL),(4) "
      "UNION ALL SELECT 5 LIMIT 1 OFFSET 3",
      catalog, custom.Binder());
  Vm restarted_vm = TakeValue(Vm::Create(restarted_eager, custom.Vm()));
  RequireStatus(restarted_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto restarted_failure = restarted_vm.Step();
  ASSERT_FALSE(restarted_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, restarted_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram completed_cohort = LowerOrThrow(
      "VALUES(1),(2),(3 IS 3),(deterministic_failing()) "
      "UNION ALL SELECT 5 LIMIT 1 OFFSET 2",
      catalog, custom.Binder());
  const auto completed_rows =
      ExecuteRows(completed_cohort, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, completed_rows.size());
  EXPECT_EQ(1, completed_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram filtered = LowerOrThrow(
      "VALUES(deterministic_failing()),(2 IS 2) "
      "UNION ALL SELECT 3 LIMIT 1 OFFSET 1",
      catalog, custom.Binder());
  const auto filtered_rows =
      ExecuteRows(filtered, *pager_database, catalog->version().generation, custom.Vm());
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ(1, filtered_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero =
      LowerOrThrow("VALUES(failing()),(2) UNION ALL SELECT 3 LIMIT 0 OFFSET failing()", catalog,
                   custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram later =
      LowerOrThrow("SELECT 1 UNION ALL SELECT failing()", catalog, custom.Binder());
  Vm later_vm = TakeValue(Vm::Create(later, custom.Vm()));
  RequireStatus(later_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(later_vm.Step()));
  EXPECT_EQ(1, later_vm.row()[0].integer_value());
  const auto later_failure = later_vm.Step();
  ASSERT_FALSE(later_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, later_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram distinct_arm =
      LowerOrThrow("SELECT DISTINCT 1 FROM items UNION ALL SELECT 2", catalog);
  const auto distinct_arm_rows =
      ExecuteRows(distinct_arm, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, distinct_arm_rows.size());
  EXPECT_EQ(1, distinct_arm_rows[0][0].integer_value());
  EXPECT_EQ(2, distinct_arm_rows[1][0].integer_value());

  const BytecodeProgram distinct_limited =
      LowerOrThrow("SELECT DISTINCT 1 FROM items UNION ALL SELECT 2 LIMIT 1", catalog);
  const auto distinct_limited_rows =
      ExecuteRows(distinct_limited, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, distinct_limited_rows.size());
  EXPECT_EQ(1, distinct_limited_rows[0][0].integer_value());

  const BytecodeProgram distinct_zero = LowerOrThrow(
      "SELECT DISTINCT failing() FROM items UNION ALL SELECT 2 LIMIT 0", catalog, custom.Binder());
  callback_count = 0;
  EXPECT_TRUE(
      ExecuteRows(distinct_zero, *pager_database, catalog->version().generation, custom.Vm())
          .empty());
  EXPECT_EQ(0U, callback_count);

  const BytecodeProgram guarded = LowerOrThrow(
      "SELECT 1 FROM items WHERE id<0 AND abs(-9223372036854775808) "
      "UNION ALL SELECT 2",
      catalog);
  Vm guarded_vm = TakeValue(Vm::Create(guarded, VmEnvironment::Core()));
  RequireStatus(guarded_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto guard_failure = guarded_vm.Step();
  ASSERT_FALSE(guard_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, guard_failure.error().code());
  RequireStatus(pager->EndRead());
}
}  // namespace
}  // namespace modern_sqlite
