#include "tests/unit/vm/vm_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace vm_test_support;

TEST(VmWriteTest, DeletesAllRowsThroughOnePassMutationCursor) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, -3, "negative");
  InsertDirectWriteRow(vfs, 1, "first");
  InsertDirectWriteRow(vfs, 3, "third");

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
        }));
    const BytecodeProgram program = TableDeleteScanProgram();
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(3U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  EXPECT_TRUE(ReadWriteTableRows(vfs).empty());

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
        }));
    const BytecodeProgram program = TableDeleteScanProgram();
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }
}

TEST(VmWriteTest, UpdatesAllRowsThroughOnePassMutationCursor) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, -3, "negative");
  InsertDirectWriteRow(vfs, 1, "first");
  InsertDirectWriteRow(vfs, 3, "third");

  std::vector<SqlValue> fields;
  fields.emplace_back();
  fields.push_back(SqlValue::Text("updated"));
  const ByteBuffer record = TakeValue(EncodeRecord(fields));
  const BytecodeProgram program =
      TableUpdateScanProgram(SqlValue::Blob(ByteBuffer::CopyOf(record.view())));

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(3U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  const auto rows = ReadWriteTableRows(vfs);
  ASSERT_EQ(3U, rows.size());
  EXPECT_EQ(-3, rows[0].first);
  EXPECT_EQ(1, rows[1].first);
  EXPECT_EQ(3, rows[2].first);
  for (const auto& [rowid, values] : rows) {
    static_cast<void>(rowid);
    ASSERT_EQ(2U, values.size());
    ExpectText(values[1], "updated");
  }

  test::WritePagerFixedVfs empty_vfs{false};
  static_cast<void>(InitializedWriteDatabase(empty_vfs));
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(empty_vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    const BytecodeProgram malformed = TableUpdateScanProgram(SqlValue::Text("not-a-record"));
    Vm vm = TakeValue(Vm::Create(malformed, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto updated = vm.Step();
    ASSERT_FALSE(updated.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, updated.error().code());
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }
}

TEST(VmWriteTest, ReplacesAndMovesUpdatedRowsAtomically) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, 1, "first");
  InsertDirectWriteRow(vfs, 3, "third");

  const auto execute = [&](const BytecodeProgram& program) {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    Result<VmStep> stepped = vm.Step();
    if (!stepped.has_value()) {
      const Error error = std::move(stepped.error());
      RequireStatus(vm.DetachExecutionContext());
      RequireStatus(statement.Rollback());
      return Result<std::uint64_t>{std::unexpected(error)};
    }
    const std::uint64_t changes = vm.change_count();
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
    return Result<std::uint64_t>{changes};
  };

  EXPECT_EQ(1U, TakeValue(execute(TableUpdateProgram(SqlValue::Integer(1), SqlValue::Integer(1),
                                                     SqlValue::Text("same")))));
  EXPECT_EQ(1U, TakeValue(execute(TableUpdateProgram(SqlValue::Integer(1), SqlValue::Text("2"),
                                                     SqlValue::Integer(42)))));

  const auto duplicate = execute(
      TableUpdateProgram(SqlValue::Integer(2), SqlValue::Integer(3), SqlValue::Text("duplicate")));
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate.error().code());

  EXPECT_EQ(0U, TakeValue(execute(TableUpdateProgram(SqlValue::Integer(99), SqlValue::Integer(100),
                                                     SqlValue::Text("missing")))));

  const auto null_rowid =
      execute(TableUpdateProgram(SqlValue::Integer(2), SqlValue{}, SqlValue::Text("invalid")));
  ASSERT_FALSE(null_rowid.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, null_rowid.error().code());

  const auto rows = ReadWriteTableRows(vfs);
  ASSERT_EQ(2U, rows.size());
  EXPECT_EQ(2, rows[0].first);
  ExpectText(rows[0].second[1], "42");
  EXPECT_EQ(3, rows[1].first);
  ExpectText(rows[1].second[1], "third");
}

TEST(VmWriteTest, CreatesTableRootsAndIncrementsSchemaCookieAtomically) {
  test::WritePagerFixedVfs vfs{false};
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    const BytecodeProgram program = CreateTablePrimitiveProgram(false);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    ASSERT_NE(nullptr, pager->header());
    EXPECT_EQ(1U, pager->header()->schema_cookie());
    EXPECT_EQ(2U, pager->page_count());
    {
      TableBtreeCursor table = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{2}));
      EXPECT_FALSE(TakeValue(table.First()));
    }
    RequireStatus(pager->EndRead());
  }

  test::WritePagerFixedVfs rollback_vfs{false};
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(rollback_vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    const BytecodeProgram program = CreateTablePrimitiveProgram(true);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, failed.error().code());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }
  EXPECT_TRUE(rollback_vfs.database_bytes().empty());
}

TEST_F(VmTest, InvalidatesSuspendedRowsWhenTheReadSnapshotEnds) {
  const BytecodeProgram program = BuildProgram(
      *pager_, 1, 0,
      [] {
        std::vector<SqlValue> values;
        values.push_back(SqlValue::Integer(7));
        return values;
      }(),
      {}, {}, {ResultColumn()},
      {
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          HaltInstruction{},
      },
      std::nullopt, true);
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(vm), 7);
  RequireStatus(pager_->EndRead());

  const auto resumed = vm.Step();
  ASSERT_FALSE(resumed.has_value());
  EXPECT_EQ(resumed.error().code(), ErrorCode::Misuse);
  EXPECT_EQ(vm.state(), VmState::Error);
  EXPECT_TRUE(vm.row().empty());

  RequireStatus(vm.Reset());
  RequireStatus(pager_->BeginRead());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(vm), 7);
}

TEST_F(VmTest, ResumesValueCoroutinesAcrossClientRowsAndReset) {
  const auto program = ValueCoroutineProgram(*pager_, false);
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 43);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, TransfersYieldedValuesIntoTheCallerDestinationAndClearsProducerSlots) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(42));
  input.constants.push_back(SqlValue::Integer(43));
  input.result_columns = {ResultColumn(), ResultColumn()};
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(5), .end = Address(10), .first_output = Reg(0), .output_count = 1});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{
          .coroutine = CoroutineId{0}, .exhausted_target = Address(4), .first_destination = Reg(1)},
      ResultRowInstruction{.first = Reg(0), .count = 2},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  for (const std::size_t iteration : {0U, 1U}) {
    if (iteration != 0U) {
      RequireStatus(vm.Reset());
      RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    }
    for (const std::int64_t expected : {42, 43}) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(2U, vm.row().size());
      EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
      ExpectInteger(vm.row()[1], expected);
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, KeepsPrivateCacheConstructionOutsideCoroutineReinitialization) {
  std::array<std::string, 2> bytes{std::string(128U, 'a'), std::string(128U, 'b')};
  bytes[0][64] = '\0';
  bytes[1][64] = '\0';
  for (const bool out_of_line : {false, true}) {
    SCOPED_TRACE(out_of_line);
    for (const bool move_output : {false, true}) {
      SCOPED_TRACE(move_output);
      for (const SqlValueType type :
           {SqlValueType::Integer, SqlValueType::Text, SqlValueType::Blob}) {
        SCOPED_TRACE(static_cast<int>(type));
        ProgramInput input;
        input.schema_version = CurrentSchema(*pager_);
        input.register_count = 3;
        for (const std::size_t index : {0U, 1U}) {
          if (type == SqlValueType::Integer) {
            input.constants.push_back(SqlValue::Integer(42 + static_cast<std::int64_t>(index)));
          } else if (type == SqlValueType::Text) {
            input.constants.push_back(SqlValue::Text(bytes[index]));
          } else {
            input.constants.push_back(SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes[index]))));
          }
        }
        input.result_columns.push_back(ResultColumn());
        input.coroutines.push_back(CoroutineDescriptor{
            .entry = Address(9), .end = Address(13), .first_output = Reg(0), .output_count = 1});
        const auto destination = move_output ? std::optional{Reg(2)} : std::nullopt;
        const RegisterId result = move_output ? Reg(2) : Reg(0);
        input.instructions = {
            LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
            InitCoroutineInstruction{.coroutine = CoroutineId{0}},
            ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                       .exhausted_target = Address(8),
                                       .first_destination = destination},
            ResultRowInstruction{.first = result, .count = 1},
            CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
            InitCoroutineInstruction{.coroutine = CoroutineId{0}},
            ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                       .exhausted_target = Address(8),
                                       .first_destination = destination},
            ResultRowInstruction{.first = result, .count = 1},
            HaltInstruction{},
            CopyInstruction{.input = Reg(1), .output = Reg(0)},
            LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
            YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
            EndCoroutineInstruction{.coroutine = CoroutineId{0}},
        };
        if (out_of_line) {
          input.instructions[0] = JumpInstruction{.target = Address(13)};
          input.instructions.emplace_back(
              LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)});
          input.instructions.emplace_back(JumpInstruction{.target = Address(1)});
        }
        const auto program = TakeProgramValue(BytecodeProgram::Create(input));
        Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
        for (const std::size_t invocation : {0U, 1U}) {
          if (invocation != 0U) {
            RequireStatus(vm.Reset());
            RequireStatus(
                vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
          }
          for (const std::size_t index : {0U, 1U}) {
            ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
            const SqlValue& value = OnlyRowValue(vm);
            if (type == SqlValueType::Integer) {
              ExpectInteger(value, 42 + static_cast<std::int64_t>(index));
            } else if (type == SqlValueType::Text) {
              ExpectText(value, bytes[index]);
            } else {
              ASSERT_EQ(SqlValueType::Blob, value.type());
              ASSERT_TRUE(value.blob_value().has_value());
              EXPECT_TRUE(std::ranges::equal(*value.blob_value(), AsBytes(bytes[index])));
            }
          }
          EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
        }
      }
    }
  }
}

TEST_F(VmTest, CancelsSuspendedValueCoroutinesBeforeReinitialization) {
  const auto program = ValueCoroutineProgram(*pager_, true);
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, KeepsIndependentValueCoroutineContinuationSlots) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 2;
  for (const std::int64_t value : {10, 11, 20, 21}) {
    input.constants.push_back(SqlValue::Integer(value));
  }
  input.result_columns.push_back(ResultColumn());
  input.coroutines = {
      CoroutineDescriptor{Address(13), Address(18), Reg(0), 1},
      CoroutineDescriptor{Address(18), Address(23), Reg(1), 1},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(10)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(10)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(10)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(10)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  for (const std::int64_t expected : {10, 20, 11, 21}) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), expected);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, CancelsAndReinitializesReadCoroutineWithItsOwnedCursor) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 1;
  input.cursors.push_back(TableDescriptor({}));
  input.result_columns.push_back(ResultColumn());
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(9),
      .end = Address(18),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(16)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(11)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const auto first = OnlyRowValue(vm).integer_value();
  ASSERT_TRUE(first.has_value());
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), *first);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, CoroutineCancellationPreservesCallerLogicalNullCursor) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 3;
  input.cursors = {TableDescriptor({}), TableDescriptor({})};
  input.result_columns = {ResultColumn(), ResultColumn()};
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(10),
      .end = Address(19),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(1)},
      NullRowInstruction{.cursor = Cursor(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      CopyInstruction{.input = Reg(0), .output = Reg(2)},
      ReadRowIdInstruction{.cursor = Cursor(1), .output = Reg(1)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      CloseCursorInstruction{.cursor = Cursor(1)},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(17)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(12)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
  EXPECT_TRUE(vm.row()[1].integer_value().has_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, BorrowedCoroutineReadsPreserveTheCallerCursorAcrossCancellation) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 3;
  input.cursors.push_back(TableDescriptor({}));
  input.result_columns = {ResultColumn(), ResultColumn()};
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(14),
      .end = Address(17),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(12)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(10)},
      CopyInstruction{.input = Reg(0), .output = Reg(2)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  EXPECT_FALSE(program.coroutine_owner(Cursor(0)).has_value());
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  ASSERT_TRUE(vm.row()[0].integer_value().has_value());
  EXPECT_EQ(vm.row()[0].integer_value(), vm.row()[1].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, KeepsBorrowedColumnAcquisitionAtTheReachedConditionalSite) {
  constexpr std::size_t kValueLimit = 64U;
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 3;
  input.parameter_count = 1;
  input.constants.push_back(SqlValue::Integer(44));
  input.constants.push_back(SqlValue::Integer(1));
  input.cursors.push_back(TableDescriptor({
      CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 6},
  }));
  input.result_columns.push_back(ResultColumn());
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(13),
      .end = Address(20),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekRowIdInstruction{.cursor = Cursor(0), .key = Reg(1), .missing_target = Address(11)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(9)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(2)},
      JumpIfInstruction{
          .condition = JumpCondition::IfFalseOrNull, .input = Reg(2), .target = Address(17)},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
      JumpInstruction{.target = Address(18)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  for (const bool acquired : {false, true}) {
    Vm vm = CreateCoreVm(program, VmLimits{.maximum_value_bytes = kValueLimit});
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(acquired ? 1 : 0)));
    const auto stepped = vm.Step();
    if (acquired) {
      ASSERT_FALSE(stepped.has_value());
      EXPECT_EQ(ErrorCode::TooLarge, stepped.error().code());
      EXPECT_TRUE(vm.row().empty());
    } else {
      ASSERT_TRUE(stepped.has_value());
      ASSERT_EQ(VmStep::Row, *stepped);
      ExpectInteger(OnlyRowValue(vm), 1);
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    }
  }
}

TEST_F(VmTest, CancelsNestedReadCoroutineSubtreeBeforeReinitialization) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 2;
  input.cursors = {TableDescriptor({}), TableDescriptor({})};
  input.result_columns.push_back(ResultColumn());
  input.coroutines = {
      CoroutineDescriptor{Address(9), Address(19), Reg(0), 1, CoroutineKind::Read},
      CoroutineDescriptor{Address(19), Address(27), Reg(1), 1, CoroutineKind::Read},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(17)},
      CopyInstruction{.input = Reg(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      OpenReadCursorInstruction{.cursor = Cursor(1)},
      RewindInstruction{.cursor = Cursor(1), .empty_target = Address(25)},
      ReadRowIdInstruction{.cursor = Cursor(1), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      CloseCursorInstruction{.cursor = Cursor(1)},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
      CloseCursorInstruction{.cursor = Cursor(1)},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  EXPECT_EQ(CoroutineId{0}, program.coroutine_parent(CoroutineId{1}));
  EXPECT_EQ(CoroutineId{1}, program.coroutine_owner(Cursor(1)));
  EXPECT_TRUE(program.coroutine_contains(CoroutineId{0}, CoroutineId{1}));
  EXPECT_FALSE(program.coroutine_contains(CoroutineId{1}, CoroutineId{0}));
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const auto first = OnlyRowValue(vm).integer_value();
  ASSERT_TRUE(first.has_value());
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), *first);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, CancelsCoroutineTemporaryAndAggregateOwnersThroughCanonicalCleanup) {
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs_, *pager_,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory,
                              .sorter_memory_threshold = ByteCount{1U << 20U}}));
  for (const std::uint32_t family : {0U, 1U, 2U, 3U}) {
    SCOPED_TRACE(family);
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 2;
    input.symbols = {"BINARY", "sum"};
    input.constants.push_back(SqlValue::Integer(42));
    input.constants.push_back(SqlValue::Integer(1));
    input.result_columns.push_back(ResultColumn());
    input.instructions = {
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
        HaltInstruction{},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
    };
    if (family == 0U) {
      input.sorters.push_back(SorterDescriptor());
      input.instructions.emplace_back(OpenSorterInstruction{.sorter = SorterId{0}});
    } else if (family == 1U) {
      input.top_ns.push_back(SorterDescriptor());
      input.instructions.emplace_back(OpenTopNInstruction{.top_n = TopNId{0}, .bound = Reg(1)});
    } else if (family == 2U) {
      auto relation = SorterDescriptor();
      relation.field_count = 1;
      input.relations.push_back(std::move(relation));
      input.instructions.emplace_back(OpenRelationInstruction{.relation = Relation(0)});
    } else {
      input.aggregates.push_back(AggregateDescriptorFor(Symbol(1), Symbol(0), 1));
      input.instructions.emplace_back(OpenAggregateInstruction{.aggregate = AggregateId{0}});
      input.instructions.emplace_back(
          StepAggregateInstruction{.aggregate = AggregateId{0}, .first_argument = Reg(0)});
    }
    input.instructions.emplace_back(YieldCoroutineInstruction{.coroutine = CoroutineId{0}});
    if (family == 0U) {
      input.instructions.emplace_back(CloseSorterInstruction{.sorter = SorterId{0}});
    } else if (family == 1U) {
      input.instructions.emplace_back(CloseTopNInstruction{.top_n = TopNId{0}});
    } else if (family == 2U) {
      input.instructions.emplace_back(CloseRelationInstruction{.relation = Relation(0)});
    } else {
      input.instructions.emplace_back(
          FinalizeAggregateInstruction{.aggregate = AggregateId{0}, .output = Reg(1)});
      input.instructions.emplace_back(CloseAggregateInstruction{.aggregate = AggregateId{0}});
    }
    input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{0}});
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = Address(9),
        .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
        .first_output = Reg(0),
        .output_count = 1,
        .kind = CoroutineKind::Read,
    });
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 42);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 42);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, CoroutineInstructionFailureClosesOwnedCursorAndPermitsReset) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 2;
  input.cursors.push_back(TableDescriptor({}));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(42));
  input.result_columns.push_back(ResultColumn());
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(5),
      .end = Address(12),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(1), .target = Address(9)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  VmLimits limits;
  limits.maximum_instructions_per_step = 9;
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core(), limits));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  const auto rejected = vm.Step();
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, rejected.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
}

TEST_F(VmTest, MatchesPinnedSqliteUnaryAndArithmeticSemantics) {
  ExpectInteger(EvaluateUnary(*database_, UnaryOperation::Negate, SqlValue::Text("5")), -5);
  ExpectReal(EvaluateUnary(*database_, UnaryOperation::Negate, SqlValue::Text("1.5")), -1.5);
  ExpectInteger(EvaluateUnary(*database_, UnaryOperation::Negate, SqlValue::Text("abc")), 0);
  ExpectReal(EvaluateUnary(*database_, UnaryOperation::Negate,
                           SqlValue::Integer(std::numeric_limits<std::int64_t>::min())),
             9223372036854775808.0);
  ExpectInteger(EvaluateUnary(*database_, UnaryOperation::BitwiseNot, SqlValue::Text("3.9")), -4);
  ExpectInteger(EvaluateUnary(*database_, UnaryOperation::LogicalNot, SqlValue::Text("2x")), 0);
  ExpectInteger(EvaluateUnary(*database_, UnaryOperation::LogicalNot, SqlValue::Text("abc")), 1);
  EXPECT_EQ(EvaluateUnary(*database_, UnaryOperation::LogicalNot, SqlValue{}).type(),
            SqlValueType::Null);

  ExpectInteger(
      EvaluateBinary(*database_, BinaryOperation::Add, SqlValue::Integer(2), SqlValue::Integer(3)),
      5);
  ExpectReal(
      EvaluateBinary(*database_, BinaryOperation::Add, SqlValue::Text("1.0"), SqlValue::Integer(2)),
      3.0);
  ExpectInteger(
      EvaluateBinary(*database_, BinaryOperation::Add, SqlValue::Text("abc"), SqlValue::Integer(2)),
      2);
  ExpectReal(EvaluateBinary(*database_, BinaryOperation::Add,
                            SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
                            SqlValue::Integer(1)),
             9223372036854775808.0);
  ExpectReal(EvaluateBinary(*database_, BinaryOperation::Multiply, SqlValue::Integer(3037000500),
                            SqlValue::Integer(3037000500)),
             9.2233720370002493e18);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::Divide, SqlValue::Integer(7),
                               SqlValue::Integer(2)),
                3);
  ExpectReal(EvaluateBinary(*database_, BinaryOperation::Divide, SqlValue::Integer(7),
                            SqlValue::Real(2.0)),
             3.5);
  EXPECT_EQ(EvaluateBinary(*database_, BinaryOperation::Divide, SqlValue::Integer(7),
                           SqlValue::Integer(0))
                .type(),
            SqlValueType::Null);
  ExpectReal(EvaluateBinary(*database_, BinaryOperation::Remainder, SqlValue::Real(7.9),
                            SqlValue::Real(2.1)),
             1.0);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::Remainder,
                               SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                               SqlValue::Integer(-1)),
                0);
}

TEST_F(VmTest, ComputesBorrowedArithmeticBeforePublishingAliasedOutputs) {
  for (const auto output : {Reg(0), Reg(1), Reg(2)}) {
    SCOPED_TRACE(output.value());
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::Add, SqlValue::Integer(2),
                                 SqlValue::Integer(3), output),
                  5);
    ExpectReal(EvaluateBinary(*database_, BinaryOperation::Add, SqlValue::Text("1.0"),
                              SqlValue::Integer(2), output),
               3.0);
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::Subtract,
                                 SqlValue::Blob(ByteBuffer::CopyOf(AsBytes("8tail"))),
                                 SqlValue::Integer(3), output),
                  5);
    const auto zero = EvaluateBinary(*database_, BinaryOperation::Subtract, SqlValue::Integer(0),
                                     SqlValue::Text("0.0"), output);
    const auto zero_value = zero.real_value();
    ASSERT_TRUE(zero_value.has_value());
    EXPECT_FALSE(std::signbit(*zero_value));
    ExpectReal(EvaluateBinary(*database_, BinaryOperation::Subtract, SqlValue::Integer(0),
                              SqlValue::Integer(std::numeric_limits<std::int64_t>::min()), output),
               9223372036854775808.0);
    const auto infinity = std::numeric_limits<double>::infinity();
    EXPECT_EQ(SqlValueType::Null,
              EvaluateBinary(*database_, BinaryOperation::Subtract, SqlValue::Real(infinity),
                             SqlValue::Real(infinity), output)
                  .type());
    ExpectReal(EvaluateBinary(*database_, BinaryOperation::Divide,
                              SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                              SqlValue::Integer(-1), output),
               9223372036854775808.0);
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::Remainder,
                                 SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                                 SqlValue::Integer(-1), output),
                  0);
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::Add, SqlValue{},
                                                 SqlValue::Text("not numeric"), output)
                                      .type());
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::Add,
                                                 SqlValue::Text("not numeric"), SqlValue{}, output)
                                      .type());
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::Subtract, SqlValue{},
                                                 SqlValue::Text("not numeric"), output)
                                      .type());
  }
  for (const auto output : {Reg(0), Reg(1)}) {
    ExpectReal(EvaluateUnary(*database_, UnaryOperation::Negate, SqlValue::Text("1.5"), output),
               -1.5);
    ExpectReal(EvaluateUnary(*database_, UnaryOperation::Negate,
                             SqlValue::Integer(std::numeric_limits<std::int64_t>::min()), output),
               9223372036854775808.0);
    EXPECT_EQ(SqlValueType::Null,
              EvaluateUnary(*database_, UnaryOperation::Negate, SqlValue{}, output).type());
  }
}

TEST_F(VmTest, PublishesPrimitiveResultsWithAliasedInputsAndNativeNullRules) {
  for (const auto output : {Reg(0), Reg(1), Reg(2)}) {
    SCOPED_TRACE(output.value());
    const SqlValue zero = EvaluateBinary(*database_, BinaryOperation::Multiply,
                                         SqlValue::Real(-0.0), SqlValue::Integer(2), output);
    ExpectReal(zero, -0.0);
    ASSERT_TRUE(zero.real_value().has_value());
    EXPECT_TRUE(std::signbit(*zero.real_value()));
    EXPECT_EQ(SqlValueType::Null,
              EvaluateBinary(*database_, BinaryOperation::Add,
                             SqlValue::Real(std::numeric_limits<double>::infinity()),
                             SqlValue::Real(-std::numeric_limits<double>::infinity()), output)
                  .type());
    ExpectReal(EvaluateBinary(*database_, BinaryOperation::Add,
                              SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
                              SqlValue::Integer(1), output),
               9223372036854775808.0);
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::Divide,
                                                 SqlValue::Integer(7), SqlValue::Integer(0), output)
                                      .type());
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::BitwiseAnd, SqlValue::Integer(6),
                                 SqlValue::Integer(3), output),
                  2);
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftRight, SqlValue::Integer(8),
                                 SqlValue::Integer(-1), output),
                  16);
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::LogicalAnd, SqlValue{},
                                 SqlValue::Integer(0), output),
                  0);
    ExpectInteger(EvaluateBinary(*database_, BinaryOperation::LogicalOr, SqlValue{},
                                 SqlValue::Integer(1), output),
                  1);
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::LogicalOr, SqlValue{},
                                                 SqlValue::Integer(0), output)
                                      .type());
    EXPECT_EQ(SqlValueType::Null, EvaluateBinary(*database_, BinaryOperation::Concatenate,
                                                 SqlValue{}, SqlValue::Text("unused"), output)
                                      .type());
  }
  for (const auto output : {Reg(0), Reg(1)}) {
    ExpectInteger(
        EvaluateUnary(*database_, UnaryOperation::BitwiseNot, SqlValue::Text("3.9"), output), -4);
    ExpectInteger(
        EvaluateUnary(*database_, UnaryOperation::LogicalNot, SqlValue::Text("abc"), output), 1);
  }
}

TEST_F(VmTest, MatchesPinnedSqliteConcatenationBitwiseAndLogicalSemantics) {
  ExpectText(EvaluateBinary(*database_, BinaryOperation::Concatenate, SqlValue::Integer(12),
                            SqlValue::Real(3.5)),
             "123.5");
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::BitwiseAnd, SqlValue::Integer(6),
                               SqlValue::Integer(3)),
                2);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftLeft, SqlValue::Integer(8),
                               SqlValue::Integer(-1)),
                4);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftRight, SqlValue::Integer(8),
                               SqlValue::Integer(-1)),
                16);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftLeft, SqlValue::Integer(-1),
                               SqlValue::Integer(64)),
                0);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftRight, SqlValue::Integer(-1),
                               SqlValue::Integer(64)),
                -1);
  ExpectInteger(EvaluateBinary(*database_, BinaryOperation::ShiftLeft, SqlValue::Integer(1),
                               SqlValue::Integer(std::numeric_limits<std::int64_t>::min())),
                0);

  ExpectInteger(
      EvaluateBinary(*database_, BinaryOperation::LogicalAnd, SqlValue{}, SqlValue::Integer(0)), 0);
  EXPECT_EQ(
      EvaluateBinary(*database_, BinaryOperation::LogicalAnd, SqlValue{}, SqlValue::Integer(1))
          .type(),
      SqlValueType::Null);
  EXPECT_EQ(EvaluateBinary(*database_, BinaryOperation::LogicalOr, SqlValue{}, SqlValue::Integer(0))
                .type(),
            SqlValueType::Null);
  ExpectInteger(
      EvaluateBinary(*database_, BinaryOperation::LogicalOr, SqlValue{}, SqlValue::Integer(1)), 1);
}

TEST_F(VmTest, ExecutesCopyAffinityCastAndConditionalJumps) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Text("42.5"));
  const BytecodeProgram conversion =
      BuildProgram(*pager_, 3, 0, std::move(constants), {}, {},
                   {ResultColumn("source"), ResultColumn("numeric"), ResultColumn("integer")},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       CopyInstruction{.input = Reg(0), .output = Reg(1)},
                       ApplyAffinityInstruction{
                           .input = Reg(1),
                           .affinity = TypeAffinity::Numeric,
                           .output = Reg(1),
                       },
                       CastInstruction{
                           .input = Reg(1),
                           .target = CastTarget::Integer,
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(0), .count = 3},
                       HaltInstruction{},
                   });
  Vm conversion_vm = CreateCoreVm(conversion);
  ASSERT_EQ(TakeValue(conversion_vm.Step()), VmStep::Row);
  ASSERT_EQ(conversion_vm.row().size(), 3U);
  ExpectText(conversion_vm.row()[0], "42.5");
  ExpectReal(conversion_vm.row()[1], 42.5);
  ExpectInteger(conversion_vm.row()[2], 42);

  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfTrue, SqlValue::Integer(1)), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfTrue, SqlValue{}), 0);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfFalse, SqlValue::Integer(0)), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfTrueOrNull, SqlValue::Integer(1)), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfTrueOrNull, SqlValue::Integer(0)), 0);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfTrueOrNull, SqlValue{}), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfFalseOrNull, SqlValue::Integer(0)), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfFalseOrNull, SqlValue::Integer(1)), 0);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfFalseOrNull, SqlValue{}), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfNull, SqlValue{}), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfNotNull, SqlValue::Integer(0)), 1);
  ExpectInteger(EvaluateJump(*database_, JumpCondition::IfNotNull, SqlValue{}), 0);
}

TEST_F(VmTest, ExecutesStrictIntegerAndIntegerOnlyRealAffinity) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Text("7.0"));
  constants.push_back(SqlValue::Integer(8));
  constants.push_back(SqlValue::Text("9"));
  const BytecodeProgram conversion = BuildProgram(
      *pager_, 6, 0, std::move(constants), {}, {},
      {ResultColumn("strict"), ResultColumn("integer_real"), ResultColumn("text_real")},
      {
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          MustBeIntegerInstruction{.input = Reg(0), .output = Reg(3)},
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
          RealAffinityInstruction{.input = Reg(1), .output = Reg(4)},
          LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
          RealAffinityInstruction{.input = Reg(2), .output = Reg(5)},
          ResultRowInstruction{.first = Reg(3), .count = 3},
          HaltInstruction{},
      });
  Vm conversion_vm = CreateCoreVm(conversion);
  ASSERT_EQ(TakeValue(conversion_vm.Step()), VmStep::Row);
  ExpectInteger(conversion_vm.row()[0], 7);
  ExpectReal(conversion_vm.row()[1], 8.0);
  ExpectText(conversion_vm.row()[2], "9");

  std::vector<SqlValue> invalid_constants;
  invalid_constants.push_back(SqlValue::Text("7.5"));
  const BytecodeProgram invalid =
      BuildProgram(*pager_, 1, 0, std::move(invalid_constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       MustBeIntegerInstruction{.input = Reg(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  Vm invalid_vm = CreateCoreVm(invalid);
  const auto failed = invalid_vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, failed.error().code());
  EXPECT_EQ("datatype mismatch", failed.error().message());

  std::vector<SqlValue> nan_constants;
  nan_constants.push_back(SqlValue::Real(std::numeric_limits<double>::quiet_NaN()));
  const BytecodeProgram nan =
      BuildProgram(*pager_, 1, 0, std::move(nan_constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       MustBeIntegerInstruction{.input = Reg(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  Vm nan_vm = CreateCoreVm(nan);
  const auto nan_failed = nan_vm.Step();
  ASSERT_FALSE(nan_failed.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, nan_failed.error().code());
}

TEST_F(VmTest, NormalizesRealStorageAffinityBeforePersistentRecords) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(INT64_C(9007199254740993)));
  constants.push_back(SqlValue::Real(1.5));
  constants.push_back(SqlValue::Text("9007199254740993"));
  constants.push_back(SqlValue::Integer(42));
  constants.push_back(SqlValue::Real(-0.0));
  constants.push_back(SqlValue::Text("42"));
  const BytecodeProgram conversion = BuildProgram(
      *pager_, 12, 0, std::move(constants), {}, {},
      {ResultColumn("integer"), ResultColumn("fractional"), ResultColumn("text"),
       ResultColumn("compact"), ResultColumn("negative_zero"), ResultColumn("compact_text")},
      {
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          RealStorageAffinityInstruction{.input = Reg(0), .output = Reg(6)},
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
          RealStorageAffinityInstruction{.input = Reg(1), .output = Reg(7)},
          LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
          RealStorageAffinityInstruction{.input = Reg(2), .output = Reg(8)},
          LoadConstantInstruction{.constant = Constant(3), .output = Reg(3)},
          RealStorageAffinityInstruction{.input = Reg(3), .output = Reg(9)},
          LoadConstantInstruction{.constant = Constant(4), .output = Reg(4)},
          RealStorageAffinityInstruction{.input = Reg(4), .output = Reg(10)},
          LoadConstantInstruction{.constant = Constant(5), .output = Reg(5)},
          RealStorageAffinityInstruction{.input = Reg(5), .output = Reg(11)},
          ResultRowInstruction{.first = Reg(6), .count = 6},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(conversion);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ExpectReal(vm.row()[0], 9007199254740992.0);
  ExpectReal(vm.row()[1], 1.5);
  ExpectReal(vm.row()[2], 9007199254740992.0);
  ExpectReal(vm.row()[3], 42.0);
  ExpectReal(vm.row()[4], 0.0);
  ASSERT_TRUE(vm.row()[4].real_value().has_value());
  EXPECT_FALSE(std::signbit(*vm.row()[4].real_value()));
  ExpectReal(vm.row()[5], 42.0);
}

TEST_F(VmTest, AppliesComparisonAndScalarCallsWithAliasedOutputs) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(2));
  constants.push_back(SqlValue::Integer(10));
  constants.push_back(SqlValue::Text("A"));
  constants.push_back(SqlValue::Text("a"));
  const BytecodeProgram program =
      BuildProgram(*pager_, 4, 0, std::move(constants), {"BINARY", "NOCASE", "nullif"}, {},
                   {ResultColumn("integer_order"), ResultColumn("nullif")},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       CompareInstruction{
                           .comparison = SqlComparison::Less,
                           .affinity = TypeAffinity::Text,
                           .collation = Symbol(0),
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(0),
                       },
                       LoadConstantInstruction{.constant = Constant(2), .output = Reg(1)},
                       LoadConstantInstruction{.constant = Constant(3), .output = Reg(2)},
                       CallScalarInstruction{
                           .function = Symbol(2),
                           .collation = Symbol(1),
                           .first_argument = Reg(1),
                           .argument_count = 2,
                           .output = Reg(1),
                       },
                       ResultRowInstruction{.first = Reg(0), .count = 2},
                       HaltInstruction{},
                   });

  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ASSERT_EQ(vm.row().size(), 2U);
  ExpectInteger(vm.row()[0], 1);
  EXPECT_EQ(vm.row()[1].type(), SqlValueType::Null);

  const BytecodeProgram text_comparison =
      BuildProgram(*pager_, 3, 0,
                   [] {
                     std::vector<SqlValue> values;
                     values.push_back(SqlValue::Text("2"));
                     values.push_back(SqlValue::Integer(10));
                     return values;
                   }(),
                   {"BINARY"}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       CompareInstruction{
                           .comparison = SqlComparison::Less,
                           .affinity = TypeAffinity::Text,
                           .collation = Symbol(0),
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(2), .count = 1},
                       HaltInstruction{},
                   });
  Vm comparison_vm = CreateCoreVm(text_comparison);
  ASSERT_EQ(TakeValue(comparison_vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(comparison_vm), 0);
}

TEST_F(VmTest, ResolvesCustomCollationsAndRejectsMissingRuntimeRegistrations) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Text("a"));
  constants.push_back(SqlValue::Text("bb"));
  const BytecodeProgram custom =
      BuildProgram(*pager_, 3, 0, std::move(constants), {"length"}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       CompareInstruction{
                           .comparison = SqlComparison::Less,
                           .affinity = TypeAffinity::None,
                           .collation = Symbol(0),
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(2), .count = 1},
                       HaltInstruction{},
                   });
  const LengthCollation length;
  const std::array<const Collation*, 1> collations{&length};
  Vm custom_vm = CreateAttachedVm(custom, *database_, kCatalogGeneration,
                                  VmEnvironment{CoreFunctionRegistry(), collations});
  ASSERT_EQ(TakeValue(custom_vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(custom_vm), 1);

  const BytecodeProgram missing_collation =
      BuildProgram(*pager_, 3, 0,
                   [] {
                     std::vector<SqlValue> values;
                     values.push_back(SqlValue::Integer(1));
                     values.push_back(SqlValue::Integer(2));
                     return values;
                   }(),
                   {"missing"}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       CompareInstruction{
                           .comparison = SqlComparison::Less,
                           .affinity = TypeAffinity::None,
                           .collation = Symbol(0),
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(2), .count = 1},
                       HaltInstruction{},
                   });
  const auto unresolved_collation = Vm::Create(missing_collation, VmEnvironment::Core());
  ASSERT_FALSE(unresolved_collation.has_value());
  EXPECT_EQ(unresolved_collation.error().code(), ErrorCode::Generic);

  const BytecodeProgram missing_function =
      BuildProgram(*pager_, 1, 0, {}, {"missing", "BINARY"}, {}, {ResultColumn()},
                   {
                       CallScalarInstruction{
                           .function = Symbol(0),
                           .collation = Symbol(1),
                           .first_argument = Reg(0),
                           .argument_count = 0,
                           .output = Reg(0),
                       },
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  const auto unresolved_function = Vm::Create(missing_function, VmEnvironment::Core());
  ASSERT_FALSE(unresolved_function.has_value());
  EXPECT_EQ(unresolved_function.error().code(), ErrorCode::Generic);
}

TEST_F(VmTest, EnforcesSchemaIdentityAndInstructionBudgets) {
  const BytecodeProgram halt =
      BuildProgram(*pager_, 0, 0, {}, {}, {}, {}, {HaltInstruction{}}, std::nullopt, true);

  Vm generation_mismatch = TakeValue(Vm::Create(halt, VmEnvironment::Core()));
  const Status generation_attach = generation_mismatch.AttachExecutionContext(
      VmExecutionContext{*database_, kCatalogGeneration + 1U});
  ASSERT_FALSE(generation_attach.has_value());
  EXPECT_EQ(generation_attach.error().code(), ErrorCode::SchemaChanged);

  SchemaVersionRequirement wrong_cookie = CurrentSchema(*pager_);
  ++wrong_cookie.schema_cookie;
  const BytecodeProgram wrong_schema =
      BuildProgram(*pager_, 0, 0, {}, {}, {}, {}, {HaltInstruction{}}, wrong_cookie);
  Vm cookie_mismatch = TakeValue(Vm::Create(wrong_schema, VmEnvironment::Core()));
  const Status cookie_attach =
      cookie_mismatch.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration});
  ASSERT_FALSE(cookie_attach.has_value());
  EXPECT_EQ(cookie_attach.error().code(), ErrorCode::SchemaChanged);
  EXPECT_TRUE(cookie_mismatch.schema_expired());
  RequireStatus(cookie_mismatch.Reset());
  EXPECT_TRUE(cookie_mismatch.schema_expired());

  RequireStatus(pager_->EndRead());
  Vm inactive = TakeValue(Vm::Create(halt, VmEnvironment::Core()));
  const Status inactive_attach =
      inactive.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration});
  ASSERT_FALSE(inactive_attach.has_value());
  EXPECT_EQ(inactive_attach.error().code(), ErrorCode::Misuse);
  Vm inactive_stale = TakeValue(Vm::Create(halt, VmEnvironment::Core()));
  const Status inactive_stale_attach = inactive_stale.AttachExecutionContext(
      VmExecutionContext{*database_, kCatalogGeneration + 1U});
  ASSERT_FALSE(inactive_stale_attach.has_value());
  EXPECT_EQ(inactive_stale_attach.error().code(), ErrorCode::Misuse);
  EXPECT_FALSE(inactive_stale.schema_expired());
  RequireStatus(pager_->BeginRead());

  const BytecodeProgram loop =
      BuildProgram(*pager_, 0, 0, {}, {}, {}, {}, {JumpInstruction{.target = Address(0)}});
  Vm vm = CreateCoreVm(loop, VmLimits{
                                 .maximum_value_bytes = 1'000'000'000,
                                 .maximum_instructions_per_step = 10,
                             });
  const auto interrupted = vm.Step();
  ASSERT_FALSE(interrupted.has_value());
  EXPECT_EQ(interrupted.error().code(), ErrorCode::Interrupted);
  EXPECT_EQ(vm.state(), VmState::Error);
  EXPECT_EQ(vm.executed_instruction_count(), 10U);
  EXPECT_FALSE(vm.schema_expired());
}

TEST_F(VmTest, RetainsGenerationGuardExpirationAcrossResetAndMoves) {
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 1, {}, {}, {}, {ResultColumn()},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  const std::string text(128U, 'e');
  for (const auto generation :
       std::array<std::optional<std::uint64_t>, 2>{kCatalogGeneration + 1U, std::nullopt}) {
    Vm original = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(original.Bind(Parameter(0), SqlValue::Text(text)));
    const auto bound = original.bindings()[0].text_value();
    if (!bound.has_value()) {
      FAIL() << "the owned binding is absent";
    }
    const char* const backing = bound->data();

    const auto failed = original.AttachExecutionContext(VmExecutionContext{*database_, generation});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::SchemaChanged, failed.error().code());
    EXPECT_TRUE(original.schema_expired());
    EXPECT_FALSE(original.has_execution_context());
    EXPECT_EQ(VmState::Ready, original.state());
    EXPECT_EQ(0U, original.executed_instruction_count());
    RequireStatus(original.Reset());
    EXPECT_TRUE(original.schema_expired());

    Vm moved = std::move(original);
    EXPECT_TRUE(moved.schema_expired());
    RequireStatus(moved.Reset());
    EXPECT_TRUE(moved.schema_expired());
    RequireStatus(moved.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    EXPECT_FALSE(moved.schema_expired());
    EXPECT_EQ(VmStep::Row, TakeValue(moved.Step()));
    const auto value = moved.row()[0].text_value();
    if (!value.has_value()) {
      FAIL() << "the retried row is absent";
    }
    EXPECT_EQ(text, value->bytes());
    EXPECT_EQ(backing, value->data());
    const auto suspended =
        moved.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration + 1U});
    ASSERT_FALSE(suspended.has_value());
    EXPECT_EQ(ErrorCode::Misuse, suspended.error().code());
    EXPECT_FALSE(moved.schema_expired());
    EXPECT_EQ(VmStep::Done, TakeValue(moved.Step()));
    RequireStatus(moved.Reset());
    EXPECT_FALSE(moved.schema_expired());
  }
}

TEST(VmSnapshotTest, ResetCanAttachToANewDataOnlySnapshot) {
  std::vector<std::byte> bytes = ReadBytes(FixturePath());
  TemporaryDatabase database(bytes);
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());

  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(9));
  const BytecodeProgram program =
      BuildProgram(*pager, 1, 0, std::move(constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   },
                   std::nullopt, true);
  Vm vm = CreateAttachedVm(program, *pager_database, kCatalogGeneration);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Done);
  RequireStatus(vm.Reset());
  RequireStatus(pager->EndRead());

  const std::uint32_t next_change = Read32(bytes, 24) + 1U;
  Write32(bytes, 24, next_change);
  Write32(bytes, 92, next_change);
  database.Rewrite(bytes);

  RequireStatus(pager->BeginRead());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration}));
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(vm), 9);
  RequireStatus(vm.Reset());
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, RetainsFieldStorageAcrossScalarAndNullRegisterStores) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(7));
  constants.push_back(SqlValue::Real(1.25));
  constants.emplace_back();
  const BytecodeProgram program = BuildProgram(
      *pager_, 1, 0, std::move(constants), {},
      {ReadCursorDescriptor{
          .root_page = RootPageNumber(1),
          .storage = CursorStorageKind::RowIdTable,
          .record_field_count = 5,
          .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                       .record_field = 4}},
          .index_columns = {},
      }},
      {ResultColumn()},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(14)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ResultRowInstruction{.first = Reg(0), .count = 1},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_TRUE(OnlyRowValue(vm).text_value().has_value());
  const std::string text{OnlyRowValue(vm).text_value()->bytes()};
  const std::size_t capacity = OnlyRowValue(vm).owned_capacity_bytes();
  ASSERT_GT(capacity, 0U);
  for (const SqlValueType expected :
       {SqlValueType::Integer, SqlValueType::Real, SqlValueType::Null}) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(expected, OnlyRowValue(vm).type());
    EXPECT_GE(OnlyRowValue(vm).owned_capacity_bytes(), capacity);
  }
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectText(OnlyRowValue(vm), text);
  EXPECT_GE(OnlyRowValue(vm).owned_capacity_bytes(), capacity);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, PublishesNullRowsThenRepositionsTheOwnedTableCursor) {
  const BytecodeProgram program = BuildProgram(
      *pager_, 2, 0, {}, {},
      {TableDescriptor({
          CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0},
          CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1},
      })},
      {ResultColumn("id"), ResultColumn("key")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          NullRowInstruction{.cursor = Cursor(0)},
          ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          NullRowInstruction{.cursor = Cursor(0), .enabled = false},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(12)},
          ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
  EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(SqlValueType::Integer, vm.row()[0].type());
  EXPECT_EQ(SqlValueType::Text, vm.row()[1].type());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, NullPublicationDiscardsCachedRecordsAndIgnoresMissingFieldDefaults) {
  CursorFieldSource missing{
      .kind = CursorFieldSourceKind::RecordField,
      .record_field = 31,
      .missing_value_kind = MissingFieldValueKind::Constant,
      .missing_value = Constant(0),
  };
  auto descriptor = TableDescriptor(
      {
          CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1},
          missing,
      },
      32);
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(42));
  const BytecodeProgram program = BuildProgram(
      *pager_, 2, 0, std::move(constants), {}, {std::move(descriptor)},
      {ResultColumn("key"), ResultColumn("default")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(12)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          NullRowInstruction{.cursor = Cursor(0)},
          NullRowInstruction{.cursor = Cursor(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(SqlValueType::Text, vm.row()[0].type());
  ExpectInteger(vm.row()[1], 42);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
  EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(SqlValueType::Text, vm.row()[0].type());
}

TEST_F(VmTest, ConsumesVirtualRowsWithoutAdvancingPhysicalTableOrIndexStorage) {
  for (const bool index : {false, true}) {
    for (const bool previous : {false, true}) {
      auto descriptor = index ? BinaryIndexDescriptor()
                              : TableDescriptor({
                                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                                      .record_field = 1},
                                });
      const std::vector<std::string> symbols =
          index ? std::vector<std::string>{"BINARY"} : std::vector<std::string>{};
      const Instruction advance =
          previous
              ? Instruction{PreviousInstruction{.cursor = Cursor(0), .previous_target = Address(4)}}
              : Instruction{NextInstruction{.cursor = Cursor(0), .next_target = Address(4)}};
      const BytecodeProgram program = BuildProgram(
          *pager_, 1, 0, {}, symbols, {std::move(descriptor)}, {ResultColumn()},
          {
              OpenReadCursorInstruction{.cursor = Cursor(0)},
              NullRowInstruction{.cursor = Cursor(0)},
              ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
              ResultRowInstruction{.first = Reg(0), .count = 1},
              advance,
              CloseCursorInstruction{.cursor = Cursor(0)},
              HaltInstruction{},
          });
      Vm vm = CreateCoreVm(program);
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      EXPECT_EQ(SqlValueType::Null, OnlyRowValue(vm).type());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      EXPECT_EQ(7U, vm.executed_instruction_count());
    }
  }
}
}  // namespace
}  // namespace modern_sqlite
