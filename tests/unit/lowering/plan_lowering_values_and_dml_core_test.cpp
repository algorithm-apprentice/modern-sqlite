#include "tests/unit/lowering/plan_lowering_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace lowering_test_support;

TEST(ReadLowering, ResetsAndRebindsValuesUnionAllParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 107}));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION ALL SELECT ?3 LIMIT ?4 OFFSET ?5", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.Bind(ParameterId{3}, SqlValue::Integer(2)));
    RequireStatus(vm.Bind(ParameterId{4}, SqlValue::Integer(1)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesOrderedUnionAllWithStablePerArmTopN) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 137}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  const BytecodeProgram stable =
      LowerOrThrow("SELECT 1,'left' UNION ALL SELECT 1,'right' ORDER BY 1", catalog);
  const auto stable_rows = ExecuteRows(stable, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, stable_rows.size());
  EXPECT_EQ("left", TextBytes(stable_rows[0][1]));
  EXPECT_EQ("right", TextBytes(stable_rows[1][1]));
  EXPECT_GT(std::ranges::count(InstructionKinds(stable), InstructionKind::CompareRecords), 0);

  const BytecodeProgram native_identity =
      LowerOrThrow("SELECT 7.0 AS a,2 AS b UNION ALL SELECT 3,7.00 ORDER BY 7.00", catalog);
  const auto native_identity_rows =
      ExecuteRows(native_identity, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, native_identity_rows.size());
  EXPECT_EQ(7.0, native_identity_rows[0][0].real_value());
  EXPECT_EQ(2, native_identity_rows[0][1].integer_value());
  EXPECT_EQ(3, native_identity_rows[1][0].integer_value());
  EXPECT_EQ(7.0, native_identity_rows[1][1].real_value());

  const BytecodeProgram grouped_stable = LowerOrThrow(
      "SELECT 1,'left' UNION ALL SELECT 1,'middle' UNION ALL SELECT 1,'right' "
      "ORDER BY 1",
      catalog);
  const auto grouped_stable_rows =
      ExecuteRows(grouped_stable, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(3U, grouped_stable_rows.size());
  EXPECT_EQ("left", TextBytes(grouped_stable_rows[0][1]));
  EXPECT_EQ("middle", TextBytes(grouped_stable_rows[1][1]));
  EXPECT_EQ("right", TextBytes(grouped_stable_rows[2][1]));

  callback_count = 0;
  const BytecodeProgram bounded = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog, custom.Binder());
  const auto bounded_rows =
      ExecuteRows(bounded, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, bounded_rows.size());
  EXPECT_EQ(1, bounded_rows[0][0].integer_value());
  EXPECT_EQ(1, bounded_rows[0][1].integer_value());
  EXPECT_EQ(2U, callback_count);

  const BytecodeProgram bounded_distinct = LowerOrThrow(
      "SELECT DISTINCT id FROM items "
      "UNION ALL SELECT id FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog);
  EXPECT_EQ(0, std::ranges::count(InstructionKinds(bounded_distinct), InstructionKind::OpenTopN));
  EXPECT_TRUE(bounded_distinct.sorters().empty());
  const auto bounded_distinct_rows =
      ExecuteRows(bounded_distinct, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, bounded_distinct_rows.size());
  EXPECT_EQ(1, bounded_distinct_rows[0][0].integer_value());

  const BytecodeProgram bounded_values =
      LowerOrThrow("VALUES(3),(1),(2) UNION ALL SELECT 4 ORDER BY 1 LIMIT 1", catalog);
  EXPECT_EQ(1, std::ranges::count(InstructionKinds(bounded_values), InstructionKind::OpenTopN));
  const auto bounded_value_rows =
      ExecuteRows(bounded_values, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, bounded_value_rows.size());
  EXPECT_EQ(1, bounded_value_rows[0][0].integer_value());

  const BytecodeProgram global_limit = LowerOrThrow(
      "SELECT 3 UNION ALL SELECT 1 UNION ALL SELECT 2 "
      "ORDER BY 1 LIMIT 2 OFFSET 1",
      catalog);
  const auto global_rows = ExecuteRows(global_limit, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &memory);
  ASSERT_EQ(2U, global_rows.size());
  EXPECT_EQ(2, global_rows[0][0].integer_value());
  EXPECT_EQ(3, global_rows[1][0].integer_value());

  callback_count = 0;
  const BytecodeProgram unlimited = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT -1",
      catalog, custom.Binder());
  const auto unlimited_rows =
      ExecuteRows(unlimited, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(6U, unlimited_rows.size());
  EXPECT_EQ(1, unlimited_rows[0][1].integer_value());
  EXPECT_EQ(2, unlimited_rows[1][1].integer_value());
  EXPECT_EQ(6U, callback_count);

  callback_count = 0;
  const BytecodeProgram overflow = LowerOrThrow(
      "SELECT id,volatile_counter() FROM items "
      "UNION ALL SELECT id,volatile_counter() FROM items "
      "ORDER BY 1 LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  Vm overflow_vm = TakeValue(Vm::Create(overflow, custom.Vm()));
  RequireStatus(overflow_vm.Bind(ParameterId{0},
                                 SqlValue::Integer(std::numeric_limits<std::int64_t>::max())));
  RequireStatus(overflow_vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(overflow_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  std::size_t overflow_rows = 0;
  while (TakeValue(overflow_vm.Step()) == VmStep::Row) {
    ++overflow_rows;
  }
  EXPECT_EQ(5U, overflow_rows);
  EXPECT_EQ(6U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT failing() UNION ALL SELECT failing() ORDER BY 1 LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));
  const BytecodeProgram file_program = LowerOrThrow(
      "SELECT 8 UNION ALL SELECT 3 UNION ALL SELECT 6 UNION ALL SELECT 1 "
      "UNION ALL SELECT 7 UNION ALL SELECT 2 UNION ALL SELECT 5 UNION ALL SELECT 4 "
      "ORDER BY 1",
      catalog);
  const auto file_rows = ExecuteRows(file_program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(8U, file_rows.size());
  for (std::size_t index = 0; index < file_rows.size(); ++index) {
    EXPECT_EQ(static_cast<std::int64_t>(index + 1U), file_rows[index][0].integer_value());
  }
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesOrderedSetMergesAndSetThenOrder) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 139}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;
  const auto execute = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    return ExecuteRows(program, *pager_database, catalog->version().generation,
                       VmEnvironment::Core(), &memory);
  };

  const auto union_rows = execute("SELECT 1.0 UNION SELECT 1 ORDER BY 1");
  ASSERT_EQ(1U, union_rows.size());
  EXPECT_EQ(SqlValueType::Integer, union_rows[0][0].type());
  EXPECT_EQ(1, union_rows[0][0].integer_value());

  const auto grouped_union = execute("SELECT 1.0 UNION SELECT 1 UNION SELECT 1.0 ORDER BY 1");
  ASSERT_EQ(1U, grouped_union.size());
  EXPECT_EQ(SqlValueType::Real, grouped_union[0][0].type());
  EXPECT_EQ(1.0, grouped_union[0][0].real_value());

  callback_count = 0;
  const BytecodeProgram grouped_union_arm = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT 'y' "
      "UNION SELECT reverse_text_representative() FROM items "
      "ORDER BY 1",
      catalog, custom.Binder());
  const auto grouped_union_arm_rows = ExecuteRows(
      grouped_union_arm, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(4U, grouped_union_arm_rows.size());
  EXPECT_EQ("a", TextBytes(grouped_union_arm_rows[0][0]));
  EXPECT_EQ("B", TextBytes(grouped_union_arm_rows[1][0]));
  EXPECT_EQ("x", TextBytes(grouped_union_arm_rows[2][0]));
  EXPECT_EQ("y", TextBytes(grouped_union_arm_rows[3][0]));
  EXPECT_EQ(3U, callback_count);

  const auto intersect_rows = execute("SELECT 1 INTERSECT SELECT 1.0 ORDER BY 1");
  ASSERT_EQ(1U, intersect_rows.size());
  EXPECT_EQ(SqlValueType::Integer, intersect_rows[0][0].type());
  EXPECT_EQ(1, intersect_rows[0][0].integer_value());

  const auto except_rows = execute("SELECT 2 UNION SELECT 1 EXCEPT SELECT 2 ORDER BY 1");
  ASSERT_EQ(1U, except_rows.size());
  EXPECT_EQ(1, except_rows[0][0].integer_value());

  const auto set_then_order = execute(
      "SELECT 'A' COLLATE NOCASE "
      "UNION SELECT 'B' "
      "UNION SELECT 'a' "
      "ORDER BY 1 COLLATE BINARY");
  ASSERT_EQ(2U, set_then_order.size());
  EXPECT_EQ("B", TextBytes(set_then_order[0][0]));
  EXPECT_EQ("a", TextBytes(set_then_order[1][0]));

  const auto set_then_order_limit = execute(
      "SELECT 'A' COLLATE NOCASE "
      "UNION SELECT 'a' "
      "UNION ALL SELECT 'B' "
      "ORDER BY 1 COLLATE BINARY LIMIT 2");
  ASSERT_EQ(2U, set_then_order_limit.size());
  EXPECT_EQ("B", TextBytes(set_then_order_limit[0][0]));
  EXPECT_EQ("a", TextBytes(set_then_order_limit[1][0]));

  callback_count = 0;
  const BytecodeProgram distinct_union = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT DISTINCT reverse_text_representative() FROM items "
      "ORDER BY 1",
      catalog, custom.Binder());
  const auto distinct_union_rows = ExecuteRows(distinct_union, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(3U, distinct_union_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_union_rows[0][0]));
  EXPECT_EQ("B", TextBytes(distinct_union_rows[1][0]));
  EXPECT_EQ("x", TextBytes(distinct_union_rows[2][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram empty_left = LowerOrThrow(
      "SELECT 1 WHERE 0 INTERSECT SELECT failing() ORDER BY 1", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(empty_left, *pager_database, catalog->version().generation, custom.Vm(), &memory)
          .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram empty_except =
      LowerOrThrow("SELECT 1 WHERE 0 EXCEPT SELECT failing() ORDER BY 1", catalog, custom.Binder());
  EXPECT_TRUE(ExecuteRows(empty_except, *pager_database, catalog->version().generation, custom.Vm(),
                          &memory)
                  .empty());
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram materialized =
      LowerOrThrow("SELECT 1 UNION SELECT failing() ORDER BY 1 LIMIT 1", catalog, custom.Binder());
  Vm materialized_vm = TakeValue(Vm::Create(materialized, custom.Vm()));
  RequireStatus(materialized_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto materialized_failure = materialized_vm.Step();
  ASSERT_FALSE(materialized_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, materialized_failure.error().code());
  EXPECT_EQ(1U, callback_count);

  const auto limit_one = execute("SELECT 3 UNION SELECT 1 ORDER BY 1 LIMIT +1");
  ASSERT_EQ(1U, limit_one.size());
  EXPECT_EQ(1, limit_one[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram bounded_union = LowerOrThrow(
      "SELECT volatile_counter()%2 FROM items "
      "UNION SELECT volatile_counter()%2 FROM items "
      "ORDER BY 1 LIMIT 1",
      catalog, custom.Binder());
  const auto bounded_union_rows = ExecuteRows(bounded_union, *pager_database,
                                              catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, bounded_union_rows.size());
  EXPECT_EQ(0, bounded_union_rows[0][0].integer_value());
  EXPECT_EQ(6U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsOrderedCompoundParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 149}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION ALL SELECT ?3 ORDER BY 1 LIMIT ?4 OFFSET ?5", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.Bind(ParameterId{3}, SqlValue::Integer(2)));
    RequireStatus(vm.Bind(ParameterId{4}, SqlValue::Integer(1)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ExecutesUnorderedSetOperatorsAndRepresentatives) {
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
  const CustomEnvironment custom;

  const auto execute = [&](std::string_view sql) {
    const BytecodeProgram program = LowerOrThrow(sql, catalog);
    return ExecuteRows(program, *pager_database, catalog->version().generation,
                       VmEnvironment::Core(), &memory);
  };

  const auto union_rows = execute("SELECT 1 UNION SELECT 1.0");
  ASSERT_EQ(1U, union_rows.size());
  EXPECT_EQ(SqlValueType::Real, union_rows[0][0].type());
  EXPECT_EQ(1.0, union_rows[0][0].real_value());

  const auto intersect_rows = execute("SELECT 1 INTERSECT SELECT 1.0");
  ASSERT_EQ(1U, intersect_rows.size());
  EXPECT_EQ(SqlValueType::Integer, intersect_rows[0][0].type());
  EXPECT_EQ(1, intersect_rows[0][0].integer_value());

  EXPECT_TRUE(execute("SELECT 1 EXCEPT SELECT 1.0").empty());
  const auto null_rows = execute("SELECT NULL UNION SELECT NULL");
  ASSERT_EQ(1U, null_rows.size());
  EXPECT_EQ(SqlValueType::Null, null_rows[0][0].type());

  const auto nocase = execute("SELECT 'a' UNION SELECT 'A' COLLATE NOCASE");
  ASSERT_EQ(1U, nocase.size());
  EXPECT_EQ("A", TextBytes(nocase[0][0]));

  const auto binary = execute("SELECT 'a' COLLATE BINARY UNION SELECT 'A' COLLATE NOCASE");
  ASSERT_EQ(2U, binary.size());
  EXPECT_EQ("A", TextBytes(binary[0][0]));
  EXPECT_EQ("a", TextBytes(binary[1][0]));

  const auto mixed = execute("SELECT 1 UNION SELECT 2 EXCEPT SELECT 1");
  ASSERT_EQ(1U, mixed.size());
  EXPECT_EQ(2, mixed[0][0].integer_value());

  const auto sorted = execute("SELECT 3 UNION SELECT 1 UNION SELECT 2");
  ASSERT_EQ(3U, sorted.size());
  EXPECT_EQ(1, sorted[0][0].integer_value());
  EXPECT_EQ(2, sorted[1][0].integer_value());
  EXPECT_EQ(3, sorted[2][0].integer_value());

  const auto distinct_arm = execute("SELECT DISTINCT 1 FROM items UNION SELECT 2");
  ASSERT_EQ(2U, distinct_arm.size());
  EXPECT_EQ(1, distinct_arm[0][0].integer_value());
  EXPECT_EQ(2, distinct_arm[1][0].integer_value());

  callback_count = 0;
  const BytecodeProgram distinct_union = LowerOrThrow(
      "SELECT 'x' COLLATE NOCASE "
      "UNION SELECT DISTINCT reverse_text_representative() FROM items",
      catalog, custom.Binder());
  const auto distinct_union_rows = ExecuteRows(distinct_union, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(3U, distinct_union_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_union_rows[0][0]));
  EXPECT_EQ("B", TextBytes(distinct_union_rows[1][0]));
  EXPECT_EQ("x", TextBytes(distinct_union_rows[2][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram distinct_intersect = LowerOrThrow(
      "SELECT DISTINCT reverse_text_representative() FROM items "
      "INTERSECT SELECT 'a' COLLATE NOCASE",
      catalog, custom.Binder());
  const auto distinct_intersect_rows = ExecuteRows(
      distinct_intersect, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, distinct_intersect_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_intersect_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram distinct_except = LowerOrThrow(
      "SELECT DISTINCT reverse_text_representative() FROM items "
      "EXCEPT SELECT 'B' COLLATE NOCASE",
      catalog, custom.Binder());
  const auto distinct_except_rows = ExecuteRows(
      distinct_except, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, distinct_except_rows.size());
  EXPECT_EQ("a", TextBytes(distinct_except_rows[0][0]));
  EXPECT_EQ(3U, callback_count);

  const auto mixed_union_all = execute("SELECT 1 UNION SELECT 2 UNION ALL SELECT 2");
  ASSERT_EQ(3U, mixed_union_all.size());
  EXPECT_EQ(1, mixed_union_all[0][0].integer_value());
  EXPECT_EQ(2, mixed_union_all[1][0].integer_value());
  EXPECT_EQ(2, mixed_union_all[2][0].integer_value());

  const auto global_limit = execute("SELECT 1 UNION SELECT 2 UNION ALL SELECT 3 LIMIT 2 OFFSET 1");
  ASSERT_EQ(2U, global_limit.size());
  EXPECT_EQ(2, global_limit[0][0].integer_value());
  EXPECT_EQ(3, global_limit[1][0].integer_value());

  const auto collapsed_union_all = execute("SELECT 1.0 UNION ALL SELECT 1 UNION SELECT 2");
  ASSERT_EQ(2U, collapsed_union_all.size());
  EXPECT_EQ(SqlValueType::Real, collapsed_union_all[0][0].type());
  EXPECT_EQ(1.0, collapsed_union_all[0][0].real_value());
  EXPECT_EQ(2, collapsed_union_all[1][0].integer_value());

  const auto table_rows = execute("SELECT name FROM items UNION SELECT name FROM items WHERE id=2");
  ASSERT_EQ(3U, table_rows.size());
  EXPECT_EQ("alpha", TextBytes(table_rows[0][0]));
  EXPECT_EQ("beta", TextBytes(table_rows[1][0]));
  EXPECT_EQ("gamma", TextBytes(table_rows[2][0]));

  const auto without_rowid_rows = execute("SELECT a FROM wr INTERSECT SELECT a FROM wr");
  ASSERT_EQ(2U, without_rowid_rows.size());
  EXPECT_EQ("left", TextBytes(without_rowid_rows[0][0]));
  EXPECT_EQ("right", TextBytes(without_rowid_rows[1][0]));

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                }));
  const BytecodeProgram file_program =
      LowerOrThrow("SELECT 3 UNION SELECT 1 UNION SELECT 2", catalog);
  const auto file_rows = ExecuteRows(file_program, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &file);
  ASSERT_EQ(3U, file_rows.size());
  EXPECT_EQ(1, file_rows[0][0].integer_value());
  EXPECT_EQ(2, file_rows[1][0].integer_value());
  EXPECT_EQ(3, file_rows[2][0].integer_value());

  const BytecodeProgram file_intersect =
      LowerOrThrow("SELECT 1 UNION SELECT 2 INTERSECT SELECT 2 INTERSECT SELECT 2", catalog);
  const auto file_intersect_rows = ExecuteRows(
      file_intersect, *pager_database, catalog->version().generation, VmEnvironment::Core(), &file);
  ASSERT_EQ(1U, file_intersect_rows.size());
  EXPECT_EQ(2, file_intersect_rows[0][0].integer_value());

  const BytecodeProgram missing_program = LowerOrThrow("SELECT 1 UNION SELECT 2", catalog);
  Vm streaming = TakeValue(Vm::Create(missing_program, VmEnvironment::Core()));
  RequireStatus(streaming.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(1, streaming.row()[0].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(streaming.Step()));
  EXPECT_EQ(2, streaming.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(streaming.Step()));
  const BytecodeProgram required_sort =
      LowerOrThrow("SELECT id+0 FROM items UNION SELECT 2", catalog);
  Vm missing = TakeValue(Vm::Create(required_sort, VmEnvironment::Core()));
  RequireStatus(missing.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto missing_storage = missing.Step();
  ASSERT_FALSE(missing_storage.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_storage.error().code());
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, SuppressesEmptySetRightArmsAndKeepsNativeUnionErrors) {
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

  for (const std::string_view sql : {
           "SELECT 1 WHERE 0 EXCEPT SELECT failing()",
           "SELECT 1 WHERE 0 INTERSECT SELECT failing()",
       }) {
    SCOPED_TRACE(sql);
    callback_count = 0;
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    EXPECT_TRUE(
        ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm(), &memory)
            .empty());
    EXPECT_EQ(0U, callback_count);
  }

  const BytecodeProgram empty_intersect =
      LowerOrThrow("SELECT 1 WHERE 0 INTERSECT SELECT failing()", catalog, custom.Binder());
  const std::vector<InstructionKind> empty_intersect_kinds = InstructionKinds(empty_intersect);
  EXPECT_EQ(2U, empty_intersect.coroutines().size());
  EXPECT_EQ(0, std::ranges::count(empty_intersect_kinds, InstructionKind::OpenRelation));
  EXPECT_EQ(4, std::ranges::count(empty_intersect_kinds, InstructionKind::ResumeCoroutine));
  EXPECT_EQ(2, std::ranges::count(empty_intersect_kinds, InstructionKind::YieldCoroutine));

  const BytecodeProgram distinct_right = LowerOrThrow(
      "SELECT 1 INTERSECT "
      "SELECT DISTINCT reverse_text_representative() FROM items",
      catalog, custom.Binder());
  const std::vector<InstructionKind> distinct_right_kinds = InstructionKinds(distinct_right);
  std::vector<std::size_t> relation_opens;
  for (std::size_t index = 0; index < distinct_right_kinds.size(); ++index) {
    if (distinct_right_kinds[index] == InstructionKind::OpenRelation) {
      relation_opens.push_back(index);
    }
  }
  const auto first_relation_close =
      std::ranges::find(distinct_right_kinds, InstructionKind::CloseRelation);
  ASSERT_EQ(1U, relation_opens.size());
  ASSERT_NE(distinct_right_kinds.end(), first_relation_close);
  EXPECT_GT(
      static_cast<std::size_t>(std::distance(distinct_right_kinds.begin(), first_relation_close)),
      relation_opens[0]);
  EXPECT_TRUE(distinct_right.coroutine_owner(RelationId{0}).has_value());

  callback_count = 0;
  const BytecodeProgram ordinary =
      LowerOrThrow("SELECT 1 UNION SELECT failing()", catalog, custom.Binder());
  Vm ordinary_vm = TakeValue(Vm::Create(ordinary, custom.Vm()));
  RequireStatus(ordinary_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto failed = ordinary_vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero =
      LowerOrThrow("SELECT failing() UNION SELECT failing() LIMIT 0", catalog, custom.Binder());
  EXPECT_TRUE(
      ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm()).empty());
  EXPECT_EQ(0U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, PreservesExactUnionLimitOneShortCircuitClassifier) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 127}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  for (const std::string_view limit : {"1", "+1", "(1)", "-(-1)"}) {
    SCOPED_TRACE(limit);
    callback_count = 0;
    const std::string sql =
        "SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT " + std::string{limit};
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    const auto rows =
        ExecuteRows(program, *pager_database, catalog->version().generation, custom.Vm());
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows[0][0].integer_value());
    EXPECT_EQ(1U, callback_count);
  }

  const BytecodeProgram representative = LowerOrThrow("SELECT 1.0 UNION SELECT 1 LIMIT 1", catalog);
  const auto representative_rows =
      ExecuteRows(representative, *pager_database, catalog->version().generation);
  ASSERT_EQ(1U, representative_rows.size());
  EXPECT_EQ(SqlValueType::Real, representative_rows[0][0].type());
  EXPECT_EQ(1.0, representative_rows[0][0].real_value());

  for (const std::string_view limit : {"1+0", "1.0", "TRUE", "+TRUE", "-(-TRUE)"}) {
    SCOPED_TRACE(limit);
    callback_count = 0;
    const std::string sql =
        "SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT " + std::string{limit};
    const BytecodeProgram program = LowerOrThrow(sql, catalog, custom.Binder());
    Vm vm = TakeValue(Vm::Create(program, custom.Vm()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_GT(callback_count, 1U);
  }

  callback_count = 0;
  const BytecodeProgram parameter =
      LowerOrThrow("SELECT volatile_counter() FROM items UNION SELECT failing() LIMIT ?1", catalog,
                   custom.Binder());
  Vm parameter_vm = TakeValue(Vm::Create(parameter, custom.Vm()));
  RequireStatus(parameter_vm.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(parameter_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto parameter_failure = parameter_vm.Step();
  ASSERT_FALSE(parameter_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, parameter_failure.error().code());
  EXPECT_GT(callback_count, 1U);

  callback_count = 0;
  const BytecodeProgram empty_left = LowerOrThrow(
      "SELECT 1 WHERE 0 UNION SELECT volatile_counter() LIMIT 1", catalog, custom.Binder());
  const auto empty_left_rows =
      ExecuteRows(empty_left, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, empty_left_rows.size());
  EXPECT_EQ(1, empty_left_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram resumed = LowerOrThrow(
      "SELECT 2 EXCEPT SELECT 1 UNION SELECT failing() LIMIT 1", catalog, custom.Binder());
  const auto resumed_rows =
      ExecuteRows(resumed, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, resumed_rows.size());
  EXPECT_EQ(2, resumed_rows[0][0].integer_value());
  EXPECT_EQ(0U, callback_count);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsUnorderedSetParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 131}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program =
      LowerOrThrow("VALUES(?1),(?2) UNION SELECT ?3 LIMIT 2 OFFSET 1", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const auto run = [&](std::int64_t first, std::int64_t second, std::int64_t third) {
    RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(first)));
    RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(second)));
    RequireStatus(vm.Bind(ParameterId{2}, SqlValue::Integer(third)));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, catalog->version().generation, memory}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(second, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(third, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  run(1, 2, 3);
  RequireStatus(vm.Reset());
  run(4, 5, 6);
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersSimpleDistinctIntoMembershipAndOptionalOrderingBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram simple = LowerOrThrow("SELECT DISTINCT name FROM items", catalog);
  ASSERT_EQ(1U, simple.relations().size());
  EXPECT_TRUE(simple.sorters().empty());
  const OrderingRecordDescriptor& membership = simple.relations().front();
  EXPECT_EQ(1U, membership.field_count);
  EXPECT_EQ(1U, membership.key_field_count);
  ASSERT_EQ(1U, membership.key_columns.size());
  EXPECT_EQ("BINARY", simple.symbol(membership.key_columns[0].collation));
  const std::vector<InstructionKind> simple_kinds = InstructionKinds(simple);
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::InsertRelation)));
  EXPECT_EQ(1U, static_cast<std::size_t>(
                    std::ranges::count(simple_kinds, InstructionKind::CloseRelation)));

  const CustomEnvironment custom;
  const BytecodeProgram ordered = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items ORDER BY volatile_counter()", catalog, custom.Binder());
  ASSERT_EQ(1U, ordered.relations().size());
  ASSERT_EQ(1U, ordered.sorters().size());
  EXPECT_TRUE(ordered.top_ns().empty());
  const auto relation_insert =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<InsertRelationInstruction>(instruction);
      });
  const auto hidden_call =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<CallScalarInstruction>(instruction);
      });
  const auto sorter_insert =
      std::ranges::find_if(ordered.instructions(), [](const Instruction& instruction) {
        return std::holds_alternative<InsertSorterInstruction>(instruction);
      });
  ASSERT_NE(ordered.instructions().end(), relation_insert);
  ASSERT_NE(ordered.instructions().end(), hidden_call);
  ASSERT_NE(ordered.instructions().end(), sorter_insert);
  EXPECT_LT(relation_insert, hidden_call);
  EXPECT_LT(hidden_call, sorter_insert);
}

TEST(ReadLowering, ExecutesSimpleDistinctRepresentativesLimitsOrderingAndCleanup) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 97}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram representative =
      LowerOrThrow("SELECT DISTINCT numeric_representative() FROM items", catalog, custom.Binder());
  const auto representative_rows = ExecuteRows(representative, *pager_database,
                                               catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, representative_rows.size());
  EXPECT_EQ(SqlValueType::Integer, representative_rows[0][0].type());
  EXPECT_EQ(1, representative_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram nulls = LowerOrThrow("SELECT DISTINCT NULL FROM items", catalog);
  const auto null_rows = ExecuteRows(nulls, *pager_database, catalog->version().generation,
                                     VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, null_rows.size());
  EXPECT_EQ(SqlValueType::Null, null_rows[0][0].type());

  const BytecodeProgram offset_after_membership =
      LowerOrThrow("SELECT DISTINCT 1 FROM items LIMIT 1 OFFSET 1", catalog);
  EXPECT_TRUE(ExecuteRows(offset_after_membership, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &memory)
                  .empty());

  const BytecodeProgram source_free = LowerOrThrow("SELECT DISTINCT 7", catalog);
  const auto source_free_rows = ExecuteRows(
      source_free, *pager_database, catalog->version().generation, VmEnvironment::Core(), &memory);
  ASSERT_EQ(1U, source_free_rows.size());
  EXPECT_EQ(7, source_free_rows[0][0].integer_value());

  callback_count = 0;
  const BytecodeProgram collated =
      LowerOrThrow("SELECT DISTINCT text_representative() COLLATE NOCASE FROM items ORDER BY 1",
                   catalog, custom.Binder());
  const auto collated_rows =
      ExecuteRows(collated, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(2U, collated_rows.size());
  EXPECT_EQ("A", TextBytes(collated_rows[0][0]));
  EXPECT_EQ("B", TextBytes(collated_rows[1][0]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram zero = LowerOrThrow(
      "SELECT DISTINCT failing() FROM items LIMIT 0 OFFSET failing()", catalog, custom.Binder());
  Vm zero_without_storage = TakeValue(Vm::Create(zero, custom.Vm()));
  RequireStatus(zero_without_storage.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Done, TakeValue(zero_without_storage.Step()));
  EXPECT_EQ(0U, callback_count);

  callback_count = 0;
  const BytecodeProgram limited = LowerOrThrow(
      "SELECT DISTINCT volatile_counter() FROM items LIMIT 1", catalog, custom.Binder());
  const auto limited_rows =
      ExecuteRows(limited, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, limited_rows.size());
  EXPECT_EQ(1, limited_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram hidden = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items ORDER BY volatile_counter()", catalog, custom.Binder());
  const auto hidden_rows =
      ExecuteRows(hidden, *pager_database, catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, hidden_rows.size());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram ordered_limit =
      LowerOrThrow("SELECT DISTINCT volatile_counter()%2 FROM items ORDER BY 1 LIMIT 1", catalog,
                   custom.Binder());
  const auto ordered_limit_rows = ExecuteRows(ordered_limit, *pager_database,
                                              catalog->version().generation, custom.Vm(), &memory);
  ASSERT_EQ(1U, ordered_limit_rows.size());
  EXPECT_EQ(0, ordered_limit_rows[0][0].integer_value());
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  const BytecodeProgram later_error =
      LowerOrThrow("SELECT DISTINCT fail_after_one(name) FROM items", catalog, custom.Binder());
  Vm later_error_vm = TakeValue(Vm::Create(later_error, custom.Vm()));
  RequireStatus(later_error_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(later_error_vm.Step()));
  EXPECT_EQ(1, later_error_vm.row()[0].integer_value());
  const auto failed_after_row = later_error_vm.Step();
  ASSERT_FALSE(failed_after_row.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed_after_row.error().code());
  EXPECT_EQ(2U, callback_count);

  const TemporaryStorageFactory file =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));
  const BytecodeProgram file_program =
      LowerOrThrow("SELECT DISTINCT name FROM items ORDER BY name", catalog);
  EXPECT_EQ(3U, ExecuteRows(file_program, *pager_database, catalog->version().generation,
                            VmEnvironment::Core(), &file)
                    .size());

  Vm missing = TakeValue(Vm::Create(representative, custom.Vm()));
  RequireStatus(missing.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  const auto missing_storage = missing.Step();
  ASSERT_FALSE(missing_storage.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_storage.error().code());

  const BytecodeProgram empty_guard = LowerOrThrow(
      "SELECT DISTINCT 1 FROM items WHERE id<0 AND abs(-9223372036854775808)", catalog);
  Vm empty_guard_vm = TakeValue(Vm::Create(empty_guard, VmEnvironment::Core()));
  RequireStatus(empty_guard_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  const auto guard_failure = empty_guard_vm.Step();
  ASSERT_FALSE(guard_failure.has_value());
  EXPECT_EQ(ErrorCode::Generic, guard_failure.error().code());
  EXPECT_EQ("integer overflow", guard_failure.error().message());
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, ResetsAndRebindsSimpleDistinctParameters) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 101}));
  const TemporaryStorageFactory memory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  const BytecodeProgram program = LowerOrThrow("SELECT DISTINCT ?1 FROM items LIMIT ?2", catalog);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));

  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(5)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(5, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(7)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation, memory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(7, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersAndExecutesOrderedStreamDistinctWithoutRelationOrTempStorage) {
  const CatalogSnapshotPtr indexed = NameIndexedMutationCatalog();
  const BytecodeProgram ordered_distinct = LowerOrThrow("SELECT DISTINCT name FROM items", indexed);
  EXPECT_TRUE(ordered_distinct.relations().empty());
  EXPECT_TRUE(ordered_distinct.sorters().empty());
  ASSERT_EQ(1U, ordered_distinct.record_comparisons().size());
  const std::vector<InstructionKind> kinds = InstructionKinds(ordered_distinct);
  EXPECT_EQ(0U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenRelation)));
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertRelation)));
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseRelation)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CompareRecords)));

  // Rowid-ordered DISTINCT also emits kCompareRecords without opening an ephemeral relation,
  // and executes cleanly even without a TemporaryStorageFactory attached.
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));

  const BytecodeProgram rowid_distinct =
      LowerOrThrow("SELECT DISTINCT id FROM items NOT INDEXED", catalog);
  EXPECT_TRUE(rowid_distinct.relations().empty());
  ASSERT_EQ(1U, rowid_distinct.record_comparisons().size());
  const auto rows = ExecuteRows(rowid_distinct, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), nullptr);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ(3, rows[2][0].integer_value());

  // Reset and re-execute with LIMIT and OFFSET to verify distinct_has_previous reinitialization.
  const BytecodeProgram bounded =
      LowerOrThrow("SELECT DISTINCT id FROM items NOT INDEXED LIMIT ?1 OFFSET ?2", catalog);
  EXPECT_TRUE(bounded.relations().empty());
  Vm vm = TakeValue(Vm::Create(bounded, VmEnvironment::Core()));
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(1)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(1)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(ParameterId{0}, SqlValue::Integer(2)));
  RequireStatus(vm.Bind(ParameterId{1}, SqlValue::Integer(0)));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(1, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(ReadLowering, LowersRuntimeLimitOrderByIntoTopNAndExternalFallbackBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram program =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT ?1 OFFSET ?2", catalog);

  ASSERT_EQ(1U, program.sorters().size());
  ASSERT_EQ(1U, program.top_ns().size());
  EXPECT_EQ(program.sorters()[0].field_count, program.top_ns()[0].field_count);
  EXPECT_EQ(program.sorters()[0].key_field_count, program.top_ns()[0].key_field_count);
  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenTopN)));
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::CheckTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::InsertTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::RewindTopN), kinds.end());
  EXPECT_NE(std::ranges::find(kinds, InstructionKind::RewindSorter), kinds.end());
}

TEST(ReadLowering, LowersConstantPositiveLimitOrderByWithoutDeadSorterFallback) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram simple =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT 5", catalog);
  EXPECT_TRUE(simple.sorters().empty());
  ASSERT_EQ(1U, simple.top_ns().size());
  const std::vector<InstructionKind> simple_kinds = InstructionKinds(simple);
  EXPECT_EQ(
      0U, static_cast<std::size_t>(std::ranges::count(simple_kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(simple_kinds, InstructionKind::OpenTopN)));

  const BytecodeProgram with_offset =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT 2 OFFSET 1", catalog);
  EXPECT_TRUE(with_offset.sorters().empty());
  ASSERT_EQ(1U, with_offset.top_ns().size());

  // Joined single-core ORDER BY ... LIMIT <const> (active_core_order_) also avoids dead Sorter.
  const BytecodeProgram joined = LowerOrThrow(
      "SELECT a.id, b.name FROM items a JOIN items b ON a.id = b.id ORDER BY b.name DESC LIMIT 3",
      catalog);
  EXPECT_TRUE(joined.sorters().empty());
  ASSERT_EQ(1U, joined.top_ns().size());

  // Large constant bounds (> 4096) bypass BoundedTopN and use sequential external Sorter directly.
  const BytecodeProgram large_offset =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT 64 OFFSET 60000", catalog);
  ASSERT_EQ(1U, large_offset.sorters().size());
  EXPECT_TRUE(large_offset.top_ns().empty());
  const std::vector<InstructionKind> large_kinds = InstructionKinds(large_offset);
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(large_kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(0U,
            static_cast<std::size_t>(std::ranges::count(large_kinds, InstructionKind::OpenTopN)));

  // Non-positive or overflowing constant limits keep the Sorter fallback path intact.
  const BytecodeProgram negative =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name LIMIT -1", catalog);
  EXPECT_EQ(1U, negative.sorters().size());
  EXPECT_EQ(1U, negative.top_ns().size());

  const BytecodeProgram overflowing = LowerOrThrow(
      "SELECT id, name FROM items ORDER BY name LIMIT 9223372036854775807 OFFSET 1", catalog);
  EXPECT_EQ(1U, overflowing.sorters().size());
  EXPECT_EQ(1U, overflowing.top_ns().size());
}

TEST(ReadLowering, SharesReadCompletionAcrossNoncoveringIndexScanExits) {
  const CatalogSnapshotPtr catalog = NameIndexedMutationCatalog();
  // Noncovering index scan with GROUP BY has multiple exits (exhausted, first_end, missing,
  // closed); sharing completion emits a single grouped drain rather than duplicating it 4x.
  const BytecodeProgram grouped = LowerOrThrow(
      "SELECT Name, SUM(Score), COUNT(*) FROM Items "
      "WHERE Name >= 'a' AND Name <= 'z' GROUP BY Name HAVING COUNT(*) > 0",
      catalog);
  const std::vector<InstructionKind> kinds = InstructionKinds(grouped);
  EXPECT_LE(static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseAggregate)),
            4U);
  EXPECT_LE(static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::Halt)), 1U);

  const BytecodeProgram ordered = LowerOrThrow(
      "SELECT Name, Score FROM Items WHERE Name >= 'a' AND Name <= 'z' ORDER BY Score DESC",
      catalog);
  const std::vector<InstructionKind> ord_kinds = InstructionKinds(ordered);
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(ord_kinds, InstructionKind::RewindSorter)));
  EXPECT_EQ(1U,
            static_cast<std::size_t>(std::ranges::count(ord_kinds, InstructionKind::CloseSorter)));
}

TEST(ReadLowering, LowersExternalOrderByIntoVerifiedSorterBytecode) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const BytecodeProgram program =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name DESC NULLS FIRST", catalog);

  ASSERT_EQ(1U, program.sorters().size());
  const OrderingRecordDescriptor& sorter = program.sorters().front();
  EXPECT_EQ(2U, sorter.field_count);
  EXPECT_EQ(1U, sorter.key_field_count);
  ASSERT_EQ(1U, sorter.key_columns.size());
  EXPECT_EQ("BINARY", program.symbol(sorter.key_columns[0].collation));
  EXPECT_EQ(BytecodeSortOrder::Descending, sorter.key_columns[0].order);
  EXPECT_EQ(BytecodeNullPlacement::First, sorter.key_columns[0].null_placement);

  const std::vector<InstructionKind> kinds = InstructionKinds(program);
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::OpenSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::InsertSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::RewindSorter)));
  EXPECT_EQ(2U,
            static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::ReadSorterField)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::NextSorter)));
  EXPECT_EQ(1U, static_cast<std::size_t>(std::ranges::count(kinds, InstructionKind::CloseSorter)));

  const auto insert = std::ranges::find_if(program.instructions(), [](const Instruction& value) {
    return std::holds_alternative<InsertSorterInstruction>(value);
  });
  ASSERT_NE(program.instructions().end(), insert);
  const auto& insert_operation = std::get<InsertSorterInstruction>(*insert);
  std::optional<std::size_t> payload_copy;
  std::optional<std::size_t> key_copy;
  std::size_t insert_index = 0;
  for (auto current = program.instructions().begin(); current != insert;
       ++current, ++insert_index) {
    const auto* copy = std::get_if<CopyInstruction>(&*current);
    if (copy == nullptr) {
      continue;
    }
    if (copy->output.value() == insert_operation.first_value.value()) {
      key_copy = insert_index;
    } else if (copy->output.value() == insert_operation.first_value.value() + 1U) {
      payload_copy = insert_index;
    }
  }
  ASSERT_TRUE(payload_copy.has_value());
  ASSERT_TRUE(key_copy.has_value());
  EXPECT_LT(*payload_copy, *key_copy);
  const auto rewind = std::ranges::find(kinds, InstructionKind::RewindSorter) - kinds.begin();
  EXPECT_LT(insert_index, static_cast<std::size_t>(rewind));

  std::vector<std::uint32_t> output_fields;
  for (const Instruction& instruction : program.instructions()) {
    if (const auto* read = std::get_if<ReadSorterFieldInstruction>(&instruction); read != nullptr) {
      output_fields.push_back(read->field);
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{1, 0}), output_fields);
}

TEST(ReadLowering, ExecutesExternalOrderByWithPmaSpillAndEmptyInputs) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 83}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));

  const BytecodeProgram ordered =
      LowerOrThrow("SELECT id, name FROM items ORDER BY name||'' DESC", catalog);
  const auto rows = ExecuteRows(ordered, *pager_database, catalog->version().generation,
                                VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(3, rows[0][0].integer_value());
  EXPECT_EQ("gamma", TextBytes(rows[0][1]));
  EXPECT_EQ(2, rows[1][0].integer_value());
  EXPECT_EQ("beta", TextBytes(rows[1][1]));
  EXPECT_EQ(1, rows[2][0].integer_value());
  EXPECT_EQ("alpha", TextBytes(rows[2][1]));

  const BytecodeProgram empty =
      LowerOrThrow("SELECT name FROM items WHERE 0 ORDER BY name||''", catalog);
  EXPECT_TRUE(ExecuteRows(empty, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());
}

TEST(ReadLowering, ExecutesOrderByForSourceFreeGuardFilterAndLookupPlans) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 89}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));
  const CustomEnvironment custom;

  callback_count = 0;
  const BytecodeProgram source_free = LowerOrThrow(
      "SELECT volatile_counter() AS value ORDER BY value, value DESC", catalog, custom.Binder());
  ASSERT_FALSE(source_free.requires_database_snapshot());
  ASSERT_EQ(1U, source_free.sorters().size());
  EXPECT_EQ(2U, source_free.sorters()[0].field_count);
  std::vector<std::uint32_t> source_free_output_fields;
  for (const Instruction& instruction : source_free.instructions()) {
    if (const auto* read = std::get_if<ReadSorterFieldInstruction>(&instruction); read != nullptr) {
      source_free_output_fields.push_back(read->field);
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{1}), source_free_output_fields);
  const auto source_free_rows = ExecuteRows(
      source_free, *pager_database, catalog->version().generation, custom.Vm(), &temporary_storage);
  ASSERT_EQ(1U, source_free_rows.size());
  EXPECT_EQ(2, source_free_rows[0][0].integer_value());
  EXPECT_EQ(2U, callback_count);

  callback_count = 0;
  const BytecodeProgram source_free_limited = LowerOrThrow(
      "SELECT volatile_counter() AS value ORDER BY value LIMIT 1", catalog, custom.Binder());
  const auto source_free_limited_rows =
      ExecuteRows(source_free_limited, *pager_database, catalog->version().generation, custom.Vm(),
                  &temporary_storage);
  ASSERT_EQ(1U, source_free_limited_rows.size());
  EXPECT_EQ(1, source_free_limited_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);

  callback_count = 0;
  const BytecodeProgram evaluation_order = LowerOrThrow(
      "SELECT volatile_counter() AS payload FROM items "
      "WHERE rowid=1 ORDER BY volatile_counter()+0",
      catalog, custom.Binder());
  const auto evaluation_rows =
      ExecuteRows(evaluation_order, *pager_database, catalog->version().generation, custom.Vm(),
                  &temporary_storage);
  ASSERT_EQ(1U, evaluation_rows.size());
  EXPECT_EQ(1, evaluation_rows[0][0].integer_value());
  EXPECT_EQ(1U, callback_count);
  EXPECT_TRUE(evaluation_order.sorters().empty());
  EXPECT_TRUE(evaluation_order.top_ns().empty());

  const BytecodeProgram rejected_guard = LowerOrThrow(
      "SELECT name FROM items WHERE stable_guard(1)=0 ORDER BY name", catalog, custom.Binder());
  EXPECT_TRUE(ExecuteRows(rejected_guard, *pager_database, catalog->version().generation,
                          custom.Vm(), &temporary_storage)
                  .empty());
  const BytecodeProgram rejected_guard_limited =
      LowerOrThrow("SELECT name FROM items WHERE stable_guard(1)=0 ORDER BY name LIMIT 1", catalog,
                   custom.Binder());
  EXPECT_TRUE(ExecuteRows(rejected_guard_limited, *pager_database, catalog->version().generation,
                          custom.Vm(), &temporary_storage)
                  .empty());

  const BytecodeProgram rejected_filter =
      LowerOrThrow("SELECT name FROM items WHERE id<0 ORDER BY name", catalog);
  EXPECT_TRUE(ExecuteRows(rejected_filter, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());
  const BytecodeProgram rejected_filter_limited =
      LowerOrThrow("SELECT name FROM items WHERE id<0 ORDER BY name LIMIT 1", catalog);
  EXPECT_TRUE(ExecuteRows(rejected_filter_limited, *pager_database, catalog->version().generation,
                          VmEnvironment::Core(), &temporary_storage)
                  .empty());

  const BytecodeProgram lookup =
      LowerOrThrow("SELECT id, name FROM items WHERE rowid=2 ORDER BY name DESC", catalog);
  const auto lookup_rows = ExecuteRows(lookup, *pager_database, catalog->version().generation,
                                       VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, lookup_rows.size());
  EXPECT_EQ(2, lookup_rows[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(lookup_rows[0][1]));
  const BytecodeProgram limited_lookup =
      LowerOrThrow("SELECT id, name FROM items WHERE rowid=2 ORDER BY name DESC LIMIT 1", catalog);
  const auto limited_lookup_rows =
      ExecuteRows(limited_lookup, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(1U, limited_lookup_rows.size());
  EXPECT_EQ("beta", TextBytes(limited_lookup_rows[0][1]));
}

TEST(ReadLowering, ExecutesExternalOrderByAcrossCoveringAndNoncoveringIndexScans) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, IndexFixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 101}));
  const TemporaryStorageFactory temporary_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));

  const BytecodeProgram covering = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC",
      catalog);
  ASSERT_EQ(1U, covering.cursors().size());
  const auto covering_rows = ExecuteRows(covering, *pager_database, catalog->version().generation,
                                         VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(4U, covering_rows.size());
  for (std::size_t index = 0; index < covering_rows.size(); ++index) {
    const std::int64_t expected = 13 - static_cast<std::int64_t>(index);
    EXPECT_EQ(expected, covering_rows[index][0].integer_value());
    EXPECT_EQ(expected, covering_rows[index][1].integer_value());
  }

  const BytecodeProgram noncovering = LowerOrThrow(
      "SELECT id, payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC",
      catalog);
  ASSERT_EQ(2U, noncovering.cursors().size());
  const auto noncovering_rows =
      ExecuteRows(noncovering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(4U, noncovering_rows.size());
  for (std::size_t index = 0; index < noncovering_rows.size(); ++index) {
    EXPECT_EQ(13 - static_cast<std::int64_t>(index), noncovering_rows[index][0].integer_value());
    EXPECT_EQ(128U, BlobBytes(noncovering_rows[index][1]).size());
  }

  const BytecodeProgram limited_covering = LowerOrThrow(
      "SELECT id, score FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC LIMIT 2 OFFSET 1",
      catalog);
  ASSERT_EQ(1U, limited_covering.cursors().size());
  const auto limited_covering_rows =
      ExecuteRows(limited_covering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, limited_covering_rows.size());
  EXPECT_EQ(12, limited_covering_rows[0][0].integer_value());
  EXPECT_EQ(11, limited_covering_rows[1][0].integer_value());

  const BytecodeProgram limited_noncovering = LowerOrThrow(
      "SELECT id, payload FROM items "
      "WHERE category>='category-000a' AND category<'category-000e' "
      "ORDER BY id DESC LIMIT 2 OFFSET 1",
      catalog);
  ASSERT_EQ(2U, limited_noncovering.cursors().size());
  const auto limited_noncovering_rows =
      ExecuteRows(limited_noncovering, *pager_database, catalog->version().generation,
                  VmEnvironment::Core(), &temporary_storage);
  ASSERT_EQ(2U, limited_noncovering_rows.size());
  EXPECT_EQ(12, limited_noncovering_rows[0][0].integer_value());
  EXPECT_EQ(11, limited_noncovering_rows[1][0].integer_value());
}

TEST(ReadLowering, PublishesInputOrderedRowsWithoutTemporaryFactory) {
  NativeVfs vfs;
  auto database = TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  RequireStatus(database->pager().BeginRead());
  const auto catalog = TakeValue(LoadCatalog(*database, CatalogLoadOptions{.generation = 103}));
  const CustomEnvironment custom;
  const auto program = LowerOrThrow(
      "SELECT volatile_counter() AS payload,name FROM items ORDER BY name LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  EXPECT_TRUE(program.sorters().empty());
  EXPECT_TRUE(program.top_ns().empty());
  callback_count = 0;
  const std::array<SqlValue, 2> parameters{SqlValue::Integer(1), SqlValue::Integer(1)};
  const auto rows = ExecuteRows(program, *database, catalog->version().generation, custom.Vm(),
                                nullptr, parameters);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(rows[0][1]));
  EXPECT_EQ(1U, callback_count);
}

TEST(ReadLowering, ExecutesRuntimeLimitOrderByStrategiesAndLazyPayloadEvaluation) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const CatalogSnapshotPtr catalog =
      TakeValue(LoadCatalog(*pager_database, CatalogLoadOptions{.generation = 103}));
  const TemporaryStorageFactory memory_storage =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));
  const CustomEnvironment custom;
  const BytecodeProgram program = LowerOrThrow(
      "SELECT volatile_counter() AS payload, name FROM items "
      "ORDER BY name||'' LIMIT ?1 OFFSET ?2",
      catalog, custom.Binder());
  EXPECT_FALSE(program.sorters().empty());

  callback_count = 0;
  std::array<SqlValue, 2> bounded_parameters{
      SqlValue::Integer(1),
      SqlValue::Integer(1),
  };
  const auto bounded = ExecuteRows(program, *pager_database, catalog->version().generation,
                                   custom.Vm(), &memory_storage, bounded_parameters);
  ASSERT_EQ(1U, bounded.size());
  EXPECT_EQ(2, bounded[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(bounded[0][1]));
  EXPECT_EQ(2U, callback_count);

  callback_count = 0;
  std::array<SqlValue, 2> negative_parameters{
      SqlValue::Integer(-1),
      SqlValue::Integer(1),
  };
  const auto negative = ExecuteRows(program, *pager_database, catalog->version().generation,
                                    custom.Vm(), &memory_storage, negative_parameters);
  ASSERT_EQ(2U, negative.size());
  EXPECT_EQ(2, negative[0][0].integer_value());
  EXPECT_EQ("beta", TextBytes(negative[0][1]));
  EXPECT_EQ(3, negative[1][0].integer_value());
  EXPECT_EQ("gamma", TextBytes(negative[1][1]));
  EXPECT_EQ(3U, callback_count);

  callback_count = 0;
  std::array<SqlValue, 2> overflow_parameters{
      SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
      SqlValue::Integer(1),
  };
  const auto overflow = ExecuteRows(program, *pager_database, catalog->version().generation,
                                    custom.Vm(), &memory_storage, overflow_parameters);
  ASSERT_EQ(2U, overflow.size());
  EXPECT_EQ("beta", TextBytes(overflow[0][1]));
  EXPECT_EQ("gamma", TextBytes(overflow[1][1]));
  EXPECT_EQ(3U, callback_count);

  const BytecodeProgram zero =
      LowerOrThrow("SELECT failing() FROM items ORDER BY name||'' LIMIT 0 OFFSET failing()",
                   catalog, custom.Binder());
  callback_count = 0;
  EXPECT_TRUE(ExecuteRows(zero, *pager_database, catalog->version().generation, custom.Vm(),
                          &memory_storage)
                  .empty());
  EXPECT_EQ(0U, callback_count);
  Vm zero_without_storage = TakeValue(Vm::Create(zero, custom.Vm()));
  RequireStatus(zero_without_storage.AttachExecutionContext(
      VmExecutionContext{*pager_database, catalog->version().generation}));
  EXPECT_EQ(VmStep::Done, TakeValue(zero_without_storage.Step()));
}

TEST(ReadLowering, VerifiesNativeCompoundProducerRegions) {
  const auto catalog = TestCatalog();
  for (const std::string_view sql : {
           "SELECT id FROM items WHERE id<=4 AND iif(id=4,abs(-9223372036854775808),1) "
           "UNION SELECT id FROM items WHERE id<=3 LIMIT 2",
           "SELECT 'a' UNION SELECT 'A' UNION ALL SELECT 'b' COLLATE NOCASE",
       }) {
    SCOPED_TRACE(sql);
    const auto program = LowerOrThrow(sql, catalog);
    EXPECT_GE(program.coroutines().size(), 2U);
  }
}

TEST(ReadLowering, LowersConstantRowsIntoVerifiedOwnedPrograms) {
  const CatalogSnapshotPtr catalog = TestCatalog();
  const PhysicalPlan plan = OptimizeOrThrow("SELECT 1 AS answer", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  EXPECT_EQ((SchemaVersionRequirement{.schema_cookie = 31, .generation = 17}),
            lowered->schema_version());
  ASSERT_EQ(1U, lowered->result_columns().size());
  EXPECT_EQ("answer", lowered->result_columns()[0].name);
  EXPECT_EQ(TypeAffinity::None, lowered->result_columns()[0].affinity);
  ASSERT_EQ(1U, lowered->constants().size());
  EXPECT_EQ(1, lowered->constants()[0].integer_value());
  EXPECT_EQ((std::vector<InstructionKind>{
                InstructionKind::LoadConstant,
                InstructionKind::ResultRow,
                InstructionKind::Halt,
            }),
            InstructionKinds(*lowered));
  EXPECT_EQ(lowered->instructions().size(),
            lowered->verification_metrics().reachable_instruction_count);
}

TEST(InsertLowering, EmitsVerifiedWriteProgramAndPreservesDuplicateInputOwnership) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  const PhysicalMutationPlan plan = OptimizeMutationOrThrow(
      "INSERT INTO Items(Name,name,rowid,id,Score) VALUES(?1,?2,?3,?4,?5)", catalog);

  LowerPlanResult lowered = LowerPlan(plan);
  ASSERT_TRUE(lowered.has_value()) << lowered.error().detail;
  EXPECT_EQ((SchemaVersionRequirement{.schema_cookie = 0, .generation = 11}),
            lowered->schema_version());
  EXPECT_EQ(ProgramStatementKind::Insert, lowered->statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, lowered->transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, lowered->rollback_mode());
  EXPECT_TRUE(lowered->mutation_result().publishes_changes);
  EXPECT_TRUE(lowered->mutation_result().publishes_last_insert_rowid);
  EXPECT_TRUE(lowered->requires_database_snapshot());
  EXPECT_EQ(5U, lowered->parameter_count());
  EXPECT_TRUE(lowered->cursors().empty());
  EXPECT_TRUE(lowered->result_columns().empty());

  ASSERT_EQ(1U, lowered->write_cursors().size());
  const WriteCursorDescriptor& cursor = lowered->write_cursor(WriteCursorId{0});
  EXPECT_EQ(RootPageNumber{2}, cursor.root_page);
  ASSERT_EQ(3U, cursor.columns.size());
  EXPECT_EQ(std::optional<std::uint32_t>{0}, cursor.rowid_alias);
  EXPECT_TRUE(cursor.columns[0].rowid_alias);
  EXPECT_TRUE(cursor.columns[0].not_null);
  EXPECT_FALSE(cursor.columns[0].default_value.has_value());
  EXPECT_FALSE(cursor.columns[1].default_value.has_value());
  EXPECT_EQ(TypeAffinity::Real, cursor.columns[2].affinity);

  std::vector<std::uint32_t> loaded_parameters;
  for (const Instruction& instruction : lowered->instructions()) {
    if (const auto* load = std::get_if<LoadParameterInstruction>(&instruction); load != nullptr) {
      loaded_parameters.push_back(load->parameter.value());
    }
  }
  EXPECT_EQ((std::vector<std::uint32_t>{0, 4, 3}), loaded_parameters);
  EXPECT_EQ((std::vector{
                InstructionKind::LoadConstant,
                InstructionKind::LoadParameter,
                InstructionKind::LoadParameter,
                InstructionKind::LoadParameter,
                InstructionKind::OpenWrite,
                InstructionKind::ResolveInsertRowId,
                InstructionKind::BuildTableRecord,
                InstructionKind::InsertTable,
                InstructionKind::CloseWrite,
                InstructionKind::Halt,
            }),
            InstructionKinds(*lowered));
}

TEST(MutationLowering, PreservesGuardErrorsBeforeFalsePredicates) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  for (const std::string_view sql :
       {"UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND 0",
        "UPDATE Items SET Score=Score WHERE abs(-9223372036854775808)>0 AND NULL",
        "DELETE FROM Items WHERE abs(-9223372036854775808)>0 AND NULL",
        "UPDATE Items SET Score=Score WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL",
        "DELETE FROM Items WHERE id=1 AND abs(-9223372036854775808)>0 AND NULL"}) {
    SCOPED_TRACE(sql);
    test::WritePagerFixedVfs vfs{false};
    InitializeMutationDatabase(vfs);
    const std::array fields{SqlValue{}, SqlValue::Text("kept"), SqlValue::Real(1.25)};
    InsertRawMutationRow(vfs, 1, fields);
    const BytecodeProgram program = LowerMutationOrThrow(sql, catalog);
    const Result<MutationOutcome> failed = ExecuteMutationProgram(program, vfs);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Generic, failed.error().code());
    EXPECT_EQ("integer overflow", failed.error().message());
    const auto rows = ReadMutationRows(vfs);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ(1, rows.front().first);
    ASSERT_EQ(3U, rows.front().second.size());
    EXPECT_EQ(SqlValueType::Null, rows.front().second[0].type());
    EXPECT_EQ("kept", TextBytes(rows.front().second[1]));
    ExpectReal(rows.front().second[2], 1.25);
  }
}

TEST(MutationLowering, RetainsPriorWorkAfterAnEmptyProgramSchemaGuardFailure) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    bool journaled;
  };
  const std::array cases{
      Case{"UPDATE Items SET Name='unused' WHERE 0", true},
      Case{"DELETE FROM Items WHERE 0", false},
      Case{"UPDATE Items SET Name='unused' WHERE id=99", false},
  };
  for (const Case& test : cases) {
    for (const bool named : {false, true}) {
      for (const bool retry : {false, true}) {
        ExpectMutationSchemaGuardRetainsPriorWork(test.sql, catalog, false, named, retry,
                                                  test.journaled);
      }
    }
  }
}

TEST(MutationLowering, RetainsPriorWorkAfterANoOpSchemaGuardFailure) {
  for (const bool indexed : {false, true}) {
    const CatalogSnapshotPtr catalog = indexed ? IndexedMutationCatalog() : MutationCatalog();
    const std::string_view sql =
        indexed ? "CREATE INDEX IF NOT EXISTS items_name ON Items(no_such_column)"
                : "CREATE TABLE IF NOT EXISTS Items(a UNIQUE)";
    for (const bool named : {false, true}) {
      for (const bool retry : {false, true}) {
        ExpectMutationSchemaGuardRetainsPriorWork(sql, catalog, indexed, named, retry, false);
      }
    }
  }
}

TEST(MutationLowering, PublishesSQLiteStatementJournalEffects) {
  const CatalogSnapshotPtr catalog = MutationCatalog();
  struct Case {
    std::string_view sql;
    ProgramWriteEffects effects;
  };
  const std::array cases{
      Case{"INSERT INTO Items VALUES(1,'x',2)", {false, true}},
      Case{"UPDATE Items SET Name='x' WHERE id=1", {false, true}},
      Case{"UPDATE Items SET Score=2", {true, false}},
      Case{"UPDATE Items SET Score=abs(Score)", {true, true}},
      Case{"UPDATE Items SET id=id+1", {true, true}},
      Case{"UPDATE Items SET Score=2 WHERE 0", {true, false}},
      Case{"UPDATE Items SET Name='x' WHERE 0", {true, true}},
      Case{"UPDATE Items SET id=id+1 WHERE NULL", {true, true}},
      Case{"UPDATE Items SET Score=abs(Score) WHERE NULL AND id=1", {false, true}},
      Case{"DELETE FROM Items WHERE id=1", {false, false}},
      Case{"DELETE FROM Items WHERE 0", {true, false}},
      Case{"DELETE FROM Items WHERE NULL AND abs(Score)>1", {true, true}},
      Case{"DELETE FROM Items WHERE Score>1", {true, false}},
      Case{"DELETE FROM Items WHERE abs(Score)>1", {true, true}},
      Case{"CREATE TABLE Added(id INTEGER)", {true, true}},
      Case{"CREATE TABLE IF NOT EXISTS Items(id INTEGER)", {false, false}},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.sql);
    const BytecodeProgram program = LowerMutationOrThrow(test_case.sql, catalog);
    EXPECT_EQ(test_case.effects, program.write_effects());
    EXPECT_EQ(test_case.effects.multi_write && test_case.effects.may_abort,
              program.uses_statement_journal());
  }
}
}  // namespace
}  // namespace modern_sqlite
