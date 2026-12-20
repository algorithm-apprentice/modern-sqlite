#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(PlanLowering, RecoversPrivateAndInlineAggregatePmaWriteFailures) {
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto catalog = MutationCatalog();
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name) VALUES(?1,?2)", catalog);
  for (std::int64_t id = 1; id <= 32; ++id) {
    const std::array parameters{SqlValue::Integer(id), SqlValue::Text("row" + std::to_string(id))};
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  }
  ASSERT_TRUE(ExecuteMutationProgram(
                  LowerMutationOrThrow("INSERT INTO Plain(Value) VALUES('parent')", catalog), vfs)
                  .has_value());
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{32U << 10U}}));
  for (const std::string_view sql : {
           "SELECT (SELECT group_concat(a.Name ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b)",
           "SELECT (SELECT group_concat(a.Name||p.Value ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b) FROM Plain p",
           "SELECT p.Value AS suffix FROM Plain p WHERE "
           "(SELECT group_concat(a.Name||suffix ORDER BY b.id,a.id) "
           "FROM Items a CROSS JOIN Items b) IS NOT NULL",
       }) {
    SCOPED_TRACE(sql);
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, factory}));
    vfs.FailPathlessWriteAfter(0U, ErrorCode::Io);
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_EQ(VmState::Error, vm.state());
    EXPECT_GT(vfs.pathless_open_count(), 0U);
    EXPECT_FALSE(vfs.pathless_file_present());
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(1U, vm.row().size());
    EXPECT_FALSE(TextBytes(vm.row()[0]).empty());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_FALSE(vfs.pathless_file_present());
  }
  RequireStatus(pager->EndRead());
}

TEST_F(ReadLoweringJoin, PreservesEarliestReadyPredicateCallSchedules) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view predicate;
    std::size_t calls;
  };
  const std::array cases{
      Case{.predicate = "volatile_counter()", .calls = 2U},
      Case{.predicate = "trace_filter(a.id)", .calls = 2U},
      Case{.predicate = "trace_filter(b.id)", .calls = 6U},
      Case{.predicate = "trace_filter(a.id+b.id)", .calls = 6U},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.predicate);
    callback_count = 0;
    callback_trace.clear();
    const std::string sql =
        "SELECT a.id,b.id FROM items a CROSS JOIN items b "
        "WHERE a.id<=2 AND b.id<=3 AND " +
        std::string{test_case.predicate};
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(6U, rows.size());
    EXPECT_EQ(test_case.calls, callback_count + callback_trace.size());
  }
}

TEST_F(ReadLoweringJoin, SkipsProjectionAndLaterWorkForLimitOffsetAndRejectedPrefixes) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT volatile_counter(),a.id,b.id FROM items a CROSS JOIN items b LIMIT 1 OFFSET 2",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1U, callback_count);
  EXPECT_EQ(2, rows[0][1].integer_value());
  EXPECT_EQ(3, rows[0][2].integer_value());
  EXPECT_TRUE(
      Execute("SELECT failing() FROM items a CROSS JOIN items b WHERE a.id>99 AND failing()",
              custom.Binder(), custom.Vm())
          .empty());
  EXPECT_TRUE(Execute("SELECT failing() FROM items a CROSS JOIN items b LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringJoin, SendsJoinedRowsThroughExistingOrderMembershipAndSetDestinations) {
  const auto distinct = Execute(
      "SELECT DISTINCT b.id FROM items a CROSS JOIN items b ORDER BY 1 DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, distinct.size());
  EXPECT_EQ(2, distinct[0][0].integer_value());
  EXPECT_EQ(1, distinct[1][0].integer_value());
  const auto united = Execute(
      "SELECT a.id+b.id FROM items a CROSS JOIN items b WHERE a.id=1 "
      "UNION SELECT 99 ORDER BY 1");
  ASSERT_EQ(4U, united.size());
  for (std::size_t index = 0; index < 3U; ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 2U), united[index][0].integer_value());
  }
  EXPECT_EQ(99, united[3][0].integer_value());
  const auto except = Execute(
      "SELECT b.id FROM items a CROSS JOIN items b "
      "EXCEPT SELECT 2 ORDER BY 1");
  ASSERT_EQ(2U, except.size());
  EXPECT_EQ(1, except[0][0].integer_value());
  EXPECT_EQ(3, except[1][0].integer_value());
}

TEST_F(ReadLoweringJoin, StopsDemandOneWithoutAnUnreachableInnerAdvance) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT a.id FROM items a CROSS JOIN items b "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  const auto filtered = Execute(
      "SELECT b.id FROM items a CROSS JOIN items b WHERE b.id>2 "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, filtered.size());
  EXPECT_EQ(3, filtered[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, EmitsThreeOwnedSourcesWithoutRowIdOrFieldAliasing) {
  const auto rows = Execute(
      "SELECT a.oid,b._rowid_,c.id FROM items a CROSS JOIN items b,items c "
      "WHERE a.id=1 AND b.id<=2 AND c.id<=3 ORDER BY 1,2,3");
  ASSERT_EQ(6U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(1, rows[index][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index / 3U + 1U), rows[index][1].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index % 3U + 1U), rows[index][2].integer_value());
  }
}

TEST_F(ReadLoweringJoin, RetainsSeparateRowIdsAndPrimaryKeyAliasesForJoinedRepresentatives) {
  const auto global = Execute(
      "SELECT a.id,a._rowid_,b.id,b._rowid_,max(b.id*10-a.id) "
      "FROM items a CROSS JOIN items b");
  ASSERT_EQ(1U, global.size());
  const std::array<std::int64_t, 5> expected{1, 1, 3, 3, 29};
  for (std::size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(expected[index], global[0][index].integer_value());
  }
  const auto grouped = Execute(
      "SELECT a.id,a._rowid_,b.id,b._rowid_,max(a.id) "
      "FROM items a CROSS JOIN items b GROUP BY b.id ORDER BY b.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(3, grouped[index][0].integer_value());
    EXPECT_EQ(3, grouped[index][1].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][2].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][3].integer_value());
    EXPECT_EQ(3, grouped[index][4].integer_value());
  }
}

TEST_F(ReadLoweringJoin, FinalizesEmptyJoinedGlobalsButProducesNoEmptyGroups) {
  const auto empty = Execute(
      "SELECT count(),sum(a.id),total(b.id),min(a.id) "
      "FROM items a CROSS JOIN items b WHERE a.id>99");
  ASSERT_EQ(1U, empty.size());
  EXPECT_EQ(0, empty[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, empty[0][1].type());
  EXPECT_EQ(0.0, empty[0][2].real_value());
  EXPECT_EQ(SqlValueType::Null, empty[0][3].type());
  EXPECT_TRUE(Execute("SELECT b.id,count() FROM items a CROSS JOIN items b WHERE 0 "
                      "GROUP BY b.id ORDER BY b.id")
                  .empty());
  const auto rejected = Execute("SELECT count() FROM items a CROSS JOIN items b WHERE 0");
  ASSERT_EQ(1U, rejected.size());
  EXPECT_EQ(0, rejected[0][0].integer_value());
}

TEST_F(ReadLoweringJoin, ReusesJoinedModifierGroupingAndCompletedRowConsumers) {
  const auto rows = Execute(
      "SELECT b.id,count(DISTINCT a.id) FILTER (WHERE a.id>1),"
      "group_concat(a.id ORDER BY a.id DESC) "
      "FROM items a CROSS JOIN items b GROUP BY b.id HAVING count()>1 "
      "ORDER BY b.id DESC LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  for (const auto& row : rows) {
    EXPECT_EQ(2, row[1].integer_value());
    EXPECT_EQ("3,2,1", TextBytes(row[2]));
  }
}

TEST_F(ReadLoweringJoin, RoutesJoinedAggregateSetAndDemandOneArmsThroughTheirLifecycle) {
  for (const std::string_view sql : {
           "SELECT count() FROM items a CROSS JOIN items b UNION SELECT 99 ORDER BY 1",
           "SELECT 99 UNION SELECT count() FROM items a CROSS JOIN items b ORDER BY 1",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql);
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(9, rows[0][0].integer_value());
    EXPECT_EQ(99, rows[1][0].integer_value());
  }
  const auto grouped = Execute(
      "SELECT a.id FROM items a CROSS JOIN items b GROUP BY a.id "
      "UNION SELECT 99 ORDER BY 1");
  ASSERT_EQ(4U, grouped.size());
  const CustomEnvironment custom;
  callback_count = 0;
  for (const std::string_view sql : {
           "SELECT count() FROM items a CROSS JOIN items b UNION SELECT failing() LIMIT 1",
           "SELECT max(a.id) FROM items a CROSS JOIN items b GROUP BY b.id "
           "UNION SELECT failing() LIMIT 1",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
  }
  const auto reverse =
      Execute("SELECT 99 UNION SELECT count() FROM items a CROSS JOIN items b LIMIT 1");
  ASSERT_EQ(1U, reverse.size());
  EXPECT_EQ(99, reverse[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, KeepsAggregateFiltersAndOrderingAtCompleteJoinedRowPhase) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT group_concat(trace_argument(a.id) ORDER BY trace_key(b.id)) "
      "FILTER (WHERE trace_filter(a.id)>1) FROM items a CROSS JOIN items b",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "argument"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "key"));
  callback_count = 0;
  EXPECT_TRUE(
      Execute("SELECT count(failing()) FROM items a CROSS JOIN items b LIMIT 0 OFFSET failing()",
              custom.Binder(), custom.Vm())
          .empty());
  const auto empty = Execute("SELECT count(failing()) FROM items a CROSS JOIN items b WHERE 0",
                             custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, empty.size());
  EXPECT_EQ(0, empty[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, ExecutesLeftChainsAndNeverExtendsWhereRejectedMatches) {
  const auto chain = Execute(
      "SELECT a.id,b.id,c.id FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "LEFT JOIN items c ON b.id=c.id ORDER BY a.id");
  ASSERT_EQ(3U, chain.size());
  for (std::size_t index = 0; index < chain.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), chain[index][0].integer_value());
    if (index == 0U) {
      EXPECT_EQ(1, chain[index][1].integer_value());
      EXPECT_EQ(1, chain[index][2].integer_value());
    } else {
      EXPECT_EQ(SqlValueType::Null, chain[index][1].type());
      EXPECT_EQ(SqlValueType::Null, chain[index][2].type());
    }
  }
  EXPECT_TRUE(
      Execute("SELECT a.id FROM items a LEFT JOIN items b ON a.id=b.id WHERE b.id>99").empty());
  const auto unmatched = Execute(
      "SELECT a.id,b.id FROM items a LEFT JOIN items b ON 0 WHERE b.id IS NULL ORDER BY a.id");
  ASSERT_EQ(3U, unmatched.size());
  for (const auto& row : unmatched) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
  }
}

TEST_F(ReadLoweringJoin, ReplaysRightRowsAfterAnUnmatchedLeftPrefix) {
  const auto rows = Execute(
      "SELECT a.id,b.id,c.id FROM items a LEFT JOIN items b ON 0 "
      "RIGHT JOIN items c ON b.id=c.id ORDER BY c.id");
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(SqlValueType::Null, rows[index][0].type());
    EXPECT_EQ(SqlValueType::Null, rows[index][1].type());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][2].integer_value());
  }
}

TEST_F(ReadLoweringJoin, SharesOneReadableBodyAcrossSixtyFourRightReplays) {
  for (const std::size_t sources : {2U, 8U, 32U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT 1 FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " RIGHT JOIN Items t" + std::to_string(index) + " ON 0";
    }
    sql += " LIMIT 0";
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(sources,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRead)));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), sources * sources * 2U + sources * 64U + 32U);
    RecordProperty("instructions_for_" + std::to_string(sources) + "_right_sources",
                   std::to_string(program.instructions().size()));
  }
}

TEST_F(ReadLoweringJoin, ComposesFullExtensionsThroughSixtyFourSourcesWithoutCopyingConsumers) {
  for (const std::size_t sources : {2U, 8U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT count() FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " FULL JOIN Items t" + std::to_string(index) + " ON 0";
    }
    const auto rows = Execute(sql);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(static_cast<std::int64_t>(sources * 3U), rows[0][0].integer_value());
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
    EXPECT_LE(program.instructions().size(), sources * sources * 2U + sources * 96U + 128U);
  }
}

TEST_F(ReadLoweringJoin, AppliesInnerForwardConditionsAndConsumesLeftRowsInAllDestinations) {
  const auto forward = Execute(
      "SELECT a.id,b.id,c.id FROM items a JOIN items b ON c.id=b.id "
      "JOIN items c ON a.id=c.id ORDER BY a.id");
  ASSERT_EQ(3U, forward.size());
  const auto grouped = Execute(
      "SELECT a.id,count(),count(b.id),sum(b.id),b._rowid_ "
      "FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "GROUP BY a.id ORDER BY a.id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(1, grouped[index][1].integer_value());
    EXPECT_EQ(index == 0U ? 1 : 0, grouped[index][2].integer_value());
    if (index == 0U) {
      EXPECT_EQ(1, grouped[index][3].integer_value());
      EXPECT_EQ(1, grouped[index][4].integer_value());
    } else {
      EXPECT_EQ(SqlValueType::Null, grouped[index][3].type());
      EXPECT_EQ(SqlValueType::Null, grouped[index][4].type());
    }
  }
  const auto distinct = Execute(
      "SELECT DISTINCT b.id FROM items a LEFT JOIN items b ON a.id=b.id AND b.id<2 "
      "ORDER BY b.id");
  ASSERT_EQ(2U, distinct.size());
  EXPECT_EQ(SqlValueType::Null, distinct[0][0].type());
  EXPECT_EQ(1, distinct[1][0].integer_value());
  const auto demanded = Execute(
      "SELECT a.id,b.id FROM items a LEFT JOIN items b ON 0 "
      "UNION SELECT 99,99 LIMIT 1");
  ASSERT_EQ(1U, demanded.size());
  EXPECT_EQ(2, demanded[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, demanded[0][1].type());
  const auto unconditional =
      Execute("SELECT a.id,b.id FROM items a LEFT JOIN items b UNION SELECT 99,99 LIMIT 1");
  ASSERT_EQ(1U, unconditional.size());
}

TEST_F(ReadLoweringJoin, EvaluatesLeftOnOnlyForPhysicalCandidates) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT trace_argument(a.id),b.id FROM items a LEFT JOIN items b "
      "ON trace_filter(b.id)>99",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(3U, std::ranges::count(callback_trace, "argument"));
  for (const auto& row : rows) {
    EXPECT_EQ(SqlValueType::Null, row[1].type());
  }
  callback_count = 0;
  EXPECT_TRUE(Execute("SELECT failing() FROM items a LEFT JOIN items b ON failing() "
                      "LIMIT 0 OFFSET failing()",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, EvaluatesFullOnOnceAndNeverMarksVirtualRightRows) {
  const CustomEnvironment custom;
  callback_trace.clear();
  const auto rows = Execute(
      "SELECT trace_argument(coalesce(a.id,b.id)),a.id,b.id FROM items a "
      "FULL JOIN items b ON trace_filter(b.id)>99",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(6U, rows.size());
  EXPECT_EQ(9U, std::ranges::count(callback_trace, "filter"));
  EXPECT_EQ(6U, std::ranges::count(callback_trace, "argument"));
  std::size_t left_only = 0;
  std::size_t right_only = 0;
  for (const auto& row : rows) {
    if (row[1].type() == SqlValueType::Null) {
      ++right_only;
      EXPECT_NE(SqlValueType::Null, row[2].type());
    } else {
      ++left_only;
      EXPECT_EQ(SqlValueType::Null, row[2].type());
    }
  }
  EXPECT_EQ(3U, left_only);
  EXPECT_EQ(3U, right_only);
}

TEST_F(ReadLoweringJoin, ShortCircuitsComputedJoinKeysWithinTheirExistingCandidatePhase) {
  const auto rows = Execute(
      "SELECT count() FROM items a JOIN items b ON 0 "
      "AND b.id=abs(a.id-a.id-9223372036854775807-1)");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(0, rows[0][0].integer_value());
  const auto guarded = Execute(
      "SELECT count() FROM items a JOIN items b ON a.id<0 "
      "AND b.id=abs(a.id-a.id-9223372036854775807-1)");
  ASSERT_EQ(1U, guarded.size());
  EXPECT_EQ(0, guarded[0][0].integer_value());
}

TEST_F(ReadLoweringJoin, KeepsComputedProbesBehindForwardOnCallbacks) {
  EXPECT_THROW(static_cast<void>(Execute("SELECT count() FROM items a JOIN items b "
                                         "ON c.id>0 AND abs(a.id-a.id-9223372036854775807-1)>0 "
                                         "JOIN items c ON c.id=a.id+1000")),
               std::runtime_error);
}

TEST_F(ReadLoweringJoin, UsesNativeVolatileKeyInvocationPhases) {
  const CustomEnvironment custom;
  struct Case {
    std::string_view key;
    std::size_t calls;
  };
  for (const Case test : {Case{"trace_argument(a.id)", 3U}, Case{"trace_argument(2)", 1U}}) {
    SCOPED_TRACE(test.key);
    callback_trace.clear();
    const auto rows =
        Execute("SELECT a.id,b.id FROM items a JOIN items b ON b.id=" + std::string{test.key},
                custom.Binder(), custom.Vm());
    EXPECT_EQ(3U, rows.size());
    EXPECT_EQ(test.calls, static_cast<std::size_t>(std::ranges::count(callback_trace, "argument")));
  }
}

TEST_F(ReadLoweringJoin, EvaluatesDeterministicScalarAccessKeysOncePerPrefix) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT a.id,b.id FROM items a JOIN items b "
      "ON b.id=deterministic_trace(a.id) ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3U, callback_count);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][1].integer_value());
  }
}

TEST_F(ReadLoweringJoin, ConsumesOnlyTheSelectedRepeatedOnOccurrence) {
  const CustomEnvironment custom;
  callback_count = 0;
  const auto rows = Execute(
      "SELECT (b.id=deterministic_trace(a.id) AND 1) AS x "
      "FROM items a LEFT JOIN items b ON x AND x ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(9U, callback_count);
  for (const auto& row : rows) {
    EXPECT_EQ(1, row[0].integer_value());
  }
}

TEST_F(ReadLoweringJoin, PreservesMergedScopesAcrossGroupingSetsAndValuesCores) {
  const auto grouped = Execute(
      "SELECT id,count(),count(b.id) FROM items a LEFT JOIN items b USING(id) "
      "GROUP BY id HAVING count()>0 ORDER BY id");
  ASSERT_EQ(3U, grouped.size());
  for (std::size_t index = 0; index < grouped.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), grouped[index][0].integer_value());
    EXPECT_EQ(1, grouped[index][1].integer_value());
    EXPECT_EQ(1, grouped[index][2].integer_value());
  }
  struct Case {
    std::string_view sql;
    std::array<std::int64_t, 4> expected;
  };
  const std::array cases{
      Case{.sql = "SELECT id FROM items a LEFT JOIN items b USING(id) UNION SELECT 99 ORDER BY 1",
           .expected = {1, 2, 3, 99}},
      Case{.sql = "VALUES(0) UNION ALL SELECT id FROM items a NATURAL LEFT JOIN items b ORDER BY 1",
           .expected = {0, 1, 2, 3}},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto rows = Execute(test_case.sql);
    ASSERT_EQ(4U, rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      EXPECT_EQ(test_case.expected[index], rows[index][0].integer_value());
    }
  }
  const CustomEnvironment custom;
  callback_count = 0;
  const auto demanded = Execute(
      "SELECT id FROM items a LEFT JOIN items b USING(id) "
      "UNION SELECT failing() LIMIT 1",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, demanded.size());
  EXPECT_EQ(2, demanded[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringJoin, KeepsUsingRepresentativesInTheirCoreAcrossSixtyFourSources) {
  for (const std::size_t sources : {2U, 8U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT id,t" + std::to_string(sources - 1U) + ".id FROM items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " LEFT JOIN items t" + std::to_string(index) + " USING(id)";
    }
    sql += " ORDER BY id";
    const auto rows = Execute(sql);
    ASSERT_EQ(3U, rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      const auto id = static_cast<std::int64_t>(index + 1U);
      EXPECT_EQ(id, rows[index][0].integer_value());
      EXPECT_EQ(id, rows[index][1].integer_value());
    }
  }
}

TEST_F(ReadLoweringJoin, SharesOneReadableBodyAcrossSixtyFourLeftSources) {
  for (const std::size_t sources : {2U, 8U, 32U, 64U}) {
    SCOPED_TRACE(sources);
    std::string sql = "SELECT 1 FROM Items t0";
    for (std::size_t index = 1; index < sources; ++index) {
      sql += " LEFT JOIN Items t" + std::to_string(index) + " ON 0";
    }
    sql += " LIMIT 0";
    const BytecodeProgram program = LowerOrThrow(sql, catalog());
    const auto kinds = InstructionKinds(program);
    EXPECT_EQ(sources,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRead)));
    EXPECT_EQ(sources - 1U,
              static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::NullRow)));
    EXPECT_EQ(1, std::ranges::count(kinds, InstructionKind::ResultRow));
    EXPECT_LE(program.instructions().size(), sources * 48U + 32U);
    RecordProperty("instructions_for_" + std::to_string(sources) + "_sources",
                   std::to_string(program.instructions().size()));
  }
}

TEST(PlanLoweringApi, ExposesStableErrorsAndBaseMappings) {
  EXPECT_EQ("invalid_input", PlanLoweringErrorCodeName(PlanLoweringErrorCode::InvalidInput));
  EXPECT_EQ("unsupported_plan", PlanLoweringErrorCodeName(PlanLoweringErrorCode::UnsupportedPlan));
  EXPECT_EQ("resource_limit", PlanLoweringErrorCodeName(PlanLoweringErrorCode::ResourceLimit));
  EXPECT_EQ("internal_invariant",
            PlanLoweringErrorCodeName(PlanLoweringErrorCode::InternalInvariant));
  EXPECT_EQ("unknown",
            PlanLoweringErrorCodeName(static_cast<PlanLoweringErrorCode>(255)));  // NOLINT
  EXPECT_EQ(ErrorCode::Misuse,
            PlanLoweringError{.code = PlanLoweringErrorCode::InvalidInput}.base_error_code());
  EXPECT_EQ(ErrorCode::Generic,
            PlanLoweringError{.code = PlanLoweringErrorCode::UnsupportedPlan}.base_error_code());
  EXPECT_EQ(ErrorCode::TooLarge,
            PlanLoweringError{.code = PlanLoweringErrorCode::ResourceLimit}.base_error_code());
  EXPECT_EQ(ErrorCode::Internal,
            PlanLoweringError{.code = PlanLoweringErrorCode::InternalInvariant}.base_error_code());
}

TEST(PlanLowering, LowersGlobalAggregatePlans) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT count() FROM Items", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  const std::vector<InstructionKind> kinds = InstructionKinds(*lowered);
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::OpenAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::StepAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::FinalizeAggregate));
  EXPECT_EQ(1U, std::ranges::count(kinds, InstructionKind::CloseAggregate));
}

TEST(PlanLowering, RunsOrderOnlyAggregatesAndSkipsGlobalScalarOrderKeys) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const CustomEnvironment custom;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT count() FROM Items ORDER BY sum(id), failing()", catalog, custom.Binder());
  const std::vector<InstructionKind> kinds = InstructionKinds(program);

  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::OpenAggregate));
  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::StepAggregate));
  EXPECT_EQ(2U, std::ranges::count(kinds, InstructionKind::FinalizeAggregate));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::CallScalar));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::OpenSorter));
  EXPECT_EQ(0U, std::ranges::count(kinds, InstructionKind::OpenTopN));
}

TEST(PlanLowering, RetainsGlobalOrderSnapshotsWithoutReadingInactiveGlobalInputCaptures) {
  test::WritePagerFixedVfs vfs{false};
  InitializeIndexedMutationDatabase(vfs);
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  ASSERT_TRUE(
      ExecuteMutationProgram(
          LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(1,'hit',7.0)", catalog),
          vfs)
          .has_value());
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  ByteBuffer corrupt = valid.Clone();
  corrupt.mutable_view()[test::kWritePagerPageSize] = std::byte{0};
  struct Case {
    std::string_view sql;
    bool requires_table = false;
  };
  for (const Case& test_case :
       {Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 ORDER BY (SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "ORDER BY EXISTS(SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o CROSS JOIN Items i "
                    "WHERE o.Name=?1 AND i.Name=?1 ORDER BY (SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Score)) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FILTER(WHERE EXISTS(SELECT o.Score)) "
                    "FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "ORDER BY sum(EXISTS(SELECT o.Score))"},
        Case{.sql = "SELECT (SELECT count(*) FROM Items i WHERE i.Name=?1 "
                    "ORDER BY o.Score) FROM Items o WHERE o.Name=?1"},
        Case{.sql = "SELECT count(*),EXISTS(SELECT o.Score) FROM Items o WHERE o.Name=?1",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 "
                    "HAVING EXISTS(SELECT o.Score)",
             .requires_table = true},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.Name=?1 ORDER BY sum(o.Score)",
             .requires_table = true}}) {
    for (const bool corrupt_input : {false, true}) {
      SCOPED_TRACE(test_case.sql);
      SCOPED_TRACE(corrupt_input);
      vfs.LoadDatabase(corrupt_input ? corrupt.view() : valid.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 1U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
      Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
      RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Text("hit")));
      RequireStatus(vm.AttachExecutionContext(
          VmExecutionContext{*pager_database, catalog->version().generation}));
      if (!corrupt_input) {
        vfs.FailDatabaseReadAfter(1U, ErrorCode::Io);
      }
      const auto stepped = vm.Step();
      if (test_case.requires_table) {
        ASSERT_FALSE(stepped.has_value());
        EXPECT_EQ(corrupt_input ? ErrorCode::Corruption : ErrorCode::Io, stepped.error().code());
        EXPECT_TRUE(vm.row().empty());
      } else {
        ASSERT_TRUE(stepped.has_value()) << stepped.error().ToString();
        EXPECT_EQ(VmStep::Row, *stepped);
        ASSERT_EQ(1U, vm.row().size());
        EXPECT_EQ(1, vm.row()[0].integer_value());
        EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      }
      RequireStatus(vm.Reset());
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(PlanLowering, RetainsGlobalOrderBindingLeavesBeforeElidingScalarKeys) {
  test::WritePagerFixedVfs vfs{false};
  const CatalogSnapshotPtr catalog = InitializeCorrelatedSourceDatabase(vfs);
  const ByteBuffer valid = ByteBuffer::CopyOf(vfs.database_bytes());
  struct Case {
    std::string_view sql;
    bool retains_value = true;
    bool joined = false;
  };
  for (const Case& test_case :
       {Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY o.Name"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY coalesce(1,o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY (SELECT o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY EXISTS(SELECT o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 "
                    "ORDER BY EXISTS(SELECT 1 ORDER BY o.Name)"},
        Case{.sql = "SELECT count(*) FROM Items o WHERE o.id>0 ORDER BY (SELECT o.Name LIMIT 0)"},
        Case{.sql = "SELECT count(*) FROM Items o CROSS JOIN Plain p ORDER BY (SELECT o.Name)",
             .joined = true},
        Case{.sql = "SELECT sum(EXISTS(SELECT o.Name)) FROM Items o", .retains_value = false},
        Case{.sql = "SELECT count(*) FROM Items o ORDER BY (SELECT o.Name)",
             .retains_value = false}}) {
    for (const bool io_failure : {false, true}) {
      SCOPED_TRACE(test_case.sql);
      SCOPED_TRACE(io_failure);
      vfs.LoadDatabase(valid.view());
      std::unique_ptr<BtreeDatabase> pager_database =
          test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
      ASSERT_NE(nullptr, pager);
      RequireStatus(pager->BeginRead());
      const BytecodeProgram program = LowerOrThrow(test_case.sql, catalog);
      VmLimits limits{};
      if (!io_failure) {
        limits.maximum_value_bytes = 256;
      }
      Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core(), limits));
      RequireStatus(vm.AttachExecutionContext(
          VmExecutionContext{*pager_database, catalog->version().generation}));
      if (io_failure) {
        vfs.FailDatabaseReadAfter(test_case.joined ? 2U : 1U, ErrorCode::Io);
      }
      const auto stepped = vm.Step();
      if (test_case.retains_value) {
        ASSERT_FALSE(stepped.has_value());
        EXPECT_EQ(io_failure ? ErrorCode::Io : ErrorCode::TooLarge, stepped.error().code());
        EXPECT_TRUE(vm.row().empty());
      } else {
        ASSERT_TRUE(stepped.has_value()) << stepped.error().ToString();
        EXPECT_EQ(VmStep::Row, *stepped);
        ASSERT_EQ(1U, vm.row().size());
        EXPECT_EQ(3, vm.row()[0].integer_value());
        EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      }
      RequireStatus(vm.Reset());
      RequireStatus(pager->EndRead());
    }
  }
}

TEST(PlanLowering, LowersIndexedMinMaxDirectionsAndReverseRanges) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();

  const BytecodeProgram minimum = LowerOrThrow("SELECT min(Score) FROM Items", catalog);
  const std::vector<InstructionKind> minimum_kinds = InstructionKinds(minimum);
  EXPECT_EQ(0U, std::ranges::count(minimum_kinds, InstructionKind::Last));
  EXPECT_EQ(1U, std::ranges::count(minimum_kinds, InstructionKind::Previous));
  EXPECT_EQ(2U, std::ranges::count(minimum_kinds, InstructionKind::SeekIndex));
  EXPECT_EQ(2U, std::ranges::count(minimum_kinds, InstructionKind::StepAggregate));

  const BytecodeProgram maximum = LowerOrThrow("SELECT max(Score) FROM Items", catalog);
  const std::vector<InstructionKind> maximum_kinds = InstructionKinds(maximum);
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::Rewind));
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::Next));
  EXPECT_EQ(1U, std::ranges::count(maximum_kinds, InstructionKind::SeekIndex));
  EXPECT_EQ(2U, std::ranges::count(maximum_kinds, InstructionKind::StepAggregate));

  const BytecodeProgram ranged =
      LowerOrThrow("SELECT min(Score) FROM Items WHERE Score>=?1 AND Score<?2", catalog);
  const auto seek = std::ranges::find_if(ranged.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<SeekIndexInstruction>(instruction);
  });
  const auto end = std::ranges::find_if(ranged.instructions(), [](const Instruction& instruction) {
    return std::holds_alternative<CheckIndexRangeInstruction>(instruction);
  });
  ASSERT_NE(ranged.instructions().end(), seek);
  ASSERT_NE(ranged.instructions().end(), end);
  EXPECT_EQ(IndexSeekMode::LessOrEqual, std::get<SeekIndexInstruction>(*seek).mode);
  EXPECT_EQ(IndexRangeEndMode::ReverseExclusive, std::get<CheckIndexRangeInstruction>(*end).mode);
}

TEST(PlanLowering, SeeksPastNullableMinMaxNullRegions) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();

  const BytecodeProgram ascending_min = LowerOrThrow("SELECT min(Name) FROM Items", catalog);
  const std::vector<IndexSeekMode> ascending_min_seeks = IndexSeekModes(ascending_min);
  ASSERT_FALSE(ascending_min_seeks.empty());
  EXPECT_EQ(IndexSeekMode::Greater, ascending_min_seeks.front());

  const BytecodeProgram descending_min = LowerOrThrow("SELECT min(Score) FROM Items", catalog);
  const std::vector<IndexSeekMode> descending_min_seeks = IndexSeekModes(descending_min);
  ASSERT_FALSE(descending_min_seeks.empty());
  EXPECT_EQ(IndexSeekMode::Less, descending_min_seeks.front());

  const BytecodeProgram ascending_max = LowerOrThrow("SELECT max(Name) FROM Items", catalog);
  const std::vector<IndexRangeEndMode> ascending_max_ends = IndexRangeEndModes(ascending_max);
  ASSERT_FALSE(ascending_max_ends.empty());
  EXPECT_EQ(IndexRangeEndMode::ReverseExclusive, ascending_max_ends.front());

  const BytecodeProgram descending_max = LowerOrThrow("SELECT max(Score) FROM Items", catalog);
  const std::vector<IndexRangeEndMode> descending_max_ends = IndexRangeEndModes(descending_max);
  ASSERT_FALSE(descending_max_ends.empty());
  EXPECT_EQ(IndexRangeEndMode::Exclusive, descending_max_ends.front());
}

TEST(PlanLowering, UsesCanonicalHomesForPrivateIndexedAggregateIsKeys) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const std::string_view sql : {
           "SELECT (SELECT min(Name) FROM Items WHERE Name IS ?1)",
           "SELECT (SELECT max(Name) FROM Items WHERE Name IS ?1)",
           "SELECT (SELECT min(Score) FROM Items WHERE Score IS NULL)",
           "SELECT (SELECT max(Score) FROM Items WHERE Score IS NULL)",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_NO_THROW(static_cast<void>(LowerOrThrow(sql, catalog)));
  }
}

TEST(PlanLowering, ClassifiesIndexRangeNullabilityFromCanonicalCatalogMetadata) {
  CatalogInput input{
      .schema_name = "main",
      .version = CatalogVersion{.schema_cookie = 0, .generation = 17},
  };
  input.definitions.push_back(
      ParseTree("CREATE TABLE nullable_pk(id INTEGER PRIMARY KEY DESC, value TEXT)"));
  input.tables.push_back(CatalogTableInput{
      .definition = SchemaDefinitionId{0},
      .name = "nullable_pk",
      .root_page = RootPageId{2},
      .columns =
          {
              CatalogColumnInput{
                  .name = "id",
                  .declared_type = "INTEGER",
                  .primary_key = true,
              },
              CatalogColumnInput{.name = "value", .declared_type = "TEXT"},
          },
  });
  input.indexes.push_back(CatalogIndexInput{
      .definition = SchemaDefinitionId{0},
      .name = "sqlite_autoindex_nullable_pk_1",
      .table = TableId{0},
      .root_page = RootPageId{3},
      .origin = IndexOrigin::PrimaryKey,
      .unique = true,
      .conflict_action = ConflictAction::Default,
      .key_term_count = 1,
      .terms =
          {
              CatalogIndexTerm{
                  .target = ColumnId{0},
                  .collation_name = "BINARY",
                  .order = SortOrder::Descending,
              },
              CatalogIndexTerm{.target = RowIdIndexTerm{}, .collation_name = "BINARY"},
          },
  });
  auto created = CatalogSnapshot::Create(std::move(input));
  ASSERT_TRUE(created.has_value()) << created.error().detail;
  const CatalogSnapshotPtr nullable = IndexedMutationCatalog();
  struct Case {
    CatalogSnapshotPtr catalog;
    ColumnId column;
    bool nullable = false;
  };
  const std::array cases{
      Case{.catalog = nullable, .column = ColumnId{1}, .nullable = true},
      Case{.catalog = IndexedMutationCatalog(true), .column = ColumnId{1}},
      Case{.catalog = nullable, .column = ColumnId{0}},
      Case{.catalog = *created, .column = ColumnId{0}, .nullable = true},
  };
  for (const Case& test_case : cases) {
    for (const SortOrder order : {SortOrder::Ascending, SortOrder::Descending}) {
      for (const PhysicalScanDirection direction :
           {PhysicalScanDirection::Forward, PhysicalScanDirection::Reverse}) {
        for (const bool prefix : {false, true}) {
          SCOPED_TRACE(test_case.catalog->table(TableId{0}).name);
          SCOPED_TRACE(test_case.column.value);
          SCOPED_TRACE(static_cast<int>(order));
          SCOPED_TRACE(static_cast<int>(direction));
          SCOPED_TRACE(prefix);
          PhysicalIndexScanNode index{
              .table = TableId{0},
              .range =
                  PhysicalIndexRange{
                      .column = test_case.column,
                      .order = order,
                      .upper = PhysicalRangeBound{.inclusive = false},
                  },
              .direction = direction,
          };
          if (prefix) {
            index.equalities.push_back(PhysicalIndexEquality{});
          }
          auto resolved = lowering_internal::ResolveIndexTraversal(index, *test_case.catalog);
          ASSERT_TRUE(resolved.has_value()) << resolved.error().detail;
          const auto& traversal = *resolved;
          const bool lower_starts =
              (order == SortOrder::Ascending) == (direction == PhysicalScanDirection::Forward);
          const PhysicalRangeBound* upper = &*index.range->upper;
          EXPECT_EQ(lower_starts ? nullptr : upper, traversal.start.expression);
          EXPECT_EQ(lower_starts ? upper : nullptr, traversal.end.expression);
          EXPECT_EQ(test_case.nullable && lower_starts, traversal.start.implicit_null);
          EXPECT_EQ(test_case.nullable && !lower_starts, traversal.end.implicit_null);
          const std::size_t prefix_count = prefix ? 1U : 0U;
          const std::size_t start_count =
              prefix_count + static_cast<std::size_t>(traversal.start.has_range_term());
          const std::size_t end_count =
              prefix_count + static_cast<std::size_t>(traversal.end.has_range_term());
          EXPECT_EQ(prefix_count + static_cast<std::size_t>(!lower_starts || test_case.nullable),
                    start_count);
          EXPECT_EQ(prefix_count + static_cast<std::size_t>(lower_starts || test_case.nullable),
                    end_count);
          EXPECT_EQ(start_count != 0U, traversal.has_start_key);
          EXPECT_EQ(end_count != 0U, traversal.has_end_key);
          EXPECT_EQ(!traversal.start.has_range_term(), traversal.start.inclusive());
          EXPECT_EQ(!traversal.end.has_range_term(), traversal.end.inclusive());
        }
      }
    }
  }
}

TEST(PlanLowering, OmitsImplicitNullSeekForEffectiveNotNullRanges) {
  for (const bool not_null : {false, true}) {
    SCOPED_TRACE(not_null);
    const BytecodeProgram program =
        LowerOrThrow("SELECT Name FROM Items WHERE Name<?1", IndexedMutationCatalog(not_null));
    ASSERT_EQ(1U, program.cursors().size());
    EXPECT_EQ(CursorStorageKind::Index, program.cursors()[0].storage);
    const auto seeks = IndexSeekModes(program);
    EXPECT_EQ(not_null ? 0U : 1U, seeks.size());
    if (!not_null) {
      ASSERT_FALSE(seeks.empty());
      EXPECT_EQ(IndexSeekMode::Greater, seeks.front());
    }
    const auto end = std::ranges::find_if(program.instructions(), [](const Instruction& value) {
      return std::holds_alternative<CheckIndexRangeInstruction>(value);
    });
    ASSERT_NE(program.instructions().end(), end);
    EXPECT_EQ(1U, std::get<CheckIndexRangeInstruction>(*end).key_count);
    EXPECT_EQ(IndexRangeEndMode::Exclusive, std::get<CheckIndexRangeInstruction>(*end).mode);
  }
}

TEST(PlanLowering, LowersNoncoveringTwoPassNullOrderingWithoutASorter) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const std::string_view ordering : {"Name NULLS LAST", "Name DESC NULLS FIRST"}) {
    SCOPED_TRACE(ordering);
    const BytecodeProgram program =
        LowerOrThrow("SELECT Score FROM Items ORDER BY " + std::string{ordering}, catalog);
    EXPECT_EQ(2U, program.cursors().size());
    EXPECT_EQ(0, std::ranges::count(InstructionKinds(program), InstructionKind::OpenSorter));
    EXPECT_EQ(0, std::ranges::count(InstructionKinds(program), InstructionKind::OpenTopN));
  }
}

TEST(PlanLowering, ResolvesNativeNullPartitionsAcrossPhysicalDirections) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  for (const IndexId index : {IndexId{0}, IndexId{1}}) {
    for (const PhysicalScanDirection direction :
         {PhysicalScanDirection::Forward, PhysicalScanDirection::Reverse}) {
      const PhysicalIndexScanNode scan{
          .index = index,
          .direction = direction,
          .two_pass_null_order = true,
      };
      const auto resolved = lowering_internal::ResolveIndexTraversal(scan, *catalog);
      ASSERT_TRUE(resolved.has_value()) << resolved.error().detail;
      EXPECT_TRUE(resolved->has_start_key);
      EXPECT_TRUE(resolved->has_end_key);
      EXPECT_TRUE(resolved->start.implicit_null);
      EXPECT_TRUE(resolved->end.implicit_null);
      EXPECT_EQ((index == IndexId{1}) != (direction == PhysicalScanDirection::Reverse),
                resolved->nulls_first);
    }
  }
}

TEST(PlanLowering, RejectsInvalidTwoPassNullIndexMetadata) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  PhysicalIndexScanNode scan{
      .index = IndexId{catalog->indexes().size()},
      .two_pass_null_order = true,
  };
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
  scan.index = IndexId{0};
  scan.equalities.resize(catalog->index(scan.index).terms.size());
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
  scan.equalities.clear();
  scan.range = PhysicalIndexRange{};
  EXPECT_FALSE(lowering_internal::ResolveIndexTraversal(scan, *catalog).has_value());
}

TEST(PlanLowering, RejectsInvalidCatalogIdentitiesDuringIndexTraversal) {
  const CatalogSnapshotPtr catalog = IndexedMutationCatalog();
  PhysicalIndexScanNode index{
      .table = TableId{catalog->tables().size()},
      .range =
          PhysicalIndexRange{
              .column = ColumnId{1},
              .upper = PhysicalRangeBound{},
          },
  };
  auto invalid_table = lowering_internal::ResolveIndexTraversal(index, *catalog);
  ASSERT_FALSE(invalid_table.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InternalInvariant, invalid_table.error().code);
  index.table = TableId{0};
  index.range->column = ColumnId{catalog->table(index.table).columns.size()};
  auto invalid_column = lowering_internal::ResolveIndexTraversal(index, *catalog);
  ASSERT_FALSE(invalid_column.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::InternalInvariant, invalid_column.error().code);
}

TEST(PlanLowering, LowersGroupedAggregateModifiers) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram distinct =
      LowerOrThrow("SELECT name,count(DISTINCT id) FROM items GROUP BY name", catalog);
  EXPECT_EQ(1U, distinct.relations().size());
  EXPECT_EQ(1U, std::ranges::count(InstructionKinds(distinct), InstructionKind::OpenRelation));

  const BytecodeProgram filtered =
      LowerOrThrow("SELECT name,count() FILTER (WHERE id>1) FROM items GROUP BY name", catalog);
  EXPECT_TRUE(filtered.relations().empty());
  EXPECT_TRUE(filtered.sorters().empty());
  EXPECT_EQ(1U, filtered.hash_groups().size());

  const BytecodeProgram ordered =
      LowerOrThrow("SELECT name,group_concat(id ORDER BY id) FROM items GROUP BY name", catalog);
  EXPECT_EQ(2U, ordered.sorters().size());
  EXPECT_EQ(2U, std::ranges::count(InstructionKinds(ordered), InstructionKind::OpenSorter));
}

TEST(ReadLowering, PreservesGlobalAggregateSkippingAndErrors) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;

  const BytecodeProgram zero =
      LowerOrThrow("SELECT sum(failing()) FROM items LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());

  const BytecodeProgram offset = LowerOrThrow(
      "SELECT failing(),count() FROM items LIMIT -1 OFFSET 1", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(offset, *pager_database, catalog->version().generation, custom.Vm()).empty());

  const BytecodeProgram immediate =
      LowerOrThrow("SELECT sum(failing()) FROM items", catalog, custom.Binder());
  Vm immediate_vm = TakeValue(Vm::Create(immediate, custom.Vm()));
  RequireStatus(immediate_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto immediate_error = immediate_vm.Step();
  ASSERT_FALSE(immediate_error.has_value());
  EXPECT_EQ(ErrorCode::Generic, immediate_error.error().code());

  const BytecodeProgram delayed =
      LowerOrThrow("SELECT group_concat(name) FROM items", catalog, custom.Binder());
  Vm delayed_vm = TakeValue(Vm::Create(delayed, custom.Vm(), VmLimits{.maximum_value_bytes = 5}));
  RequireStatus(delayed_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto delayed_error = delayed_vm.Step();
  ASSERT_FALSE(delayed_error.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, delayed_error.error().code());
}

TEST(ReadLowering, PreservesGlobalAggregateRepresentatives) {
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
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "alpha", SqlValue::Real(1.5));
  add_row(2, "beta", SqlValue::Real(3.0));
  add_row(3, "gamma", SqlValue{});

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());

  const BytecodeProgram ordinary = LowerOrThrow("SELECT id,count() FROM Items", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, ordinary_rows.size());
  EXPECT_EQ(1, ordinary_rows[0][0].integer_value());
  EXPECT_EQ(3, ordinary_rows[0][1].integer_value());

  const BytecodeProgram minimum_then_maximum =
      LowerOrThrow("SELECT id,min(Score),max(Score) FROM Items", catalog);
  const auto minimum_then_maximum_rows =
      ExecuteRows(minimum_then_maximum, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, minimum_then_maximum_rows.size());
  EXPECT_EQ(2, minimum_then_maximum_rows[0][0].integer_value());
  EXPECT_EQ(1.5, minimum_then_maximum_rows[0][1].real_value());
  EXPECT_EQ(3.0, minimum_then_maximum_rows[0][2].real_value());

  const BytecodeProgram maximum_then_minimum =
      LowerOrThrow("SELECT id,max(Score),min(Score) FROM Items", catalog);
  const auto maximum_then_minimum_rows =
      ExecuteRows(maximum_then_minimum, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, maximum_then_minimum_rows.size());
  EXPECT_EQ(1, maximum_then_minimum_rows[0][0].integer_value());
  EXPECT_EQ(3.0, maximum_then_minimum_rows[0][1].real_value());
  EXPECT_EQ(1.5, maximum_then_minimum_rows[0][2].real_value());

  const BytecodeProgram all_null =
      LowerOrThrow("SELECT id,min(Score) FROM Items WHERE Score IS NULL", catalog);
  const auto all_null_rows = ExecuteRows(all_null, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, all_null_rows.size());
  EXPECT_EQ(3, all_null_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, all_null_rows[0][1].type());

  const BytecodeProgram empty = LowerOrThrow("SELECT id,count() FROM Items WHERE 0", catalog);
  const auto empty_rows = ExecuteRows(empty, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, empty_rows.size());
  EXPECT_EQ(SqlValueType::Null, empty_rows[0][0].type());
  EXPECT_EQ(0, empty_rows[0][1].integer_value());

  const BytecodeProgram representative_having =
      LowerOrThrow("SELECT count() FROM Items HAVING id=1", catalog);
  EXPECT_EQ(
      1U,
      ExecuteRows(representative_having, *pager_database, catalog->version().generation).size());

  RequireStatus(pager->EndRead());
  NativeVfs indexed_vfs;
  pager_database = TakeValue(BtreeDatabase::Open(indexed_vfs, IndexFixturePath().string()));
  pager = &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr indexed =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const BytecodeProgram indexed_covering = LowerOrThrow("SELECT id,min(score) FROM items", indexed);
  EXPECT_TRUE(
      std::ranges::any_of(indexed_covering.instructions(), [](const Instruction& instruction) {
        const auto* step = std::get_if<StepAggregateInstruction>(&instruction);
        return step != nullptr && step->effect_output.has_value();
      }));
  const auto indexed_covering_rows =
      ExecuteRows(indexed_covering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, indexed_covering_rows.size());
  EXPECT_EQ(4096, indexed_covering_rows[0][0].integer_value());
  EXPECT_EQ(0, indexed_covering_rows[0][1].integer_value());

  const BytecodeProgram indexed_noncovering =
      LowerOrThrow("SELECT payload,min(score) FROM items", indexed);
  const auto indexed_noncovering_rows =
      ExecuteRows(indexed_noncovering, *pager_database, indexed->version().generation);
  ASSERT_EQ(1U, indexed_noncovering_rows.size());
  EXPECT_FALSE(BlobBytes(indexed_noncovering_rows[0][0]).empty());
  EXPECT_EQ(0, indexed_noncovering_rows[0][1].integer_value());
}

TEST(ReadLowering, ExecutesAggregateFiltersDistinctAndLocalOrdering) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 109}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram program = LowerOrThrow(
      "SELECT count(DISTINCT score) FILTER (WHERE id>1),"
      "group_concat(name ORDER BY id DESC),"
      "group_concat(DISTINCT category ORDER BY category) "
      "FROM items",
      catalog);
  const auto rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &memory);

  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(3U, rows[0].size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("gamma,beta,alpha", TextBytes(rows[0][1]));
  EXPECT_EQ("one,two", TextBytes(rows[0][2]));
}

TEST(ReadLowering, PreservesAggregateModifierEvaluationSchedules) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 111}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_trace.clear();
  const BytecodeProgram filtered = LowerOrThrow(
      "SELECT group_concat(trace_argument(name) ORDER BY trace_key(id)) "
      "FILTER (WHERE trace_filter(id>1)) FROM items",
      catalog, custom.Binder());
  const auto filtered_rows =
      ExecuteRows(filtered, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ("beta,gamma", TextBytes(filtered_rows[0][0]));
  EXPECT_EQ((std::vector<std::string>{
                "filter",
                "filter",
                "key",
                "argument",
                "filter",
                "key",
                "argument",
            }),
            callback_trace);

  callback_trace.clear();
  const BytecodeProgram minimum =
      LowerOrThrow("SELECT min(trace_argument(score) ORDER BY trace_key(id)) FROM items", catalog,
                   custom.Binder());
  const auto minimum_rows =
      ExecuteRows(minimum, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, minimum_rows.size());
  EXPECT_EQ(1.5, minimum_rows[0][0].real_value());
  EXPECT_EQ((std::vector<std::string>{"argument", "argument", "argument"}), callback_trace);

  callback_count = 0;
  const BytecodeProgram reused =
      LowerOrThrow("SELECT group_concat(volatile_counter() ORDER BY volatile_counter()) FROM items",
                   catalog, custom.Binder());
  const auto reused_rows =
      ExecuteRows(reused, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, reused_rows.size());
  EXPECT_EQ("1,2,3", TextBytes(reused_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram separator = LowerOrThrow(
      "SELECT group_concat(name,'-' ORDER BY id DESC),"
      "string_agg(name,'/' ORDER BY id DESC),"
      "count(name ORDER BY id DESC),"
      "sum(id ORDER BY name DESC),"
      "total(id ORDER BY name DESC),"
      "avg(id ORDER BY name DESC) "
      "FROM items",
      catalog);
  const auto separator_rows = ExecuteRows(separator, *pager_database, catalog->version().generation,
                                          VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, separator_rows.size());
  EXPECT_EQ("gamma-beta-alpha", TextBytes(separator_rows[0][0]));
  EXPECT_EQ("gamma/beta/alpha", TextBytes(separator_rows[0][1]));
  EXPECT_EQ(3, separator_rows[0][2].integer_value());
  EXPECT_EQ(6, separator_rows[0][3].integer_value());
  EXPECT_EQ(6.0, separator_rows[0][4].real_value());
  EXPECT_EQ(2.0, separator_rows[0][5].real_value());

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT group_concat(failing() ORDER BY failing()) "
      "FILTER (WHERE failing()) FROM items LIMIT 0",
      catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm(), &memory)
          .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram numeric_distinct = LowerOrThrow(
      "SELECT count(DISTINCT numeric_representative()) FROM items", catalog, custom.Binder());
  const auto numeric_distinct_rows = ExecuteRows(
      numeric_distinct, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, numeric_distinct_rows.size());
  EXPECT_EQ(1, numeric_distinct_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);
}

TEST(ReadLowering, PreservesAggregateDistinctOrderedRepresentatives) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "A", 30);
  add_row(2, "a", 10);
  add_row(3, "B", 20);
  add_row(4, "b", 40);

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram unique = LowerOrThrow(
      "SELECT group_concat(DISTINCT Name COLLATE NOCASE "
      "ORDER BY Name COLLATE NOCASE) FROM Items",
      catalog);
  const auto unique_rows = ExecuteRows(unique, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, unique_rows.size());
  EXPECT_EQ("a,b", TextBytes(unique_rows[0][0]));

  const BytecodeProgram ordinary = LowerOrThrow(
      "SELECT group_concat(DISTINCT Name COLLATE NOCASE ORDER BY Score) FROM Items", catalog);
  const auto ordinary_rows = ExecuteRows(ordinary, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, ordinary_rows.size());
  EXPECT_EQ("B,A", TextBytes(ordinary_rows[0][0]));

  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT id<=3,group_concat(DISTINCT Name COLLATE NOCASE ORDER BY Score) "
      "FROM Items GROUP BY id<=3 ORDER BY 1",
      catalog);
  const auto grouped_rows = ExecuteRows(grouped, *pager_database, catalog->version().generation,
                                        VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, grouped_rows.size());
  EXPECT_EQ(0, grouped_rows[0][0].integer_value());
  EXPECT_EQ("b", TextBytes(grouped_rows[0][1]));
  EXPECT_EQ(1, grouped_rows[1][0].integer_value());
  EXPECT_EQ("B,A", TextBytes(grouped_rows[1][1]));
}

TEST(ReadLowering, PreservesFilteredAndDistinctMinMaxRepresentativeGates) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const BytecodeProgram insert =
      LowerMutationOrThrow("INSERT INTO Items(id,Name,Score) VALUES(?1,?2,?3)", catalog);
  const auto add_row = [&](std::int64_t id, std::string name, std::int64_t score) {
    const std::array parameters{
        SqlValue::Integer(id),
        SqlValue::Text(std::move(name)),
        SqlValue::Integer(score),
    };
    ASSERT_TRUE(ExecuteMutationProgram(insert, vfs, parameters).has_value());
  };
  add_row(1, "replace", 2);
  add_row(2, "replace", 1);
  add_row(3, "replace", 1);
  add_row(4, "keep", 1);
  add_row(5, "keep", 2);
  add_row(6, "keep", 2);
  add_row(7, "filtered", 2);
  add_row(8, "filtered", 1);

  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));

  const BytecodeProgram stale_replace =
      LowerOrThrow("SELECT id,min(DISTINCT Score) FROM Items WHERE id<=3", catalog);
  const auto stale_replace_rows =
      ExecuteRows(stale_replace, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, stale_replace_rows.size());
  EXPECT_EQ(3, stale_replace_rows[0][0].integer_value());
  EXPECT_EQ(1.0, stale_replace_rows[0][1].real_value());

  const BytecodeProgram stale_keep =
      LowerOrThrow("SELECT id,min(DISTINCT Score) FROM Items WHERE id>=4 AND id<=6", catalog);
  const auto stale_keep_rows = ExecuteRows(
      stale_keep, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, stale_keep_rows.size());
  EXPECT_EQ(4, stale_keep_rows[0][0].integer_value());
  EXPECT_EQ(1.0, stale_keep_rows[0][1].real_value());

  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT Name,id,min(DISTINCT Score) FROM Items WHERE id<=6 GROUP BY Name ORDER BY Name",
      catalog);
  const auto grouped_rows = ExecuteRows(grouped, *pager_database, catalog->version().generation,
                                        VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, grouped_rows.size());
  EXPECT_EQ("keep", TextBytes(grouped_rows[0][0]));
  EXPECT_EQ(4, grouped_rows[0][1].integer_value());
  EXPECT_EQ("replace", TextBytes(grouped_rows[1][0]));
  EXPECT_EQ(3, grouped_rows[1][1].integer_value());

  const BytecodeProgram filtered =
      LowerOrThrow("SELECT id,min(Score) FILTER (WHERE id=3) FROM Items WHERE id<=3", catalog);
  const auto filtered_rows = ExecuteRows(filtered, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, filtered_rows.size());
  EXPECT_EQ(3, filtered_rows[0][0].integer_value());

  const BytecodeProgram rejected =
      LowerOrThrow("SELECT id,min(Score) FILTER (WHERE 0) FROM Items WHERE id<=3", catalog);
  const auto rejected_rows = ExecuteRows(rejected, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, rejected_rows.size());
  EXPECT_EQ(1, rejected_rows[0][0].integer_value());
  EXPECT_EQ(SqlValueType::Null, rejected_rows[0][1].type());

  const BytecodeProgram global_final_skip = LowerOrThrow(
      "SELECT id,min(Score),max(id) FILTER (WHERE 0) "
      "FROM Items WHERE Name='filtered'",
      catalog);
  const auto global_final_skip_rows =
      ExecuteRows(global_final_skip, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, global_final_skip_rows.size());
  EXPECT_EQ(8, global_final_skip_rows[0][0].integer_value());

  const BytecodeProgram grouped_final_skip = LowerOrThrow(
      "SELECT Name,id,min(Score),max(id) FILTER (WHERE 0) "
      "FROM Items WHERE Name='filtered' GROUP BY Name",
      catalog);
  const auto grouped_final_skip_rows =
      ExecuteRows(grouped_final_skip, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, grouped_final_skip_rows.size());
  EXPECT_EQ(7, grouped_final_skip_rows[0][1].integer_value());
}

TEST(ReadLowering, SharesTemporaryStorageAcrossAggregateModifiers) {
  constexpr ByteCount kModifierSpillThreshold{64U * 1024U};
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 139}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const TemporaryStorageFactory file = TakeValue(
      TemporaryStorageFactory::Create(vfs, *pager,
                                      TemporaryStorageOptions{
                                          .mode = TemporaryStoreMode::File,
                                          .sorter_memory_threshold = kModifierSpillThreshold,
                                      }));
  const BytecodeProgram program = LowerOrThrow(
      "SELECT flag+0,"
      "count(DISTINCT category),"
      "group_concat(category ORDER BY score DESC),"
      "group_concat(DISTINCT category ORDER BY category DESC) "
      "FROM items GROUP BY flag+0 ORDER BY 1",
      catalog);

  const auto memory_rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  const auto file_rows = ExecuteRows(program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(memory_rows.size(), file_rows.size());
  ASSERT_EQ(2U, memory_rows.size());
  for (std::size_t row = 0; row < memory_rows.size(); ++row) {
    ASSERT_EQ(4U, memory_rows[row].size());
    ASSERT_EQ(4U, file_rows[row].size());
    EXPECT_EQ(memory_rows[row][0].integer_value(), file_rows[row][0].integer_value());
    EXPECT_EQ(memory_rows[row][1].integer_value(), file_rows[row][1].integer_value());
    EXPECT_EQ(TextBytes(memory_rows[row][2]), TextBytes(file_rows[row][2]));
    EXPECT_EQ(TextBytes(memory_rows[row][3]), TextBytes(file_rows[row][3]));
  }
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesCompletedGroups) {
  const auto rows = Execute("SELECT DISTINCT count() FROM items GROUP BY id");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, StreamsGlobalCompoundArms) {
  const auto rows = Execute("SELECT count() FROM items UNION ALL SELECT sum(id) FROM items");
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(6, rows[1][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, DeduplicatesGlobalUnionRows) {
  const auto rows = Execute("SELECT count() FROM items UNION SELECT count() FROM items");
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersMixedCompoundArms) {
  const auto rows = Execute(
      "SELECT count() FROM items UNION ALL SELECT id FROM items ORDER BY 1 LIMIT 3 OFFSET 1");
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(2, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());
}

TEST_F(ReadLoweringAggregateIntegration, OrdersCompoundsThroughExpressionAliases) {
  const auto rows = Execute("SELECT 7 AS true,7+0 UNION ALL SELECT true+0,9 ORDER BY true+0");
  ASSERT_EQ(2U, rows.size());
  ASSERT_EQ(2U, rows[0].size());
  ASSERT_EQ(2U, rows[1].size());
  EXPECT_EQ(7, rows[0][0].integer_value());
  EXPECT_EQ(7, rows[0][1].integer_value());
  EXPECT_EQ(1, rows[1][0].integer_value());
  EXPECT_EQ(9, rows[1][1].integer_value());

  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"SELECT 7 AS false,7+0 UNION ALL SELECT false+0,9 ORDER BY false+0", {{7, 7}, {0, 9}}},
      Case{R"(SELECT 7 AS x,7+0 UNION ALL SELECT 2,9 ORDER BY "X"+0)", {{7, 7}, {2, 9}}},
      Case{"SELECT 7 AS x,3 AS x,7+1 UNION ALL SELECT 2,9,1 ORDER BY x+1", {{2, 9, 1}, {7, 3, 8}}},
      Case{"SELECT id AS x,id+1 FROM items UNION ALL SELECT 9,10 ORDER BY x+1",
           {{1, 2}, {2, 3}, {3, 4}, {9, 10}}},
      Case{"SELECT sum(id) AS x,sum(id)+1 FROM items UNION ALL SELECT 0,1 ORDER BY x+1",
           {{0, 1}, {6, 7}}},
      Case{"SELECT (SELECT 7) AS x,(SELECT 7)+0 "
           "UNION ALL SELECT 1 AS x,1+0 ORDER BY x+0",
           {{1, 1}, {7, 7}}},
      Case{"SELECT (SELECT 7) IN () AS x,((SELECT 7) IN ())+0 "
           "UNION ALL SELECT 2,9 ORDER BY x+0",
           {{0, 0}, {2, 9}}},
      Case{"SELECT a.id+b.id AS x,a.id+b.id+1 FROM items a JOIN items b ON b.id=a.id "
           "UNION ALL SELECT 0,1 ORDER BY x+1",
           {{0, 1}, {2, 3}, {4, 5}, {6, 7}}},
      Case{"SELECT EXISTS(SELECT o.id AS x,o.id+1 UNION ALL SELECT 0,1 ORDER BY x+1) "
           "FROM items o",
           {{1}, {1}, {1}}},
      Case{R"(SELECT 7 AS x WHERE EXISTS(SELECT "x" AS y,"x"+0 )"
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
           {{7}}},
      Case{"SELECT EXISTS(SELECT o.id AS x,sum(o.id)+0 "
           "UNION ALL SELECT 0,1 ORDER BY sum(x)+0) FROM items o",
           {{1}}},
      Case{"SELECT sum(id) AS x FROM items HAVING EXISTS(SELECT x AS y,x+0 "
           "UNION ALL SELECT 0,1 ORDER BY y+0)",
           {{6}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, OrdersByNativeEagerComparisonSources) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"VALUES(7,30),(8,20) UNION ALL SELECT 2,40 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column2,1",
           {{8, 20}, {7, 30}, {2, 40}}},
      Case{"VALUES(7,30),(8,20),(9,10) UNION ALL SELECT 2,40 "
           "ORDER BY \"*\".\"3-row values clause\".CoLuMn2",
           {{9, 10}, {8, 20}, {7, 30}, {2, 40}}},
      Case{"VALUES(7),(8) UNION ALL SELECT 9 "
           "ORDER BY (\"2-ROW VALUES CLAUSE\".column1) COLLATE NOCASE DESC",
           {{9}, {8}, {7}}},
      Case{"VALUES(7,30),(8,20),(9 IS 9,10),(10,40),(11 IS 11,50),(12,60) "
           "UNION ALL SELECT 2,70 ORDER BY \"2-ROW VALUES CLAUSE\".column2",
           {{1, 10}, {8, 20}, {7, 30}, {10, 40}, {1, 50}, {12, 60}, {2, 70}}},
      Case{"SELECT (VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM items o WHERE v",
           {{1}, {1}, {1}}},
      Case{"SELECT EXISTS(VALUES(o.id),(8 IS 8),(9) UNION ALL SELECT 2 "
           "ORDER BY \"2-ROW VALUES CLAUSE\".column1) AS v FROM items o WHERE v",
           {{1}, {1}, {1}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
  const auto collated = Execute(
      "VALUES('b' COLLATE NOCASE),('A') UNION ALL SELECT 'x' "
      "ORDER BY \"2-ROW VALUES CLAUSE\".column1");
  ASSERT_EQ(3U, collated.size());
  EXPECT_EQ("A", TextBytes(collated[0][0]));
  EXPECT_EQ("b", TextBytes(collated[1][0]));
  EXPECT_EQ("x", TextBytes(collated[2][0]));
}

TEST_F(ReadLoweringAggregateIntegration, OrdersInterleavedCompoundKeysInSqlOrder) {
  struct Case {
    std::string_view sql;
    std::vector<std::vector<std::int64_t>> expected;
  };
  const std::array cases{
      Case{"SELECT 1 AS x,9 UNION ALL SELECT 2,8 AS y ORDER BY y,x", {{2, 8}, {1, 9}}},
      Case{"SELECT 7 AS x,3 AS y UNION ALL SELECT 2,9 ORDER BY y,x,y", {{7, 3}, {2, 9}}},
      Case{"SELECT 2 AS x,7 UNION ALL SELECT 1,7 AS y ORDER BY y,x", {{1, 7}, {2, 7}}},
      Case{"SELECT 1,9 UNION ALL SELECT 2,8 AS y UNION ALL SELECT 3 AS x,7 ORDER BY x,y",
           {{1, 9}, {2, 8}, {3, 7}}},
      Case{"VALUES(7,3),(8 IS 8,4),(9,5) UNION ALL SELECT 2,9 AS y ORDER BY y,column1,y",
           {{7, 3}, {1, 4}, {9, 5}, {2, 9}}},
      Case{"SELECT (SELECT 7) AS x,7+0 UNION ALL SELECT 8 AS x,8+0 ORDER BY x+0,1 DESC",
           {{7, 7}, {8, 8}}},
      Case{"SELECT sum((SELECT id)) AS x,sum((SELECT id))+1 FROM items "
           "UNION ALL SELECT 0,1 AS y ORDER BY y,x",
           {{0, 1}, {6, 7}}},
      Case{"SELECT EXISTS(SELECT 1,2 UNION ALL SELECT 3,4 "
           "ORDER BY 1 COLLATE missing_a,2 COLLATE missing_b)",
           {{1}}},
      Case{"SELECT 2 AS x,7 UNION SELECT 1,7 AS y ORDER BY y COLLATE BINARY,x", {{1, 7}, {2, 7}}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto actual = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), actual.size());
    for (std::size_t row = 0; row < actual.size(); ++row) {
      ASSERT_EQ(test.expected[row].size(), actual[row].size());
      for (std::size_t column = 0; column < actual[row].size(); ++column) {
        ASSERT_EQ(SqlValueType::Integer, actual[row][column].type());
        EXPECT_EQ(test.expected[row][column], actual[row][column].integer_value());
      }
    }
  }
}
}  // namespace
}  // namespace modern_sqlite
