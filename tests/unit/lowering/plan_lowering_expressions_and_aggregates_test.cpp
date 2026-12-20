#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(ReadLowering, PreservesMixedValueAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view function : {"iif", "abs"}) {
    SCOPED_TRACE(function);
    std::string sql = "SELECT ";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += std::string{function} + '(';
    }
    sql += "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += function == "iif" ? ",1,0)" : ")";
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedComparisonTruthAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {"=0)", " IS TRUE)"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(400U, '(') + "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedMembershipAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {" IN (?2,?3))", " IN (0,1,2))"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(400U, '(') + "?1";
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 400U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST(ReadLowering, PreservesMixedLogicalSelectionAndArithmeticDepthOnTheDefaultStack) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  for (const std::string_view suffix : {" AND ?2)", " OR ?2)"}) {
    SCOPED_TRACE(suffix);
    std::string sql = "SELECT " + std::string(480U, '(') + "?1";
    for (std::size_t depth = 0; depth < 480U; ++depth) {
      sql += "+0";
    }
    for (std::size_t depth = 0; depth < 480U; ++depth) {
      sql += suffix;
    }
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    EXPECT_FALSE(program.instructions().empty());
  }
}

TEST_F(ReadLoweringAggregateIntegration, OmitsUnrequestedDistinctAccumulators) {
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT (SELECT group_concat(DISTINCT Name,',') FROM Items))",
           "SELECT EXISTS(SELECT (SELECT 1 "
           "LIMIT (SELECT group_concat(DISTINCT Name,',') FROM Items)))",
       }) {
    SCOPED_TRACE(sql);
    const auto program = LowerOrThrow(sql, catalog());
    EXPECT_FALSE(std::ranges::any_of(program.instructions(), [](const Instruction& instruction) {
      return std::holds_alternative<OpenAggregateInstruction>(instruction);
    }));
    const auto rows = Execute(program);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows.front().size());
    ExpectInteger(rows.front().front(), 1);
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesValuesAggregatesInTheirOuterOwner) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::vector<std::int64_t> expected;
    std::size_t callbacks;
  };
  const std::array cases{
      Case{"SELECT (VALUES(8),(sum(id))) FROM items", {8}, 0},
      Case{"SELECT (VALUES(sum(id))) FROM items", {6}, 0},
      Case{"SELECT (VALUES(sum(deterministic_trace(id))),(8)) FROM items", {6}, 3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items", {8}, 3},
      Case{"SELECT EXISTS(VALUES(8),(sum(deterministic_trace(id)))) FROM items", {1}, 3},
      Case{"SELECT 1 OR (VALUES(8),(sum(deterministic_trace(id)))) FROM items", {1}, 3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items WHERE 0", {8}, 0},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) FROM items "
           "GROUP BY id%2 ORDER BY id%2",
           {8, 8},
           3},
      Case{"SELECT (VALUES(8),(9),(sum(deterministic_trace(id)))) FROM items", {8}, 3},
      Case{"SELECT (VALUES(id),(8),(9),(sum(deterministic_trace(id)))) FROM items", {2}, 3},
      Case{"SELECT (VALUES(8),(sum(id)) UNION ALL SELECT 9) FROM items", {8}, 0},
      Case{
          "SELECT (VALUES(8),(sum(1) FILTER(WHERE deterministic_trace(id)>1))) FROM items", {8}, 3},
      Case{"SELECT (VALUES(8),(group_concat(1 ORDER BY deterministic_trace(id)))) FROM items",
           {8},
           3},
      Case{"SELECT (VALUES(8),(sum(deterministic_trace(id)))) AS v FROM items ORDER BY v", {8}, 3},
      Case{"SELECT (VALUES(8),(sum((SELECT deterministic_trace(id))))) AS v "
           "FROM items ORDER BY v",
           {8},
           6},
      Case{"SELECT (VALUES(8),(sum((SELECT deterministic_trace(id))))) AS v "
           "FROM items HAVING v",
           {8},
           6},
      Case{"SELECT (SELECT (VALUES(8),(sum(i.id))) FROM items i WHERE i.id<=2) FROM items o",
           {8, 8, 8},
           0},
      Case{"SELECT (SELECT (VALUES(8),(sum(o.id)))) FROM items o", {8}, 0},
      Case{"SELECT (VALUES(8),(sum(o.id+i.id))) FROM items o,items i", {8}, 0},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    const auto rows = Execute(program, environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
    EXPECT_EQ(test.callbacks, callback_count);
  }

  const auto missing_collation =
      LowerOrThrow("SELECT (VALUES(8),(min(id COLLATE missing))) FROM items", catalog());
  const auto rejected = Vm::Create(missing_collation, VmEnvironment::Core());
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Generic, rejected.error().code());
  EXPECT_NE(std::string::npos,
            rejected.error().ToString().find("required collation is not registered"));
}

TEST_F(ReadLoweringAggregateIntegration, GeneratesOnlyTheFirstOrdinaryValuesRow) {
  struct Case {
    std::string_view sql;
    std::array<std::int64_t, 3> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(8),(id+0x10000000000000000)) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),(id+0x10000000000000000)) AS v FROM items WHERE v", {8, 8, 8}},
      Case{"SELECT (VALUES(8),(max(id,0x10000000000000000))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),((SELECT 0x10000000000000000))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(8),((SELECT id,name))) FROM items", {8, 8, 8}},
      Case{"SELECT (VALUES(id),(0x10000000000000000)) FROM items", {2, 1, 3}},
      Case{"SELECT (VALUES(id),(0x10000000000000000 IS 0x10000000000000000)) FROM items",
           {2, 1, 3}},
      Case{"SELECT EXISTS(VALUES(8),(id+0x10000000000000000)) FROM items", {1, 1, 1}},
      Case{"SELECT 1 OR (VALUES(8),(id+0x10000000000000000)) FROM items", {1, 1, 1}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesFallbackValuesInvocationAndGenerationOwners) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t callbacks;
    std::size_t generated_calls;
    std::vector<std::int64_t> expected;
  };
  const std::array cases{
      Case{"SELECT (VALUES(volatile_counter()),(id)) FROM items", 3, 1, {1, 2, 3}},
      Case{"SELECT (VALUES(volatile_counter()),(id)) AS v FROM items WHERE v", 6, 2, {2, 4, 6}},
      Case{"SELECT (VALUES(8),(deterministic_trace(id))) FROM items", 0, 0, {8, 8, 8}},
      Case{"SELECT (VALUES(8),(deterministic_trace(id)) UNION ALL SELECT 9) FROM items",
           0,
           1,
           {8, 8, 8}},
      Case{"SELECT (VALUES(8),(9),(deterministic_trace(id))) FROM items", 0, 1, {8, 8, 8}},
      Case{"SELECT EXISTS(VALUES(volatile_counter()),(id)) FROM items", 0, 0, {1, 1, 1}},
      Case{"VALUES(volatile_counter()),(2 IS 2)", 1, 1, {1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) FROM items", 1, 1, {7, 7, 7}},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(test.generated_calls,
              std::ranges::count_if(program.instructions(), [](const Instruction& instruction) {
                return std::holds_alternative<CallScalarInstruction>(instruction) ||
                       std::holds_alternative<CallColumnScalarInstruction>(instruction);
              }));
    const auto rows = Execute(program, environment.Vm());
    ASSERT_EQ(test.expected.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.expected[index]);
    }
    EXPECT_EQ(test.callbacks, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, AllocatesScalarArgumentsOnlyForGeneratedCalls) {
  const CustomEnvironment environment;
  for (const std::string_view sql : {
           "SELECT EXISTS(SELECT deterministic_trace(7)) FROM items",
           "SELECT EXISTS(SELECT fail_after_one(7)) FROM items",
           "SELECT EXISTS(SELECT deterministic_trace(?1)) FROM items",
       }) {
    SCOPED_TRACE(sql);
    const PhysicalPlan plan = OptimizeOrThrow(sql, catalog(), environment.Binder());
    ProgramLimits limits;
    limits.maximum_registers = 8;
    const auto lowered = LowerPlan(plan, limits);
    ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
    const auto rows = Execute(*lowered, environment.Vm());
    ASSERT_EQ(3U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row.front(), 1);
    }
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsConstantScalarArgumentsPerGenerationSite) {
  const BytecodeProgram program =
      LowerOrThrow("SELECT max(id,7) AS v FROM items WHERE v", catalog());
  std::vector<CallScalarInstruction> calls;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* call = std::get_if<CallScalarInstruction>(&instruction);
        call != nullptr && program.symbol(call->function) == "max") {
      calls.push_back(*call);
    }
  }
  ASSERT_EQ(2U, calls.size());
  ASSERT_EQ(2U, calls[0].argument_count);
  ASSERT_EQ(2U, calls[1].argument_count);
  const auto first_end =
      static_cast<std::uint64_t>(calls[0].first_argument.value()) + calls[0].argument_count;
  const auto second_end =
      static_cast<std::uint64_t>(calls[1].first_argument.value()) + calls[1].argument_count;
  EXPECT_TRUE(first_end <= calls[1].first_argument.value() ||
              second_end <= calls[0].first_argument.value())
      << "generated retained argument ranges overlap";
  const auto rows = Execute(program);
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row.front(), 7);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsScalarArgumentValuesBeyondTheNativeMaskWidth) {
  for (const std::size_t dynamic_arguments : {31U, 32U, 64U}) {
    SCOPED_TRACE(dynamic_arguments);
    std::string arguments = "id";
    for (std::size_t index = 1; index < dynamic_arguments; ++index) {
      arguments += ",id";
    }
    const BytecodeProgram program = LowerOrThrow(
        "SELECT max(" + arguments + ",111) AS x,max(" + arguments + ",222) FROM items WHERE x",
        catalog());
    std::size_t calls = 0;
    std::uint64_t previous_end = 0;
    for (const Instruction& instruction : program.instructions()) {
      if (const auto* call = std::get_if<CallScalarInstruction>(&instruction);
          call != nullptr && program.symbol(call->function) == "max") {
        EXPECT_EQ(dynamic_arguments + 1U, call->argument_count);
        EXPECT_GE(call->first_argument.value(), previous_end);
        previous_end =
            static_cast<std::uint64_t>(call->first_argument.value()) + call->argument_count;
        ++calls;
      }
    }
    EXPECT_EQ(3U, calls);
    const auto rows = Execute(program);
    ASSERT_EQ(3U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(2U, row.size());
      ExpectInteger(row[0], 111);
      ExpectInteger(row[1], 222);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, ChecksGeneratedScalarRangesAtTheirExactLimit) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t registers;
    std::vector<std::int64_t> rows;
    std::size_t calls;
    bool core_registry = false;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(id) FROM items", 4, {2, 1, 3}, 3},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0", 6, {}, 0},
      Case{"SELECT iif(id>0,1,deterministic_trace(7)) FROM items", 10, {1, 1, 1}, 0},
      Case{"SELECT volatile_counter() FROM items", 2, {1, 2, 3}, 3},
      Case{"SELECT max(id,7) AS v FROM items WHERE v", 9, {7, 7, 7}, 0, true},
      Case{"SELECT max(id,?1) AS v FROM items WHERE v", 9, {}, 0, true},
      Case{"SELECT max(id,coalesce(7,8)) AS v FROM items WHERE v", 13, {7, 7, 7}, 0, true},
      Case{"SELECT max(id,id) AS v FROM items WHERE v", 7, {2, 1, 3}, 0, true},
  };
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto binding = test.core_registry ? BindEnvironment::Core() : environment.Binder();
    const auto runtime = test.core_registry ? VmEnvironment::Core() : environment.Vm();
    const PhysicalPlan plan = OptimizeOrThrow(test.sql, catalog(), binding);
    ProgramLimits limits;
    limits.maximum_registers = test.registers;
    const auto lowered = LowerPlan(plan, limits);
    ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
    const auto rows = Execute(*lowered, runtime);
    ASSERT_EQ(test.rows.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.rows[index]);
    }
    EXPECT_EQ(test.calls, callback_count);
    --limits.maximum_registers;
    const auto rejected = LowerPlan(plan, limits);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, rejected.error().code);
    const auto* cause = rejected.error().program_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, cause->code);
    ++limits.maximum_registers;
    EXPECT_TRUE(LowerPlan(plan, limits).has_value());
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, RetainsGeneratedBodiesBehindFalseInputGuards) {
  const CustomEnvironment environment;
  for (const std::string_view sql : {
           "SELECT deterministic_trace(7)+id FROM items WHERE 0",
           "SELECT deterministic_trace(7)+id FROM items WHERE NULL",
           "SELECT deterministic_trace(7) WHERE 0",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const BytecodeProgram program = LowerOrThrow(sql, catalog(), environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(1, std::ranges::count_if(program.instructions(), [&](const Instruction& instruction) {
                const auto* call = std::get_if<CallScalarInstruction>(&instruction);
                return call != nullptr && program.symbol(call->function) == "deterministic_trace";
              }));
    EXPECT_TRUE(Execute(sql, environment.Binder(), environment.Vm()).empty());
    EXPECT_EQ(0U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesConstantScalarOncePerReachedGenerationSite) {
  const CustomEnvironment environment;
  constexpr std::string_view sql = "SELECT deterministic_trace(7) FROM items";
  callback_count = 0;
  static_cast<void>(LowerOrThrow(sql, catalog(), environment.Binder()));
  EXPECT_EQ(0U, callback_count);
  const auto rows = Execute(sql, environment.Binder(), environment.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, SharesOriginalValuesOnceSitesAcrossAliasConsumers) {
  const CustomEnvironment environment;
  constexpr std::string_view sql =
      "SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items WHERE v";
  callback_count = 0;
  static_cast<void>(LowerOrThrow(sql, catalog(), environment.Binder()));
  EXPECT_EQ(0U, callback_count);
  const auto rows = Execute(sql, environment.Binder(), environment.Vm());
  ASSERT_EQ(3U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, PreservesOriginalValuesSitesAndCallerBoundaries) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::vector<std::int64_t> rows;
  };
  const std::array cases{
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) AS v FROM items WHERE v",
           1,
           {7, 7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) AS v FROM items "
           "WHERE v IN (7,8)",
           1,
           {7, 7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) IN (7,8) AS v "
           "FROM items WHERE v",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id))+"
           "(VALUES(deterministic_trace(7)),(8),(items.id)) FROM items",
           2,
           {14, 14, 14}},
      Case{"SELECT (VALUES(deterministic_trace(7)+deterministic_trace(7)),(8)) AS v "
           "FROM items WHERE v",
           2,
           {14, 14, 14}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8) UNION ALL SELECT items.id ORDER BY 1) "
           "AS v FROM items WHERE v",
           1,
           {2, 1, 3}},
      Case{"SELECT (VALUES(0),(deterministic_trace(7)) UNION ALL SELECT items.id ORDER BY 1) "
           "AS v FROM items WHERE v IS NOT NULL",
           1,
           {0, 0, 0}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(9 IS 9),(deterministic_trace(10)) "
           "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
           2,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items "
           "WHERE v GROUP BY id%2",
           1,
           {7, 7}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(items.id)) AS v FROM items "
           "WHERE v IN (7,8)",
           4,
           {7, 7, 7}},
      Case{"SELECT (VALUES(volatile_counter()),(8),(items.id)) AS v FROM items WHERE v",
           6,
           {2, 4, 6}},
      Case{"SELECT (VALUES(deterministic_trace(items.id)),(8)) AS v FROM items WHERE v",
           6,
           {2, 1, 3}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8)) AS v FROM items WHERE v LIMIT 0", 0, {}},
      Case{"SELECT 0 AND (VALUES(deterministic_trace(7)),(8))", 0, {0}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows.size(), rows.size());
    for (std::size_t index = 0; index < rows.size(); ++index) {
      ASSERT_EQ(1U, rows[index].size());
      ExpectInteger(rows[index][0], test.rows[index]);
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST(PlanLowering, SharesOriginalValuesMembershipProductsInBothTemporaryModes) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const CustomEnvironment environment;
  const auto program = LowerOrThrow(
      "SELECT (VALUES(deterministic_trace(?1 IN (7,8,9))),(8) "
      "UNION ALL SELECT items.id ORDER BY 1) AS v FROM items WHERE v",
      catalog, environment.Binder());
  for (const auto mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto temporary = TakeValue(
        TemporaryStorageFactory::Create(vfs, pager, TemporaryStorageOptions{.mode = mode}));
    for (const std::int64_t value : {7, 8}) {
      callback_count = 0;
      const std::array parameters{SqlValue::Integer(value)};
      const auto rows = ExecuteRows(program, *database, catalog->version().generation,
                                    environment.Vm(), &temporary, parameters);
      ASSERT_EQ(3U, rows.size());
      for (const auto& row : rows) {
        ASSERT_EQ(1U, row.size());
        ExpectInteger(row[0], 1);
      }
      EXPECT_EQ(1U, callback_count);
    }
  }
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, RecomputesOriginalValuesProductsAfterInstructionBudgetFailure) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const CustomEnvironment environment;
  const auto program = LowerOrThrow(
      "SELECT (VALUES(iif(?1,deterministic_trace(?2 IN (1,2,3,4,5,6,7,8,9,10)),"
      "deterministic_trace(?2))),(8)) AS v FROM items WHERE v IS NOT NULL",
      catalog, environment.Binder());
  const auto attach = [&](Vm& vm, bool long_branch, std::int64_t value) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(long_branch ? 1 : 0)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(value)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation, temporary}));
  };
  Vm ordinary = TakeValue(Vm::Create(program, environment.Vm()));
  attach(ordinary, false, 7);
  ASSERT_EQ(VmStep::Row, TakeValue(ordinary.Step()));
  const auto short_step = ordinary.executed_instruction_count();
  RequireStatus(ordinary.Reset());
  Vm limited = TakeValue(
      Vm::Create(program, environment.Vm(), VmLimits{.maximum_instructions_per_step = short_step}));
  attach(limited, true, 7);
  const auto failed = limited.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, failed.error().code());
  EXPECT_EQ(VmState::Error, limited.state());
  EXPECT_TRUE(limited.row().empty());
  RequireStatus(limited.Reset());
  callback_count = 0;
  attach(limited, false, 9);
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(VmStep::Row, TakeValue(limited.Step()));
    ASSERT_EQ(1U, limited.row().size());
    ExpectInteger(limited.row()[0], 9);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(limited.Step()));
  EXPECT_EQ(1U, callback_count);
  RequireStatus(limited.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST(MutationLowering, RetainsGeneratedReadQueryBodiesBehindFalseInputGuards) {
  const CustomEnvironment environment;
  test::WritePagerFixedVfs vfs{false};
  const auto catalog = InitializeCorrelatedSourceDatabase(vfs);
  callback_count = 0;
  const auto program = LowerMutationOrThrow(
      "INSERT INTO Items(id,Name,Score) VALUES(9,'guarded',"
      "(SELECT deterministic_trace(7) FROM Items WHERE 0))",
      catalog, environment.Binder());
  EXPECT_EQ(0U, callback_count);
  EXPECT_EQ(1, std::ranges::count_if(program.instructions(), [&](const Instruction& instruction) {
              const auto* call = std::get_if<CallScalarInstruction>(&instruction);
              return call != nullptr && program.symbol(call->function) == "deterministic_trace";
            }));
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, environment.Vm())).changes);
  EXPECT_EQ(0U, callback_count);
  const auto rows = ReadMutationRows(vfs);
  ASSERT_EQ(4U, rows.size());
  EXPECT_EQ(9, rows.back().first);
  ASSERT_EQ(3U, rows.back().second.size());
  EXPECT_EQ(SqlValueType::Null, rows.back().second[2].type());
}

TEST(MutationLowering, SharesOriginalValuesSitesThroughMutationQueryHosts) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment environment;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  for (const std::string_view sql : {
           "INSERT INTO Items(id,Name,Score) VALUES(9,'original',"
           "(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v))",
           "UPDATE Items SET Score=(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v) "
           "WHERE id=9",
           "DELETE FROM Items WHERE id=9 AND "
           "(SELECT (VALUES(deterministic_trace(7)),(8)) AS v WHERE v)",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const auto program = LowerMutationOrThrow(sql, catalog, environment.Binder());
    EXPECT_EQ(0U, callback_count);
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, environment.Vm())).changes);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, SharesReachedOnceSitesAcrossGroupedOutputCopies) {
  const CustomEnvironment environment;
  callback_count = 0;
  const auto rows = Execute("SELECT deterministic_trace(7) FROM items GROUP BY id%2",
                            environment.Binder(), environment.Vm());
  ASSERT_EQ(2U, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(1U, row.size());
    ExpectInteger(row[0], 7);
  }
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, KeepsNestedGroupedCompoundDefinitionsAcrossOuterReplay) {
  const CustomEnvironment environment;
  for (const bool eventful_second_arm : {false, true}) {
    SCOPED_TRACE(eventful_second_arm);
    const std::string sql =
        std::string{
            "SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
            "HAVING max(i.id)>o.id UNION ALL SELECT "} +
        (eventful_second_arm ? "deterministic_trace(99)" : "99") +
        " FROM items j GROUP BY j.id%2) FROM items o GROUP BY o.id%2";
    callback_count = 0;
    const auto rows = Execute(sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(2U, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row[0], 7);
    }
    EXPECT_EQ(1U, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsGroupedOnceDefinitionsNestedAndOccurrenceOwned) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows;
    std::int64_t value = 7;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(deterministic_trace(7)) FROM items "
           "GROUP BY deterministic_trace(7),id",
           3, 3},
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items GROUP BY id%2", 2, 2,
           14},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%2 "
           "UNION ALL SELECT deterministic_trace(7) FROM items GROUP BY id%2 ORDER BY 1",
           2, 4},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%1", 1, 1},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0 GROUP BY id%2", 0, 0},
      Case{"SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
           "HAVING max(i.id)>o.id) FROM items o GROUP BY o.id%2",
           1, 2},
      Case{"SELECT (SELECT deterministic_trace(7) FROM items i GROUP BY i.id%2 "
           "HAVING max(i.id)>o.id) IN (7,8) FROM items o GROUP BY o.id%2",
           2, 2, 1},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY id%2 HAVING max(id)>99", 0, 0},
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items GROUP BY id%2 "
           "HAVING deterministic_trace(7)",
           3, 2, 14},
      Case{"SELECT deterministic_trace(1 IN (1,2,3))+deterministic_trace(2) "
           "FROM items GROUP BY id%2",
           2, 2, 3},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectInteger(row[0], test.value);
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsConstantFunctionSitesDistinctAndReachabilityLazy) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t rows = 3;
    std::optional<std::int64_t> value = 7;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(7)+deterministic_trace(7) FROM items", 2, 3, 14},
      Case{"SELECT deterministic_trace(7) AS v FROM items WHERE v", 2},
      Case{"SELECT coalesce(deterministic_trace(NULL),deterministic_trace(7)) FROM items", 2},
      Case{"SELECT iif(id>0,deterministic_trace(7),deterministic_trace(8)) FROM items", 1},
      Case{"SELECT deterministic_trace(NULL) FROM items", 1, 3, std::nullopt},
      Case{"SELECT deterministic_trace(7) FROM items WHERE 0", 0, 0},
      Case{"SELECT deterministic_trace(7) FROM items LIMIT 0", 0, 0},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY deterministic_trace(7)", 1, 1},
      Case{"SELECT deterministic_trace(7) FROM items GROUP BY deterministic_trace(7) HAVING 0", 1,
           0},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      if (test.value.has_value()) {
        ExpectInteger(row[0], *test.value);
      } else {
        EXPECT_EQ(SqlValueType::Null, row[0].type());
      }
    }
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesFactoringModesAcrossQueriesAndValuesProducers) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::vector<std::int64_t> rows;
  };
  const std::array cases{
      Case{"SELECT deterministic_trace(7) IN (7,8) FROM items", 3, {1, 1, 1}},
      Case{"SELECT 7 IN (7,deterministic_trace(8),9) FROM items", 1, {1, 1, 1}},
      Case{"SELECT deterministic_trace(7 IN (7,8,9)) FROM items", 1, {1, 1, 1}},
      Case{"SELECT (SELECT deterministic_trace(7)+items.id "
           "UNION ALL SELECT deterministic_trace(8)+items.id ORDER BY 1) FROM items",
           2,
           {8, 9, 10}},
      Case{"SELECT (SELECT deterministic_trace(7)+items.id "
           "UNION ALL SELECT deterministic_trace(8)+items.id ORDER BY 1) IN (8,9,10) FROM items",
           6,
           {1, 1, 1}},
      Case{"SELECT (SELECT sum(deterministic_trace(7)) FROM items) FROM items", 1, {21, 21, 21}},
      Case{"SELECT (SELECT sum(deterministic_trace(7)) FROM items) IN (21,22) FROM items",
           3,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(8),(items.id)) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(deterministic_trace(7)),(items.id)) IN (7,8) FROM items", 3, {1, 1, 1}},
      Case{"SELECT (VALUES(0),(deterministic_trace(7)) UNION ALL SELECT items.id "
           "LIMIT 1 OFFSET 1) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT (VALUES(items.id),(deterministic_trace(7)),(8) UNION ALL SELECT 9 "
           "LIMIT 1 OFFSET 1) IN (7,8) FROM items",
           1,
           {1, 1, 1}},
      Case{"SELECT deterministic_trace(id) FROM items", 3, {1, 2, 3}},
      Case{"SELECT volatile_counter() FROM items", 3, {1, 2, 3}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(test.rows.size(), rows.size());
    std::vector<std::int64_t> values;
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ASSERT_EQ(SqlValueType::Integer, row[0].type());
      values.push_back(TakeOptional(row[0].integer_value(), "expected an integer result"));
    }
    std::ranges::sort(values);
    EXPECT_EQ(test.rows, values);
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, KeepsEffectiveOuterOnProtectionForConstantFunctions) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
  };
  const std::array cases{
      Case{"SELECT a.id FROM items a LEFT JOIN items b ON deterministic_trace(7)", 9},
      Case{"SELECT a.id FROM items a LEFT JOIN items b ON deterministic_trace(7) WHERE b.id>0", 1},
      Case{"SELECT deterministic_trace(7) AS v FROM items a LEFT JOIN items b ON v", 2},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto rows = Execute(test.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(9U, rows.size());
    EXPECT_EQ(test.calls, callback_count);
  }
}

TEST(PlanLowering, RetainsGeneratedOnceValuesAcrossCoroutineMovesResetAndFailure) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  const CustomEnvironment environment;
  const auto attach = [&](Vm& vm, const SqlValue& value, bool fail) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(fail ? 1 : 0)));
    RequireStatus(vm.Bind(ParameterId{1}, value));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation, temporary}));
  };
  std::string text(128, 'a');
  std::string bytes(192, 'b');
  text[31] = '\0';
  bytes[31] = '\0';
  struct Case {
    std::string_view sql;
    std::size_t rows;
    std::size_t sites;
  };
  const std::array cases{
      Case{"SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) FROM items "
           "UNION ALL SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) FROM items "
           "ORDER BY 1",
           6, 2},
      Case{"SELECT iif(?1,deterministic_failing(),deterministic_trace(?2)) "
           "FROM items GROUP BY id%2",
           2, 1},
      Case{"SELECT (VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))),(8)) AS v "
           "FROM items WHERE v IS NOT NULL",
           3, 1},
      Case{"SELECT (VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))),(?2) "
           "UNION ALL SELECT ?2 ORDER BY 1) AS v FROM items WHERE v IS NOT NULL",
           3, 1},
      Case{"SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2",
           3, 1},
      Case{"SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2 "
           "UNION ALL SELECT ?2 FROM items WHERE "
           "iif(?1,deterministic_failing(),deterministic_trace(?2))=?2 ORDER BY 1",
           6, 2},
      Case{"SELECT ?2 FROM items WHERE "
           "(VALUES(iif(?1,deterministic_failing(),deterministic_trace(?2))=?2),(0))",
           3, 1},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_count = 0;
    const auto program = LowerOrThrow(test.sql, catalog, environment.Binder());
    ASSERT_EQ(0U, callback_count);
    Vm first = TakeValue(Vm::Create(program, environment.Vm()));
    attach(first, SqlValue::Integer(7), true);
    const auto failed = first.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_EQ(VmState::Error, first.state());
    EXPECT_TRUE(first.row().empty());
    EXPECT_EQ(1U, callback_count);
    RequireStatus(first.Reset());
    Vm second = TakeValue(Vm::Create(program, environment.Vm()));
    attach(first, SqlValue::Text(text), false);
    attach(second, SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes))), false);
    for (std::size_t row = 0; row < test.rows; ++row) {
      ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
      ASSERT_EQ(1U, first.row().size());
      EXPECT_EQ(text, TextBytes(first.row()[0]));
      ASSERT_EQ(VmStep::Row, TakeValue(second.Step()));
      ASSERT_EQ(1U, second.row().size());
      EXPECT_TRUE(std::ranges::equal(AsBytes(bytes), BlobBytes(second.row()[0])));
    }
    EXPECT_EQ(1U + 2U * test.sites, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    EXPECT_EQ(VmStep::Done, TakeValue(second.Step()));

    RequireStatus(first.Reset());
    attach(first, SqlValue::Text(text), false);
    ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
    ASSERT_EQ(1U, first.row().size());
    EXPECT_EQ(text, TextBytes(first.row()[0]));
    RequireStatus(first.Reset());
    EXPECT_TRUE(first.row().empty());
    attach(first, SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes))), false);
    for (std::size_t row = 0; row < test.rows; ++row) {
      ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
      ASSERT_EQ(1U, first.row().size());
      EXPECT_TRUE(std::ranges::equal(AsBytes(bytes), BlobBytes(first.row()[0])));
    }
    EXPECT_EQ(1U + 4U * test.sites, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    RequireStatus(first.DetachExecutionContext());
    RequireStatus(second.DetachExecutionContext());
  }
  RequireStatus(pager.EndRead());
}

TEST_F(ReadLoweringAggregateIntegration, UsesNativeSubtractionForGeneralUnaryMinus) {
  struct Case {
    std::string_view sql;
    bool negative;
  };
  for (const Case& test : {
           Case{"SELECT -'0.0'", false},
           Case{"SELECT -x'302e30'", false},
           Case{"SELECT -0.0", true},
           Case{"SELECT -((0.0))", true},
           Case{"SELECT -(+((+0.0)))", true},
           Case{"SELECT -(-0.0)", false},
           Case{"SELECT -(-(-0.0))", false},
           Case{"SELECT -(0.0 COLLATE BINARY)", false},
           Case{"SELECT -likely(0.0)", false},
           Case{"SELECT -(SELECT 0.0)", false},
           Case{"SELECT -(score-score) FROM items WHERE score IS NOT NULL GROUP BY score LIMIT 1",
                false},
       }) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(1U, rows[0].size());
    const auto value = rows[0][0].real_value();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(0.0, *value);
    EXPECT_EQ(test.negative, std::signbit(*value));
  }
  const std::array parameters{SqlValue::Real(0.0), SqlValue::Real(-0.0), SqlValue::Text("0.0"),
                              SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("0.0")))};
  for (const SqlValue& parameter : parameters) {
    const auto rows = Execute("SELECT -?1", BindEnvironment::Core(), VmEnvironment::Core(),
                              std::span{&parameter, 1U});
    ASSERT_EQ(1U, rows.size());
    const auto value = rows[0][0].real_value();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(0.0, *value);
    EXPECT_FALSE(std::signbit(*value));
  }
  const auto null = Execute("SELECT -NULL");
  ASSERT_EQ(1U, null.size());
  EXPECT_EQ(SqlValueType::Null, null[0][0].type());
  const std::array minimum{SqlValue::Integer(std::numeric_limits<std::int64_t>::min())};
  const auto overflow =
      Execute("SELECT -?1", BindEnvironment::Core(), VmEnvironment::Core(), minimum);
  ASSERT_EQ(1U, overflow.size());
  ExpectReal(overflow[0][0], 9223372036854775808.0);
  const auto folded_minimum = Execute("SELECT -(-9223372036854775808)");
  ASSERT_EQ(1U, folded_minimum.size());
  ExpectReal(folded_minimum[0][0], 9223372036854775808.0);
  const CustomEnvironment custom;
  callback_count = 0;
  const auto function = Execute("SELECT -deterministic_trace(0.0)", custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, function.size());
  const auto value = function[0][0].real_value();
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(0.0, *value);
  EXPECT_FALSE(std::signbit(*value));
  EXPECT_EQ(1U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, GeneratesSignedIntegerAliasesFromTheirOriginalTokens) {
  struct Case {
    std::string_view sql;
    std::size_t rows = 3;
  };
  for (const Case& test : {
           Case{"SELECT 9223372036854775808 AS x FROM items WHERE typeof(-x)='integer'"},
           Case{"SELECT 9_223_372_036_854_775_808 AS x FROM items "
                "WHERE typeof(-(+x))='integer'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "WHERE (SELECT typeof(-x))='integer'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "GROUP BY x HAVING typeof(-x)='integer'",
                1},
           Case{"SELECT 9223372036854775808.0 AS x FROM items WHERE typeof(-x)='real'"},
           Case{"SELECT +9223372036854775808 AS x FROM items WHERE typeof(-x)='real'"},
           Case{"SELECT 9223372036854775808 AS x FROM items "
                "WHERE typeof(-(x COLLATE BINARY))='real'"},
           Case{"SELECT 0x8000000000000000 AS x FROM items WHERE 0 AND -x", 0},
       }) {
    SCOPED_TRACE(test.sql);
    const auto rows = Execute(test.sql);
    ASSERT_EQ(test.rows, rows.size());
    for (const auto& row : rows) {
      ASSERT_EQ(1U, row.size());
      ExpectReal(row[0], 9223372036854775808.0);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesSignedNumericKindsAndBoundaryBits) {
  const auto rows = Execute(
      "SELECT -7,-0x7fffffffffffffff,-0xffffffffffffffff,-9223372036854775809,"
      "-0.0,-5e-324,-(-5e-324),"
      "EXISTS(SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer')");
  ASSERT_EQ(1U, rows.size());
  ASSERT_EQ(8U, rows[0].size());
  ExpectInteger(rows[0][0], -7);
  ExpectInteger(rows[0][1], -9223372036854775807LL);
  ExpectInteger(rows[0][2], 1);
  ExpectReal(rows[0][3], -9223372036854775808.0);
  for (const auto index : {4U, 5U, 6U}) {
    ASSERT_EQ(SqlValueType::Real, rows[0][index].type());
  }
  const auto zero = TakeOptional(rows[0][4].real_value(), "expected signed REAL zero");
  EXPECT_EQ(0.0, zero);
  EXPECT_TRUE(std::signbit(zero));
  EXPECT_EQ(-std::numeric_limits<double>::denorm_min(), rows[0][5].real_value());
  EXPECT_EQ(std::numeric_limits<double>::denorm_min(), rows[0][6].real_value());
  ExpectInteger(rows[0][7], 1);
}

TEST(PlanLowering, OwnsSignedConstantsAcrossPlanRetirementAndVmReset) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 142}));
  BytecodeProgram original = [&catalog] {
    const std::string sql =
        "SELECT 9223372036854775808 AS x,iif(?1,-0.0,-5e-324) "
        "WHERE typeof(-x)='integer'";
    return LowerOrThrow(sql, catalog);
  }();
  const BytecodeProgram program = std::move(original);
  Vm first = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  Vm second = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(first.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(second.Bind(ParameterId{0}, SqlValue::Integer(0)));
  for (const auto pass : {0, 1}) {
    SCOPED_TRACE(pass);
    RequireStatus(
        first.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    RequireStatus(second.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
    ASSERT_EQ(VmStep::Row, TakeValue(second.Step()));
    ASSERT_EQ(2U, first.row().size());
    ASSERT_EQ(2U, second.row().size());
    ExpectReal(first.row()[0], 9223372036854775808.0);
    ExpectReal(second.row()[0], 9223372036854775808.0);
    const auto zero = TakeOptional(first.row()[1].real_value(), "expected owned negative zero");
    EXPECT_EQ(0.0, zero);
    EXPECT_TRUE(std::signbit(zero));
    EXPECT_EQ(-std::numeric_limits<double>::denorm_min(), second.row()[1].real_value());
    EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    EXPECT_EQ(VmStep::Done, TakeValue(second.Step()));
    RequireStatus(first.Reset());
    RequireStatus(second.Reset());
    EXPECT_FALSE(first.has_execution_context());
    EXPECT_FALSE(second.has_execution_context());
  }
  RequireStatus(pager.EndRead());

  const PhysicalPlan plan = OptimizeOrThrow("SELECT -0.0", TestCatalog());
  ProgramLimits limits;
  limits.maximum_constants = 1;
  const auto limited = LowerPlan(plan, limits);
  ASSERT_FALSE(limited.has_value());
  EXPECT_EQ(PlanLoweringErrorCode::ResourceLimit, limited.error().code);
  const auto* cause = limited.error().program_error();
  ASSERT_NE(nullptr, cause);
  EXPECT_EQ(ProgramErrorCode::ConstantLimitExceeded, cause->code);
  EXPECT_TRUE(LowerPlan(plan).has_value());
}

TEST(PlanLowering, RejectsSignedHexadecimalMinimumAtGeneratedValueSites) {
  struct Case {
    std::string_view sql;
    bool mutation = false;
    std::string_view token = "0x8000000000000000";
  };
  const auto read_catalog = TestCatalog();
  const auto mutation_catalog = MutationCatalog();
  for (const Case& test : {
           Case{"SELECT -0x8000000000000000"},
           Case{"SELECT -((0x8_000_0000_0000_0000))", false, "0x8_000_0000_0000_0000"},
           Case{"SELECT -(+0x8000000000000000)"},
           Case{"SELECT 0x8000000000000000 AS x FROM items WHERE -x"},
           Case{"SELECT -0x8000000000000000 FROM items WHERE 0"},
           Case{"SELECT EXISTS(SELECT 0x8000000000000000 AS x GROUP BY -x)"},
           Case{"INSERT INTO Items(id) VALUES(-0x8000000000000000)", true},
           Case{"UPDATE Items SET Score=-0x8000000000000000 WHERE 0", true},
           Case{"DELETE FROM Items WHERE -0x8000000000000000", true},
       }) {
    SCOPED_TRACE(test.sql);
    const auto failed = test.mutation
                            ? LowerPlan(OptimizeMutationOrThrow(test.sql, mutation_catalog))
                            : LowerPlan(OptimizeOrThrow(test.sql, read_catalog));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(PlanLoweringErrorCode::LiteralMaterialization, failed.error().code);
    EXPECT_EQ(ErrorCode::Generic, failed.error().base_error_code());
    EXPECT_EQ("hex literal too big: -0x8000000000000000", failed.error().detail);
    const auto* cause = failed.error().bind_error();
    ASSERT_NE(nullptr, cause);
    EXPECT_EQ(BindErrorCode::InvalidLiteral, cause->code);
    EXPECT_TRUE(cause->value_requirement);
    EXPECT_EQ(test.sql.find(test.token), cause->span.begin().value());
    EXPECT_EQ(test.token.size(), cause->span.length().value());
  }
}

TEST(MutationLowering, MaterializesSignedNumericAliasesInMutationQueries) {
  const auto catalog = MutationCatalog();
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  const auto insert = LowerMutationOrThrow(
      "INSERT INTO Items(id,Name,Score) VALUES(1,'signed',"
      "(SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer'))",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(insert, vfs)).changes);
  {
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].second.size());
    ExpectReal(rows[0].second[2], 9223372036854775808.0);
  }
  const auto update = LowerMutationOrThrow(
      "UPDATE Items SET Name=iif(EXISTS("
      "SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer'),"
      "'updated','wrong') WHERE id=1",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(update, vfs)).changes);
  {
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    ASSERT_EQ(3U, rows[0].second.size());
    EXPECT_EQ("updated", TextBytes(rows[0].second[1]));
    ExpectReal(rows[0].second[2], 9223372036854775808.0);
  }
  const auto deletion = LowerMutationOrThrow(
      "DELETE FROM Items WHERE EXISTS("
      "SELECT 9223372036854775808 AS x WHERE typeof(-x)='integer')",
      catalog);
  EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(deletion, vfs)).changes);
  EXPECT_TRUE(ReadMutationRows(vfs).empty());
}

TEST_F(ReadLoweringAggregateIntegration, KeepsUnaryConstructionBeforeAliasReplacement) {
  struct Case {
    std::string_view sql;
    std::string_view sign;
    bool existence = false;
  };
  const CustomEnvironment custom;
  for (const Case& test : {
           Case{"SELECT 0.0 AS x WHERE trace_zero_sign(-x)", "negative"},
           Case{"SELECT +0.0 AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT -0.0 AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT 0.0 COLLATE BINARY AS x WHERE trace_zero_sign(-x)", "positive"},
           Case{"SELECT 0.0 AS x WHERE trace_zero_sign(-(+x))", "negative"},
           Case{"SELECT +0.0 AS x WHERE trace_zero_sign(-(+x))", "positive"},
           Case{"SELECT EXISTS(SELECT -0.0 AS x WHERE trace_zero_sign(-x))", "positive", true},
       }) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, callback_trace.size());
    EXPECT_EQ(test.sign, callback_trace[0]);
    if (test.existence) {
      ASSERT_EQ(1U, rows.size());
      ExpectInteger(rows[0][0], 0);
    } else {
      EXPECT_TRUE(rows.empty());
    }
  }
}

TEST(MutationLowering, SharesGeneralUnarySubtractionAcrossInsertAndUpdate) {
  const auto catalog = MutationCatalog();
  const CustomEnvironment custom;
  test::WritePagerFixedVfs vfs{false};
  InitializeMutationDatabase(vfs);
  for (const auto sql : {
           "INSERT INTO Items(id,Name,Score) VALUES(1,'zero',trace_zero_sign(-'0.0'))",
           "UPDATE Items SET Score=trace_zero_sign(-Score) WHERE id=1",
       }) {
    SCOPED_TRACE(sql);
    callback_trace.clear();
    const auto program = LowerMutationOrThrow(sql, catalog, custom.Binder());
    EXPECT_TRUE(callback_trace.empty());
    EXPECT_EQ(1U, TakeValue(ExecuteMutationProgram(program, vfs, {}, custom.Vm())).changes);
    EXPECT_EQ((std::vector<std::string>{"positive"}), callback_trace);
  }
}

TEST(PlanLowering, SelectsNativeInListsAndTracksNullsOnlyForDistinctDestinations) {
  struct Case {
    std::string_view sql;
    std::size_t relations;
    bool track_nulls;
  };
  const std::array cases{
      Case{.sql = "SELECT ?1 IN (1,2)", .relations = 0, .track_nulls = false},
      Case{.sql = "SELECT id IN (1,id,3) FROM items", .relations = 0, .track_nulls = false},
      Case{.sql = "SELECT ?1 IN (1,2,3)", .relations = 1, .track_nulls = true},
      Case{.sql = "SELECT 1 WHERE ?1 IN (1,2,3)", .relations = 1, .track_nulls = false},
      Case{.sql = "SELECT 1 WHERE ?1 NOT IN (1,2,3)", .relations = 1, .track_nulls = true},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, TestCatalog());
    ASSERT_EQ(test_case.relations, program.relations().size());
    if (!program.relations().empty()) {
      EXPECT_EQ(RelationPurpose::ReusableMembership, program.relations().front().relation_purpose);
      EXPECT_EQ(test_case.track_nulls, program.relations().front().track_nulls);
    }
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesNativeInCallbackOrderAndShortCircuiting) {
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    bool is_null = false;
  };
  const std::array cases{
      Case{.sql = "SELECT trace_argument(1) IN (1,stable_trace_key(2),3)",
           .trace = {"key", "argument"}},
      Case{.sql = "SELECT trace_argument(1) IN (1,stable_trace_key(2))", .trace = {"argument"}},
      Case{.sql = "SELECT trace_argument(1) IN (stable_trace_key(1))",
           .trace = {"argument", "key"}},
      Case{.sql = "SELECT 1 IN (1,trace_key(2),3)", .trace = {}},
      Case{.sql = "SELECT NULL IN (trace_key(1),trace_key(2))",
           .trace = {"key", "key"},
           .is_null = true},
  };
  for (const auto& test_case : cases) {
    callback_trace.clear();
    const auto rows = Execute(test_case.sql, environment.Binder(), environment.Vm());
    ASSERT_EQ(1U, rows.size());
    if (test_case.is_null) {
      EXPECT_EQ(SqlValueType::Null, rows[0][0].type());
    } else {
      ExpectInteger(rows[0][0], 1);
    }
    EXPECT_EQ(test_case.trace, callback_trace);
  }
}

TEST_F(ReadLoweringAggregateIntegration,
       KeepsNativeInCachesOccurrenceOwnedAcrossCallsAndCoroutines) {
  OpenFixture(MembershipFixturePath());
  const CustomEnvironment environment;
  struct Case {
    std::string_view sql;
    std::size_t calls;
    std::size_t relations;
  };
  const std::array cases{
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) AS v FROM t WHERE v",
           .calls = 2,
           .relations = 2},
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) AS v FROM t ORDER BY v",
           .calls = 1,
           .relations = 1},
      Case{.sql = "SELECT x,(SELECT x IN (1,deterministic_trace(2),3)) FROM t",
           .calls = 1,
           .relations = 1},
      Case{.sql = "SELECT x IN (1,deterministic_trace(2),3) FROM t "
                  "UNION SELECT x IN (1,deterministic_trace(2),3) FROM t ORDER BY 1",
           .calls = 2,
           .relations = 2},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, catalog(), environment.Binder());
    EXPECT_EQ(test_case.relations, program.relations().size());
    callback_count = 0;
    const auto rows = Execute(test_case.sql, environment.Binder(), environment.Vm());
    EXPECT_FALSE(rows.empty());
    EXPECT_EQ(test_case.calls, callback_count);
  }
}

TEST_F(ReadLoweringAggregateIntegration, PreservesNativeInLateErrorsAndUnreachedListLaziness) {
  const CustomEnvironment environment;
  callback_count = 0;
  const auto skipped = Execute(
      "SELECT 1 IN (1,deterministic_failing()),"
      "1 IN (1,failing(),3),failing() IN (),"
      "iif(0,1 IN (1,deterministic_failing(),3),99)",
      environment.Binder(), environment.Vm());
  ASSERT_EQ(1U, skipped.size());
  ExpectInteger(skipped[0][0], 1);
  ExpectInteger(skipped[0][1], 1);
  ExpectInteger(skipped[0][2], 0);
  ExpectInteger(skipped[0][3], 99);
  EXPECT_EQ(0U, callback_count);
  for (const auto sql : {"SELECT 1 IN (1,deterministic_failing(),3)",
                         "SELECT NULL IN (1,deterministic_failing())"}) {
    callback_count = 0;
    EXPECT_THROW(static_cast<void>(Execute(sql, environment.Binder(), environment.Vm())),
                 std::runtime_error);
    EXPECT_EQ(1U, callback_count);
  }
}

TEST(PlanLowering, AppliesNativeColumnArgumentHintsBeforeNonlocalValueLimits) {
  constexpr std::size_t kValueLimit = 64U;
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto program =
      LowerOrThrow("SELECT typeof(value),length(value) FROM storage_values WHERE id=11", catalog);
  Vm vm = TakeValue(
      Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = kValueLimit}));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  const auto row = vm.Step();
  ASSERT_TRUE(row.has_value()) << row.error().ToString();
  ASSERT_EQ(VmStep::Row, *row);
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ("blob", TextBytes(vm.row()[0]));
  ExpectInteger(vm.row()[1], 2'000);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, PreservesColumnHintFallbackAndCapturedPhases) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  struct Case {
    std::string_view sql;
    bool too_large = false;
    std::optional<std::string_view> text{};
    std::optional<std::int64_t> integer{};
  };
  const std::array cases{
      Case{.sql = "SELECT typeof(value) FROM storage_values WHERE id=10", .text = "text"},
      Case{.sql = "SELECT length(value) FROM storage_values WHERE id=10", .too_large = true},
      Case{.sql = "SELECT typeof(coalesce(value,NULL)) FROM storage_values WHERE id=11",
           .too_large = true},
      Case{.sql = "SELECT length(value) FROM storage_values WHERE id=5", .integer = 4},
      Case{.sql = "SELECT typeof(score) FROM items WHERE id=2", .text = "real"},
      Case{.sql = "SELECT count(*),typeof(value) FROM storage_values WHERE id=11",
           .too_large = true},
      Case{.sql = "SELECT (SELECT typeof(o.value)) FROM storage_values o WHERE id=11",
           .text = "blob"},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const auto program = LowerOrThrow(test_case.sql, catalog);
    Vm vm =
        TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 64U}));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    const auto row = vm.Step();
    if (test_case.too_large) {
      ASSERT_FALSE(row.has_value());
      EXPECT_EQ(ErrorCode::TooLarge, row.error().code());
      EXPECT_TRUE(vm.row().empty());
    } else {
      ASSERT_TRUE(row.has_value()) << row.error().ToString();
      ASSERT_EQ(VmStep::Row, *row);
      ASSERT_EQ(1U, vm.row().size());
      if (test_case.text.has_value()) {
        EXPECT_EQ(*test_case.text, TextBytes(vm.row()[0]));
      } else {
        ASSERT_TRUE(test_case.integer.has_value());
        ExpectInteger(vm.row()[0], *test_case.integer);
      }
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    }
    RequireStatus(vm.DetachExecutionContext());
  }
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, GivesRuntimeColumnFunctionOverridesRealBytesAndTheRegisteredCollation) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, ReadCompatibilityFixturePath().string()));
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 141}));
  const auto program =
      LowerOrThrow("SELECT typeof(value),length(value) FROM storage_values WHERE id=11", catalog);
  EXPECT_EQ(2, std::ranges::count_if(program.instructions(), [](const auto& instruction) {
              return std::holds_alternative<CallColumnScalarInstruction>(instruction);
            }));
  const std::array functions{
      ScalarFunction{"typeof", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::Required, ColumnOverrideProbe::Invoke},
      ScalarFunction{"length", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::Required, ColumnOverrideProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const ColumnOverrideBinary binary;
  const std::array<const Collation*, 2> collations{&binary, &NoCaseCollation()};
  const VmEnvironment environment{registry, collations};
  {
    const ColumnOverrideProbe probe{binary};
    callback_count = 0;
    Vm vm = TakeValue(Vm::Create(program, environment));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(2U, vm.row().size());
    ExpectInteger(vm.row()[0], 2'000);
    ExpectInteger(vm.row()[1], 2'000);
    EXPECT_EQ(2U, callback_count);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.DetachExecutionContext());
    callback_count = 0;
    Vm limited = TakeValue(Vm::Create(program, environment, VmLimits{.maximum_value_bytes = 64U}));
    RequireStatus(limited.AttachExecutionContext(
        VmExecutionContext{*database, catalog->version().generation}));
    const auto failed = limited.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());
    EXPECT_EQ(0U, callback_count);
    RequireStatus(limited.DetachExecutionContext());
  }
  const auto custom =
      LowerOrThrow("SELECT length(value COLLATE NOCASE) FROM storage_values WHERE id=11", catalog,
                   BindEnvironment{registry, collations, 0});
  EXPECT_FALSE(std::ranges::any_of(custom.instructions(), [](const auto& instruction) {
    return std::holds_alternative<CallColumnScalarInstruction>(instruction);
  }));
  {
    const ColumnOverrideProbe probe{NoCaseCollation()};
    const auto rows = ExecuteRows(custom, *database, catalog->version().generation, environment);
    ASSERT_EQ(1U, rows.size());
    ExpectInteger(rows[0][0], 2'000);
  }
  RequireStatus(pager.EndRead());
}

TEST(PlanLowering, SkipsOnlyUnneededPayloadReadsAndPreservesHeaderErrorsAndRetry) {
  test::WritePagerFixedVfs vfs{false};
  const auto catalog = InitializeCorrelatedSourceDatabase(vfs);
  [[maybe_unused]] const auto updated = TakeValue(ExecuteMutationProgram(
      LowerMutationOrThrow("UPDATE Items SET Score=1.0 WHERE id=1", catalog), vfs));
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  const auto metadata =
      LowerOrThrow("SELECT typeof(Name),length(Name),typeof(Score) FROM Items WHERE id=1", catalog);
  {
    Vm cold = TakeValue(Vm::Create(metadata, VmEnvironment::Core()));
    RequireStatus(
        cold.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
    vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
    const auto failed = cold.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_TRUE(cold.row().empty());
    RequireStatus(cold.DetachExecutionContext());
  }
  {
    auto cursor = TakeValue(TableBtreeCursor::Open(*database, PageNumber{2}));
    ASSERT_TRUE(TakeValue(cursor.Seek(1, BtreeSeekMode::Equal)));
    ASSERT_FALSE(TakeValue(cursor.payload()).is_fully_local());
  }
  const auto reads = vfs.total_database_reads();
  const auto pins = pager.cache_pin_count();
  vfs.FailDatabaseReadAfter(0, ErrorCode::Io);
  Vm vm = TakeValue(Vm::Create(metadata, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(3U, vm.row().size());
  EXPECT_EQ("blob", TextBytes(vm.row()[0]));
  ExpectInteger(vm.row()[1], 4'096);
  EXPECT_EQ("real", TextBytes(vm.row()[2]));
  EXPECT_EQ(reads, vfs.total_database_reads());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  EXPECT_EQ(pins, pager.cache_pin_count());
  RequireStatus(vm.DetachExecutionContext());
  const auto ordinary = LowerOrThrow("SELECT Name FROM Items WHERE id=1", catalog);
  Vm full = TakeValue(Vm::Create(ordinary, VmEnvironment::Core()));
  RequireStatus(
      full.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  const auto failed = full.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_TRUE(full.row().empty());
  EXPECT_EQ(pins, pager.cache_pin_count());
  RequireStatus(full.Reset());
  RequireStatus(
      full.AttachExecutionContext(VmExecutionContext{*database, catalog->version().generation}));
  ASSERT_EQ(VmStep::Row, TakeValue(full.Step()));
  EXPECT_EQ(4'096U, BlobBytes(full.row()[0]).size());
  EXPECT_EQ(VmStep::Done, TakeValue(full.Step()));
  RequireStatus(full.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST_F(ReadLoweringAggregateIntegration, ExecutesUnconstrainedNoncoveringOrderedIndexSources) {
  for (const bool reverse : {false, true}) {
    const std::string sql =
        std::string{"SELECT Score FROM Items ORDER BY Name "} + (reverse ? "DESC" : "ASC");
    SCOPED_TRACE(sql);
    const auto plan = OptimizeOrThrow(sql, catalog());
    const auto* index = std::get_if<PhysicalIndexScanNode>(&plan.nodes().front().payload);
    ASSERT_NE(nullptr, index);
    EXPECT_FALSE(index->covering);
    EXPECT_TRUE(index->equalities.empty());
    EXPECT_FALSE(index->range.has_value());
    EXPECT_EQ(reverse ? PhysicalScanDirection::Reverse : PhysicalScanDirection::Forward,
              index->direction);
    const auto rows = Execute(sql);
    ASSERT_EQ(3U, rows.size());
    EXPECT_EQ(3.0, rows[1][0].real_value());
    EXPECT_EQ(1.5, rows[reverse ? 2U : 0U][0].real_value());
    EXPECT_EQ(SqlValueType::Null, rows[reverse ? 0U : 2U][0].type());
  }
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadLogicalPredicateBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT id FROM items WHERE id>0 OR failing() ORDER BY id",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadIifConditionBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute("SELECT iif(id>0 OR failing(),id,0) FROM items ORDER BY id",
                            custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, rows.size());
  for (std::size_t index = 0; index < rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), rows[index][0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, ShortCircuitsDeadAggregateFilterBranches) {
  const CustomEnvironment custom;
  const auto rows = Execute(
      "SELECT count(*) FILTER (WHERE id>0 OR failing()),"
      "count(DISTINCT id) FILTER (WHERE id>0 OR failing()),"
      "group_concat(id ORDER BY id) FILTER (WHERE id>0 OR failing()) FROM items",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ(3, rows[0][1].integer_value());
  EXPECT_EQ("1,2,3", TextBytes(rows[0][2]));
  EXPECT_EQ(0U, callback_count);

  const auto grouped = Execute(
      "SELECT name,count(*) FILTER (WHERE id>0 OR failing()) "
      "FROM items GROUP BY name ORDER BY name",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, grouped.size());
  for (const auto& row : grouped) {
    EXPECT_EQ(1, row[1].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, PreservesPredicateTruthTestNullSemantics) {
  const CustomEnvironment custom;
  for (const std::string_view sql : {
           "SELECT 1 WHERE (1 OR failing()) IS TRUE",
           "SELECT 1 WHERE (0 AND failing()) IS NOT TRUE",
           "SELECT 1 WHERE (0 AND failing()) IS FALSE",
           "SELECT 1 WHERE (1 OR failing()) IS NOT FALSE",
           "SELECT 1 WHERE NULL IS NOT TRUE",
           "SELECT 1 WHERE NULL IS NOT FALSE",
       }) {
    SCOPED_TRACE(sql);
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
  }
  for (const std::string_view sql : {
           "SELECT 1 WHERE NULL IS TRUE",
           "SELECT 1 WHERE NULL IS FALSE",
       }) {
    SCOPED_TRACE(sql);
    EXPECT_TRUE(Execute(sql, custom.Binder(), custom.Vm()).empty());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, MatchesConditionalQueryOperandScheduling) {
  const CustomEnvironment custom;
  for (const std::string_view sql : {
           "SELECT 1 WHERE (SELECT failing()) OR 1",
           "SELECT 1 WHERE (SELECT failing())=NULL",
           "SELECT 1 WHERE NULL=(SELECT failing())",
           "SELECT 1 WHERE (SELECT NULL)=(SELECT failing())",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const auto rows = Execute(sql, custom.Binder(), custom.Vm());
    if (sql == std::string_view{"SELECT 1 WHERE (SELECT failing()) OR 1"}) {
      ASSERT_EQ(1U, rows.size());
    } else {
      EXPECT_TRUE(rows.empty());
    }
    EXPECT_EQ(0U, callback_count);
  }

  callback_count = 0;
  EXPECT_THROW(static_cast<void>(
                   Execute("SELECT 1 WHERE (SELECT failing())=1", custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(static_cast<void>(Execute("SELECT 1 WHERE (SELECT failing()) IS NULL",
                                         custom.Binder(), custom.Vm())),
               std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_THROW(
      static_cast<void>(Execute("SELECT 1 FROM items WHERE id=1 AND (SELECT failing())=name",
                                custom.Binder(), custom.Vm())),
      std::runtime_error);
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  EXPECT_TRUE(Execute("SELECT 1 FROM items WHERE id=3 AND (SELECT failing())=score",
                      custom.Binder(), custom.Vm())
                  .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const auto null_extended = Execute(
      "SELECT iif(b.name=(SELECT failing()+a.id),1,0) "
      "FROM items a LEFT JOIN items b ON b.id<0 ORDER BY a.id",
      custom.Binder(), custom.Vm());
  ASSERT_EQ(3U, null_extended.size());
  for (const auto& row : null_extended) {
    EXPECT_EQ(0, row[0].integer_value());
  }
  EXPECT_EQ(0U, callback_count);
}

TEST_F(ReadLoweringAggregateIntegration, UsesNativeConstructionFlagsForConditionalQueryOrder) {
  struct Case {
    std::string_view sql;
    std::vector<std::string> trace;
    std::size_t rows;
  };
  const std::array cases{
      Case{"SELECT 7 WHERE ((SELECT trace_argument(10)) COLLATE BINARY) OR trace_key(1)",
           {"argument"},
           1},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE q OR trace_key(1) LIMIT 1 OFFSET 1",
           {"key"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE +q OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q "
           "WHERE likely(q) OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q "
           "WHERE (q+0) OR trace_key(1) LIMIT 1 OFFSET 1",
           {"argument"},
           0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE q=NULL", {"argument"}, 0},
      Case{"SELECT (SELECT trace_argument(10)) AS q WHERE NULL=q", {"argument"}, 0},
      Case{"SELECT 7 WHERE ((SELECT trace_argument(10)) COLLATE BINARY)=NULL", {"argument"}, 0},
      Case{"SELECT 7 WHERE (+(SELECT trace_argument(10)))=NULL", {}, 0},
  };
  const CustomEnvironment custom;
  for (const Case& test : cases) {
    SCOPED_TRACE(test.sql);
    callback_trace.clear();
    const auto rows = Execute(test.sql, custom.Binder(), custom.Vm());
    EXPECT_EQ(test.rows, rows.size());
    EXPECT_EQ(test.trace, callback_trace);
  }
}
}  // namespace
}  // namespace modern_sqlite
