#include "tests/unit/vm/vm_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace vm_test_support;

TEST_F(VmTest, ScansTableRowsAndClosesCursorsAtHalt) {
  const BytecodeProgram program = TableScanProgram(*pager_);
  Vm vm = CreateCoreVm(program);

  std::size_t rows = 0;
  std::int64_t first_rowid = 0;
  std::int64_t last_rowid = 0;
  std::string first_key;
  while (true) {
    const VmStep step = TakeValue(vm.Step());
    if (step == VmStep::Done) {
      break;
    }
    ASSERT_EQ(vm.row().size(), 2U);
    ASSERT_EQ(vm.row()[0].type(), SqlValueType::Integer);
    const std::int64_t rowid = vm.row()[0].integer_value().value_or(0);
    if (rows == 0) {
      first_rowid = rowid;
      ASSERT_EQ(vm.row()[1].type(), SqlValueType::Text);
      first_key = std::string{vm.row()[1].text_value().value_or(Utf8View{}).bytes()};
    }
    last_rowid = rowid;
    ++rows;
  }

  EXPECT_EQ(rows, 166U);
  EXPECT_EQ(first_rowid, std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(first_key, "bin-min");
  EXPECT_EQ(last_rowid, std::numeric_limits<std::int64_t>::max());
  RequireStatus(pager_->EndRead());
}

TEST_F(VmTest, KeepsCursorPinsAcrossRowsAndReleasesThemOnReset) {
  const BytecodeProgram program = TableScanProgram(*pager_);
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);

  const Status pinned = pager_->EndRead();
  ASSERT_FALSE(pinned.has_value());
  EXPECT_EQ(pinned.error().code(), ErrorCode::Busy);

  RequireStatus(vm.Reset());
  RequireStatus(pager_->EndRead());

  RequireStatus(pager_->BeginRead());
  {
    Vm scoped_vm = CreateCoreVm(program);
    ASSERT_EQ(TakeValue(scoped_vm.Step()), VmStep::Row);
    const Status scoped_pin = pager_->EndRead();
    ASSERT_FALSE(scoped_pin.has_value());
    EXPECT_EQ(scoped_pin.error().code(), ErrorCode::Busy);
  }
  RequireStatus(pager_->EndRead());
}

TEST_F(VmTest, SeeksRowidsReadsOverflowFieldsAndReturnsNullForMissingFields) {
  const BytecodeProgram payload_program =
      SeekFieldProgram(*pager_, CursorFieldSource{
                                    .kind = CursorFieldSourceKind::RecordField,
                                    .record_field = 6,
                                });
  Vm payload_vm = CreateCoreVm(payload_program);
  const SqlValue key = SqlValue::Text("44.0");
  RequireStatus(payload_vm.Bind(Parameter(0), key));
  ASSERT_EQ(TakeValue(payload_vm.Step()), VmStep::Row);
  ASSERT_EQ(OnlyRowValue(payload_vm).type(), SqlValueType::Blob);
  EXPECT_EQ(OnlyRowValue(payload_vm).blob_value().value_or(ByteView{}).size(), 3000U);
  EXPECT_EQ(TakeValue(payload_vm.Step()), VmStep::Done);

  const BytecodeProgram missing_program =
      SeekFieldProgram(*pager_,
                       CursorFieldSource{
                           .kind = CursorFieldSourceKind::RecordField,
                           .record_field = 7,
                       },
                       8);
  Vm missing_vm = CreateCoreVm(missing_program);
  const SqlValue integer_key = SqlValue::Integer(44);
  RequireStatus(missing_vm.Bind(Parameter(0), integer_key));
  ASSERT_EQ(TakeValue(missing_vm.Step()), VmStep::Row);
  EXPECT_EQ(OnlyRowValue(missing_vm).type(), SqlValueType::Null);

  std::vector<SqlValue> default_constants;
  default_constants.push_back(SqlValue::Text("legacy"));
  const BytecodeProgram default_program =
      SeekFieldProgram(*pager_,
                       CursorFieldSource{
                           .kind = CursorFieldSourceKind::RecordField,
                           .record_field = 7,
                           .missing_value_kind = MissingFieldValueKind::Constant,
                           .missing_value = Constant(0),
                       },
                       8, std::move(default_constants));
  Vm default_vm = CreateCoreVm(default_program);
  RequireStatus(default_vm.Bind(Parameter(0), integer_key));
  ASSERT_EQ(TakeValue(default_vm.Step()), VmStep::Row);
  ExpectText(OnlyRowValue(default_vm), "legacy");

  const BytecodeProgram unsupported_program =
      SeekFieldProgram(*pager_,
                       CursorFieldSource{
                           .kind = CursorFieldSourceKind::RecordField,
                           .record_field = 7,
                           .missing_value_kind = MissingFieldValueKind::Unsupported,
                       },
                       8);
  Vm unsupported_vm = CreateCoreVm(unsupported_program);
  RequireStatus(unsupported_vm.Bind(Parameter(0), integer_key));
  const auto unsupported = unsupported_vm.Step();
  ASSERT_FALSE(unsupported.has_value());
  EXPECT_EQ(ErrorCode::Generic, unsupported.error().code());

  RequireStatus(missing_vm.Reset());
  const SqlValue fractional = SqlValue::Real(44.5);
  RequireStatus(missing_vm.Bind(Parameter(0), fractional));
  RequireStatus(
      missing_vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(TakeValue(missing_vm.Step()), VmStep::Done);

  RequireStatus(missing_vm.Reset());
  const SqlValue rounded_past_max =
      SqlValue::Real(static_cast<double>(std::numeric_limits<std::int64_t>::max()));
  RequireStatus(missing_vm.Bind(Parameter(0), rounded_past_max));
  RequireStatus(
      missing_vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(TakeValue(missing_vm.Step()), VmStep::Done);

  RequireStatus(missing_vm.Reset());
  const SqlValue minimum =
      SqlValue::Real(static_cast<double>(std::numeric_limits<std::int64_t>::min()));
  RequireStatus(missing_vm.Bind(Parameter(0), minimum));
  RequireStatus(
      missing_vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  ASSERT_EQ(TakeValue(missing_vm.Step()), VmStep::Row);
  EXPECT_EQ(OnlyRowValue(missing_vm).type(), SqlValueType::Null);
}

TEST_F(VmTest, AppliesValueLimitsToTheSelectedColumnInsteadOfTheOverflowRecord) {
  constexpr std::size_t kValueLimit = 64U;
  const BytecodeProgram small_program =
      SeekFieldProgram(*pager_, CursorFieldSource{
                                    .kind = CursorFieldSourceKind::RecordField,
                                    .record_field = 1,
                                });
  Vm small_vm = CreateCoreVm(small_program, VmLimits{.maximum_value_bytes = kValueLimit});
  const SqlValue key = SqlValue::Integer(44);
  RequireStatus(small_vm.Bind(Parameter(0), key));
  const auto small = small_vm.Step();
  ASSERT_TRUE(small.has_value()) << small.error().ToString();
  EXPECT_EQ(VmStep::Row, *small);
  ExpectText(OnlyRowValue(small_vm), "bin-05");
  EXPECT_EQ(VmStep::Done, TakeValue(small_vm.Step()));

  const BytecodeProgram large_program =
      SeekFieldProgram(*pager_, CursorFieldSource{
                                    .kind = CursorFieldSourceKind::RecordField,
                                    .record_field = 6,
                                });
  Vm large_vm = CreateCoreVm(large_program, VmLimits{.maximum_value_bytes = kValueLimit});
  RequireStatus(large_vm.Bind(Parameter(0), key));
  const auto large = large_vm.Step();
  ASSERT_FALSE(large.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, large.error().code());
}

TEST(VmColumn, SharesRepeatedNonlocalTableBytesOnlyAboveTheNativeThreshold) {
  for (const bool blob : {false, true}) {
    SCOPED_TRACE(blob);
    for (const std::size_t size : {3'999U, 4'000U, 4'001U}) {
      SCOPED_TRACE(size);
      test::WritePagerFixedVfs vfs{false};
      auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      ASSERT_NE(nullptr, database);
      Pager& pager = database->pager();
      RequireStatus(pager.BeginRead());
      RequireStatus(pager.BeginWrite());
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      RequireStatus(session.InitializeDatabase());
      auto table = TakeValue(session.CreateTableBtree());
      ByteBuffer bytes{ByteCount{size}};
      std::ranges::fill(bytes.mutable_view(), std::byte{0x5a});
      const std::array values{blob ? SqlValue::Blob(bytes.Clone())
                                   : SqlValue::Text(std::string(size, 'Z'))};
      const ByteBuffer record = TakeValue(EncodeRecord(values));
      RequireStatus(table.Insert(1, record.view()));
      auto descriptor = TableDescriptor(
          {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
      descriptor.root_page = RootPageNumber(table.root_page().value());
      const BytecodeProgram program = RepeatedColumnProgram(pager, descriptor);
      Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration);
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
      instrumentation::CounterCollection work;
      {
        const instrumentation::ScopedCounterCollection collect{work};
#endif
        ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION
      }
      EXPECT_EQ(size * (size > 4'000U ? 1U : 2U),
                work.Value(instrumentation::Counter::BytesCopied));
#endif
      const auto row = vm.row();
      ASSERT_EQ(2U, row.size());
      const auto type = blob ? SqlValueType::Blob : SqlValueType::Text;
      ASSERT_EQ(type, row[0].type());
      ASSERT_EQ(type, row[1].type());
      const ByteView first = blob ? *row[0].blob_value() : AsBytes(row[0].text_value()->bytes());
      const ByteView second = blob ? *row[1].blob_value() : AsBytes(row[1].text_value()->bytes());
      EXPECT_TRUE(std::ranges::equal(bytes.view(), first));
      EXPECT_TRUE(std::ranges::equal(bytes.view(), second));
      EXPECT_EQ(size > 4'000U, first.data() == second.data());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(pager.Rollback());
    }
  }
}

TEST(VmColumn, DoesNotPublishSharedBytesAfterALatePayloadReadFailure) {
  constexpr std::size_t kBytes = 5'001U;
  test::WritePagerFixedVfs vfs{false};
  PageNumber root;
  ByteBuffer bytes{ByteCount{kBytes}};
  std::ranges::fill(bytes.mutable_view(), std::byte{0x5a});
  {
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    {
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      RequireStatus(session.InitializeDatabase());
      auto table = TakeValue(session.CreateTableBtree());
      root = table.root_page();
      const auto record = TakeValue(EncodeRecord(std::array{SqlValue::Blob(bytes.Clone())}));
      RequireStatus(table.Insert(1, record.view()));
    }
    RequireStatus(pager.Commit());
    RequireStatus(pager.EndRead());
  }
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 4U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  auto descriptor = TableDescriptor(
      {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
  descriptor.root_page = RootPageNumber(root.value());
  const auto program = RepeatedColumnProgram(pager, descriptor);
  Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration);
  const auto pins = pager.cache_pin_count();
  const auto reads = vfs.total_database_reads();
  vfs.FailDatabaseReadAfter(2U, ErrorCode::Io);
  const auto failed = vm.Step();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ErrorCode::Io, failed.error().code());
  EXPECT_EQ(VmState::Error, vm.state());
  EXPECT_TRUE(vm.row().empty());
  EXPECT_EQ(pins, pager.cache_pin_count());
  EXPECT_EQ(reads + 3U, vfs.total_database_reads());
  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database, kCatalogGeneration}));
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const auto row = vm.row();
  ASSERT_EQ(2U, row.size());
  ASSERT_TRUE(row[0].blob_value().has_value());
  ASSERT_TRUE(row[1].blob_value().has_value());
  EXPECT_TRUE(std::ranges::equal(bytes.view(), *row[0].blob_value()));
  EXPECT_TRUE(std::ranges::equal(bytes.view(), *row[1].blob_value()));
  EXPECT_EQ(row[0].blob_value()->data(), row[1].blob_value()->data());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(pager.EndRead());
}

TEST(VmColumn, DoesNotShareNonlocalIndexValuesOrFullyLocalLargeTableValues) {
  constexpr std::size_t kBytes = 5'001U;
  for (const bool index_source : {false, true}) {
    SCOPED_TRACE(index_source);
    test::WritePagerFixedVfs vfs{false};
    auto database = index_source
                        ? test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U)
                        : TakeValue(BtreeDatabase::OpenEphemeralMemory(
                              vfs, PagerOptions{.empty_database_page_size = ByteCount{65'536U},
                                                .cache_capacity_pages = 8U}));
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    ByteBuffer bytes{ByteCount{kBytes}};
    std::ranges::fill(bytes.mutable_view(), std::byte{0x5a});
    auto descriptor = TableDescriptor(
        {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
    std::vector<std::string> symbols;
    if (index_source) {
      const std::array orders{IndexColumnOrder{}, IndexColumnOrder{}};
      auto index = TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(
          orders, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}))));
      const std::array values{SqlValue::Blob(bytes.Clone()), SqlValue::Integer(1)};
      RequireStatus(index.Insert(values));
      descriptor.root_page = RootPageNumber(index.root_page().value());
      descriptor.storage = CursorStorageKind::Index;
      descriptor.record_field_count = 2U;
      descriptor.index_key_field_count = 1U;
      descriptor.index_columns = {
          IndexColumnMetadata{.collation = Symbol(0), .order = BytecodeSortOrder::Ascending},
          IndexColumnMetadata{.collation = Symbol(0), .order = BytecodeSortOrder::Ascending},
      };
      symbols = {"BINARY"};
    } else {
      auto table = TakeValue(session.CreateTableBtree());
      const auto record = TakeValue(EncodeRecord(std::array{SqlValue::Blob(bytes.Clone())}));
      RequireStatus(table.Insert(1, record.view()));
      descriptor.root_page = RootPageNumber(table.root_page().value());
    }
    const auto program = RepeatedColumnProgram(pager, descriptor, std::move(symbols));
    Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    const auto row = vm.row();
    ASSERT_EQ(2U, row.size());
    ASSERT_TRUE(row[0].blob_value().has_value());
    ASSERT_TRUE(row[1].blob_value().has_value());
    EXPECT_TRUE(std::ranges::equal(bytes.view(), *row[0].blob_value()));
    EXPECT_TRUE(std::ranges::equal(bytes.view(), *row[1].blob_value()));
    EXPECT_NE(row[0].blob_value()->data(), row[1].blob_value()->data());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    if (index_source) {
      RequireStatus(pager.Rollback());
    }
  }
}

TEST(VmColumn, KeysSharedValuesByPhysicalPositionAndResultSuspension) {
  enum class Transition { Reseek, Move, Suspend };
  constexpr std::size_t kBytes = 5'001U;
  for (const auto transition : {Transition::Reseek, Transition::Move, Transition::Suspend}) {
    SCOPED_TRACE(static_cast<int>(transition));
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    ByteBuffer first{ByteCount{kBytes}};
    ByteBuffer second{ByteCount{kBytes}};
    std::ranges::fill(first.mutable_view(), std::byte{0x11});
    std::ranges::fill(second.mutable_view(), std::byte{0x22});
    const auto first_record = TakeValue(EncodeRecord(std::array{SqlValue::Blob(first.Clone())}));
    const auto second_record = TakeValue(EncodeRecord(std::array{SqlValue::Blob(second.Clone())}));
    RequireStatus(table.Insert(1, first_record.view()));
    RequireStatus(table.Insert(2, second_record.view()));
    auto descriptor = TableDescriptor(
        {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
    descriptor.root_page = RootPageNumber(table.root_page().value());
    Instruction between = RewindInstruction{.cursor = Cursor(0), .empty_target = Address(10)};
    if (transition == Transition::Move) {
      between =
          SeekRowIdInstruction{.cursor = Cursor(0), .key = Reg(2), .missing_target = Address(10)};
    } else if (transition == Transition::Suspend) {
      between = ResultRowInstruction{.first = Reg(0), .count = 2};
    }
    std::vector<SqlValue> constants;
    constants.push_back(SqlValue::Integer(2));
    constants.emplace_back();
    const auto program = BuildProgram(
        pager, 3, 0, std::move(constants), {}, {descriptor},
        {ResultColumn("first"), ResultColumn("second")},
        {
            LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
            LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
            OpenReadCursorInstruction{.cursor = Cursor(0)},
            RewindInstruction{.cursor = Cursor(0), .empty_target = Address(10)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
            between,
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
            ResultRowInstruction{.first = Reg(0), .count = 2},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
        });
    Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration);
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    if (transition == Transition::Suspend) {
      EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    }
    const auto row = vm.row();
    ASSERT_EQ(2U, row.size());
    ASSERT_TRUE(row[0].blob_value().has_value());
    ASSERT_TRUE(row[1].blob_value().has_value());
    EXPECT_TRUE(std::ranges::equal(first.view(), *row[0].blob_value()));
    EXPECT_TRUE(std::ranges::equal(transition == Transition::Move ? second.view() : first.view(),
                                   *row[1].blob_value()));
    EXPECT_EQ(transition == Transition::Reseek,
              row[0].blob_value()->data() == row[1].blob_value()->data());
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(pager.Rollback());
  }
}

TEST(VmColumn, InvalidatesSharedValuesAfterWritesToAnUnrelatedTable) {
  constexpr std::size_t kBytes = 5'001U;
  for (const bool mutation_reader : {false, true}) {
    SCOPED_TRACE(mutation_reader);
    test::WritePagerFixedVfs vfs{false};
    PageNumber source_root;
    PageNumber destination_root;
    ByteBuffer bytes{ByteCount{kBytes}};
    std::ranges::fill(bytes.mutable_view(), std::byte{0x5a});
    {
      auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      ASSERT_NE(nullptr, database);
      RequireStatus(database->pager().BeginRead());
      RequireStatus(database->pager().BeginWrite());
      {
        auto session = TakeValue(BtreeWriteSession::Open(*database));
        RequireStatus(session.InitializeDatabase());
        auto source = TakeValue(session.CreateTableBtree());
        auto destination = TakeValue(session.CreateTableBtree());
        source_root = source.root_page();
        destination_root = destination.root_page();
        const auto record = TakeValue(EncodeRecord(std::array{SqlValue::Blob(bytes.Clone())}));
        RequireStatus(source.Insert(1, record.view()));
        const auto initial = TakeValue(EncodeRecord(std::array{SqlValue::Integer(5)}));
        RequireStatus(destination.Insert(1, initial.view()));
      }
      RequireStatus(database->pager().Commit());
      RequireStatus(database->pager().EndRead());
    }
    auto coordinator = OpenWriteCoordinator(vfs);
    auto statement = TakeValue(
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
    ProgramInput input;
    input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
    input.statement_kind = ProgramStatementKind::Update;
    input.transaction_access = ProgramTransactionAccess::Write;
    input.mutation_result.publishes_changes = true;
    input.register_count = 5;
    input.constants.push_back(SqlValue::Integer(1));
    input.constants.push_back(
        SqlValue::Blob(TakeValue(EncodeRecord(std::array{SqlValue::Integer(7)}))));
    auto source = TableDescriptor(
        {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
    source.root_page = RootPageNumber(source_root.value());
    input.cursors.push_back(std::move(source));
    input.write_cursors.push_back(WriteCursorDescriptor{
        .root_page = RootPageNumber(destination_root.value()),
        .columns = {WriteColumnDescriptor{}},
        .rowid_alias = std::nullopt,
        .index_columns = {},
    });
    input.symbols = {"nested_column_step", "observe_column_cache", "BINARY"};
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(3)},
        mutation_reader ? Instruction{OpenMutationCursorInstruction{.cursor = Cursor(0)}}
                        : Instruction{OpenReadCursorInstruction{.cursor = Cursor(0)}},
        RewindInstruction{.cursor = Cursor(0), .empty_target = Address(14)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
        OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
        UpdateTableInstruction{
            .cursor = WriteCursor(0), .old_rowid = Reg(2), .new_rowid = Reg(2), .record = Reg(3)},
        CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
        CallScalarInstruction{.function = Symbol(0),
                              .collation = Symbol(2),
                              .first_argument = Reg(0),
                              .argument_count = 0,
                              .output = Reg(4)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
        CallScalarInstruction{.function = Symbol(1),
                              .collation = Symbol(2),
                              .first_argument = Reg(0),
                              .argument_count = 3,
                              .output = Reg(4)},
        CloseCursorInstruction{.cursor = Cursor(0)},
        HaltInstruction{},
        CloseCursorInstruction{.cursor = Cursor(0)},
        HaltInstruction{},
    };
    const auto program = TakeProgramValue(BytecodeProgram::Create(input));
    const std::array functions{
        ScalarFunction{"nested_column_step", FunctionArity::Exact(0),
                       FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                       ColumnWriteCacheProbe::Nested},
        ScalarFunction{"observe_column_cache", FunctionArity::Exact(3),
                       FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                       ColumnWriteCacheProbe::Observe},
    };
    const FunctionRegistry registry{functions};
    const std::array<const Collation*, 1> collations{&BinaryCollation()};
    Vm vm = TakeValue(Vm::Create(program, VmEnvironment{registry, collations}));
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
    const ColumnWriteCacheProbe probe{vm, bytes.view()};
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_TRUE(probe.valid());
    EXPECT_EQ(1U, vm.change_count());
    RequireStatus(vm.DetachExecutionContext());
    RequireStatus(statement.Succeed());
  }
}

TEST(VmColumn, KeepsDifferentSharedColumnsAliveAfterTheirCursorCloses) {
  constexpr std::size_t kBytes = 5'001U;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  auto table = TakeValue(session.CreateTableBtree());
  ByteBuffer first{ByteCount{kBytes}};
  ByteBuffer second{ByteCount{kBytes}};
  std::ranges::fill(first.mutable_view(), std::byte{0x11});
  std::ranges::fill(second.mutable_view(), std::byte{0x22});
  const auto record = TakeValue(
      EncodeRecord(std::array{SqlValue::Blob(first.Clone()), SqlValue::Blob(second.Clone())}));
  RequireStatus(table.Insert(1, record.view()));
  const auto pins = pager.cache_pin_count();
  auto descriptor = TableDescriptor(
      {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0},
       CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1}},
      2);
  descriptor.root_page = RootPageNumber(table.root_page().value());
  const auto program = BuildProgram(
      pager, 2, 0, {}, {}, {descriptor}, {ResultColumn("first"), ResultColumn("second")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration);
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const auto row = vm.row();
  ASSERT_EQ(2U, row.size());
  ASSERT_TRUE(row[0].blob_value().has_value());
  ASSERT_TRUE(row[1].blob_value().has_value());
  EXPECT_TRUE(std::ranges::equal(first.view(), *row[0].blob_value()));
  EXPECT_TRUE(std::ranges::equal(second.view(), *row[1].blob_value()));
  EXPECT_NE(row[0].blob_value()->data(), row[1].blob_value()->data());
  EXPECT_EQ(pins, pager.cache_pin_count());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager.Rollback());
}

TEST_F(VmTest, ScansIndexRecordsWithResolvedOrderingMetadata) {
  const BytecodeProgram program = BuildProgram(
      *pager_, 2, 0, {}, {"BINARY"}, {BinaryIndexDescriptor()},
      {ResultColumn("binary_key"), ResultColumn("id")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(6)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          NextInstruction{.cursor = Cursor(0), .next_target = Address(2)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ASSERT_EQ(vm.row().size(), 2U);
  ExpectText(vm.row()[0], "bin-00");
  ExpectInteger(vm.row()[1], 13);
}

TEST_F(VmTest, ScansIndexRecordsInReverse) {
  const BytecodeProgram program = BuildProgram(
      *pager_, 2, 0, {}, {"BINARY"}, {BinaryIndexDescriptor()},
      {ResultColumn("binary_key"), ResultColumn("id")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          LastInstruction{.cursor = Cursor(0), .empty_target = Address(6)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          PreviousInstruction{.cursor = Cursor(0), .previous_target = Address(2)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ASSERT_EQ(vm.row().size(), 2U);
  ExpectText(vm.row()[0], "bin-zero");
  ExpectInteger(vm.row()[1], 0);
}

TEST_F(VmTest, SeeksAndBoundsDuplicateIndexPrefixes) {
  const auto build = [&](std::string_view key, IndexRangeEndMode end_mode) {
    std::vector<SqlValue> constants;
    constants.push_back(SqlValue::Text(std::string(key)));
    return BuildProgram(
        *pager_, 3, 0, std::move(constants), {"BINARY"}, {BinaryIndexDescriptor()},
        {ResultColumn("binary_key"), ResultColumn("id")},
        {
            LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
            OpenReadCursorInstruction{.cursor = Cursor(0)},
            SeekIndexInstruction{
                .cursor = Cursor(0),
                .first_key = Reg(0),
                .key_count = 1,
                .missing_target = Address(8),
                .mode = IndexSeekMode::GreaterOrEqual,
            },
            CheckIndexRangeInstruction{
                .cursor = Cursor(0),
                .first_key = Reg(0),
                .key_count = 1,
                .end_target = Address(10),
                .mode = end_mode,
            },
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)},
            ResultRowInstruction{.first = Reg(1), .count = 2},
            NextInstruction{.cursor = Cursor(0), .next_target = Address(3)},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
        });
  };

  {
    const BytecodeProgram inclusive = build("bin-05", IndexRangeEndMode::Inclusive);
    Vm vm = CreateCoreVm(inclusive);
    constexpr std::array<std::int64_t, 12> kExpectedRowIds{
        5, 18, 31, 44, 57, 70, 83, 96, 109, 122, 135, 148,
    };
    for (const std::int64_t expected_rowid : kExpectedRowIds) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(2U, vm.row().size());
      ExpectText(vm.row()[0], "bin-05");
      ExpectInteger(vm.row()[1], expected_rowid);
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  {
    const BytecodeProgram exclusive = build("bin-05", IndexRangeEndMode::Exclusive);
    Vm vm = CreateCoreVm(exclusive);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  {
    const BytecodeProgram missing = build("zzz", IndexRangeEndMode::Inclusive);
    Vm vm = CreateCoreVm(missing);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  const auto build_reverse = [&](IndexRangeEndMode end_mode) {
    std::vector<SqlValue> constants;
    constants.push_back(SqlValue::Text("bin-05"));
    return BuildProgram(
        *pager_, 3, 0, std::move(constants), {"BINARY"}, {BinaryIndexDescriptor()},
        {ResultColumn("binary_key"), ResultColumn("id")},
        {
            LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
            OpenReadCursorInstruction{.cursor = Cursor(0)},
            SeekIndexInstruction{
                .cursor = Cursor(0),
                .first_key = Reg(0),
                .key_count = 1,
                .missing_target = Address(8),
                .mode = IndexSeekMode::LessOrEqual,
            },
            CheckIndexRangeInstruction{
                .cursor = Cursor(0),
                .first_key = Reg(0),
                .key_count = 1,
                .end_target = Address(10),
                .mode = end_mode,
            },
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)},
            ResultRowInstruction{.first = Reg(1), .count = 2},
            PreviousInstruction{.cursor = Cursor(0), .previous_target = Address(3)},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
            CloseCursorInstruction{.cursor = Cursor(0)},
            HaltInstruction{},
        });
  };

  {
    const BytecodeProgram inclusive = build_reverse(IndexRangeEndMode::ReverseInclusive);
    Vm vm = CreateCoreVm(inclusive);
    constexpr std::array<std::int64_t, 12> kExpectedRowIds{
        148, 135, 122, 109, 96, 83, 70, 57, 44, 31, 18, 5,
    };
    for (const std::int64_t expected_rowid : kExpectedRowIds) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(2U, vm.row().size());
      ExpectText(vm.row()[0], "bin-05");
      ExpectInteger(vm.row()[1], expected_rowid);
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  {
    const BytecodeProgram exclusive = build_reverse(IndexRangeEndMode::ReverseExclusive);
    Vm vm = CreateCoreVm(exclusive);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, ReadsIndexRowidsAndRequiresMatchingTableRows) {
  const BytecodeProgram lookup = BuildProgram(
      *pager_, 2, 0, {}, {"BINARY"},
      {
          BinaryIndexDescriptor(),
          TableDescriptor({
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RowId,
                  .record_field = 0,
              },
          }),
      },
      {ResultColumn("index_rowid"), ResultColumn("table_rowid")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(8)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(0)},
          OpenReadCursorInstruction{.cursor = Cursor(1)},
          SeekTableRowIdInstruction{.cursor = Cursor(1), .key = Reg(0)},
          ReadRowIdInstruction{.cursor = Cursor(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          HaltInstruction{},
          HaltInstruction{},
      });
  Vm lookup_vm = CreateCoreVm(lookup);
  ASSERT_EQ(VmStep::Row, TakeValue(lookup_vm.Step()));
  ASSERT_EQ(2U, lookup_vm.row().size());
  ExpectInteger(lookup_vm.row()[0], 13);
  ExpectInteger(lookup_vm.row()[1], 13);
  EXPECT_EQ(VmStep::Done, TakeValue(lookup_vm.Step()));

  const auto failing_lookup = [&](SqlValue key) {
    std::vector<SqlValue> constants;
    constants.push_back(std::move(key));
    return BuildProgram(*pager_, 1, 0, std::move(constants), {},
                        {
                            TableDescriptor({
                                CursorFieldSource{
                                    .kind = CursorFieldSourceKind::RowId,
                                    .record_field = 0,
                                },
                            }),
                        },
                        {},
                        {
                            LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                            OpenReadCursorInstruction{.cursor = Cursor(0)},
                            SeekTableRowIdInstruction{.cursor = Cursor(0), .key = Reg(0)},
                            HaltInstruction{},
                        });
  };

  const BytecodeProgram invalid_type_program = failing_lookup(SqlValue::Text("42"));
  Vm invalid_type = CreateCoreVm(invalid_type_program);
  const auto invalid_type_step = invalid_type.Step();
  ASSERT_FALSE(invalid_type_step.has_value());
  EXPECT_EQ(ErrorCode::Corruption, invalid_type_step.error().code());

  const BytecodeProgram missing_program =
      failing_lookup(SqlValue::Integer(std::numeric_limits<std::int64_t>::max() - 1));
  Vm missing = CreateCoreVm(missing_program);
  const auto missing_step = missing.Step();
  ASSERT_FALSE(missing_step.has_value());
  EXPECT_EQ(ErrorCode::Corruption, missing_step.error().code());
}

TEST_F(VmTest, ReadsRowidsThroughDedicatedAndDescriptorInstructions) {
  const BytecodeProgram program = BuildProgram(
      *pager_, 2, 0, {}, {},
      {
          TableDescriptor({
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RowId,
                  .record_field = 0,
              },
          }),
      },
      {ResultColumn("mapped_rowid"), ResultColumn("direct_rowid")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(6)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          HaltInstruction{},
          HaltInstruction{},
      });
  Vm vm = CreateCoreVm(program);
  ASSERT_EQ(TakeValue(vm.Step()), VmStep::Row);
  ASSERT_EQ(vm.row().size(), 2U);
  ExpectInteger(vm.row()[0], std::numeric_limits<std::int64_t>::min());
  ExpectInteger(vm.row()[1], std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Done);
}

TEST(VmIndexPeer, MatchesNativeCallbackRecordAndRowidTraces) {
  using Row = std::array<std::optional<std::int64_t>, 4>;
  struct Case {
    IndexPeerMutation mutation;
    bool covering;
    std::vector<Row> rows;
  };
  const std::array cases{
      Case{.mutation = IndexPeerMutation::Erase,
           .covering = true,
           .rows = {{2, 1, std::nullopt, std::nullopt}, {4, 0, 4, 2}, {6, 0, 6, 3}}},
      Case{.mutation = IndexPeerMutation::MoveKey,
           .covering = true,
           .rows = {{2, 1, std::nullopt, std::nullopt}, {3, 0, 3, 1}, {4, 0, 4, 2}, {6, 0, 6, 3}}},
      Case{.mutation = IndexPeerMutation::ReplaceSameKey,
           .covering = true,
           .rows = {{2, 1, 2, 1}, {4, 0, 4, 2}, {6, 0, 6, 3}}},
      Case{.mutation = IndexPeerMutation::Erase,
           .covering = false,
           .rows = {{20, 1, std::nullopt, std::nullopt}, {40, 0, 40, 2}, {60, 0, 60, 3}}},
  };
  for (const auto& item : cases) {
    SCOPED_TRACE(item.covering);
    SCOPED_TRACE(static_cast<std::uint8_t>(item.mutation));
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    auto session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    auto table = TakeValue(session.CreateTableBtree());
    const std::array orders{IndexColumnOrder{}, IndexColumnOrder{}};
    auto index =
        TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(orders))));
    for (std::int64_t rowid = 1; rowid <= 3; ++rowid) {
      const auto record = TakeValue(EncodeRecord(
          std::array{SqlValue{}, SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid * 20)}));
      RequireStatus(table.Insert(rowid, record.view()));
      RequireStatus(
          index.Insert(std::array{SqlValue::Integer(rowid * 2), SqlValue::Integer(rowid)}));
    }
    const std::array functions{
        ScalarFunction{"mutate_index_peer", FunctionArity::Exact(0),
                       FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                       IndexPeerMutationProbe::Invoke},
    };
    const FunctionRegistry registry{functions};
    const std::array<const Collation*, 1> collations{&BinaryCollation()};
    std::vector<ReadCursorDescriptor> cursors{
        ReadCursorDescriptor{
            .root_page = RootPageNumber(index.root_page().value()),
            .storage = CursorStorageKind::Index,
            .record_field_count = 2,
            .fields =
                {
                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                      .record_field = 0},
                    CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                      .record_field = 1},
                },
            .index_columns =
                {
                    IndexColumnMetadata{.collation = Symbol(1),
                                        .order = BytecodeSortOrder::Ascending},
                    IndexColumnMetadata{.collation = Symbol(1),
                                        .order = BytecodeSortOrder::Ascending},
                },
            .index_key_field_count = 2,
        },
    };
    std::vector<Instruction> instructions{OpenReadCursorInstruction{.cursor = Cursor(0)}};
    if (!item.covering) {
      auto descriptor = TableDescriptor(
          {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 2}}, 3);
      descriptor.root_page = RootPageNumber(table.root_page().value());
      cursors.push_back(std::move(descriptor));
      instructions.emplace_back(OpenReadCursorInstruction{.cursor = Cursor(1)});
    }
    const auto rewind_position = static_cast<std::uint32_t>(instructions.size());
    instructions.emplace_back(RewindInstruction{.cursor = Cursor(0), .empty_target = Address(0)});
    const auto loop = static_cast<std::uint32_t>(instructions.size());
    if (!item.covering) {
      instructions.emplace_back(
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(4)});
      instructions.emplace_back(SeekTableRowIdInstruction{.cursor = Cursor(1), .key = Reg(4)});
    }
    const CursorId value_cursor = item.covering ? Cursor(0) : Cursor(1);
    instructions.emplace_back(
        ReadFieldInstruction{.cursor = value_cursor, .field = Field(0), .output = Reg(0)});
    instructions.emplace_back(CallScalarInstruction{.function = Symbol(0),
                                                    .collation = Symbol(1),
                                                    .first_argument = Reg(0),
                                                    .argument_count = 0,
                                                    .output = Reg(1)});
    instructions.emplace_back(
        ReadFieldInstruction{.cursor = value_cursor, .field = Field(0), .output = Reg(2)});
    instructions.emplace_back(
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(3)});
    instructions.emplace_back(ResultRowInstruction{.first = Reg(0), .count = 4});
    if (!item.covering) {
      instructions.emplace_back(NullRowInstruction{.cursor = Cursor(1), .enabled = false});
    }
    instructions.emplace_back(NextInstruction{.cursor = Cursor(0), .next_target = Address(loop)});
    const auto end = static_cast<std::uint32_t>(instructions.size());
    instructions.emplace_back(HaltInstruction{});
    std::get<RewindInstruction>(instructions[rewind_position]).empty_target = Address(end);
    const auto program =
        BuildProgram(pager, 5, 0, {}, {"mutate_index_peer", "BINARY"}, std::move(cursors),
                     {ResultColumn("before"), ResultColumn("mutated"), ResultColumn("after"),
                      ResultColumn("rowid")},
                     std::move(instructions));
    Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration,
                             VmEnvironment{registry, collations});
    const IndexPeerMutationProbe probe{table, index, item.mutation};
    for (const auto& expected : item.rows) {
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(expected.size(), vm.row().size());
      for (std::size_t field = 0; field < expected.size(); ++field) {
        if (expected[field].has_value()) {
          ExpectInteger(vm.row()[field], *expected[field]);
        } else {
          EXPECT_EQ(SqlValueType::Null, vm.row()[field].type());
        }
      }
    }
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    EXPECT_EQ(item.rows.size(), IndexPeerMutationProbe::calls());
    RequireStatus(pager.Rollback());
  }
}

TEST(VmCursorTrip, PropagatesNativeAbortBeforeReusingCachedFieldsOrRowids) {
  for (const bool index_cursor : {false, true}) {
    for (const bool rowid : {false, true}) {
      SCOPED_TRACE(index_cursor);
      SCOPED_TRACE(rowid);
      test::WritePagerFixedVfs vfs{false};
      auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
      ASSERT_NE(nullptr, database);
      Pager& pager = database->pager();
      RequireStatus(pager.BeginRead());
      RequireStatus(pager.BeginWrite());
      auto session = TakeValue(BtreeWriteSession::Open(*database));
      RequireStatus(session.InitializeDatabase());
      auto table = TakeValue(session.CreateTableBtree());
      const auto record = TakeValue(EncodeRecord(std::array{SqlValue::Text("original")}));
      RequireStatus(table.Insert(1, record.view()));
      const std::array columns{IndexColumnOrder{}, IndexColumnOrder{}};
      auto index =
          TakeValue(session.CreateIndexBtree(TakeValue(IndexComparisonInfo::CopyOf(columns))));
      RequireStatus(index.Insert(std::array{SqlValue::Text("first"), SqlValue::Integer(1)}));
      const std::array functions{
          ScalarFunction{"trip_cursors", FunctionArity::Exact(0),
                         FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                         CursorTripProbe::Invoke},
      };
      const FunctionRegistry registry{functions};
      const std::array<const Collation*, 1> collations{&BinaryCollation()};
      auto descriptor = TableDescriptor(
          {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
      descriptor.root_page = RootPageNumber(table.root_page().value());
      if (index_cursor) {
        descriptor.root_page = RootPageNumber(index.root_page().value());
        descriptor.storage = CursorStorageKind::Index;
        descriptor.record_field_count = 2;
        descriptor.fields.front().record_field = rowid ? 1U : 0U;
        descriptor.index_columns = {
            IndexColumnMetadata{.collation = Symbol(1), .order = BytecodeSortOrder::Ascending},
            IndexColumnMetadata{.collation = Symbol(1), .order = BytecodeSortOrder::Ascending},
        };
        descriptor.index_key_field_count = 2;
      }
      std::vector<Instruction> instructions{
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
      };
      const auto emit_read = [&](RegisterId output) {
        if (rowid && !index_cursor) {
          instructions.emplace_back(ReadRowIdInstruction{.cursor = Cursor(0), .output = output});
        } else {
          instructions.emplace_back(
              ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = output});
        }
      };
      emit_read(Reg(0));
      instructions.emplace_back(CallScalarInstruction{.function = Symbol(0),
                                                      .collation = Symbol(1),
                                                      .first_argument = Reg(0),
                                                      .argument_count = 0,
                                                      .output = Reg(1)});
      emit_read(Reg(2));
      instructions.emplace_back(ResultRowInstruction{.first = Reg(0), .count = 3});
      instructions.emplace_back(NextInstruction{.cursor = Cursor(0), .next_target = Address(2)});
      instructions.emplace_back(HaltInstruction{});
      const auto program =
          BuildProgram(pager, 3, 0, {}, {"trip_cursors", "BINARY"}, {std::move(descriptor)},
                       {ResultColumn("before"), ResultColumn("tripped"), ResultColumn("after")},
                       std::move(instructions));
      Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration,
                               VmEnvironment{registry, collations});
      const CursorTripProbe probe{*database};

      const auto fault = vm.Step();

      ASSERT_FALSE(fault.has_value());
      EXPECT_EQ(ErrorCode::Aborted, fault.error().code());
      EXPECT_EQ(kSqliteAbortRollback, fault.error().sqlite_code());
      EXPECT_TRUE(vm.row().empty());
      EXPECT_EQ(0U, pager.cache_pin_count());
      RequireStatus(pager.Rollback());
    }
  }
}

TEST(VmColumn, RetiresSharedBytesWhenAPeerRestoresTheSamePhysicalRow) {
  constexpr std::size_t kBytes = 5'001U;
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  auto session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  auto table = TakeValue(session.CreateTableBtree());
  ByteBuffer before{ByteCount{kBytes}};
  ByteBuffer after{ByteCount{kBytes}};
  std::ranges::fill(before.mutable_view(), std::byte{0x11});
  std::ranges::fill(after.mutable_view(), std::byte{0x22});
  const auto original = TakeValue(EncodeRecord(std::array{SqlValue::Blob(before.Clone())}));
  const auto replacement = TakeValue(EncodeRecord(std::array{SqlValue::Blob(after.Clone())}));
  RequireStatus(table.Insert(1, original.view()));
  const std::array functions{
      ScalarFunction{"mutate_peer", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, TablePeerMutationProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  auto descriptor = TableDescriptor(
      {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0}}, 1);
  descriptor.root_page = RootPageNumber(table.root_page().value());
  const auto program = BuildProgram(
      pager, 3, 0, {}, {"mutate_peer", "BINARY"}, {descriptor},
      {ResultColumn("before"), ResultColumn("after")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          CallScalarInstruction{.function = Symbol(0),
                                .collation = Symbol(1),
                                .first_argument = Reg(0),
                                .argument_count = 0,
                                .output = Reg(2)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          HaltInstruction{},
          HaltInstruction{},
      });
  Vm vm =
      CreateAttachedVm(program, *database, kCatalogGeneration, VmEnvironment{registry, collations});
  const TablePeerMutationProbe probe{table, replacement.view()};
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  const auto row = vm.row();
  ASSERT_EQ(2U, row.size());
  ASSERT_TRUE(row[0].blob_value().has_value());
  ASSERT_TRUE(row[1].blob_value().has_value());
  EXPECT_TRUE(std::ranges::equal(before.view(), *row[0].blob_value()));
  EXPECT_TRUE(std::ranges::equal(after.view(), *row[1].blob_value()));
  EXPECT_NE(row[0].blob_value()->data(), row[1].blob_value()->data());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager.Rollback());
}

TEST(VmTablePeer, RestoresSavedWriterBeforeCurrentUpdate) { ExpectPeerSavedCurrentMutation(false); }

TEST(VmTablePeer, RestoresSavedWriterBeforeCurrentDelete) { ExpectPeerSavedCurrentMutation(true); }

TEST(VmTablePeer, InvalidatesDecodedFieldsAfterARealCallbackReplacesTheCurrentRow) {
  test::WritePagerFixedVfs vfs{false};
  auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  ASSERT_NE(nullptr, database);
  Pager& pager = database->pager();
  RequireStatus(pager.BeginRead());
  RequireStatus(pager.BeginWrite());
  BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
  RequireStatus(session.InitializeDatabase());
  TableBtreeWriter table = TakeValue(session.CreateTableBtree());
  const ByteBuffer original =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(10), SqlValue::Integer(20)}));
  const ByteBuffer replacement =
      TakeValue(EncodeRecord(std::array{SqlValue::Integer(100), SqlValue::Integer(200)}));
  RequireStatus(table.Insert(1, original.view()));
  const std::array functions{
      ScalarFunction{"mutate_peer", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, TablePeerMutationProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  const BytecodeProgram program = BuildProgram(
      pager, 3, 0, {}, {"mutate_peer", "BINARY"},
      {TableDescriptor(
          {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0},
           CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1}},
          2)},
      {ResultColumn("before"), ResultColumn("after")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          CallScalarInstruction{.function = Symbol(0),
                                .collation = Symbol(1),
                                .first_argument = Reg(0),
                                .argument_count = 0,
                                .output = Reg(2)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          HaltInstruction{},
          HaltInstruction{},
      });
  Vm vm =
      CreateAttachedVm(program, *database, kCatalogGeneration, VmEnvironment{registry, collations});
  const TablePeerMutationProbe probe{table, replacement.view()};
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  ExpectInteger(vm.row()[0], 10);
  ExpectInteger(vm.row()[1], 200);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(pager.Rollback());
}

TEST(VmTablePeer, PublishesDeletedOriginalNullsThenResumesAtTheSuccessor) {
  const std::array<Instruction, 3> moved_reads{
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(2), .output = Reg(2)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(3)},
  };
  for (std::size_t first = 0; first < moved_reads.size(); ++first) {
    SCOPED_TRACE(first);
    test::WritePagerFixedVfs vfs{false};
    auto database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
    ASSERT_NE(nullptr, database);
    Pager& pager = database->pager();
    RequireStatus(pager.BeginRead());
    RequireStatus(pager.BeginWrite());
    BtreeWriteSession session = TakeValue(BtreeWriteSession::Open(*database));
    RequireStatus(session.InitializeDatabase());
    TableBtreeWriter table = TakeValue(session.CreateTableBtree());
    const ByteBuffer original =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(10), SqlValue::Integer(20)}));
    const ByteBuffer successor =
        TakeValue(EncodeRecord(std::array{SqlValue::Integer(30), SqlValue::Integer(40)}));
    RequireStatus(table.Insert(1, original.view()));
    RequireStatus(table.Insert(3, successor.view()));
    const std::array functions{
        ScalarFunction{"mutate_peer", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, TablePeerMutationProbe::Invoke},
    };
    const FunctionRegistry registry{functions};
    const std::array<const Collation*, 1> collations{&BinaryCollation()};
    const BytecodeProgram program = BuildProgram(
        pager, 5, 0, {}, {"mutate_peer", "BINARY"},
        {TableDescriptor(
            {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0},
             CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1},
             CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0}},
            2)},
        {ResultColumn("before"), ResultColumn("after"), ResultColumn("mapped_rowid"),
         ResultColumn("direct_rowid")},
        {
            OpenReadCursorInstruction{.cursor = Cursor(0)},
            RewindInstruction{.cursor = Cursor(0), .empty_target = Address(16)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
            CallScalarInstruction{.function = Symbol(0),
                                  .collation = Symbol(1),
                                  .first_argument = Reg(0),
                                  .argument_count = 0,
                                  .output = Reg(4)},
            moved_reads[first],
            moved_reads[(first + 1U) % moved_reads.size()],
            moved_reads[(first + 2U) % moved_reads.size()],
            ResultRowInstruction{.first = Reg(0), .count = 4},
            NextInstruction{.cursor = Cursor(0), .next_target = Address(10)},
            HaltInstruction{},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(1)},
            ReadFieldInstruction{.cursor = Cursor(0), .field = Field(2), .output = Reg(2)},
            ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(3)},
            ResultRowInstruction{.first = Reg(0), .count = 4},
            HaltInstruction{},
            HaltInstruction{},
        });
    Vm vm = CreateAttachedVm(program, *database, kCatalogGeneration,
                             VmEnvironment{registry, collations});
    const TablePeerMutationProbe probe{table, {}, true};
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(4U, vm.row().size());
    ExpectInteger(vm.row()[0], 10);
    EXPECT_EQ(SqlValueType::Null, vm.row()[1].type());
    EXPECT_EQ(SqlValueType::Null, vm.row()[2].type());
    EXPECT_EQ(SqlValueType::Null, vm.row()[3].type());
    RequireStatus(table.Insert(2, original.view()));
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(4U, vm.row().size());
    ExpectInteger(vm.row()[0], 30);
    ExpectInteger(vm.row()[1], 40);
    ExpectInteger(vm.row()[2], 3);
    ExpectInteger(vm.row()[3], 3);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
    RequireStatus(pager.Rollback());
  }
}

TEST_F(VmTest, RejectsBindingMutationFromActiveCallback) {
  const std::array functions{
      ScalarFunction{"mutate_bindings", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, BindingMutationProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  const BytecodeProgram program =
      BuildProgram(*pager_, 2, 1, {}, {"mutate_bindings", "BINARY"}, {},
                   {ResultColumn("binding"), ResultColumn("blocked")},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       CallScalarInstruction{.function = Symbol(0),
                                             .collation = Symbol(1),
                                             .first_argument = Reg(0),
                                             .argument_count = 0,
                                             .output = Reg(1)},
                       ResultRowInstruction{.first = Reg(0), .count = 2},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration,
                           VmEnvironment{registry, collations});
  const std::string original(256, 'b');
  RequireStatus(vm.Bind(Parameter(0), SqlValue::Text(original)));
  const BindingMutationProbe probe{vm};
  ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  ExpectText(vm.row()[0], original);
  ExpectInteger(vm.row()[1], 1);
  ASSERT_TRUE(vm.bindings()[0].text_value().has_value());
  EXPECT_EQ(original, vm.bindings()[0].text_value()->bytes());
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
}

TEST_F(VmTest, RejectsLifecycleMutationFromActiveCallbacks) {
  const std::array functions{
      ScalarFunction{"mutate_vm", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, BindingMutationProbe::Invoke},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  std::vector<SqlValue> constants;
  constants.push_back(SqlValue::Integer(42));
  const BytecodeProgram program =
      BuildProgram(*pager_, 2, 0, std::move(constants), {"mutate_vm", "BINARY"}, {},
                   {ResultColumn("value"), ResultColumn("blocked")},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       CallScalarInstruction{.function = Symbol(0),
                                             .collation = Symbol(1),
                                             .first_argument = Reg(0),
                                             .argument_count = 0,
                                             .output = Reg(1)},
                       ResultRowInstruction{.first = Reg(0), .count = 2},
                       HaltInstruction{},
                   });
  for (const auto operation :
       {BindingMutationProbe::Operation::Reset, BindingMutationProbe::Operation::Detach,
        BindingMutationProbe::Operation::Step}) {
    Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration,
                             VmEnvironment{registry, collations});
    const BindingMutationProbe probe{vm, operation};
    ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
    ASSERT_EQ(2U, vm.row().size());
    ExpectInteger(vm.row()[0], 42);
    ExpectInteger(vm.row()[1], 1);
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }
}

TEST_F(VmTest, CleansUpCursorsBeforeRethrowingForeignExceptions) {
  const std::array<ScalarFunction, 1> functions{
      ScalarFunction{"throwing", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ThrowingFunction},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 0, {}, {"throwing", "BINARY"},
                   {
                       TableDescriptor({}),
                   },
                   {},
                   {
                       OpenReadCursorInstruction{.cursor = Cursor(0)},
                       RewindInstruction{.cursor = Cursor(0), .empty_target = Address(5)},
                       CallScalarInstruction{
                           .function = Symbol(0),
                           .collation = Symbol(1),
                           .first_argument = Reg(0),
                           .argument_count = 0,
                           .output = Reg(0),
                       },
                       CloseCursorInstruction{.cursor = Cursor(0)},
                       HaltInstruction{},
                       CloseCursorInstruction{.cursor = Cursor(0)},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration,
                           VmEnvironment{registry, collations});

  EXPECT_THROW(
      {
        const auto result = vm.Step();
        EXPECT_FALSE(result.has_value());
      },
      std::runtime_error);
  EXPECT_EQ(vm.state(), VmState::Error);
  RequireStatus(pager_->EndRead());
}

TEST_F(VmTest, TryStepFastCapturesForeignExceptionsWithoutTerminating) {
  const std::array<ScalarFunction, 1> functions{
      ScalarFunction{"throwing", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ThrowingFunction},
  };
  const FunctionRegistry registry{functions};
  const std::array<const Collation*, 1> collations{&BinaryCollation()};
  const BytecodeProgram program =
      BuildProgram(*pager_, 1, 0, {}, {"throwing", "BINARY"},
                   {
                       TableDescriptor({}),
                   },
                   {},
                   {
                       OpenReadCursorInstruction{.cursor = Cursor(0)},
                       RewindInstruction{.cursor = Cursor(0), .empty_target = Address(5)},
                       CallScalarInstruction{
                           .function = Symbol(0),
                           .collation = Symbol(1),
                           .first_argument = Reg(0),
                           .argument_count = 0,
                           .output = Reg(0),
                       },
                       CloseCursorInstruction{.cursor = Cursor(0)},
                       HaltInstruction{},
                       CloseCursorInstruction{.cursor = Cursor(0)},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration,
                           VmEnvironment{registry, collations});

  VmStep step = VmStep::Done;
  EXPECT_FALSE(vm.TryStepFast(step));
  EXPECT_EQ(vm.state(), VmState::Error);
  ASSERT_TRUE(vm.has_pending_fast_error());
  const auto err = vm.TakePendingFastError();
  EXPECT_EQ(err.code(), ErrorCode::Generic);
  EXPECT_NE(err.message().find("expected scalar callback failure"), std::string_view::npos);

  // Also verify non-std::exception throws are caught cleanly as ErrorCode::Internal.
  const auto throw_int_fn = [](const ScalarFunctionContext&,
                               std::span<const SqlValue>) -> Result<SqlValue> { throw 42; };
  const std::array<ScalarFunction, 1> int_functions{
      ScalarFunction{"throwing", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, throw_int_fn},
  };
  const FunctionRegistry int_registry{int_functions};
  Vm int_vm = CreateAttachedVm(program, *database_, kCatalogGeneration,
                               VmEnvironment{int_registry, collations});
  EXPECT_FALSE(int_vm.TryStepFast(step));
  EXPECT_EQ(int_vm.state(), VmState::Error);
  ASSERT_TRUE(int_vm.has_pending_fast_error());
  EXPECT_EQ(int_vm.TakePendingFastError().code(), ErrorCode::Internal);
  RequireStatus(pager_->EndRead());
}

TEST_F(VmTest, RejectsStaleTransactionWriterContextWithoutTerminating) {
  test::WritePagerFixedVfs vfs{false};
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  TransactionWriter* const stale_writer = statement.writer();
  ASSERT_NE(stale_writer, nullptr);
  RequireStatus(stale_writer->InitializeDatabase());
  RequireStatus(statement.Succeed());

  // Constructing VmExecutionContext from a stale TransactionWriter must NOT terminate;
  // attaching it to a VM must cleanly return ErrorCode::Misuse.
  const VmExecutionContext stale_context{*stale_writer, std::nullopt};
  const BytecodeProgram program = BuildProgram(*pager_, 1, 0, {}, {}, {}, {}, {HaltInstruction{}});
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const Status attached = vm.AttachExecutionContext(stale_context);
  ASSERT_FALSE(attached.has_value());
  EXPECT_EQ(attached.error().code(), ErrorCode::Misuse);
}

TEST_F(VmTest, EnforcesValueLimitsAtCreationBindingAndExecution) {
  std::vector<SqlValue> constant;
  constant.push_back(SqlValue::Text("abcd"));
  const BytecodeProgram constant_program =
      BuildProgram(*pager_, 1, 0, std::move(constant), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  const auto oversized_constant =
      Vm::Create(constant_program, VmEnvironment::Core(), VmLimits{.maximum_value_bytes = 3});
  ASSERT_FALSE(oversized_constant.has_value());
  EXPECT_EQ(oversized_constant.error().code(), ErrorCode::TooLarge);

  const BytecodeProgram parameter_program =
      BuildProgram(*pager_, 1, 1, {}, {}, {}, {ResultColumn()},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  Vm parameter_vm = CreateCoreVm(parameter_program, VmLimits{.maximum_value_bytes = 3});
  const SqlValue oversized_binding = SqlValue::Text("abcd");
  const Status bound = parameter_vm.Bind(Parameter(0), oversized_binding);
  ASSERT_FALSE(bound.has_value());
  EXPECT_EQ(bound.error().code(), ErrorCode::TooLarge);

  std::vector<SqlValue> concat_constants;
  concat_constants.push_back(SqlValue::Text("ab"));
  concat_constants.push_back(SqlValue::Text("cd"));
  const BytecodeProgram concat_program =
      BuildProgram(*pager_, 3, 0, std::move(concat_constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       BinaryInstruction{
                           .operation = BinaryOperation::Concatenate,
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = Reg(2),
                       },
                       ResultRowInstruction{.first = Reg(2), .count = 1},
                       HaltInstruction{},
                   });
  Vm concat_vm = CreateCoreVm(concat_program, VmLimits{.maximum_value_bytes = 3});
  const auto concatenated = concat_vm.Step();
  ASSERT_FALSE(concatenated.has_value());
  EXPECT_EQ(concatenated.error().code(), ErrorCode::TooLarge);
  EXPECT_EQ(concat_vm.state(), VmState::Error);
}

TEST_F(VmTest, UsesSharedDatabaseFormatNormalization) {
  std::vector<std::byte> bytes = ReadBytes(FixturePath());
  Write32(bytes, 44, 0);
  Write32(bytes, 56, 0);
  const TemporaryDatabase database(bytes);
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, database.path().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());

  const BytecodeProgram program = BuildProgram(*pager, 0, 0, {}, {},
                                               {
                                                   TableDescriptor({}),
                                               },
                                               {},
                                               {
                                                   OpenReadCursorInstruction{.cursor = Cursor(0)},
                                                   CloseCursorInstruction{.cursor = Cursor(0)},
                                                   HaltInstruction{},
                                               });
  Vm vm = CreateAttachedVm(program, *pager_database, kCatalogGeneration);
  EXPECT_EQ(TakeValue(vm.Step()), VmStep::Done);
  RequireStatus(pager->EndRead());
}

TEST_F(VmTest, MovedFromMachinesRejectOperations) {
  const BytecodeProgram program = BuildProgram(*pager_, 0, 0, {}, {}, {}, {}, {HaltInstruction{}});
  Vm source = CreateCoreVm(program);
  Vm destination = std::move(source);

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(source.state(), VmState::Invalid);
  const auto stepped = source.Step();
  ASSERT_FALSE(stepped.has_value());
  EXPECT_EQ(stepped.error().code(), ErrorCode::Misuse);
  const Status reset = source.Reset();
  ASSERT_FALSE(reset.has_value());
  EXPECT_EQ(reset.error().code(), ErrorCode::Misuse);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  EXPECT_EQ(TakeValue(destination.Step()), VmStep::Done);
}

TEST_F(VmTest, IndexEqualPeekAndDeferredMaterialization) {
  // 1) Direct B-tree cursor check: TryPeekEqualLocalFast leaves the cursor unpositioned (zero-pin).
  {
    const ReadCursorDescriptor desc = BinaryIndexDescriptor();
    std::vector<IndexColumnOrder> cols;
    cols.emplace_back(BinaryCollation(), IndexSortDirection::Ascending);
    cols.emplace_back(BinaryCollation(), IndexSortDirection::Ascending);
    IndexBtreeCursor cursor =
        TakeValue(IndexBtreeCursor::Open(*database_, PageNumber(desc.root_page.value()),
                                         TakeValue(IndexComparisonInfo::CopyOf(cols))));
    // Prime the page cache via one normal seek, then clear cursor position.
    const std::array<SqlValue, 1> hit_key{SqlValue::Text("bin-05")};
    ASSERT_TRUE(TakeValue(cursor.Seek(hit_key, BtreeSeekMode::Equal)));
    RequireStatus(cursor.ClearPosition());
    ASSERT_FALSE(cursor.HasPosition());

    BtreeSeekLocalResult hit_res{};
    ASSERT_TRUE(cursor.TryPeekEqualLocalFast(hit_key, hit_res));
    EXPECT_TRUE(hit_res.found);
    EXPECT_TRUE(hit_res.has_local);
    EXPECT_FALSE(hit_res.local_payload.empty());
    EXPECT_FALSE(cursor.HasPosition());

    const std::array<SqlValue, 1> miss_key{SqlValue::Text("zzz-missing")};
    ASSERT_FALSE(TakeValue(cursor.Seek(miss_key, BtreeSeekMode::Equal)));
    RequireStatus(cursor.ClearPosition());
    BtreeSeekLocalResult miss_res{};
    ASSERT_TRUE(cursor.TryPeekEqualLocalFast(miss_key, miss_res));
    EXPECT_FALSE(miss_res.found);
    EXPECT_FALSE(cursor.HasPosition());
  }

  // 2) VM check: Cursor(0) uses the exact lowered 2-write key pattern (Copy + ApplyAffinity) and
  //    SeekIndex(Equal) (peek-eligible), then Cursor(1) executes a non-peek SeekIndex(GE) which
  //    bumps fast_row_epoch_ so ReadField on Cursor(0) exercises ExecFastMaterializeDeferredPeek.
  //    Run >16 passes to exceed the fast-ops compile threshold.
  const BytecodeProgram epoch_bump_program = BuildProgram(
      *pager_, 4, 1, {}, {"BINARY"}, {BinaryIndexDescriptor(), BinaryIndexDescriptor()},
      {ResultColumn("k"), ResultColumn("id")},
      {
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
          CopyInstruction{.input = Reg(0), .output = Reg(1)},
          ApplyAffinityInstruction{
              .input = Reg(1), .affinity = TypeAffinity::Text, .output = Reg(1)},
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          SeekIndexInstruction{
              .cursor = Cursor(0),
              .first_key = Reg(1),
              .key_count = 1,
              .missing_target = Address(16),
              .mode = IndexSeekMode::Equal,
          },
          OpenReadCursorInstruction{.cursor = Cursor(1)},
          SeekIndexInstruction{
              .cursor = Cursor(1),
              .first_key = Reg(1),
              .key_count = 1,
              .missing_target = Address(13),
              .mode = IndexSeekMode::GreaterOrEqual,
          },
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(3)},
          ResultRowInstruction{.first = Reg(2), .count = 2},
          CloseCursorInstruction{.cursor = Cursor(1)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(1)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  {
    Vm vm = CreateCoreVm(epoch_bump_program);
    for (int pass = 0; pass < 24; ++pass) {
      if (pass > 0) {
        RequireStatus(
            vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
      }
      RequireStatus(vm.Bind(Parameter(0), SqlValue::Text("bin-05")));
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ASSERT_EQ(2U, vm.row().size());
      ExpectText(vm.row()[0], "bin-05");
      EXPECT_TRUE(vm.row()[1].integer_value().has_value());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
    }
    RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
    RequireStatus(vm.Bind(Parameter(0), SqlValue::Text("zzz-missing")));
    EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  }

  // 3) Slow-interpreter resume after a peeked SeekIndex(Equal): warm up past the 16-step fast-ops
  //    threshold with interval=0, then enable the progress handler (interval=1) after Row 1 so
  //    Step 2 enters the slow interpreter and exercises vm_step.cpp deferred-peek materialization.
  const BytecodeProgram resume_program = BuildProgram(
      *pager_, 4, 1, {}, {"BINARY"}, {BinaryIndexDescriptor()}, {ResultColumn("v")},
      {
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
          CopyInstruction{.input = Reg(0), .output = Reg(1)},
          ApplyAffinityInstruction{
              .input = Reg(1), .affinity = TypeAffinity::Text, .output = Reg(1)},
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          SeekIndexInstruction{
              .cursor = Cursor(0),
              .first_key = Reg(1),
              .key_count = 1,
              .missing_target = Address(11),
              .mode = IndexSeekMode::Equal,
          },
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
          ResultRowInstruction{.first = Reg(2), .count = 1},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(3)},
          ResultRowInstruction{.first = Reg(3), .count = 1},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  {
    std::uint64_t progress_calls = 0;
    VmProgressHandler handler{
        .callback = [](void* ctx) noexcept -> int {
          ++(*static_cast<std::uint64_t*>(ctx));
          return 0;
        },
        .user_data = &progress_calls,
        .interval = 0U,
    };
    Vm vm = TakeValue(Vm::Create(resume_program, VmEnvironment::Core()));
    for (int pass = 0; pass < 20; ++pass) {
      handler.interval = 0U;
      VmExecutionContext ctx{*database_, kCatalogGeneration};
      ctx.WithProgressHandler(&handler);
      RequireStatus(vm.AttachExecutionContext(ctx));
      RequireStatus(vm.Bind(Parameter(0), SqlValue::Text("bin-05")));
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectText(OnlyRowValue(vm), "bin-05");
      if (pass == 19) {
        handler.interval = 1U;
      }
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      EXPECT_TRUE(OnlyRowValue(vm).integer_value().has_value());
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
    }
    EXPECT_GT(progress_calls, 0U);
  }

  // 4) Adversarial verifier-legal loop where a non-branching ReadField(Cursor(0)) appears in the
  //    same basic block between writing the SeekIndex key register and SeekIndex(Cursor(0)):
  //    peek eligibility MUST be rejected so iteration 2 reads the previous row ("bin-05"), never
  //    the newly overwritten key ("bin-06").
  std::vector<SqlValue> adv_consts;
  adv_consts.push_back(SqlValue::Text("bin-05"));
  adv_consts.push_back(SqlValue::Text("bin-06"));
  adv_consts.push_back(SqlValue::Integer(0));
  adv_consts.push_back(SqlValue::Integer(1));
  adv_consts.push_back(SqlValue::Integer(2));
  const BytecodeProgram adv_program = BuildProgram(
      *pager_, 7, 0, std::move(adv_consts), {"BINARY"},
      {BinaryIndexDescriptor(), BinaryIndexDescriptor()}, {ResultColumn("k")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          OpenReadCursorInstruction{.cursor = Cursor(1)},
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          LoadConstantInstruction{.constant = Constant(2), .output = Reg(5)},
          NullRowInstruction{.cursor = Cursor(0), .enabled = true},
          CopyInstruction{.input = Reg(0), .output = Reg(1)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
          SeekIndexInstruction{
              .cursor = Cursor(0),
              .first_key = Reg(1),
              .key_count = 1,
              .missing_target = Address(20),
              .mode = IndexSeekMode::Equal,
          },
          SeekIndexInstruction{
              .cursor = Cursor(1),
              .first_key = Reg(1),
              .key_count = 1,
              .missing_target = Address(17),
              .mode = IndexSeekMode::GreaterOrEqual,
          },
          NullRowInstruction{.cursor = Cursor(1), .enabled = false},
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
          LoadConstantInstruction{.constant = Constant(3), .output = Reg(3)},
          BinaryInstruction{
              .operation = BinaryOperation::Add,
              .left = Reg(5),
              .right = Reg(3),
              .output = Reg(5),
          },
          LoadConstantInstruction{.constant = Constant(4), .output = Reg(4)},
          CompareInstruction{
              .comparison = SqlComparison::Less,
              .affinity = TypeAffinity::None,
              .collation = Symbol(0),
              .left = Reg(5),
              .right = Reg(4),
              .output = Reg(6),
          },
          JumpIfInstruction{
              .condition = JumpCondition::IfTrue,
              .input = Reg(6),
              .target = Address(5),
          },
          ResultRowInstruction{.first = Reg(2), .count = 1},
          CloseCursorInstruction{.cursor = Cursor(1)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(1)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
  {
    Vm vm = CreateCoreVm(adv_program);
    for (int pass = 0; pass < 20; ++pass) {
      if (pass > 0) {
        RequireStatus(
            vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
      }
      ASSERT_EQ(VmStep::Row, TakeValue(vm.Step()));
      ExpectText(OnlyRowValue(vm), "bin-05");
      EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
      RequireStatus(vm.Reset());
    }
  }
}

TEST(Vm, ExecutesSnapshotFreeProgramsAndPublishesBindingsWithoutAReadTransaction) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program =
      BuildProgram(*pager, 1, 1, {}, {}, {}, {ResultColumn()},
                   {
                       LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
                       ResultRowInstruction{.first = Reg(0), .count = 1},
                       HaltInstruction{},
                   });
  ASSERT_FALSE(program.requires_database_snapshot());
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  const SqlValue value = SqlValue::Integer(41);
  RequireStatus(vm.Bind(Parameter(0), value));
  ASSERT_EQ(1U, vm.bindings().size());
  ExpectInteger(vm.bindings().front(), 41);
  RequireStatus(pager->EndRead());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration}));

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(OnlyRowValue(vm), 41);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));
  RequireStatus(vm.Reset());
  ASSERT_EQ(1U, vm.bindings().size());
  ExpectInteger(vm.bindings().front(), 41);
}

TEST(Vm, RejectsSnapshotRequiredProgramsWithoutAReadTransaction) {
  NativeVfs vfs;
  std::unique_ptr<BtreeDatabase> pager_database =
      TakeValue(BtreeDatabase::Open(vfs, FixturePath().string()));
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  RequireStatus(pager->BeginRead());
  ProgramInput input;
  input.schema_version = CurrentSchema(*pager);
  input.requires_database_snapshot = true;
  input.instructions.emplace_back(HaltInstruction{});
  const BytecodeProgram program = TakeProgramValue(BytecodeProgram::Create(input));
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(pager->EndRead());

  const Status attached =
      vm.AttachExecutionContext(VmExecutionContext{*pager_database, kCatalogGeneration});
  ASSERT_FALSE(attached.has_value());
  EXPECT_EQ(ErrorCode::Misuse, attached.error().code());
  EXPECT_EQ(VmState::Ready, vm.state());
}

TEST(Vm, RejectsTemporaryStorageFactoryForDifferentPager) {
  NativeVfs first_vfs;
  NativeVfs second_vfs;
  std::unique_ptr<BtreeDatabase> first_database =
      TakeValue(BtreeDatabase::Open(first_vfs, FixturePath().string()));
  Pager* first = first_database == nullptr ? nullptr : &first_database->pager();
  std::unique_ptr<BtreeDatabase> second_database =
      TakeValue(BtreeDatabase::Open(second_vfs, FixturePath().string()));
  Pager* second = second_database == nullptr ? nullptr : &second_database->pager();
  const TemporaryStorageFactory second_factory =
      TakeValue(TemporaryStorageFactory::Create(second_vfs, *second));
  const BytecodeProgram program = BuildProgram(*first, 0, 0, {}, {}, {}, {}, {HaltInstruction{}});
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));

  const Status attached = vm.AttachExecutionContext(
      VmExecutionContext{*first_database, kCatalogGeneration, second_factory});
  ASSERT_FALSE(attached.has_value());
  EXPECT_EQ(ErrorCode::Misuse, attached.error().code());
  EXPECT_FALSE(vm.has_execution_context());
}

TEST_F(VmTest, ExecutesAggregateLifecycleAndResetReuse) {
  const BytecodeProgram program = BuildAggregateSumProgram(*pager_);
  Vm vm = CreateAttachedVm(program, *database_, kCatalogGeneration);

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  ExpectInteger(vm.row()[0],
                static_cast<std::int64_t>(BytecodeAggregateStepEffect::NoRepresentativePreference));
  ExpectInteger(vm.row()[1], 5);

  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ASSERT_EQ(2U, vm.row().size());
  ExpectInteger(vm.row()[0],
                static_cast<std::int64_t>(BytecodeAggregateStepEffect::NoRepresentativePreference));
  ExpectInteger(vm.row()[1], 4);
  EXPECT_EQ(VmStep::Done, TakeValue(vm.Step()));

  RequireStatus(vm.Reset());
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*database_, kCatalogGeneration}));
  EXPECT_EQ(VmStep::Row, TakeValue(vm.Step()));
  ExpectInteger(vm.row()[1], 5);
}
}  // namespace
}  // namespace modern_sqlite
