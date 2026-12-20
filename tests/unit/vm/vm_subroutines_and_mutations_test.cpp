#include "tests/unit/vm/vm_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace vm_test_support;

TEST(VmReadSubroutine, PreservesCallerRowsAcrossNormalEmptyAndRepeatedPrivateReads) {
  for (const bool populated : {false, true}) {
    SCOPED_TRACE(populated);
    test::WritePagerFixedVfs vfs{false};
    [[maybe_unused]] const auto initialized = InitializedWriteDatabase(vfs);
    if (populated) {
      InsertDirectWriteRow(vfs, 9, "private");
    }
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const auto program = PrivateReadSubroutineProgram(*pager);
    Vm vm = CreateAttachedVm(program, *pager_database, 0);
    for (std::size_t iteration = 0; iteration < 3U; ++iteration) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(2U, vm.row().size());
      ExpectInteger(vm.row()[0], populated ? 9 : 0);
      EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
      RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, 0}));
    }
    RequireStatus(pager->EndRead());
  }
}

TEST(VmReadSubroutine, RecoversPrivateCursorIoFailureWithoutRetainingContinuations) {
  test::WritePagerFixedVfs vfs{false};
  [[maybe_unused]] const auto initialized = InitializedWriteDatabase(vfs);
  InsertDirectWriteRow(vfs, 9, "private");
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const auto program = PrivateReadSubroutineProgram(*pager);
  Vm vm = CreateAttachedVm(program, *pager_database, 0);
  vfs.FailDatabaseReadAfter(0U, ErrorCode::Io);
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, 0}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(vm.row()[0], 9);
  EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(VmReadSubroutine, PreservesParentCapabilitiesAcrossNestedReadCalls) {
  test::WritePagerFixedVfs vfs{false};
  [[maybe_unused]] const auto initialized = InitializedWriteDatabase(vfs);
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  const ReadCursorDescriptor cursor{
      .root_page = RootPageNumber(1),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields = {},
      .index_columns = {},
  };
  for (const std::uint32_t count : {1U, 8U, 33U, 64U}) {
    SCOPED_TRACE(count);
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager, 0);
    input.register_count = 1;
    input.cursors = std::vector<ReadCursorDescriptor>(count, cursor);
    input.result_columns = {ResultColumn()};
    input.instructions = {
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        HaltInstruction{},
    };
    for (std::uint32_t index = 0; index < count; ++index) {
      const auto entry = static_cast<std::uint32_t>(input.instructions.size());
      input.instructions.push_back(OpenReadCursorInstruction{.cursor = Cursor(index)});
      input.instructions.push_back(NullRowInstruction{.cursor = Cursor(index)});
      if (index + 1U < count) {
        input.instructions.push_back(
            CallSubroutineInstruction{.subroutine = SubroutineId{index + 1U}});
      }
      input.instructions.push_back(ReadRowIdInstruction{.cursor = Cursor(index), .output = Reg(0)});
      input.instructions.push_back(CloseCursorInstruction{.cursor = Cursor(index)});
      input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{index}});
      input.subroutines.push_back(SubroutineDescriptor{
          .entry = Address(entry),
          .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
          .kind = SubroutineKind::Read,
      });
    }
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    EXPECT_EQ(count, program.verification_metrics().maximum_subroutine_depth);
    Vm vm = CreateAttachedVm(program, *pager_database, 0);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(SqlValueType::Null, OnlyRowValue(vm).type());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, ExecutesPrivateReadTemporaryAndAggregateLifecycles) {
  const TemporaryStorageFactory factory = TakeValue(TemporaryStorageFactory::Create(
      vfs_, *pager_,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory,
                              .sorter_memory_threshold = ByteCount{1U << 20U}}));
  for (const std::uint32_t family : {0U, 1U, 2U, 3U}) {
    SCOPED_TRACE(family);
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 2;
    input.parameter_count = 1;
    input.symbols = {"BINARY", "sum"};
    input.result_columns = {ResultColumn()};
    input.instructions = {
        LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(1), .count = 1},
        HaltInstruction{},
    };
    if (family == 0U) {
      input.sorters.push_back(SorterDescriptor());
      input.instructions.push_back(OpenSorterInstruction{.sorter = SorterId{0}});
      input.instructions.push_back(CloseSorterInstruction{.sorter = SorterId{0}});
    } else if (family == 1U) {
      input.top_ns.push_back(SorterDescriptor());
      input.instructions.push_back(OpenTopNInstruction{.top_n = TopNId{0}, .bound = Reg(0)});
      input.instructions.push_back(CloseTopNInstruction{.top_n = TopNId{0}});
    } else if (family == 2U) {
      input.relations.push_back(SorterDescriptor());
      input.instructions.push_back(OpenRelationInstruction{.relation = RelationId{0}});
      input.instructions.push_back(CloseRelationInstruction{.relation = RelationId{0}});
    } else {
      input.aggregates.push_back(AggregateDescriptorFor(Symbol(1), Symbol(0), 1));
      input.instructions.push_back(OpenAggregateInstruction{.aggregate = AggregateId{0}});
      input.instructions.push_back(
          StepAggregateInstruction{.aggregate = AggregateId{0}, .first_argument = Reg(0)});
      input.instructions.push_back(
          FinalizeAggregateInstruction{.aggregate = AggregateId{0}, .output = Reg(1)});
      input.instructions.push_back(CloseAggregateInstruction{.aggregate = AggregateId{0}});
    }
    if (family != 3U) {
      input.instructions.push_back(CopyInstruction{.input = Reg(0), .output = Reg(1)});
    }
    input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
    input.subroutines.push_back(SubroutineDescriptor{
        .entry = Address(4),
        .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
        .kind = SubroutineKind::Read,
    });
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    for (const std::int64_t value : {1, 3}) {
      RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(value)));
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectInteger(OnlyRowValue(vm), value);
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
      RequireStatus(
          vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    }
  }
}

TEST(VmReadSubroutine, RecoversPrivateSorterFactoryAndPmaWriteFailures) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager);
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(4096));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(0));
  input.symbols = {"BINARY"};
  input.result_columns = {ResultColumn()};
  input.sorters.push_back(OrderingRecordDescriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
  });
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(5), .end = Address(16), .kind = SubroutineKind::Read});
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      OpenSorterInstruction{.sorter = SorterId{0}},
      InsertSorterInstruction{.sorter = SorterId{0}, .first_value = Reg(0), .value_count = 1},
      BinaryInstruction{.operation = BinaryOperation::Subtract,
                        .left = Reg(0),
                        .right = Reg(1),
                        .output = Reg(0)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(6)},
      RewindSorterInstruction{.sorter = SorterId{0}, .empty_target = Address(13)},
      ReadSorterFieldInstruction{.sorter = SorterId{0}, .field = 0, .output = Reg(0)},
      CloseSorterInstruction{.sorter = SorterId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
      CloseSorterInstruction{.sorter = SorterId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{32U << 10U}}));
  Vm vm = CreateAttachedVm(program, *pager_database, kCatalogGeneration);
  const auto missing = vm.Step();
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing.error().code());
  RequireStatus(vm.Reset());
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  vfs.FailPathlessWriteAfter(0U, ErrorCode::Io);
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_GT(vfs.pathless_open_count(), 0U);
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(vm.Reset());
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 1);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, TransfersOwnedBindingsWithoutCopyingTheirBacking) {
  const BytecodeProgram program =
      BuildProgram(*pager_, 5, 5, {}, {}, {},
                   {ResultColumn("null"), ResultColumn("integer"), ResultColumn("real"),
                    ResultColumn("text"), ResultColumn("blob")},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       LoadParameterInstruction{.parameter = Parameter(1), .output = Reg(1)},
                       LoadParameterInstruction{.parameter = Parameter(2), .output = Reg(2)},
                       LoadParameterInstruction{.parameter = Parameter(3), .output = Reg(3)},
                       LoadParameterInstruction{.parameter = Parameter(4), .output = Reg(4)},
                       ResultRowInstruction{.first = Reg(0), .count = 5},
                       HaltInstruction{},
                   });
  std::optional<Vm> source{TakeValue(Vm::Create(program, VmEnvironment::Core()))};
  ASSERT_TRUE(source.has_value());
  Vm destination = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  std::string text(128U, 't');
  text[64] = '\0';
  const SqlValue blob = SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(std::string(512U, 'b'))));
  RequireStatus(source->Bind(Parameter(1), SqlValue::Integer(-42)));
  RequireStatus(source->Bind(Parameter(2), SqlValue::Real(3.125)));
  RequireStatus(source->Bind(Parameter(3), SqlValue::Text(text)));
  RequireStatus(source->Bind(Parameter(4), blob));
  RequireStatus(destination.Bind(Parameter(0), SqlValue::Text(std::string(128U, 'x'))));
  const auto source_text = source->bindings()[3].text_value();
  const auto source_blob = source->bindings()[4].blob_value();
  const auto expected_blob = blob.blob_value();
  if (!source_text.has_value() || !source_blob.has_value() || !expected_blob.has_value()) {
    FAIL() << "caller and source bindings must retain their text/blob types";
  }
  const char* const owned_text = source_text->data();
  const std::byte* const owned_blob = source_blob->data();
  EXPECT_NE(text.data(), owned_text);
  EXPECT_NE(expected_blob->data(), owned_blob);

  RequireStatus(destination.TransferBindingsFrom(*source));

  ASSERT_EQ(5U, source->bindings().size());
  ASSERT_EQ(5U, destination.bindings().size());
  for (const SqlValue& value : source->bindings()) {
    EXPECT_EQ(SqlValueType::Null, value.type());
  }
  EXPECT_EQ(SqlValueType::Null, destination.bindings()[0].type());
  EXPECT_EQ(-42, destination.bindings()[1].integer_value());
  EXPECT_EQ(3.125, destination.bindings()[2].real_value());
  const auto destination_text = destination.bindings()[3].text_value();
  const auto destination_blob = destination.bindings()[4].blob_value();
  if (!destination_text.has_value() || !destination_blob.has_value()) {
    FAIL() << "transferred bindings must retain their text/blob types";
  }
  EXPECT_EQ(owned_text, destination_text->data());
  EXPECT_EQ(std::string_view{text}, destination_text->bytes());
  EXPECT_EQ(owned_blob, destination_blob->data());
  EXPECT_TRUE(std::ranges::equal(*expected_blob, *destination_blob));
  RequireStatus(source->Bind(Parameter(3), SqlValue::Text("reused")));
  source.reset();

  RequireStatus(
      destination.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(destination.Step()));
  ASSERT_EQ(5U, destination.row().size());
  const auto row_text = destination.row()[3].text_value();
  const auto row_blob = destination.row()[4].blob_value();
  if (!row_text.has_value() || !row_blob.has_value()) {
    FAIL() << "parameter loads must retain their text/blob types";
  }
  EXPECT_EQ(owned_text, row_text->data());
  EXPECT_EQ(owned_blob, row_blob->data());
  EXPECT_EQ(std::string_view{text}, row_text->bytes());
  EXPECT_EQ(VmStep::Done, TakeValue(destination.Step()));
  RequireStatus(destination.Reset());
  const auto reset_text = destination.bindings()[3].text_value();
  if (!reset_text.has_value()) {
    FAIL() << "reset must retain the owned text binding";
  }
  EXPECT_EQ(owned_text, reset_text->data());
  RequireStatus(destination.ClearBindings());
  EXPECT_EQ(SqlValueType::Null, destination.bindings()[4].type());
}

TEST_F(VmTest, RejectsInvalidBindingTransfersBeforeChangingEitherOwner) {
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 2, {}, {}, {}, {ResultColumn("value")},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  Vm source = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  Vm destination = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const SqlValue blob = SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(std::string(128U, 'b'))));
  RequireStatus(source.Bind(Parameter(0), SqlValue::Integer(7)));
  RequireStatus(source.Bind(Parameter(1), blob));
  RequireStatus(destination.Bind(Parameter(0), SqlValue::Integer(99)));
  const auto source_blob = source.bindings()[1].blob_value();
  if (!source_blob.has_value()) {
    FAIL() << "source must own its bound blob";
  }
  const std::byte* const source_bytes = source_blob->data();
  const auto expect_unchanged = [&] {
    EXPECT_EQ(7, source.bindings()[0].integer_value());
    const auto preserved_blob = source.bindings()[1].blob_value();
    if (!preserved_blob.has_value()) {
      FAIL() << "rejected transfer must retain the source blob";
    }
    EXPECT_EQ(source_bytes, preserved_blob->data());
    EXPECT_EQ(99, destination.bindings()[0].integer_value());
    EXPECT_EQ(SqlValueType::Null, destination.bindings()[1].type());
  };
  const auto self = source.TransferBindingsFrom(source);
  ASSERT_FALSE(self.has_value());
  EXPECT_EQ(ErrorCode::Misuse, self.error().code());
  expect_unchanged();

  const BytecodeProgram one_parameter =
      BuildProgram(*pager_, 0, 1, {}, {}, {}, {}, {HaltInstruction{}});
  Vm mismatched = TakeValue(Vm::Create(one_parameter, VmEnvironment::Core()));
  RequireStatus(mismatched.Bind(Parameter(0), SqlValue::Integer(99)));
  const auto count = mismatched.TransferBindingsFrom(source);
  ASSERT_FALSE(count.has_value());
  EXPECT_EQ(ErrorCode::Misuse, count.error().code());
  EXPECT_EQ(99, mismatched.bindings()[0].integer_value());
  expect_unchanged();

  Vm limited =
      TakeValue(Vm::Create(program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 64U}));
  RequireStatus(limited.Bind(Parameter(0), SqlValue::Integer(99)));
  const auto limit = limited.TransferBindingsFrom(source);
  ASSERT_FALSE(limit.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, limit.error().code());
  EXPECT_EQ(99, limited.bindings()[0].integer_value());
  EXPECT_EQ(SqlValueType::Null, limited.bindings()[1].type());
  expect_unchanged();

  Vm moved_source = std::move(source);
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  const auto invalid_source = destination.TransferBindingsFrom(source);
  ASSERT_FALSE(invalid_source.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_source.error().code());
  source = std::move(moved_source);
  Vm moved_destination = std::move(destination);
  const auto invalid_destination = destination.TransferBindingsFrom(source);
  ASSERT_FALSE(invalid_destination.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_destination.error().code());
  destination = std::move(moved_destination);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  expect_unchanged();

  for (const VmState state : {VmState::Ready, VmState::Row, VmState::Done, VmState::Error}) {
    SCOPED_TRACE(static_cast<int>(state));
    const auto advance = [&](Vm& vm) {
      RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
      if (state == VmState::Error) {
        const auto failed = vm.Step();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(ErrorCode::Interrupted, failed.error().code());
        RequireStatus(vm.DetachExecutionContext());
      } else if (state != VmState::Ready) {
        EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
        if (state == VmState::Done) {
          EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
          RequireStatus(vm.DetachExecutionContext());
        }
      }
    };
    const VmLimits limits{
        .maximum_instructions_per_step =
            state == VmState::Error ? 0U : std::numeric_limits<std::uint64_t>::max(),
    };
    Vm active = TakeValue(Vm::Create(program, VmEnvironment::Core(), limits));
    RequireStatus(active.Bind(Parameter(0), SqlValue::Integer(11)));
    advance(active);
    const auto from_active = destination.TransferBindingsFrom(active);
    ASSERT_FALSE(from_active.has_value());
    EXPECT_EQ(ErrorCode::Misuse, from_active.error().code());
    EXPECT_EQ(11, active.bindings()[0].integer_value());
    expect_unchanged();
    const auto into_active = active.TransferBindingsFrom(source);
    ASSERT_FALSE(into_active.has_value());
    EXPECT_EQ(ErrorCode::Misuse, into_active.error().code());
    EXPECT_EQ(11, active.bindings()[0].integer_value());
    expect_unchanged();
    RequireStatus(active.Reset());
  }
}

TEST_F(VmTest, ExecutesBindingsRowsHaltAndReset) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(40));
  const BytecodeProgram program =
      BuildProgram(*pager_, 3, 1, std::move(constants), {}, {}, {ResultColumn("sum")},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(1)},
                       BinaryInstruction{
                           .operation = BinaryOperation::Add,
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(2), .count = 1},
                       HaltInstruction{},
                   });

  Vm vm = CreateCoreVm(program);
  EXPECT_EQ(vm.state(), VmState::Ready);

  const SqlValue binding = SqlValue::Integer(2);
  RequireStatus(vm.Bind(Parameter(0), binding));
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Row);
  EXPECT_EQ(vm.state(), VmState::Row);
  ExpectInteger(OnlyRowValue(vm), 42);
  EXPECT_EQ(vm.executed_instruction_count(), 4U);
  const Status rebound_while_suspended = vm.Bind(Parameter(0), binding);
  ASSERT_FALSE(rebound_while_suspended.has_value());
  EXPECT_EQ(rebound_while_suspended.error().code(), ErrorCode::Misuse);

  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Done);
  EXPECT_EQ(vm.state(), VmState::Done);
  EXPECT_TRUE(vm.row().empty());
  EXPECT_EQ(vm.executed_instruction_count(), 5U);
  const auto repeated = vm.Step();
  ASSERT_FALSE(repeated.has_value());
  EXPECT_EQ(repeated.error().code(), ErrorCode::Misuse);

  RequireStatus(vm.Reset());
  EXPECT_EQ(vm.state(), VmState::Ready);
  EXPECT_EQ(vm.executed_instruction_count(), 0U);
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ExpectInteger(OnlyRowValue(vm), 42);

  RequireStatus(vm.Reset());
  RequireStatus(vm.ClearBindings());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Row);
  EXPECT_EQ(OnlyRowValue(vm).type(), SqlValueType::Null);
}

TEST_F(VmTest, ExecutesNestedTypedSubroutinesAndRebindsWithoutLosingContinuations) {
  for (const std::uint32_t count : {1U, 8U, 64U}) {
    SCOPED_TRACE(count);
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 2;
    input.parameter_count = 1;
    input.constants.push_back(SqlValue::Integer(1));
    input.result_columns.push_back(ResultColumn());
    input.instructions = {
        LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        HaltInstruction{},
    };
    for (std::uint32_t index = 0; index < count; ++index) {
      const auto entry = static_cast<std::uint32_t>(input.instructions.size());
      if (index + 1U < count) {
        input.instructions.push_back(
            CallSubroutineInstruction{.subroutine = SubroutineId{index + 1U}});
      }
      input.instructions.push_back(BinaryInstruction{
          .operation = BinaryOperation::Add, .left = Reg(0), .right = Reg(1), .output = Reg(0)});
      input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{index}});
      input.subroutines.push_back(SubroutineDescriptor{
          .entry = Address(entry),
          .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
      });
    }
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    EXPECT_EQ(count, program.verification_metrics().maximum_subroutine_depth);
    Vm vm = CreateCoreVm(program);
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(10)));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 10 + count);
    EXPECT_EQ(3U * count + 3U, vm.executed_instruction_count());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 10 + count);
    RequireStatus(vm.Reset());
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(20)));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 20 + count);
  }
}

TEST_F(VmTest, ResetsInterruptedSubroutineContinuationsBeforeAnotherExecution) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 2;
  input.parameter_count = 1;
  input.constants.push_back(SqlValue::Integer(42));
  input.result_columns.push_back(ResultColumn());
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(8), .end = Address(11)});
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(5)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      CopyInstruction{.input = Reg(1), .output = Reg(1)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program, VmLimits{.maximum_instructions_per_step = 4});
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(1)));
  const auto interrupted = vm.Step();
  ASSERT_FALSE(interrupted.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, interrupted.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(0)));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 42);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, RecoversTypedScalarErrorsFromSubroutinesWithoutLosingBindings) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 1;
  input.parameter_count = 1;
  input.symbols = {"BINARY", "abs"};
  input.result_columns.push_back(ResultColumn());
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(4), .end = Address(6)});
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      CallScalarInstruction{.function = Symbol(1),
                            .collation = Symbol(0),
                            .first_argument = Reg(0),
                            .argument_count = 1,
                            .output = Reg(0)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(-7)));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 7);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, MatchesIndependentSharedSubroutineDagModel) {
  std::minstd_rand random{0x53756231U};
  for (std::uint32_t example = 0; example < 32U; ++example) {
    const std::uint32_t count = example < 3U ? std::array{2U, 8U, 16U}[example]
                                             : 2U + static_cast<std::uint32_t>(random() % 15U);
    SCOPED_TRACE(example);
    SCOPED_TRACE(count);
    std::vector<std::optional<std::uint32_t>> extra_targets(count);
    for (std::uint32_t index = 0; index + 2U < count; ++index) {
      if (random() % 2U == 0U) {
        extra_targets[index] =
            index + 2U + static_cast<std::uint32_t>(random() % (count - index - 2U));
      }
    }
    std::vector<std::int64_t> contributions(count, 1);
    for (std::size_t index = count; index-- > 0U;) {
      if (index + 1U < count) {
        contributions[index] += contributions[index + 1U];
      }
      if (extra_targets[index].has_value()) {
        contributions[index] += contributions[*extra_targets[index]];
      }
    }
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 2;
    input.parameter_count = 1;
    input.constants.push_back(SqlValue::Integer(1));
    input.result_columns.push_back(ResultColumn());
    input.instructions = {
        LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{count - 1U}},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        HaltInstruction{},
    };
    for (std::uint32_t index = 0; index < count; ++index) {
      const auto entry = static_cast<std::uint32_t>(input.instructions.size());
      if (index + 1U < count) {
        input.instructions.push_back(
            CallSubroutineInstruction{.subroutine = SubroutineId{index + 1U}});
      }
      if (extra_targets[index].has_value()) {
        input.instructions.push_back(
            CallSubroutineInstruction{.subroutine = SubroutineId{*extra_targets[index]}});
      }
      input.instructions.push_back(BinaryInstruction{
          .operation = BinaryOperation::Add, .left = Reg(0), .right = Reg(1), .output = Reg(0)});
      input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{index}});
      input.subroutines.push_back(SubroutineDescriptor{
          .entry = Address(entry),
          .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
      });
    }
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    EXPECT_EQ(count, program.verification_metrics().maximum_subroutine_depth);
    Vm vm = CreateCoreVm(program);
    for (const std::int64_t seed : {-1, 0, 10}) {
      RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(seed)));
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectInteger(OnlyRowValue(vm), seed + 1 + contributions.front());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
      RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    }
  }
}

TEST_F(VmTest, ExecutesLoopingSubroutineThroughTheCanonicalRegisterLattice) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 4;
  input.constants.push_back(SqlValue::Integer(0));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(3));
  input.symbols = {"BINARY"};
  input.result_columns.push_back(ResultColumn());
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(6), .end = Address(10)});
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      BinaryInstruction{
          .operation = BinaryOperation::Add, .left = Reg(0), .right = Reg(1), .output = Reg(0)},
      CompareInstruction{.comparison = SqlComparison::Less,
                         .affinity = TypeAffinity::Numeric,
                         .collation = Symbol(0),
                         .left = Reg(0),
                         .right = Reg(2),
                         .output = Reg(3)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(3), .target = Address(6)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 3);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, CollectsAndIteratesBoundedRowidLists) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(3));
  constants.push_back(SqlValue::Integer(1));
  constants.push_back(SqlValue::Integer(2));
  const BytecodeProgram program =
      BuildProgram(*pager_, 2, 0, std::move(constants), {}, {}, {ResultColumn("rowid")},
                   {
                       ClearRowIdListInstruction{},
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       RewindRowIdListInstruction{
                           .output = Reg(1),
                           .empty_target = Address(11),
                       },
                       ResultRowInstruction{.first = Reg(1), .count = 1},
                       NextRowIdListInstruction{
                           .output = Reg(1),
                           .next_target = Address(8),
                       },
                       HaltInstruction{},
                       HaltInstruction{},
                   });

  Vm vm = CreateCoreVm(program);
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(3, OnlyRowValue(vm).integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(1, OnlyRowValue(vm).integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, OnlyRowValue(vm).integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(3, OnlyRowValue(vm).integer_value());
  RequireStatus(vm.Reset());

  std::vector<SqlValue> overflow_constants;
  overflow_constants.push_back(SqlValue::Integer(1));
  overflow_constants.push_back(SqlValue::Integer(2));
  overflow_constants.push_back(SqlValue::Integer(3));
  const BytecodeProgram overflow =
      BuildProgram(*pager_, 1, 0, std::move(overflow_constants), {}, {}, {},
                   {
                       ClearRowIdListInstruction{},
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       HaltInstruction{},
                   });
  Vm limited = CreateCoreVm(overflow, VmLimits{.maximum_value_bytes = 16});
  const auto too_large = limited.Step();
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, too_large.error().code());
  RequireStatus(limited.DetachExecutionContext());

  std::vector<SqlValue> invalid_constants;
  invalid_constants.push_back(SqlValue::Text("1.5"));
  const BytecodeProgram invalid =
      BuildProgram(*pager_, 1, 0, std::move(invalid_constants), {}, {}, {},
                   {
                       ClearRowIdListInstruction{},
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       AppendRowIdListInstruction{.input = Reg(0)},
                       HaltInstruction{},
                   });
  Vm invalid_vm = CreateCoreVm(invalid);
  const auto mismatch = invalid_vm.Step();
  ASSERT_FALSE(mismatch.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, mismatch.error().code());
  RequireStatus(invalid_vm.DetachExecutionContext());
}

TEST_F(VmTest, AttachesAndDetachesExecutionContextsExplicitly) {
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(7));
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 0, std::move(constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });

  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  EXPECT_FALSE(vm.has_execution_context());
  const auto detached_step = vm.Step();
  ASSERT_FALSE(detached_step.has_value());
  EXPECT_EQ(ErrorCode::Misuse, detached_step.error().code());
  EXPECT_EQ(VmState::Ready, vm.state());

  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_TRUE(vm.has_execution_context());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const Status suspended_detach = vm.DetachExecutionContext();
  ASSERT_FALSE(suspended_detach.has_value());
  EXPECT_EQ(ErrorCode::Misuse, suspended_detach.error().code());

  RequireStatus(vm.Reset());
  EXPECT_FALSE(vm.has_execution_context());
  EXPECT_EQ(VmState::Ready, vm.state());

  ProgramInput write_input;
  write_input.schema_version = CurrentSchema(*pager_);
  write_input.statement_kind = ProgramStatementKind::Update;
  write_input.transaction_access = ProgramTransactionAccess::Write;
  write_input.mutation_result.publishes_changes = true;
  write_input.instructions.emplace_back(HaltInstruction{});
  const BytecodeProgram write_program = TakeProgramValue(BytecodeProgram::Create(write_input));
  Vm write_vm = TakeValue(Vm::Create(write_program, VmEnvironment::Core()));
  const Status missing_writer =
      write_vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration});
  ASSERT_FALSE(missing_writer.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_writer.error().code());
  EXPECT_FALSE(write_vm.has_execution_context());
}

TEST(VmWriteTest, InsertsGeneratedRowidRecordAndPublishesMutationResults) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  ASSERT_NE(nullptr, statement.writer());

  const BytecodeProgram program = TableInsertProgram(SqlValue{}, SqlValue::Integer(42));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  EXPECT_EQ(1U, vm.change_count());
  EXPECT_EQ(std::optional<std::int64_t>{1}, vm.last_insert_rowid_event());
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(statement.Succeed());

  const auto rows = ReadWriteTableRows(vfs);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0].first);
  ASSERT_EQ(2U, rows[0].second.size());
  EXPECT_EQ(SqlValueType::Null, rows[0].second[0].type());
  ExpectText(rows[0].second[1], "42");
}

TEST(VmWriteTest, RejectsDuplicateRowidAndNotNullBeforePublishingChanges) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram seed = TableInsertProgram(SqlValue::Integer(1), SqlValue::Text("seed"));
    Vm vm = TakeValue(Vm::Create(seed, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram duplicate =
        TableInsertProgram(SqlValue::Text("1"), SqlValue::Text("duplicate"));
    Vm vm = TakeValue(Vm::Create(duplicate, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto inserted = vm.Step();
    ASSERT_FALSE(inserted.has_value());
    EXPECT_EQ(ErrorCode::Constraint, inserted.error().code());
    EXPECT_EQ(0U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram fractional =
        TableInsertProgram(SqlValue::Text("1.5"), SqlValue::Text("fractional"));
    Vm vm = TakeValue(Vm::Create(fractional, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto inserted = vm.Step();
    ASSERT_FALSE(inserted.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, inserted.error().code());
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram not_null = TableInsertProgram(SqlValue{}, SqlValue{});
    Vm vm = TakeValue(Vm::Create(not_null, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto inserted = vm.Step();
    ASSERT_FALSE(inserted.has_value());
    EXPECT_EQ(ErrorCode::Constraint, inserted.error().code());
    EXPECT_EQ(0U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }

  const auto rows = ReadWriteTableRows(vfs);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(1, rows[0].first);
  ExpectText(rows[0].second[1], "seed");
}

TEST(VmWriteTest, RetainsEquivalentAnalyzePrefixesAndNativeComparedWidths) {
  class TraceCollation final : public Collation {
   public:
    explicit TraceCollation(std::string_view name) : name_(name) {}

    [[nodiscard]] std::string_view name() const noexcept override { return name_; }

    [[nodiscard]] std::weak_ordering Compare(Utf8View left,
                                             Utf8View right) const noexcept override {
      if (comparisons < arguments.size()) {
        arguments[comparisons] = {left.bytes().empty() ? '\0' : left.bytes().front(),
                                  right.bytes().empty() ? '\0' : right.bytes().front()};
      }
      ++comparisons;
      return NoCaseCollation().Compare(left, right);
    }

    void Reset() const noexcept {
      comparisons = 0;
      arguments = {};
    }

    mutable std::size_t comparisons = 0;
    mutable std::array<std::pair<char, char>, 2> arguments{};

   private:
    std::string_view name_;
  };
  const TraceCollation head{"STAT1_HEAD"};
  const TraceCollation tail{"STAT1_TAIL"};
  const std::array<const Collation*, 3> collations{&BinaryCollation(), &head, &tail};
  const std::array<ScalarFunction, 1> functions{
      ScalarFunction{"check_stat1", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None,
                     [](const ScalarFunctionContext&,
                        std::span<const SqlValue> arguments) -> Result<SqlValue> {
                       ExpectText(arguments[0], "3 3 1");
                       return SqlValue{};
                     }},
  };
  const FunctionRegistry registry{functions};
  test::WritePagerFixedVfs vfs{false};
  PageNumber root{0};
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    RequireStatus(statement.writer()->InitializeDatabase());
    const std::array<IndexColumnOrder, 3> columns{IndexColumnOrder{head}, IndexColumnOrder{tail},
                                                  IndexColumnOrder{BinaryCollation()}};
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        *(statement.writer()), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    root = index.root_page();
    const std::array<std::pair<std::string_view, std::string_view>, 3> keys{
        std::pair{"A", "x"}, std::pair{"a", "y"}, std::pair{"a", "z"}};
    std::int64_t rowid = 0;
    for (const auto& [first, second] : keys) {
      const std::array values{SqlValue::Text(std::string{first}),
                              SqlValue::Text(std::string{second}), SqlValue::Integer(++rowid)};
      RequireStatus(index.Insert(values));
    }
    RequireStatus(statement.Succeed());
  }
  for (const Stat1IndexPolicy policy : {Stat1IndexPolicy::Ordinary, Stat1IndexPolicy::UniqueNotNull,
                                        Stat1IndexPolicy::PrimaryWithoutRowid}) {
    head.Reset();
    tail.Reset();
    ProgramInput input;
    input.statement_kind = ProgramStatementKind::Analyze;
    input.transaction_access = ProgramTransactionAccess::Write;
    input.rollback_mode = ProgramRollbackMode::StatementScope;
    input.register_count = 2;
    input.symbols = {"BINARY", "STAT1_HEAD", "STAT1_TAIL", "check_stat1"};
    input.cursors.push_back(ReadCursorDescriptor{
        .root_page = RootPageNumber(root.value()),
        .storage = CursorStorageKind::Index,
        .record_field_count = 3,
        .fields = {},
        .index_columns =
            {
                IndexColumnMetadata{.collation = Symbol(1), .order = BytecodeSortOrder::Ascending},
                IndexColumnMetadata{.collation = Symbol(2), .order = BytecodeSortOrder::Ascending},
                IndexColumnMetadata{.collation = Symbol(0), .order = BytecodeSortOrder::Ascending},
            },
        .index_key_field_count = policy == Stat1IndexPolicy::UniqueNotNull ||
                                         policy == Stat1IndexPolicy::PrimaryWithoutRowid
                                     ? 2U
                                     : 3U,
    });
    input.instructions = {
        ComputeIndexStat1Instruction{
            .cursor = Cursor(0), .key_term_count = 2, .policy = policy, .output = Reg(0)},
        CallScalarInstruction{.function = Symbol(3),
                              .collation = Symbol(0),
                              .first_argument = Reg(0),
                              .argument_count = 1,
                              .output = Reg(1)},
        HaltInstruction{},
    };
    const BytecodeProgram program = TakeProgramValue(BytecodeProgram::Create(input));
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write, .rollback = StatementRollbackMode::StatementScope}));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment{registry, collations}));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(2U, head.comparisons);
    EXPECT_EQ((std::array{std::pair{'A', 'a'}, std::pair{'A', 'a'}}), head.arguments);
    EXPECT_EQ(policy == Stat1IndexPolicy::Ordinary ? 2U : 0U, tail.comparisons);
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }
}

TEST(VmWriteTest, PreflightsMaintainsAndValidatesIndexEntries) {
  test::WritePagerFixedVfs vfs{false};
  PageNumber index_root{0};
  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    RequireStatus(statement.writer()->InitializeDatabase());
    const std::array<IndexColumnOrder, 2> columns{
        IndexColumnOrder{BinaryCollation()},
        IndexColumnOrder{BinaryCollation()},
    };
    IndexBtreeWriter index = TakeValue(modern_sqlite::test::CreateIndexBtree(
        *(statement.writer()), columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    index_root = index.root_page();
    std::array<SqlValue, 2> seed{SqlValue::Text("key"), SqlValue::Integer(7)};
    RequireStatus(index.Insert(seed));
    RequireStatus(statement.Succeed());
  }

  enum class IndexAction : std::uint8_t {
    Check,
    Insert,
    InsertUnchecked,
    Delete,
  };
  const auto program = [&](ProgramStatementKind statement_kind, SqlValue key, std::int64_t rowid,
                           IndexAction action,
                           std::optional<std::int64_t> ignored_rowid = std::nullopt) {
    ProgramInput input;
    input.schema_version = SchemaVersionRequirement{};
    input.statement_kind = statement_kind;
    input.transaction_access = ProgramTransactionAccess::Write;
    input.rollback_mode = ProgramRollbackMode::StatementScope;
    input.mutation_result =
        statement_kind == ProgramStatementKind::Insert
            ? MutationResultMetadata{
                  .publishes_changes = true,
                  .publishes_last_insert_rowid = true,
              }
            : MutationResultMetadata{
                  .publishes_changes = true,
                  .publishes_last_insert_rowid = false,
              };
    input.register_count = 2;
    input.constants.push_back(std::move(key));
    input.constants.push_back(SqlValue::Integer(rowid));
    input.symbols.emplace_back("BINARY");
    input.write_cursors.push_back(WriteCursorDescriptor{
        .root_page = RootPageNumber(index_root.value()),
        .columns = {},
        .rowid_alias = std::nullopt,
        .index_columns =
            {
                IndexColumnMetadata{
                    .collation = Symbol(0),
                    .order = BytecodeSortOrder::Ascending,
                },
                IndexColumnMetadata{
                    .collation = Symbol(0),
                    .order = BytecodeSortOrder::Ascending,
                },
            },
        .key_term_count = 1,
        .unique = true,
        .unique_not_null = false,
        .storage = WriteCursorStorageKind::Index,
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
    };
    if (action != IndexAction::Delete && action != IndexAction::InsertUnchecked) {
      input.instructions.emplace_back(CheckUniqueIndexInstruction{
          .cursor = WriteCursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .ignored_rowid =
              ignored_rowid.has_value() ? std::optional<RegisterId>{Reg(1)} : std::nullopt,
      });
    }
    if (action == IndexAction::Insert || action == IndexAction::InsertUnchecked) {
      input.instructions.emplace_back(InsertIndexInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(0),
          .value_count = 2,
      });
    } else if (action == IndexAction::Delete) {
      input.instructions.emplace_back(DeleteIndexInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(0),
          .value_count = 2,
      });
    }
    input.instructions.emplace_back(CloseWriteCursorInstruction{.cursor = WriteCursor(0)});
    input.instructions.emplace_back(HaltInstruction{});
    return TakeProgramValue(BytecodeProgram::Create(input));
  };

  const auto execute = [&](const BytecodeProgram& bytecode) {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement =
        TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::StatementScope,
        }));
    Vm vm = TakeValue(Vm::Create(bytecode, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    Result<VmStep> stepped = vm.Step();
    RequireStatus(vm.DetachExecutionContext());
    if (stepped.has_value()) {
      RequireStatus(statement.Succeed());
    } else {
      RequireStatus(statement.Rollback());
    }
    return stepped;
  };

  const BytecodeProgram duplicate =
      program(ProgramStatementKind::Insert, SqlValue::Text("key"), 9, IndexAction::Insert);
  const auto duplicate_result = execute(duplicate);
  ASSERT_FALSE(duplicate_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, duplicate_result.error().code());
  const BytecodeProgram unchecked_duplicate =
      program(ProgramStatementKind::Insert, SqlValue::Text("key"), 9, IndexAction::InsertUnchecked);
  const auto unchecked_result = execute(unchecked_duplicate);
  ASSERT_FALSE(unchecked_result.has_value());
  EXPECT_EQ(ErrorCode::Constraint, unchecked_result.error().code());

  const BytecodeProgram ignored =
      program(ProgramStatementKind::Update, SqlValue::Text("key"), 7, IndexAction::Check, 7);
  EXPECT_EQ(VmStep::Done, TakeValue(execute(ignored)));

  const BytecodeProgram first_null =
      program(ProgramStatementKind::Insert, SqlValue{}, 8, IndexAction::Insert);
  const BytecodeProgram second_null =
      program(ProgramStatementKind::Insert, SqlValue{}, 9, IndexAction::Insert);
  EXPECT_EQ(VmStep::Done, TakeValue(execute(first_null)));
  EXPECT_EQ(VmStep::Done, TakeValue(execute(second_null)));

  const BytecodeProgram deletion =
      program(ProgramStatementKind::Delete, SqlValue::Text("key"), 7, IndexAction::Delete);
  EXPECT_EQ(VmStep::Done, TakeValue(execute(deletion)));
  const auto missing_delete = execute(deletion);
  ASSERT_FALSE(missing_delete.has_value());
  EXPECT_EQ(ErrorCode::Corruption, missing_delete.error().code());

  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  const std::array<IndexColumnOrder, 2> columns{
      IndexColumnOrder{BinaryCollation()},
      IndexColumnOrder{BinaryCollation()},
  };
  IndexBtreeWriter index = TakeValue(modern_sqlite::test::OpenIndexBtree(
      *(statement.writer()), index_root, columns,
      modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                   .all_field_count = (columns).size()}));
  std::array<SqlValue, 1> key{SqlValue::Text("key")};
  EXPECT_FALSE(TakeValue(index.FindPrefixRowId(key)).has_value());
  std::array<SqlValue, 1> null_key{};
  EXPECT_EQ(std::optional<std::int64_t>{8}, TakeValue(index.FindPrefixRowId(null_key)));
  RequireStatus(statement.Succeed());
}

TEST(VmWriteTest, RefillsStablePhysicalKeysWithReusableRecordsInMemoryAndFileModes) {
  const std::string large_key(1400, 'a');
  const std::array records{
      std::array{SqlValue::Text("b"), SqlValue::Integer(-7)},
      std::array{SqlValue::Text(large_key),
                 SqlValue::Integer(std::numeric_limits<std::int64_t>::min())},
      std::array{SqlValue::Text("b"), SqlValue::Integer(std::numeric_limits<std::int64_t>::max())},
      std::array{SqlValue::Text("c"), SqlValue::Integer(0)},
  };
  const BytecodeProgram program = IndexRefillProgram(records);
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    SCOPED_TRACE(static_cast<int>(mode));
    test::WritePagerFixedVfs vfs{false};
    static_cast<void>(InitializedWriteDatabase(vfs));
    const TemporaryStorageOptions options{
        .mode = mode,
        .sorter_memory_threshold = ByteCount{mode == TemporaryStoreMode::Memory ? 1U << 20U : 128U},
    };
    EXPECT_EQ(VmStep::Done, TakeValue(ExecuteIndexRefill(program, vfs, options)));
    EXPECT_FALSE(vfs.pathless_file_present());
    if (mode == TemporaryStoreMode::File) {
      EXPECT_GT(vfs.pathless_open_count(), 0U);
    }
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    {
      const std::array columns{IndexColumnOrder{BinaryCollation()},
                               IndexColumnOrder{BinaryCollation()}};
      IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
          *pager_database, PageNumber{2}, columns,
          modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                       .all_field_count = (columns).size()}));
      bool positioned = TakeValue(cursor.First());
      for (const std::size_t ordinal : {1U, 0U, 2U, 3U}) {
        ASSERT_TRUE(positioned);
        const ByteBuffer payload = TakeValue(cursor.CopyPayload());
        const auto fields = TakeValue(DecodeRecord(payload.view()));
        ASSERT_EQ(2U, fields.size());
        EXPECT_EQ(records[ordinal][0].text_value(), fields[0].text_value());
        EXPECT_EQ(records[ordinal][1].integer_value(), fields[1].integer_value());
        positioned = TakeValue(cursor.Next());
      }
      EXPECT_FALSE(positioned);
    }
    RequireStatus(pager->EndRead());
  }
}

TEST(VmWriteTest, RejectsInvalidPhysicalRefillOrderIncludingNullableUniqueKeys) {
  const auto rejects = [](SqlValue key, SqlValue first_rowid, SqlValue second_rowid, bool unique,
                          ErrorCode expected) {
    test::WritePagerFixedVfs vfs{false};
    const ByteBuffer original = InitializedWriteDatabase(vfs);
    const std::array records{
        std::array{key.Clone(), std::move(first_rowid)},
        std::array{std::move(key), std::move(second_rowid)},
    };
    const BytecodeProgram program = IndexRefillProgram(records, unique);
    const auto rejected = ExecuteIndexRefill(program, vfs);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(expected, rejected.error().code());
    EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
    EXPECT_FALSE(vfs.pathless_file_present());
  };
  rejects(SqlValue::Text("same"), SqlValue::Integer(9), SqlValue::Integer(3), false,
          ErrorCode::Misuse);
  rejects(SqlValue::Text("same"), SqlValue::Integer(3), SqlValue::Integer(3), false,
          ErrorCode::Misuse);
  rejects(SqlValue{}, SqlValue::Integer(9), SqlValue::Integer(3), true, ErrorCode::Misuse);
  rejects(SqlValue::Text("same"), SqlValue::Integer(9), SqlValue::Integer(3), true,
          ErrorCode::Constraint);
  rejects(SqlValue::Text("same"), SqlValue::Integer(1), SqlValue::Real(2.0), true,
          ErrorCode::Constraint);
}

TEST(VmWriteTest, EnforcesIntegerSuffixAndEncodedRefillValueLimit) {
  const auto rejects = [](const std::array<SqlValue, 2>& record, VmLimits limits,
                          ErrorCode expected) {
    test::WritePagerFixedVfs vfs{false};
    const ByteBuffer original = InitializedWriteDatabase(vfs);
    const BytecodeProgram program =
        IndexRefillProgram(std::span<const std::array<SqlValue, 2>>{&record, 1});
    const auto rejected = ExecuteIndexRefill(
        program, vfs, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}, limits);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(expected, rejected.error().code());
    EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
  };
  rejects({SqlValue::Text("key"), SqlValue::Real(1.0)}, {}, ErrorCode::Misuse);
  rejects({SqlValue::Text(std::string(32, 'x')),
           SqlValue::Integer(std::numeric_limits<std::int64_t>::max())},
          VmLimits{.maximum_value_bytes = 33}, ErrorCode::TooLarge);
}

TEST(VmWriteTest, RollsBackRefillFactoryAndSpillFailuresWithoutRetainedPins) {
  const std::array records{
      std::array{SqlValue::Text(std::string(1400, 'a')), SqlValue::Integer(1)},
      std::array{SqlValue::Text("b"), SqlValue::Integer(2)},
  };
  const BytecodeProgram program = IndexRefillProgram(records);
  for (const bool fail_read : {false, true}) {
    test::WritePagerFixedVfs vfs{false};
    const ByteBuffer original = InitializedWriteDatabase(vfs);
    if (fail_read) {
      vfs.FailPathlessReadAfter(0, ErrorCode::Io);
    } else {
      vfs.FailPathlessWriteAfter(0, ErrorCode::Io);
    }
    const auto rejected =
        ExecuteIndexRefill(program, vfs,
                           TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                                                   .sorter_memory_threshold = ByteCount{128}});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ErrorCode::Io, rejected.error().code());
    EXPECT_GT(vfs.pathless_open_count(), 0U);
    EXPECT_FALSE(vfs.pathless_file_present());
    EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
  }
  test::WritePagerFixedVfs vfs{false};
  const ByteBuffer original = InitializedWriteDatabase(vfs);
  const auto missing_factory = ExecuteIndexRefill(program, vfs, std::nullopt);
  ASSERT_FALSE(missing_factory.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_factory.error().code());
  EXPECT_TRUE(std::ranges::equal(original.view(), vfs.database_bytes()));
}

TEST(VmWriteTest, IgnoresLegacyIndexDescendingWithoutChangingQueryOrdering) {
  constexpr std::size_t kSchemaFormatOffset = 44;
  test::WritePagerFixedVfs vfs{false};
  ByteBuffer original = InitializedWriteDatabase(vfs);
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{
          original.mutable_view().data() + kSchemaFormatOffset, sizeof(std::uint32_t)},
      static_cast<std::uint32_t>(DatabaseSchemaFormat::Three));
  vfs.LoadDatabase(original.view());
  const std::array records{
      std::array{SqlValue::Integer(3), SqlValue::Integer(1)},
      std::array{SqlValue{}, SqlValue::Integer(2)},
      std::array{SqlValue::Integer(1), SqlValue::Integer(3)},
  };
  const BytecodeProgram refill = IndexRefillProgram(records, false, BytecodeSortOrder::Descending);
  EXPECT_EQ(VmStep::Done, TakeValue(ExecuteIndexRefill(refill, vfs)));
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  ASSERT_NE(nullptr, pager);
  RequireStatus(pager->BeginRead());
  {
    const std::array columns{IndexColumnOrder{BinaryCollation()},
                             IndexColumnOrder{BinaryCollation()}};
    IndexBtreeCursor cursor = TakeValue(modern_sqlite::test::OpenIndexCursor(
        *pager_database, PageNumber{2}, columns,
        modern_sqlite::IndexKeyShape{.key_field_count = (columns).size(),
                                     .all_field_count = (columns).size()}));
    ASSERT_TRUE(TakeValue(cursor.First()));
    ByteBuffer payload = TakeValue(cursor.CopyPayload());
    auto fields = TakeValue(DecodeRecord(
        payload.view(), RecordCodecOptions{.schema_format = DatabaseSchemaFormat::Three}));
    EXPECT_EQ(SqlValueType::Null, fields[0].type());
    ASSERT_TRUE(TakeValue(cursor.Next()));
    payload = TakeValue(cursor.CopyPayload());
    fields = TakeValue(DecodeRecord(
        payload.view(), RecordCodecOptions{.schema_format = DatabaseSchemaFormat::Three}));
    ExpectInteger(fields[0], 1);
    ASSERT_TRUE(TakeValue(cursor.Next()));
    payload = TakeValue(cursor.CopyPayload());
    fields = TakeValue(DecodeRecord(
        payload.view(), RecordCodecOptions{.schema_format = DatabaseSchemaFormat::Three}));
    ExpectInteger(fields[0], 3);
    EXPECT_FALSE(TakeValue(cursor.Next()));
  }
  const auto query = BuildSorterProgram(*pager, BytecodeSortOrder::Descending);
  const auto temporary = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager, TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}));
  Vm vm = TakeValue(Vm::Create(query, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, temporary}));
  for (std::int64_t expected = 3; expected > 0; --expected) {
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(vm.row()[0], expected);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager->EndRead());
}

TEST(VmWriteTest, GeneratesRowidsAcrossNegativeAndRandomBoundaries) {
  {
    test::WritePagerFixedVfs vfs{false};
    static_cast<void>(InitializedWriteDatabase(vfs));
    InsertDirectWriteRow(vfs, -1, "negative");
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableInsertProgram(SqlValue{}, SqlValue::Text("zero"));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(std::optional<std::int64_t>{0}, vm.last_insert_rowid_event());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    test::WritePagerFixedVfs vfs{false};
    static_cast<void>(InitializedWriteDatabase(vfs));
    InsertDirectWriteRow(vfs, std::numeric_limits<std::int64_t>::max(), "maximum");
    vfs.SetRandomByte(std::byte{0});
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableInsertProgram(SqlValue{}, SqlValue::Text("random"));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const std::size_t random_calls_before = vfs.random_call_count();
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(std::optional<std::int64_t>{1}, vm.last_insert_rowid_event());
    EXPECT_GE(vfs.random_call_count() - random_calls_before, 1U);
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    test::WritePagerFixedVfs vfs{false};
    static_cast<void>(InitializedWriteDatabase(vfs));
    InsertDirectWriteRow(vfs, 1, "collision");
    InsertDirectWriteRow(vfs, std::numeric_limits<std::int64_t>::max(), "maximum");
    vfs.SetRandomByte(std::byte{0});
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableInsertProgram(SqlValue{}, SqlValue::Text("full"));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const std::size_t random_calls_before = vfs.random_call_count();
    const auto inserted = vm.Step();
    ASSERT_FALSE(inserted.has_value());
    EXPECT_EQ(ErrorCode::Full, inserted.error().code());
    EXPECT_EQ(100U, vfs.random_call_count() - random_calls_before);
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }
}

TEST(VmWriteTest, DeletesRowsAndSeeksStrictlyGreaterRowids) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, 1, "first");
  InsertDirectWriteRow(vfs, 3, "third");

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableDeleteProgram(SqlValue::Integer(1));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(1U, vm.change_count());
    EXPECT_FALSE(vm.last_insert_rowid_event().has_value());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableDeleteProgram(SqlValue::Integer(2));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }

  {
    TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
    TransactionStatement statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    const BytecodeProgram program = TableDeleteProgram(SqlValue::Text("not-rowid"));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const auto deleted = vm.Step();
    ASSERT_FALSE(deleted.has_value());
    EXPECT_EQ(ErrorCode::TypeMismatch, deleted.error().code());
    EXPECT_EQ(0U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Rollback());
  }

  {
    std::unique_ptr<BtreeDatabase> pager_database =
        test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    ASSERT_NE(nullptr, pager);
    RequireStatus(pager->BeginRead());
    const BytecodeProgram program = TableSeekProgram(SqlValue::Integer(1), RowIdSeekMode::Greater);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, 0}));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(1U, vm.row().size());
    EXPECT_EQ(3, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(pager->EndRead());
  }

  const auto rows = ReadWriteTableRows(vfs);
  ASSERT_EQ(1U, rows.size());
  EXPECT_EQ(3, rows[0].first);
  ExpectText(rows[0].second[1], "third");
}

TEST(VmWriteTest, SeeksRowIdRangesUsingSqliteNumericBoundaryRules) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, -3, "negative");
  InsertDirectWriteRow(vfs, 1, "first");
  InsertDirectWriteRow(vfs, 3, "third");

  const auto expect = [&](SqlValue key, RowIdSeekMode mode, std::optional<std::int64_t> expected) {
    EXPECT_EQ(expected, ExecuteTableSeek(vfs, std::move(key), mode));
  };
  expect(SqlValue::Integer(1), RowIdSeekMode::GreaterOrEqual, 1);
  expect(SqlValue::Integer(1), RowIdSeekMode::Greater, 3);
  expect(SqlValue::Integer(1), RowIdSeekMode::LessOrEqual, 1);
  expect(SqlValue::Integer(1), RowIdSeekMode::Less, -3);
  expect(SqlValue::Real(1.5), RowIdSeekMode::Greater, 3);
  expect(SqlValue::Real(1.5), RowIdSeekMode::LessOrEqual, 1);
  expect(SqlValue::Real(-1.5), RowIdSeekMode::GreaterOrEqual, 1);
  expect(SqlValue::Real(-1.5), RowIdSeekMode::Less, -3);
  expect(SqlValue::Text("1.5"), RowIdSeekMode::GreaterOrEqual, 3);
  expect(SqlValue::Text("not-numeric"), RowIdSeekMode::GreaterOrEqual, std::nullopt);
  expect(SqlValue::Text("not-numeric"), RowIdSeekMode::LessOrEqual, 3);
  expect(SqlValue::Blob(ByteBuffer{ByteCount{1}}), RowIdSeekMode::Greater, std::nullopt);
  expect(SqlValue::Blob(ByteBuffer{ByteCount{1}}), RowIdSeekMode::Less, 3);
  expect(SqlValue{}, RowIdSeekMode::LessOrEqual, std::nullopt);
}

TEST(VmWriteTest, SeeksRowIdRangeSignedEndpointsAndInfinities) {
  test::WritePagerFixedVfs vfs{false};
  static_cast<void>(InitializedWriteDatabase(vfs));
  InsertDirectWriteRow(vfs, std::numeric_limits<std::int64_t>::min(), "minimum");
  InsertDirectWriteRow(vfs, std::numeric_limits<std::int64_t>::max(), "maximum");

  const double infinity = std::numeric_limits<double>::infinity();
  EXPECT_EQ(std::numeric_limits<std::int64_t>::min(),
            ExecuteTableSeek(vfs, SqlValue::Real(-infinity), RowIdSeekMode::GreaterOrEqual));
  EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
            ExecuteTableSeek(vfs, SqlValue::Real(infinity), RowIdSeekMode::LessOrEqual));
  EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
            ExecuteTableSeek(vfs, SqlValue::Text("not-numeric"), RowIdSeekMode::Less));
  EXPECT_EQ(std::numeric_limits<std::int64_t>::min(),
            ExecuteTableSeek(
                vfs, SqlValue::Real(static_cast<double>(std::numeric_limits<std::int64_t>::min())),
                RowIdSeekMode::GreaterOrEqual));
  EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
            ExecuteTableSeek(
                vfs, SqlValue::Real(static_cast<double>(std::numeric_limits<std::int64_t>::max())),
                RowIdSeekMode::LessOrEqual));

  const auto expect_two_to_63 = [&](SqlValue key) {
    EXPECT_EQ(std::nullopt, ExecuteTableSeek(vfs, key.Clone(), RowIdSeekMode::GreaterOrEqual));
    EXPECT_EQ(std::nullopt, ExecuteTableSeek(vfs, key.Clone(), RowIdSeekMode::Greater));
    EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
              ExecuteTableSeek(vfs, key.Clone(), RowIdSeekMode::LessOrEqual));
    EXPECT_EQ(std::numeric_limits<std::int64_t>::max(),
              ExecuteTableSeek(vfs, std::move(key), RowIdSeekMode::Less));
  };
  expect_two_to_63(SqlValue::Real(9223372036854775808.0));
  expect_two_to_63(SqlValue::Text("9223372036854775808.0"));
}
}  // namespace
}  // namespace modern_sqlite
