#include "tests/unit/vm/vm_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace vm_test_support;

TEST_F(VmTest, PublishesMinMaxRepresentativeEffectsAndCleansAbortedState) {
  const BytecodeProgram program = BuildAggregateMinEffectProgram(*pager_);
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);

  const std::array expected{
      BytecodeAggregateStepEffect::ReplaceRepresentative,
      BytecodeAggregateStepEffect::KeepRepresentative,
      BytecodeAggregateStepEffect::ReplaceRepresentative,
  };
  for (const BytecodeAggregateStepEffect effect : expected) {
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), static_cast<std::int64_t>(effect));
  }
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 1);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm),
                static_cast<std::int64_t>(BytecodeAggregateStepEffect::ReplaceRepresentative));
}

TEST_F(VmTest, ResolvesAggregateDescriptorsAtCreation) {
  const auto program_with = [&](std::string function, std::uint32_t argument_count,
                                std::string collation) {
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.symbols.push_back(std::move(function));
    input.symbols.push_back(std::move(collation));
    input.aggregates.push_back(AggregateDescriptorFor(Symbol(0), Symbol(1), argument_count));
    input.instructions = {HaltInstruction{}};
    return TakeProgramValue(BytecodeProgram::Create(input));
  };

  const BytecodeProgram unknown = program_with("missing", 1, "BINARY");
  const auto unknown_vm = Vm::Create(unknown, VmEnvironment::Core());
  ASSERT_FALSE(unknown_vm.has_value());
  EXPECT_EQ(ErrorCode::Generic, unknown_vm.error().code());

  const BytecodeProgram wrong_arity = program_with("sum", 0, "BINARY");
  const auto wrong_arity_vm = Vm::Create(wrong_arity, VmEnvironment::Core());
  ASSERT_FALSE(wrong_arity_vm.has_value());
  EXPECT_EQ(ErrorCode::Generic, wrong_arity_vm.error().code());

  const BytecodeProgram missing_collation = program_with("sum", 1, "missing");
  const auto missing_collation_vm = Vm::Create(missing_collation, VmEnvironment::Core());
  ASSERT_FALSE(missing_collation_vm.has_value());
  EXPECT_EQ(ErrorCode::Generic, missing_collation_vm.error().code());
}

TEST_F(VmTest, FinalizesEmptyAggregateAndReportsDelayedErrors) {
  ProgramInput empty_input;
  empty_input.schema_version = CurrentSchema(*pager_);
  empty_input.register_count = 1;
  empty_input.symbols = {"count", "BINARY"};
  empty_input.aggregates.push_back(AggregateDescriptorFor(Symbol(0), Symbol(1), 0));
  empty_input.result_columns = {
      ResultColumnMetadata{
          .name = "count",
          .declared_type = std::nullopt,
          .affinity = TypeAffinity::None,
      },
  };
  empty_input.instructions = {
      OpenAggregateInstruction{.aggregate = AggregateId(0)},
      FinalizeAggregateInstruction{.aggregate = AggregateId(0), .output = Reg(0)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  const BytecodeProgram empty_program = TakeProgramValue(BytecodeProgram::Create(empty_input));
  Vm empty = CreateAttachedVm(empty_program, *database_, kCatalogGeneration);
  EXPECT_EQ(VmStep::Row, TakeValue(empty.Step()));
  ExpectInteger(OnlyRowValue(empty), 0);
  EXPECT_EQ(VmStep::Done, TakeValue(empty.Step()));

  const BytecodeProgram delayed_program = BuildAggregateConcatErrorProgram(*pager_);
  Vm delayed = TakeValue(
      Vm::Create(delayed_program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 5}));
  RequireStatus(delayed.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(delayed.Step()));
  EXPECT_EQ("def", OnlyRowValue(delayed).text_value().value_or(Utf8View{}).bytes());
  const auto finalized = delayed.Step();
  ASSERT_FALSE(finalized.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, finalized.error().code());
  EXPECT_EQ(VmState::Error, delayed.state());

  RequireStatus(delayed.Reset());
  RequireStatus(delayed.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(delayed.Step()));
}

TEST_F(VmTest, EncodesRecordAndMovesRegisterOwners) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 5;
  input.constants.push_back(SqlValue::Integer(42));
  input.constants.push_back(SqlValue::Text("X"));
  input.result_columns = {ResultColumn("source0"), ResultColumn("source1"), ResultColumn("record"),
                          ResultColumn("moved0"), ResultColumn("moved1")};
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 2, .output = Reg(2)},
      MoveInstruction{.first_input = Reg(0), .first_output = Reg(3), .count = 2},
      ResultRowInstruction{.first = Reg(0), .count = 5},
      HaltInstruction{},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(5U, vm.row().size());
  EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
  EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
  const auto record = vm.row()[2].blob_value();
  ASSERT_TRUE(record.has_value());
  constexpr std::array<std::byte, 5> kGolden{std::byte{0x03}, std::byte{0x01}, std::byte{0x0f},
                                             std::byte{0x2a}, std::byte{0x58}};
  EXPECT_TRUE(std::ranges::equal(kGolden, *record));
  EXPECT_EQ(42, vm.row()[3].integer_value());
  EXPECT_EQ("X", vm.row()[4].text_value().value_or(Utf8View{}).bytes());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  VmLimits limits;
  limits.maximum_value_bytes = kGolden.size() - 1U;
  auto limited = CreateCoreVm(program, limits);
  const auto too_large = limited.Step();
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, too_large.error().code());
  EXPECT_EQ(VmState::Error, limited.state());
  EXPECT_TRUE(limited.row().empty());
}

TEST_F(VmTest, EncodedOrderingOwnsInsertedBytesBeforeRegisterReuse) {
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs_, *pager_,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory,
                              .sorter_memory_threshold = ByteCount{1U << 20U}}));
  for (const bool bounded : {false, true}) {
    SCOPED_TRACE(bounded);
    const auto program = BuildEncodedOrderingProgram(*pager_, bounded);
    auto vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(2U, vm.row().size());
    EXPECT_EQ(42, vm.row()[0].integer_value());
    EXPECT_EQ("X", vm.row()[1].text_value().value_or(Utf8View{}).bytes());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, EncodedOrderingRejectsWrongTypesAndMalformedRecords) {
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs_, *pager_,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory,
                              .sorter_memory_threshold = ByteCount{1U << 20U}}));
  for (const bool bounded : {false, true}) {
    for (const auto input : {EncodedOrderingInput::WrongType, EncodedOrderingInput::Malformed}) {
      const auto program = BuildEncodedOrderingProgram(*pager_, bounded, input);
      auto vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
      RequireStatus(
          vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
      const auto failed = vm.Step();
      ASSERT_FALSE(failed.has_value());
      EXPECT_EQ(input == EncodedOrderingInput::WrongType ? ErrorCode::TypeMismatch
                                                         : ErrorCode::Corruption,
                failed.error().code());
      EXPECT_EQ(VmState::Error, vm.state());
      EXPECT_TRUE(vm.row().empty());
    }
  }
}

TEST_F(VmTest, ExecutesSorterBytecodeAndCanResetForAnotherRun) {
  const BytecodeProgram program = BuildSorterProgram(*pager_);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1U << 20U},
                                                }));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));

  const std::array<std::string_view, 3> payloads{"one", "two", "three"};
  for (std::int64_t expected = 1; expected <= 3; ++expected) {
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(2U, vm.row().size());
    EXPECT_EQ(expected, vm.row()[0].integer_value());
    EXPECT_EQ(payloads[static_cast<std::size_t>(expected - 1)],
              vm.row()[1].text_value().value_or(Utf8View{}).bytes());
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(1, vm.row()[0].integer_value());
}

TEST(Vm, SpillsSorterBytecodeAndDeletesTemporaryFilesAtHalt) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = BuildSorterProgram(*pager);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{128},
                                                }));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration, factory}));

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_TRUE(vfs.pathless_file_present());
  while (TakeValue(vm.Step()) == VmStep::Row) {
  }
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST(Vm, SorterBytecodeRequiresTemporaryStorageFactoryAndCleansIoFailures) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, test::kWritePagerInputPath));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = BuildSorterProgram(*pager);

  Vm missing = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      missing.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration}));
  const auto missing_factory = missing.Step();
  ASSERT_FALSE(missing_factory.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_factory.error().code());

  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{128},
                                                }));
  vfs.FailPathlessWriteAfter(0, ErrorCode::Io);
  Vm failing = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(failing.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  const auto failed = failing.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, ResolvesOrderingCapabilityCollations) {
  ProgramInput missing_collation;
  missing_collation.schema_version = CurrentSchema(*pager_);
  missing_collation.symbols.emplace_back("missing");
  missing_collation.sorters.push_back(SorterDescriptor());
  missing_collation.instructions = {
      OpenSorterInstruction{.sorter = SorterId(0)},
      HaltInstruction{},
  };
  const BytecodeProgram missing_program =
      TakeProgramValue(BytecodeProgram::Create(missing_collation));
  const auto unresolved = Vm::Create(missing_program, VmEnvironment::Core());
  ASSERT_FALSE(unresolved.has_value());
  EXPECT_EQ(ErrorCode::Generic, unresolved.error().code());

  ProgramInput missing_relation;
  missing_relation.schema_version = CurrentSchema(*pager_);
  missing_relation.symbols.emplace_back("missing");
  missing_relation.relations.push_back(SorterDescriptor());
  missing_relation.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      HaltInstruction{},
  };
  const BytecodeProgram missing_relation_program =
      TakeProgramValue(BytecodeProgram::Create(missing_relation));
  const auto unresolved_relation = Vm::Create(missing_relation_program, VmEnvironment::Core());
  ASSERT_FALSE(unresolved_relation.has_value());
  EXPECT_EQ(ErrorCode::Generic, unresolved_relation.error().code());

  ProgramInput missing_comparison;
  missing_comparison.schema_version = CurrentSchema(*pager_);
  missing_comparison.symbols.emplace_back("missing");
  RecordComparisonDescriptor comparison{
      .field_count = 2,
      .key_columns = {
          RecordComparisonColumnMetadata{.field_index = 0, .ordering = {.collation = Symbol(0)}},
          RecordComparisonColumnMetadata{.field_index = 1, .ordering = {.collation = Symbol(0)}},
      }};
  missing_comparison.record_comparisons.push_back(std::move(comparison));
  missing_comparison.instructions = {HaltInstruction{}};
  const BytecodeProgram missing_comparison_program =
      TakeProgramValue(BytecodeProgram::Create(missing_comparison));
  const auto unresolved_comparison = Vm::Create(missing_comparison_program, VmEnvironment::Core());
  ASSERT_FALSE(unresolved_comparison.has_value());
  EXPECT_EQ(ErrorCode::Generic, unresolved_comparison.error().code());
}

TEST_F(VmTest, ExecutesBoundedTopNAdmissionAndSkipsRejectedPayloadWork) {
  const BytecodeProgram program = BuildTopNProgram(*pager_);
  const TemporaryStorageFactory factory = TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ(1, vm.row()[0].integer_value());
  EXPECT_EQ(10, vm.row()[1].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2, vm.row()[0].integer_value());
  EXPECT_EQ(20, vm.row()[1].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  EXPECT_EQ(28U, vm.executed_instruction_count());
}

TEST_F(VmTest, ValidatesTheRuntimeResidualBoundBeforeResettingATopNBlock) {
  struct Case {
    SqlValue bound;
    std::optional<ErrorCode> error;
  };
  const std::array cases{
      Case{SqlValue::Text("not an integer"), ErrorCode::TypeMismatch},
      Case{SqlValue::Integer(-1), ErrorCode::TypeMismatch},
      Case{SqlValue::Integer(3), ErrorCode::Misuse},
      Case{SqlValue::Integer(1), std::nullopt},
      Case{SqlValue::Integer(0), std::nullopt},
  };
  const TemporaryStorageFactory factory = TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_));
  for (const Case& test : cases) {
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 2;
    input.symbols.emplace_back("BINARY");
    input.constants.push_back(SqlValue::Integer(2));
    input.constants.push_back(test.bound.Clone());
    input.top_ns.push_back(SorterDescriptor());
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        OpenTopNInstruction{.top_n = TopNId{0}, .bound = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        ResetTopNInstruction{.top_n = TopNId{0}, .residual_bound = Reg(1)},
        CloseTopNInstruction{.top_n = TopNId{0}},
        HaltInstruction{},
    };
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    const auto stepped = vm.Step();
    if (test.error.has_value()) {
      ASSERT_FALSE(stepped.has_value());
      EXPECT_EQ(*test.error, stepped.error().code());
    } else {
      ASSERT_TRUE(stepped.has_value());
      EXPECT_EQ(VmStep::Done, *stepped);
    }
  }
}

TEST(Vm, ExecutesFileBackedTopNAndDeletesTransientFilesOnHaltAndFailure) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(
      BtreeDatabase::Open(vfs, test::kWritePagerInputPath,
                          PagerOptions{
                              .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                              .cache_capacity_pages = 64,
                          }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = BuildTopNProgram(*pager);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{256},
                                                }));

  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_TRUE(vfs.pathless_file_present());
  while (TakeValue(vm.Step()) == VmStep::Row) {
  }
  EXPECT_FALSE(vfs.pathless_file_present());

  {
    Vm abandoned = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(abandoned.AttachExecutionContext(
        VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
    EXPECT_EQ(VmStep::Row, TakeValue(abandoned.Step()));
    EXPECT_TRUE(vfs.pathless_file_present());
  }
  EXPECT_FALSE(vfs.pathless_file_present());

  vfs.FailPathlessWriteAfter(0, ErrorCode::Io);
  Vm failing = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(failing.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  const auto failed = failing.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, HandlesZeroBoundAndTopNMemoryFailures) {
  const BytecodeProgram zero_program = BuildTopNProgram(*pager_, 0);
  const TemporaryStorageFactory normal = TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_));
  Vm missing = TakeValue(Vm::Create(zero_program, VmEnvironment::Core()));
  RequireStatus(missing.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  const auto missing_factory = missing.Step();
  ASSERT_FALSE(missing_factory.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_factory.error().code());

  Vm zero = TakeValue(Vm::Create(zero_program, VmEnvironment::Core()));
  RequireStatus(
      zero.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, normal}));
  EXPECT_EQ(VmStep::Done, TakeValue(zero.Step()));

  const BytecodeProgram bounded_program = BuildTopNProgram(*pager_);
  const TemporaryStorageFactory tiny =
      TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                    .sorter_memory_threshold = ByteCount{1},
                                                }));
  Vm failing = TakeValue(Vm::Create(bounded_program, VmEnvironment::Core()));
  RequireStatus(
      failing.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, tiny}));
  const auto failed = failing.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, failed.error().code());

  const BytecodeProgram negative_program = BuildTopNProgram(*pager_, -1);
  Vm negative = TakeValue(Vm::Create(negative_program, VmEnvironment::Core()));
  RequireStatus(
      negative.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, normal}));
  const auto rejected_bound = negative.Step();
  ASSERT_FALSE(rejected_bound.has_value());
  EXPECT_EQ(ErrorCode::TypeMismatch, rejected_bound.error().code());
}

TEST_F(VmTest, ExecutesRelationBytecodeAndCanResetForAnotherRun) {
  const BytecodeProgram program = BuildRelationProgram(*pager_);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  EXPECT_EQ(SqlValueType::Real, vm.row()[0].type());
  EXPECT_EQ(2.0, vm.row()[0].real_value());
  EXPECT_EQ(22, vm.row()[1].integer_value());
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(3, vm.row()[0].integer_value());
  EXPECT_EQ(30, vm.row()[1].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(2.0, vm.row()[0].real_value());
}

TEST_F(VmTest, PreservesFrozenMembershipAcrossPrivateCallsAndClearsItOnResetRebind) {
  const auto program =
      TakeProgramValue(BytecodeProgram::Create(ReusableMembershipProgramInput(*pager_)));
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto factory = TakeValue(
        TemporaryStorageFactory::Create(vfs_, *pager_, TemporaryStorageOptions{.mode = mode}));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    for (const std::optional<std::int64_t> value :
         {std::optional<std::int64_t>{3}, std::optional<std::int64_t>{5},
          std::optional<std::int64_t>{}}) {
      RequireStatus(
          vm.Bind(Parameter(0), value.has_value() ? SqlValue::Integer(*value) : SqlValue{}));
      RequireStatus(
          vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
      for (const std::int64_t key : {3, 5}) {
        ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
        ASSERT_EQ(1U, vm.row().size());
        if (value.has_value()) {
          ExpectInteger(vm.row()[0], *value == key ? 1 : 0);
        } else {
          EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
        }
      }
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
    }
  }
}

TEST_F(VmTest, PreservesFrozenMembershipWhenACoroutineIsCancelledAndReinitialized) {
  const auto program = TakeProgramValue(
      BytecodeProgram::Create(ReusableMembershipProgramInput(*pager_, false, true)));
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto factory = TakeValue(
        TemporaryStorageFactory::Create(vfs_, *pager_, TemporaryStorageOptions{.mode = mode}));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(3)));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(vm.row()[0], 1);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(vm.row()[0], 0);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, TreatsNullAsANonmatchInEmptyFrozenMembership) {
  const auto program =
      TakeProgramValue(BytecodeProgram::Create(ReusableMembershipProgramInput(*pager_, true)));
  const auto factory = TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
  RequireStatus(vm.Bind(Parameter(0), SqlValue{}));
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(vm.row()[0], 0);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, RequiresTemporaryStorageOnlyWhenLazyMembershipIsReached) {
  auto input = ReusableMembershipProgramInput(*pager_);
  input.subroutines.clear();
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(0)},
      JumpIfInstruction{.condition = JumpCondition::IfFalse, .input = Reg(0), .target = Address(6)},
      CheckRelationMembershipInstruction{.relation = Relation(0), .ready_target = Address(5)},
      InsertRelationInstruction{.relation = Relation(0),
                                .first_value = Reg(0),
                                .value_count = 1,
                                .duplicate_target = Address(4)},
      SealRelationInstruction{.relation = Relation(0)},
      ProbeRelationMembershipInstruction{.relation = Relation(0),
                                         .key = Reg(0),
                                         .found_target = Address(6),
                                         .missing_target = Address(6),
                                         .null_target = Address(6)},
      HaltInstruction{},
  };
  const auto skipped_program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm skipped = CreateCoreVm(skipped_program);
  EXPECT_EQ(VmStep::Done, TakeValue(skipped.Step()));
  const auto reached_program =
      TakeProgramValue(BytecodeProgram::Create(ReusableMembershipProgramInput(*pager_)));
  Vm reached = CreateCoreVm(reached_program);
  RequireStatus(reached.Bind(Parameter(0), SqlValue::Integer(3)));
  const auto failed = reached.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Misuse, failed.error().code());
}

TEST_F(VmTest, ReprobesBorrowedLookupRecordsAndInvalidatesDecodedViewsBeforeMovement) {
  const BytecodeProgram program = BuildLookupRelationProgram(*pager_);
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto factory = TakeValue(
        TemporaryStorageFactory::Create(vfs_, *pager_, TemporaryStorageOptions{.mode = mode}));
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    for (std::size_t run = 0; run < 2U; ++run) {
      RequireStatus(
          vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
      RequireStatus(vm.Bind(Parameter(0), SqlValue::Text("A")));
      for (const std::optional<std::int64_t> rowid :
           {std::optional<std::int64_t>{}, std::optional<std::int64_t>{1},
            std::optional<std::int64_t>{2}, std::optional<std::int64_t>{},
            std::optional<std::int64_t>{1}, std::optional<std::int64_t>{2}}) {
        ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
        ASSERT_EQ(2U, vm.row().size());
        if (rowid.has_value()) {
          ASSERT_TRUE(vm.row()[0].text_value().has_value());
          EXPECT_EQ(std::string(2048, 'p') + std::to_string(*rowid),
                    vm.row()[0].text_value()->bytes());
          EXPECT_EQ(*rowid, vm.row()[1].integer_value());
        } else {
          EXPECT_EQ(SqlValueType::Null, vm.row()[0].type());
          EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
        }
      }
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
    }
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    RequireStatus(vm.Bind(Parameter(0), SqlValue{}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(4, vm.row()[1].integer_value());
    RequireStatus(vm.Reset());
  }
}

TEST(Vm, EmptyLookupRemainsFileLazyAndPositionedResetDropsBorrowedViewsFirst) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::Open(
      vfs, test::kWritePagerInputPath,
      PagerOptions{.empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                   .cache_capacity_pages = 1}));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const auto factory = TakeValue(TemporaryStorageFactory::Create(
      vfs, *pager,
      TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                              .sorter_memory_threshold = ByteCount{64}}));
  const BytecodeProgram empty = BuildLookupRelationProgram(*pager, true);
  Vm empty_vm = TakeValue(Vm::Create(empty, VmEnvironment::Core()));
  RequireStatus(empty_vm.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(empty_vm.Step()));
  EXPECT_EQ(SqlValueType::Null, empty_vm.row()[0].type());
  EXPECT_FALSE(vfs.pathless_file_present());
  EXPECT_EQ(VmStep::Done, TakeValue(empty_vm.Step()));
  EXPECT_FALSE(vfs.pathless_file_present());

  const BytecodeProgram populated = BuildLookupRelationProgram(*pager);
  Vm positioned = TakeValue(Vm::Create(populated, VmEnvironment::Core()));
  RequireStatus(positioned.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  RequireStatus(positioned.Bind(Parameter(0), SqlValue::Text("a")));
  EXPECT_EQ(VmStep::Row, TakeValue(positioned.Step()));
  EXPECT_EQ(VmStep::Row, TakeValue(positioned.Step()));
  EXPECT_TRUE(vfs.pathless_file_present());
  EXPECT_EQ(1, positioned.row()[1].integer_value());
  RequireStatus(positioned.Reset());
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST(Vm, BorrowedLookupPropagatesConstructionAndPositionedReadFailuresWithCleanup) {
  for (const bool after_position : {false, true}) {
    test::WritePagerFixedVfs vfs;
    std::unique_ptr<BtreeDatabase> pager_database = TakeValue(BtreeDatabase::Open(
        vfs, test::kWritePagerInputPath,
        PagerOptions{.empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                     .cache_capacity_pages = 1}));
    Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
    RequireStatus(pager->BeginRead());
    const auto factory = TakeValue(TemporaryStorageFactory::Create(
        vfs, *pager,
        TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                                .sorter_memory_threshold = ByteCount{64}}));
    const BytecodeProgram program = BuildLookupRelationProgram(*pager);
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
    RequireStatus(vm.AttachExecutionContext(
        VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Text("A")));
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    if (after_position) {
      EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
      EXPECT_EQ(1, vm.row()[1].integer_value());
      vfs.FailPathlessReadAfter(0, ErrorCode::Io);
    } else {
      vfs.FailPathlessWriteAfter(0, ErrorCode::Io);
    }
    const auto failed = vm.Step();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(ErrorCode::Io, failed.error().code());
    EXPECT_FALSE(vfs.pathless_file_present());
    RequireStatus(pager->EndRead());
  }
}

TEST(Vm, FileBackedRelationCleansUpAtHaltResetAndIoFailure) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(
      BtreeDatabase::Open(vfs, test::kWritePagerInputPath,
                          PagerOptions{
                              .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                              .cache_capacity_pages = 1,
                          }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = BuildRelationProgram(*pager);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{64},
                                                }));

  Vm reset = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(reset.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(reset.Step()));
  EXPECT_TRUE(vfs.pathless_file_present());
  RequireStatus(reset.Reset());
  EXPECT_FALSE(vfs.pathless_file_present());

  Vm halted = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(halted.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  while (TakeValue(halted.Step()) == VmStep::Row) {
  }
  EXPECT_FALSE(vfs.pathless_file_present());

  Vm missing = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      missing.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration}));
  const auto missing_factory = missing.Step();
  ASSERT_FALSE(missing_factory.has_value());
  EXPECT_EQ(ErrorCode::Misuse, missing_factory.error().code());

  vfs.FailPathlessWriteAfter(0, ErrorCode::Io);
  Vm failing = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(failing.AttachExecutionContext(
      VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  const auto failed = failing.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST(Vm, RelationDrainCanFailAfterRowsAndStillDeletesItsTransientFile) {
  test::WritePagerFixedVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database = TakeValue(
      BtreeDatabase::Open(vfs, test::kWritePagerInputPath,
                          PagerOptions{
                              .empty_database_page_size = ByteCount{test::kWritePagerPageSize},
                              .cache_capacity_pages = 1,
                          }));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = BuildRelationDrainProgram(*pager);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs, *pager,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::File,
                                                    .sorter_memory_threshold = ByteCount{1024},
                                                }));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  EXPECT_EQ(0, vm.row()[0].integer_value());
  EXPECT_TRUE(vfs.pathless_file_present());

  vfs.FailPathlessReadAfter(0, ErrorCode::Io);
  std::size_t rows_seen = 1;
  Result<VmStep> stepped = VmStep::Row;
  while (stepped.has_value() && *stepped == VmStep::Row) {
    stepped = vm.Step();
    if (stepped.has_value() && *stepped == VmStep::Row) {
      ++rows_seen;
    }
  }
  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(ErrorCode::Io, stepped.error().code());
  EXPECT_GT(rows_seen, 0U);
  EXPECT_LT(rows_seen, 24U);
  EXPECT_FALSE(vfs.pathless_file_present());
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, ComparesConsecutiveRecordRangesWithOrderingMetadata) {
  const BytecodeProgram program = BuildRecordComparisonProgram(*pager_);
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(3U, vm.row().size());
  EXPECT_EQ(-1, vm.row()[0].integer_value());
  EXPECT_EQ(1, vm.row()[1].integer_value());
  EXPECT_EQ(0, vm.row()[2].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, ComparesSelectedRowFieldsWithRepeatedKeysAndAliasedOutputs) {
  for (const std::uint32_t output : {1U, 5U, 6U}) {
    ProgramInput input;
    input.schema_version = CurrentSchema(*pager_);
    input.register_count = 7;
    input.symbols = {"BINARY"};
    input.constants.push_back(SqlValue::Integer(99));
    input.constants.push_back(SqlValue::Integer(1));
    input.constants.push_back(SqlValue::Integer(0));
    input.constants.push_back(SqlValue::Integer(2));
    input.record_comparisons.push_back(RecordComparisonDescriptor{
        .field_count = 3,
        .key_columns =
            {
                RecordComparisonColumnMetadata{.field_index = 2,
                                               .ordering = {.collation = Symbol(0)}},
                RecordComparisonColumnMetadata{
                    .field_index = 1,
                    .ordering = {.collation = Symbol(0), .order = BytecodeSortOrder::Descending}},
                RecordComparisonColumnMetadata{.field_index = 2,
                                               .ordering = {.collation = Symbol(0)}},
                RecordComparisonColumnMetadata{.field_index = 1,
                                               .ordering = {.collation = Symbol(0)}},
            },
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)},
        LoadConstantInstruction{.constant = Constant(2), .output = Reg(4)},
        LoadConstantInstruction{.constant = Constant(3), .output = Reg(5)},
        CompareRecordsInstruction{.comparison = RecordComparison(0),
                                  .left_first = Reg(0),
                                  .right_first = Reg(3),
                                  .output = Reg(output)},
        ResultRowInstruction{.first = Reg(output), .count = 1},
        HaltInstruction{},
    };
    input.result_columns = {ResultColumn()};
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);
    EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
    EXPECT_EQ(-1, vm.row()[0].integer_value());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, ReplaceRelationBranchesWhenAnEquivalentKeyAlreadyExists) {
  const BytecodeProgram program = BuildReplaceBranchProgram(*pager_);
  const TemporaryStorageFactory factory =
      TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_,
                                                TemporaryStorageOptions{
                                                    .mode = TemporaryStoreMode::Memory,
                                                }));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(
      vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(1U, vm.row().size());
  EXPECT_EQ(1, vm.row()[0].integer_value());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
TEST_F(VmTest, RecordsExecutedInstructionsWhenInstrumentationIsEnabled) {
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 0,
                   [] {
                     std::vector<SqlValue> values;
                     values.push_back(SqlValue::Integer(1));
                     return values;
                   }(),
                   {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  Vm vm = CreateCoreVm(program);
  instrumentation::CounterCollection counters;
  const instrumentation::ScopedCounterCollection collection(counters);

  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Row);
  EXPECT_EQ(counters.Value(instrumentation::Counter::VmInstructions), 2U);
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Done);
  EXPECT_EQ(counters.Value(instrumentation::Counter::VmInstructions), 3U);
}
#endif

TEST_F(VmTest, RunsTypedOnceSitesPerInvocationAcrossRowsAndReset) {
  ProgramBuilder builder = TakeProgramValue(ProgramBuilder::Create(
      CurrentSchema(*pager_), ProgramResourceCounts{.registers = 3, .parameters = 1}));
  const auto zero = TakeProgramValue(builder.AddConstant(SqlValue::Integer(0)));
  const auto one = TakeProgramValue(builder.AddConstant(SqlValue::Integer(1)));
  const auto shared = TakeProgramValue(builder.AddOnceSite());
  const auto distinct = TakeProgramValue(builder.AddOnceSite());
  RequireProgramResult(builder.Append(LoadConstantInstruction{.constant = zero, .output = Reg(0)}));
  RequireProgramResult(
      builder.Append(LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(1)}));
  RequireProgramResult(builder.Append(LoadConstantInstruction{.constant = one, .output = Reg(2)}));
  for (std::size_t index = 0; index < 3U; ++index) {
    const auto after = TakeProgramValue(builder.CreateLabel());
    RequireProgramResult(builder.EmitOnce(index == 2U ? distinct : shared, after));
    RequireProgramResult(builder.Append(BinaryInstruction{
        .operation = BinaryOperation::Add,
        .left = Reg(0),
        .right = index == 2U ? Reg(2) : Reg(1),
        .output = Reg(0),
    }));
    RequireProgramResult(builder.BindLabel(after));
    RequireProgramResult(builder.Append(ResultRowInstruction{.first = Reg(0), .count = 1}));
  }
  RequireProgramResult(builder.Append(HaltInstruction{}));
  const auto program = TakeProgramValue(std::move(builder).Build({ResultColumn()}));
  const auto run = [](Vm& vm, std::int64_t parameter) {
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(parameter)));
    for (const std::int64_t expected : {parameter, parameter, parameter + 1}) {
      EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectInteger(OnlyRowValue(vm), expected);
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  };
  Vm first = CreateCoreVm(program);
  run(first, 7);
  RequireStatus(first.Reset());
  RequireStatus(first.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  run(first, 19);
  Vm independent = CreateCoreVm(program);
  run(independent, 37);
}

TEST(VmInvocationEpoch, ClearsSitesOnlyAtTheNativeRolloverBoundary) {
  std::uint32_t epoch = 0x7fff'fffdU;
  std::array<std::uint32_t, 3> sites{1U, epoch, 0x7fff'fffeU};
  const auto retained = sites;
  vm_internal::AdvanceInvocationEpoch(epoch, sites);
  EXPECT_EQ(0x7fff'fffeU, epoch);
  EXPECT_EQ(retained, sites);
  vm_internal::AdvanceInvocationEpoch(epoch, sites);
  EXPECT_EQ(1U, epoch);
  EXPECT_EQ((std::array<std::uint32_t, 3>{}), sites);
  sites[1] = epoch;
  vm_internal::AdvanceInvocationEpoch(epoch, sites);
  EXPECT_EQ(2U, epoch);
  EXPECT_EQ(1U, sites[1]);
  epoch = 0x7fff'fffeU;
  vm_internal::AdvanceInvocationEpoch(epoch, {});
  EXPECT_EQ(1U, epoch);
}

TEST_F(VmTest, ReexecutesOnceBodiesAfterScalarErrorRetirement) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 1;
  input.parameter_count = 1;
  input.once_site_count = 1;
  input.symbols = {"BINARY", "abs"};
  input.result_columns.push_back(ResultColumn());
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(3)},
      CallScalarInstruction{.function = Symbol(1),
                            .collation = Symbol(0),
                            .first_argument = Reg(0),
                            .argument_count = 1,
                            .output = Reg(0)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  RequireStatus(vm.DetachExecutionContext());
  for (const std::int64_t value : {-7, -9}) {
    RequireStatus(vm.Reset());
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(value)));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), -value);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, ReexecutesOnceBodiesAfterInstructionBudgetFailure) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 1;
  input.parameter_count = 1;
  input.once_site_count = 1;
  input.constants.push_back(SqlValue::Integer(1));
  input.result_columns.push_back(ResultColumn());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(4)},
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(3)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program, VmLimits{.maximum_instructions_per_step = 8});
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(1)));
  const auto interrupted = vm.Step();
  ASSERT_FALSE(interrupted.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, interrupted.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  const auto repeated = vm.Step();
  ASSERT_FALSE(repeated.has_value());
  EXPECT_EQ(ErrorCode::Misuse, repeated.error().code());
  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(0)));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 0);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, KeepsOnceEpochsAcrossCoroutineCancellationAndReinitialization) {
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager_);
  input.register_count = 1;
  input.once_site_count = 1;
  input.constants.push_back(SqlValue::Integer(0));
  input.constants.push_back(SqlValue::Integer(42));
  input.result_columns.push_back(ResultColumn());
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(8), .end = Address(13), .first_output = Reg(0), .output_count = 1});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(7)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(7)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(11)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  for (std::size_t invocation = 0; invocation < 2U; ++invocation) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 42);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 0);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  }
}

TEST_F(VmTest, ExecutesSharedInvocationBodyOnceAcrossDistinctAndRestartedCoroutines) {
  auto input = SharedInvocationRuntimeInput(
      *pager_,
      {LoadConstantInstruction{.constant = Constant(1), .output = Reg(4)},
       BinaryInstruction{
           .operation = BinaryOperation::Add, .left = Reg(0), .right = Reg(4), .output = Reg(0)}});
  input.constants[0] = SqlValue::Integer(0);
  input.constants[1] = SqlValue::Integer(1);
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  for (std::size_t invocation = 0; invocation < 2U; ++invocation) {
    for (std::size_t row = 0; row < 3U; ++row) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectInteger(OnlyRowValue(vm), 1);
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(vm.Reset());
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  }
}

TEST_F(VmTest, RetainsInvocationOwnedBytesAcrossMovedOutputsIndependentVmsAndRebinding) {
  std::array<std::string, 2> bytes{std::string(128, 'a'), std::string(192, 'b')};
  bytes[0][31] = '\0';
  bytes[1][31] = '\0';
  for (const bool out_of_line : {false, true}) {
    auto input = SharedInvocationRuntimeInput(
        *pager_, {LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)}});
    if (out_of_line) {
      const auto construction = input.instructions.front();
      input.instructions.front() =
          JumpInstruction{.target = Address(static_cast<std::uint32_t>(input.instructions.size()))};
      input.instructions.push_back(construction);
      input.instructions.emplace_back(JumpInstruction{.target = Address(1)});
    }
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    for (const auto type : {SqlValueType::Text, SqlValueType::Blob}) {
      SCOPED_TRACE(out_of_line);
      SCOPED_TRACE(static_cast<int>(type));
      const auto bind = [&](Vm& vm, std::size_t index) {
        const auto value = type == SqlValueType::Text
                               ? SqlValue::Text(bytes[index])
                               : SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes[index])));
        RequireStatus(vm.Bind(Parameter(0), value));
      };
      const auto expect = [&](const Vm& vm, std::size_t index) {
        const auto& value = OnlyRowValue(vm);
        if (type == SqlValueType::Text) {
          ExpectText(value, bytes[index]);
        } else {
          ASSERT_EQ(SqlValueType::Blob, value.type());
          ASSERT_TRUE(value.blob_value().has_value());
          EXPECT_TRUE(std::ranges::equal(*value.blob_value(), AsBytes(bytes[index])));
        }
      };
      Vm first = CreateCoreVm(program);
      Vm independent = CreateCoreVm(program);
      bind(first, 0);
      bind(independent, 1);
      for (std::size_t row = 0; row < 3U; ++row) {
        ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
        expect(first, 0);
        ASSERT_EQ(VmStep::Row, TakeValue(independent.Step()));
        expect(independent, 1);
      }
      EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
      EXPECT_EQ(VmStep::Done, TakeValue(independent.Step()));
      RequireStatus(first.Reset());
      RequireStatus(
          first.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
      bind(first, 1);
      for (std::size_t row = 0; row < 3U; ++row) {
        ASSERT_EQ(VmStep::Row, TakeValue(first.Step()));
        expect(first, 1);
      }
      EXPECT_EQ(VmStep::Done, TakeValue(first.Step()));
    }
  }
}

TEST_F(VmTest, ReexecutesSharedInvocationBodiesAfterTypedScalarFailure) {
  auto input = SharedInvocationRuntimeInput(
      *pager_, {LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(4)},
                CallScalarInstruction{.function = Symbol(1),
                                      .collation = Symbol(0),
                                      .first_argument = Reg(4),
                                      .argument_count = 1,
                                      .output = Reg(0)}});
  input.symbols = {"BINARY", "abs"};
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program);
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(std::numeric_limits<std::int64_t>::min())));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Generic, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(-7)));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 7);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, ReexecutesSharedInvocationBodiesAfterInstructionBudgetFailure) {
  auto input = SharedInvocationRuntimeInput(
      *pager_, {LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(4)},
                JumpIfInstruction{
                    .condition = JumpCondition::IfTrue, .input = Reg(4), .target = Address(20)},
                CopyInstruction{.input = Reg(4), .output = Reg(0)}});
  const auto program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = CreateCoreVm(program, VmLimits{.maximum_instructions_per_step = 16});
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(1)));
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Interrupted, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  RequireStatus(vm.Reset());
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Integer(0)));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  for (std::size_t row = 0; row < 3U; ++row) {
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ExpectInteger(OnlyRowValue(vm), 0);
  }
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, PreservesHashJoinSubtypeAcrossSpillAndAccountsProbeMissSteps) {
  // 1. Subtype preservation (e.g. JSON 'J' = 74) inside BuildHashJoin -> ReadHashJoinField
  //    both in-memory and under forced 1 KiB disk spill (subtype side-channel blob).
  ProgramInput subtype_input;
  subtype_input.schema_version = CurrentSchema(*pager_);
  subtype_input.register_count = 5;
  subtype_input.constants.push_back(SqlValue::Integer(1));
  subtype_input.constants.push_back(SqlValue::Text("[1,2]"));
  subtype_input.symbols = {"BINARY", "json"};
  subtype_input.hash_joins.push_back(HashJoinDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
      .key_reject_null = {std::uint8_t{1U}},
      .payload_field_count = 1,
  });
  subtype_input.result_columns = {ResultColumn("j")};
  subtype_input.instructions = {
      OpenHashJoinInstruction{.hash_join = HashJoinId{0}},
      CheckHashJoinInstruction{
          .hash_join = HashJoinId{0}, .ready_target = Address(7), .empty_target = Address(12)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      CallScalarInstruction{.function = Symbol(1),
                            .collation = Symbol(0),
                            .first_argument = Reg(1),
                            .argument_count = 1,
                            .output = Reg(1)},
      BuildHashJoinInstruction{.hash_join = HashJoinId{0}, .first_value = Reg(0), .value_count = 2},
      SealHashJoinInstruction{.hash_join = HashJoinId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
      ProbeHashJoinInstruction{.hash_join = HashJoinId{0},
                               .first_key = Reg(2),
                               .key_count = 1,
                               .missing_target = Address(12)},
      ReadHashJoinFieldInstruction{.hash_join = HashJoinId{0}, .field = 1, .output = Reg(3)},
      ResultRowInstruction{.first = Reg(3), .count = 1},
      NextHashJoinInstruction{.hash_join = HashJoinId{0}, .next_target = Address(9)},
      CloseHashJoinInstruction{.hash_join = HashJoinId{0}},
      HaltInstruction{},
  };
  const auto subtype_program = TakeProgramValue(BytecodeProgram::Create(subtype_input));
  for (const bool spill : {false, true}) {
    SCOPED_TRACE(spill ? "spilled" : "in_memory");
    const auto factory = TakeValue(TemporaryStorageFactory::Create(
        vfs_, *pager_,
        TemporaryStorageOptions{
            .mode = spill ? TemporaryStoreMode::File : TemporaryStoreMode::Memory,
            .sorter_memory_threshold = spill ? ByteCount{1024} : ByteCount{1U << 20U},
        }));
    Vm vm = TakeValue(Vm::Create(subtype_program, VmEnvironment::Core()));
    RequireStatus(
        vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration, factory}));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(1U, vm.row().size());
    ExpectText(vm.row()[0], "[1,2]");
    EXPECT_EQ(std::uint8_t{'J'}, vm.row()[0].subtype());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  // 2. FastOp ProbeHashJoin accounts pending_steps accurately on every miss inside a scan loop.
  ProgramInput miss_input;
  miss_input.schema_version = CurrentSchema(*pager_);
  miss_input.register_count = 4;
  miss_input.constants.push_back(SqlValue::Integer(-999999));
  miss_input.constants.push_back(SqlValue::Integer(1));
  miss_input.symbols = {"BINARY"};
  miss_input.cursors.push_back(ReadCursorDescriptor{
      .root_page = RootPageNumber(2),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 1,
      .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0}},
      .index_columns = {},
  });
  miss_input.hash_joins.push_back(HashJoinDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
      .key_reject_null = {std::uint8_t{1U}},
      .payload_field_count = 0,
  });
  miss_input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      OpenHashJoinInstruction{.hash_join = HashJoinId{0}},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(13)},
      CheckHashJoinInstruction{
          .hash_join = HashJoinId{0}, .ready_target = Address(8), .empty_target = Address(12)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      BuildHashJoinInstruction{.hash_join = HashJoinId{0}, .first_value = Reg(0), .value_count = 1},
      SealHashJoinInstruction{.hash_join = HashJoinId{0}},
      JumpInstruction{.target = Address(3)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      CopyInstruction{.input = Reg(1), .output = Reg(2)},
      ProbeHashJoinInstruction{.hash_join = HashJoinId{0},
                               .first_key = Reg(2),
                               .key_count = 1,
                               .missing_target = Address(12)},
      NextHashJoinInstruction{.hash_join = HashJoinId{0}, .next_target = Address(11)},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(3)},
      CloseHashJoinInstruction{.hash_join = HashJoinId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  const auto miss_program = TakeProgramValue(BytecodeProgram::Create(miss_input));
  Vm vm = CreateCoreVm(miss_program);
  ASSERT_EQ(VmStep::Done, TakeValue(vm.Step()));
  // Every outer row misses ProbeHashJoin: executed_instruction_count must include ReadRowId,
  // Copy, ProbeHashJoin, and Next on every single outer iteration!
  EXPECT_GE(vm.executed_instruction_count(), 20U);
}
}  // namespace
}  // namespace modern_sqlite
