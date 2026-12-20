#include "tests/unit/vm/vm_test_support.hpp"

namespace modern_sqlite::vm_test_support {

void RequireStatus(Status status) {
  if (!status.has_value()) {
    throw std::runtime_error(status.error().ToString());
  }
}

[[nodiscard]] std::filesystem::path FixturePath() {
  return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "fixtures" /
         "btree_read" / "sqlite-3.54.0-btree-read.db";
}

[[nodiscard]] std::vector<std::byte> ReadBytes(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    throw std::runtime_error("unable to open VM test fixture");
  }
  const std::vector<char> characters{std::istreambuf_iterator<char>{stream},
                                     std::istreambuf_iterator<char>{}};
  std::vector<std::byte> bytes(characters.size());
  if (!characters.empty()) {
    std::memcpy(bytes.data(), characters.data(), characters.size());
  }
  return bytes;
}

void Write32(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{bytes.data() + offset, sizeof(std::uint32_t)},
      value);
}

[[nodiscard]] std::uint32_t Read32(const std::vector<std::byte>& bytes, std::size_t offset) {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + offset, sizeof(std::uint32_t)});
}

[[nodiscard]] ResultColumnMetadata ResultColumn(std::string name, TypeAffinity affinity) {
  return ResultColumnMetadata{
      .name = std::move(name),
      .declared_type = std::nullopt,
      .affinity = affinity,
  };
}

[[nodiscard]] SchemaVersionRequirement CurrentSchema(const Pager& pager, std::uint64_t generation) {
  const DatabaseHeader* header = pager.header();
  return SchemaVersionRequirement{
      .schema_cookie = header == nullptr ? 0U : header->schema_cookie(),
      .generation = generation,
  };
}

// The adjacent counts mirror ProgramInput and remain explicit at each test call site.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
[[nodiscard]] BytecodeProgram BuildProgram(
    const Pager& pager, std::uint32_t register_count, std::uint32_t parameter_count,
    std::vector<SqlValue> constants, std::vector<std::string> symbols,
    std::vector<ReadCursorDescriptor> cursors, std::vector<ResultColumnMetadata> result_columns,
    std::vector<Instruction> instructions, std::optional<SchemaVersionRequirement> schema,
    bool requires_database_snapshot) {
  ProgramInput input;
  input.schema_version = schema.value_or(CurrentSchema(pager));
  input.register_count = register_count;
  input.parameter_count = parameter_count;
  input.requires_database_snapshot = requires_database_snapshot;
  input.constants = std::move(constants);
  input.symbols = std::move(symbols);
  input.cursors = std::move(cursors);
  input.result_columns = std::move(result_columns);
  input.instructions = std::move(instructions);
  return TakeProgramValue(BytecodeProgram::Create(input));
}
// NOLINTEND(bugprone-easily-swappable-parameters)

[[nodiscard]] const SqlValue& OnlyRowValue(const Vm& vm) {
  const std::span<const SqlValue> row = vm.row();
  if (row.size() != 1U) {
    throw std::runtime_error("expected exactly one VM result value");
  }
  return row.front();
}

[[nodiscard]] Vm CreateAttachedVm(const BytecodeProgram& program, BtreeDatabase& database,
                                  std::uint64_t catalog_generation, VmEnvironment environment,
                                  VmLimits limits) {
  Vm vm = TakeValue(Vm::Create(program, environment, limits));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{database, catalog_generation}));
  return vm;
}

[[nodiscard]] OrderingRecordDescriptor SorterDescriptor(SymbolId collation,
                                                        BytecodeSortOrder order) {
  return OrderingRecordDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              OrderingColumnMetadata{
                  .collation = collation,
                  .order = order,
                  .null_placement = order == BytecodeSortOrder::Descending
                                        ? BytecodeNullPlacement::Last
                                        : BytecodeNullPlacement::First,
              },
          },
  };
}

[[nodiscard]] AggregateDescriptor AggregateDescriptorFor(SymbolId function, SymbolId collation,
                                                         std::uint32_t argument_count) {
  return AggregateDescriptor{
      .function = function,
      .collation = collation,
      .argument_count = argument_count,
  };
}

[[nodiscard]] BytecodeProgram BuildAggregateSumProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.symbols = {"sum", "BINARY"};
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(4));
  input.aggregates.push_back(AggregateDescriptorFor(Symbol(0), Symbol(1), 1));
  input.result_columns = {
      ResultColumnMetadata{
          .name = "effect",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
      ResultColumnMetadata{
          .name = "sum",
          .declared_type = std::nullopt,
          .affinity = TypeAffinity::None,
      },
  };
  input.instructions = {
      OpenAggregateInstruction{.aggregate = AggregateId(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = Reg(1),
      },
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = Reg(1),
      },
      FinalizeAggregateInstruction{.aggregate = AggregateId(0), .output = Reg(2)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      ResetAggregateInstruction{.aggregate = AggregateId(0)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = std::nullopt,
      },
      FinalizeAggregateInstruction{.aggregate = AggregateId(0), .output = Reg(2)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      CloseAggregateInstruction{.aggregate = AggregateId(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildAggregateMinEffectProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.symbols = {"min", "BINARY"};
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(5));
  input.constants.push_back(SqlValue::Integer(1));
  input.aggregates.push_back(AggregateDescriptorFor(Symbol(0), Symbol(1), 1));
  input.result_columns = {
      ResultColumnMetadata{
          .name = "value",
          .declared_type = std::nullopt,
          .affinity = TypeAffinity::None,
      },
  };
  input.instructions = {
      OpenAggregateInstruction{.aggregate = AggregateId(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = Reg(1),
      },
      ResultRowInstruction{.first = Reg(1), .count = 1},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = Reg(1),
      },
      ResultRowInstruction{.first = Reg(1), .count = 1},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
          .effect_output = Reg(1),
      },
      ResultRowInstruction{.first = Reg(1), .count = 1},
      FinalizeAggregateInstruction{.aggregate = AggregateId(0), .output = Reg(2)},
      ResultRowInstruction{.first = Reg(2), .count = 1},
      CloseAggregateInstruction{.aggregate = AggregateId(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildAggregateConcatErrorProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 2;
  input.symbols = {"group_concat", "BINARY"};
  input.constants.push_back(SqlValue::Text("abc"));
  input.constants.push_back(SqlValue::Text("def"));
  input.aggregates.push_back(AggregateDescriptorFor(Symbol(0), Symbol(1), 1));
  input.result_columns = {
      ResultColumnMetadata{
          .name = "stepped",
          .declared_type = "TEXT",
          .affinity = TypeAffinity::Text,
      },
  };
  input.instructions = {
      OpenAggregateInstruction{.aggregate = AggregateId(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
      },
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = AggregateId(0),
          .first_argument = Reg(0),
      },
      ResultRowInstruction{.first = Reg(0), .count = 1},
      FinalizeAggregateInstruction{.aggregate = AggregateId(0), .output = Reg(1)},
      CloseAggregateInstruction{.aggregate = AggregateId(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildSorterProgram(const Pager& pager, BytecodeSortOrder order) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Text("three"));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Text("one"));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Text("two"));
  input.sorters.push_back(SorterDescriptor(Symbol(0), order));
  input.result_columns = {
      ResultColumnMetadata{
          .name = "key",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
      ResultColumnMetadata{
          .name = "payload",
          .declared_type = "TEXT",
          .affinity = TypeAffinity::Text,
      },
  };
  input.instructions = {
      OpenSorterInstruction{.sorter = SorterId(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      InsertSorterInstruction{.sorter = SorterId(0), .first_value = Reg(0), .value_count = 2},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(1)},
      InsertSorterInstruction{.sorter = SorterId(0), .first_value = Reg(0), .value_count = 2},
      LoadConstantInstruction{.constant = Constant(4), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(5), .output = Reg(1)},
      InsertSorterInstruction{.sorter = SorterId(0), .first_value = Reg(0), .value_count = 2},
      RewindSorterInstruction{.sorter = SorterId(0), .empty_target = Address(15)},
      ReadSorterFieldInstruction{.sorter = SorterId(0), .field = 0, .output = Reg(0)},
      ReadSorterFieldInstruction{.sorter = SorterId(0), .field = 1, .output = Reg(1)},
      ResultRowInstruction{.first = Reg(0), .count = 2},
      NextSorterInstruction{.sorter = SorterId(0), .next_target = Address(11)},
      ResetSorterInstruction{.sorter = SorterId(0)},
      CloseSorterInstruction{.sorter = SorterId(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildTopNProgram(const Pager& pager, std::int64_t bound) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(bound));
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(30));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(10));
  input.constants.push_back(SqlValue::Integer(4));
  input.constants.push_back(SqlValue::Integer(40));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Integer(20));
  input.top_ns.push_back(SorterDescriptor());
  input.result_columns = {
      ResultColumnMetadata{
          .name = "key",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
      ResultColumnMetadata{
          .name = "payload",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
  };
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenTopNInstruction{.top_n = TopNId(0), .bound = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      CheckTopNInstruction{
          .top_n = TopNId(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(6),
      },
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
      InsertTopNInstruction{.top_n = TopNId(0), .first_value = Reg(1), .value_count = 2},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(1)},
      CheckTopNInstruction{
          .top_n = TopNId(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(10),
      },
      LoadConstantInstruction{.constant = Constant(4), .output = Reg(2)},
      InsertTopNInstruction{.top_n = TopNId(0), .first_value = Reg(1), .value_count = 2},
      LoadConstantInstruction{.constant = Constant(5), .output = Reg(1)},
      CheckTopNInstruction{
          .top_n = TopNId(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(14),
      },
      LoadConstantInstruction{.constant = Constant(6), .output = Reg(2)},
      InsertTopNInstruction{.top_n = TopNId(0), .first_value = Reg(1), .value_count = 2},
      LoadConstantInstruction{.constant = Constant(7), .output = Reg(1)},
      CheckTopNInstruction{
          .top_n = TopNId(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(18),
      },
      LoadConstantInstruction{.constant = Constant(8), .output = Reg(2)},
      InsertTopNInstruction{.top_n = TopNId(0), .first_value = Reg(1), .value_count = 2},
      RewindTopNInstruction{.top_n = TopNId(0), .empty_target = Address(23)},
      ReadTopNFieldInstruction{.top_n = TopNId(0), .field = 0, .output = Reg(1)},
      ReadTopNFieldInstruction{.top_n = TopNId(0), .field = 1, .output = Reg(2)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      NextTopNInstruction{.top_n = TopNId(0), .next_target = Address(19)},
      ResetTopNInstruction{.top_n = TopNId(0)},
      CloseTopNInstruction{.top_n = TopNId(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

void AppendReusableMembershipBody(ProgramInput& input, bool empty) {
  const auto entry = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions.push_back(CheckRelationMembershipInstruction{
      .relation = Relation(0), .ready_target = Address(entry + 3U)});
  if (empty) {
    input.instructions.push_back(CopyInstruction{.input = Reg(0), .output = Reg(0)});
  } else {
    input.instructions.push_back(InsertRelationInstruction{
        .relation = Relation(0),
        .first_value = Reg(0),
        .value_count = 1,
        .duplicate_target = Address(entry + 2U),
    });
  }
  input.instructions.push_back(SealRelationInstruction{.relation = Relation(0)});
  input.instructions.push_back(ProbeRelationMembershipInstruction{
      .relation = Relation(0),
      .key = Reg(1),
      .found_target = Address(entry + 4U),
      .missing_target = Address(entry + 6U),
      .null_target = Address(entry + 8U),
  });
  input.instructions.push_back(LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)});
  input.instructions.push_back(JumpInstruction{.target = Address(entry + 10U)});
  input.instructions.push_back(LoadConstantInstruction{.constant = Constant(3), .output = Reg(2)});
  input.instructions.push_back(JumpInstruction{.target = Address(entry + 10U)});
  input.instructions.push_back(LoadConstantInstruction{.constant = Constant(4), .output = Reg(2)});
  input.instructions.push_back(JumpInstruction{.target = Address(entry + 10U)});
}

[[nodiscard]] ProgramInput ReusableMembershipProgramInput(const Pager& pager, bool empty,
                                                          bool coroutine) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.parameter_count = 1;
  input.symbols = {"BINARY"};
  for (const std::int64_t value : {3, 5, 1, 0}) {
    input.constants.push_back(SqlValue::Integer(value));
  }
  input.constants.emplace_back();
  input.result_columns.push_back(ResultColumn("membership"));
  input.relations.push_back(OrderingRecordDescriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {{.collation = Symbol(0)}},
      .relation_purpose = RelationPurpose::ReusableMembership,
      .track_nulls = true,
  });
  if (coroutine) {
    input.instructions = {
        LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(12)},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(12)},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
        HaltInstruction{},
    };
  } else {
    input.instructions = {
        LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        LoadConstantInstruction{.constant = Constant(4), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        HaltInstruction{},
    };
  }
  const auto entry = Address(static_cast<std::uint32_t>(input.instructions.size()));
  AppendReusableMembershipBody(input, empty);
  if (coroutine) {
    input.instructions.push_back(YieldCoroutineInstruction{.coroutine = CoroutineId{0}});
    input.instructions.push_back(EndCoroutineInstruction{.coroutine = CoroutineId{0}});
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = entry,
        .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
        .first_output = Reg(2),
        .output_count = 1,
        .kind = CoroutineKind::Read,
    });
  } else {
    input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
    input.subroutines.push_back(SubroutineDescriptor{
        .entry = entry,
        .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
        .kind = SubroutineKind::Read,
    });
  }
  return input;
}

[[nodiscard]] BytecodeProgram BuildLookupRelationProgram(const Pager& pager, bool empty) {
  auto builder = TakeProgramValue(ProgramBuilder::Create(
      CurrentSchema(pager), ProgramResourceCounts{.registers = 6, .parameters = 1}));
  const SymbolId binary = TakeProgramValue(builder.AddSymbol("BINARY"));
  const SymbolId nocase = TakeProgramValue(builder.AddSymbol("NOCASE"));
  const RelationId relation = TakeProgramValue(builder.AddRelation(OrderingRecordDescriptor{
      .field_count = 3,
      .key_field_count = 3,
      .key_columns =
          {
              {.collation = nocase},
              {.collation = binary},
              {.collation = binary},
          },
      .relation_purpose = RelationPurpose::Lookup,
  }));
  const CursorId cursor = TakeProgramValue(builder.AddCursor(ReadCursorDescriptor{
      .root_page = RootPageNumber(0),
      .storage = CursorStorageKind::EphemeralIndex,
      .record_field_count = 3,
      .fields =
          {
              CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1},
              CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 2},
          },
      .index_columns = {},
      .relation = relation,
  }));
  const auto check = TakeProgramValue(builder.CreateLabel());
  const auto ready = TakeProgramValue(builder.CreateLabel());
  const auto done = TakeProgramValue(builder.CreateLabel());
  const auto emit_row = [&] {
    RequireProgramResult(builder.Append(
        ReadFieldInstruction{.cursor = cursor, .field = Field(0), .output = Reg(4)}));
    RequireProgramResult(builder.Append(
        ReadFieldInstruction{.cursor = cursor, .field = Field(1), .output = Reg(5)}));
    RequireProgramResult(builder.Append(ResultRowInstruction{.first = Reg(4), .count = 2}));
  };
  RequireProgramResult(builder.Append(OpenRelationInstruction{.relation = relation}));
  RequireProgramResult(builder.Append(OpenReadCursorInstruction{.cursor = cursor}));
  RequireProgramResult(builder.Append(NullRowInstruction{.cursor = cursor}));
  emit_row();
  RequireProgramResult(builder.Append(NullRowInstruction{.cursor = cursor, .enabled = false}));
  RequireProgramResult(builder.BindLabel(check));
  RequireProgramResult(builder.EmitCheckRelationLookup(relation, ready, done));
  if (!empty) {
    const std::array<std::string_view, 3> keys{"a", "A", "b"};
    const std::array<std::int64_t, 4> rowids{2, 1, 3, 4};
    for (std::size_t index = 0; index < rowids.size(); ++index) {
      std::array<SqlValue, 3> values{
          index < keys.size() ? SqlValue::Text(std::string{keys[index]}) : SqlValue{},
          SqlValue::Text(std::string(2048, 'p') + std::to_string(rowids[index])),
          SqlValue::Integer(rowids[index]),
      };
      for (std::size_t field = 0; field < values.size(); ++field) {
        const ConstantId value = TakeProgramValue(builder.AddConstant(std::move(values[field])));
        RequireProgramResult(builder.Append(LoadConstantInstruction{
            .constant = value, .output = Reg(static_cast<std::uint32_t>(field))}));
      }
      const auto inserted = TakeProgramValue(builder.CreateLabel());
      RequireProgramResult(builder.EmitInsertRelation(relation, Reg(0), 3,
                                                      RelationInsertMode::KeepExisting, inserted));
      RequireProgramResult(builder.BindLabel(inserted));
    }
  }
  RequireProgramResult(builder.Append(SealRelationInstruction{.relation = relation}));
  RequireProgramResult(builder.EmitJump(check));
  RequireProgramResult(builder.BindLabel(ready));
  for (std::size_t probe = 0; probe < 2U; ++probe) {
    const auto row = TakeProgramValue(builder.CreateLabel());
    const auto exhausted = TakeProgramValue(builder.CreateLabel());
    RequireProgramResult(
        builder.Append(LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(3)}));
    RequireProgramResult(builder.EmitSeekRelationPrefix(cursor, Reg(3), 1, exhausted));
    RequireProgramResult(builder.BindLabel(row));
    emit_row();
    RequireProgramResult(builder.EmitNextRelationPrefix(cursor, Reg(3), 1, row));
    RequireProgramResult(builder.BindLabel(exhausted));
    if (probe == 0U) {
      RequireProgramResult(builder.Append(NullRowInstruction{.cursor = cursor}));
      emit_row();
      RequireProgramResult(builder.Append(NullRowInstruction{.cursor = cursor, .enabled = false}));
    }
  }
  RequireProgramResult(builder.BindLabel(done));
  RequireProgramResult(builder.Append(CloseCursorInstruction{.cursor = cursor}));
  RequireProgramResult(builder.Append(ResetRelationInstruction{.relation = relation}));
  RequireProgramResult(builder.Append(CloseRelationInstruction{.relation = relation}));
  RequireProgramResult(builder.Append(HaltInstruction{}));
  return TakeProgramValue(
      std::move(builder).Build({ResultColumn("payload"), ResultColumn("rowid")}));
}

[[nodiscard]] BytecodeProgram BuildRelationProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Integer(20));
  input.constants.push_back(SqlValue::Real(2.0));
  input.constants.push_back(SqlValue::Integer(21));
  input.constants.push_back(SqlValue::Integer(22));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(10));
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(30));
  input.constants.push_back(SqlValue::Integer(4));
  input.relations.push_back(SorterDescriptor());
  input.result_columns = {
      ResultColumnMetadata{
          .name = "key",
          .declared_type = "NUMERIC",
          .affinity = TypeAffinity::Numeric,
      },
      ResultColumnMetadata{
          .name = "payload",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
  };
  input.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(4),
      },
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(8),
      },
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(4), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::ReplaceExisting,
          .duplicate_target = Address(10),
      },
      LoadConstantInstruction{.constant = Constant(5), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(6), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(13),
      },
      LoadConstantInstruction{.constant = Constant(7), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(8), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(16),
      },
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      ContainsRelationInstruction{
          .relation = Relation(0),
          .first_key = Reg(0),
          .key_count = 1,
          .found_target = Address(19),
      },
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(9), .output = Reg(0)},
      DeleteRelationInstruction{
          .relation = Relation(0),
          .first_key = Reg(0),
          .key_count = 1,
      },
      LoadConstantInstruction{.constant = Constant(5), .output = Reg(0)},
      DeleteRelationInstruction{
          .relation = Relation(0),
          .first_key = Reg(0),
          .key_count = 1,
      },
      RewindRelationInstruction{.relation = Relation(0), .empty_target = Address(28)},
      ReadRelationFieldInstruction{.relation = Relation(0), .field = 0, .output = Reg(0)},
      ReadRelationFieldInstruction{.relation = Relation(0), .field = 1, .output = Reg(1)},
      ResultRowInstruction{.first = Reg(0), .count = 2},
      NextRelationInstruction{.relation = Relation(0), .next_target = Address(24)},
      ResetRelationInstruction{.relation = Relation(0)},
      CloseRelationInstruction{.relation = Relation(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildRelationDrainProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  ByteBuffer payload{ByteCount{900}};
  std::ranges::fill(payload.mutable_view(), std::byte{0x5a});
  input.constants.push_back(SqlValue::Blob(std::move(payload)));
  constexpr std::uint32_t kRowCount = 24;
  for (std::uint32_t key = 0; key < kRowCount; ++key) {
    input.constants.push_back(SqlValue::Integer(key));
  }
  input.relations.push_back(SorterDescriptor());
  input.result_columns = {
      ResultColumnMetadata{
          .name = "key",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
  };
  input.instructions.emplace_back(OpenRelationInstruction{.relation = Relation(0)});
  input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)});
  for (std::uint32_t key = 0; key < kRowCount; ++key) {
    input.instructions.emplace_back(
        LoadConstantInstruction{.constant = Constant(key + 1U), .output = Reg(0)});
    const auto next =
        InstructionAddress(static_cast<std::uint32_t>(input.instructions.size() + 1U));
    input.instructions.emplace_back(InsertRelationInstruction{
        .relation = Relation(0),
        .first_value = Reg(0),
        .value_count = 2,
        .mode = RelationInsertMode::KeepExisting,
        .duplicate_target = next,
    });
  }
  const auto rewind_address = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions.emplace_back(RewindRelationInstruction{
      .relation = Relation(0),
      .empty_target = Address(rewind_address + 4U),
  });
  input.instructions.emplace_back(
      ReadRelationFieldInstruction{.relation = Relation(0), .field = 0, .output = Reg(0)});
  input.instructions.emplace_back(ResultRowInstruction{.first = Reg(0), .count = 1});
  input.instructions.emplace_back(NextRelationInstruction{
      .relation = Relation(0), .next_target = Address(rewind_address + 1U)});
  input.instructions.emplace_back(ResetRelationInstruction{.relation = Relation(0)});
  input.instructions.emplace_back(CloseRelationInstruction{.relation = Relation(0)});
  input.instructions.emplace_back(HaltInstruction{});
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildRecordComparisonProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 15;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Real(1.0));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Real(1.0));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.emplace_back();
  input.constants.push_back(SqlValue::Real(1.0));
  input.constants.emplace_back();
  RecordComparisonDescriptor descriptor{
      .field_count = 2,
      .key_columns =
          {
              RecordComparisonColumnMetadata{.field_index = 0,
                                             .ordering = {.collation = Symbol(0)}},
              RecordComparisonColumnMetadata{
                  .field_index = 1,
                  .ordering = {.collation = Symbol(0),
                               .order = BytecodeSortOrder::Descending,
                               .null_placement = BytecodeNullPlacement::First}},
          },
  };
  input.record_comparisons.push_back(std::move(descriptor));
  for (std::uint32_t index = 0; index < 12; ++index) {
    input.instructions.emplace_back(
        LoadConstantInstruction{.constant = Constant(index), .output = Reg(index)});
  }
  input.instructions.emplace_back(CompareRecordsInstruction{
      .comparison = RecordComparison(0),
      .left_first = Reg(0),
      .right_first = Reg(2),
      .output = Reg(12),
  });
  input.instructions.emplace_back(CompareRecordsInstruction{
      .comparison = RecordComparison(0),
      .left_first = Reg(4),
      .right_first = Reg(6),
      .output = Reg(13),
  });
  input.instructions.emplace_back(CompareRecordsInstruction{
      .comparison = RecordComparison(0),
      .left_first = Reg(8),
      .right_first = Reg(10),
      .output = Reg(14),
  });
  input.result_columns = {
      ResultColumnMetadata{
          .name = "less",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
      ResultColumnMetadata{
          .name = "greater",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
      ResultColumnMetadata{
          .name = "equal",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
  };
  input.instructions.emplace_back(ResultRowInstruction{.first = Reg(12), .count = 3});
  input.instructions.emplace_back(HaltInstruction{});
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram BuildReplaceBranchProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 3;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(10));
  input.constants.push_back(SqlValue::Integer(20));
  input.constants.push_back(SqlValue::Integer(0));
  input.constants.push_back(SqlValue::Integer(1));
  input.relations.push_back(SorterDescriptor());
  input.result_columns = {
      ResultColumnMetadata{
          .name = "replaced",
          .declared_type = "INTEGER",
          .affinity = TypeAffinity::Integer,
      },
  };
  input.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(4),
      },
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(1)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::ReplaceExisting,
          .duplicate_target = Address(8),
      },
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(2)},
      JumpInstruction{.target = Address(9)},
      LoadConstantInstruction{.constant = Constant(4), .output = Reg(2)},
      CloseRelationInstruction{.relation = Relation(0)},
      ResultRowInstruction{.first = Reg(2), .count = 1},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] TransactionCoordinator OpenWriteCoordinator(test::WritePagerFixedVfs& vfs) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open VM write-test pager"};
  }
  return TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
}

[[nodiscard]] ByteBuffer InitializedWriteDatabase(test::WritePagerFixedVfs& vfs) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  RequireStatus(statement.writer()->InitializeDatabase());
  RequireStatus(statement.Succeed());
  return ByteBuffer::CopyOf(vfs.database_bytes());
}

[[nodiscard]] BytecodeProgram IndexRefillProgram(std::span<const std::array<SqlValue, 2>> records,
                                                 bool unique, BytecodeSortOrder order) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::CreateIndex;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.write_effects = ProgramWriteEffects{.multi_write = true, .may_abort = true};
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(0),
      .columns = {},
      .index_columns =
          {
              IndexColumnMetadata{.collation = Symbol(0), .order = order},
              IndexColumnMetadata{.collation = Symbol(0), .order = BytecodeSortOrder::Ascending},
          },
      .key_term_count = 1,
      .unique = unique,
      .pending_root = true,
      .storage = WriteCursorStorageKind::Index,
  });
  OrderingRecordDescriptor sorter = SorterDescriptor(Symbol(0), order);
  sorter.index_refill_cursor = WriteCursor(0);
  input.sorters.push_back(std::move(sorter));
  input.instructions = {
      CreateIndexRootInstruction{.cursor = WriteCursor(0), .output = Reg(0)},
      OpenSorterInstruction{.sorter = SorterId(0)},
  };
  for (const auto& record : records) {
    for (std::uint32_t field = 0; field < record.size(); ++field) {
      const ConstantId constant{static_cast<std::uint32_t>(input.constants.size())};
      input.constants.push_back(record[field].Clone());
      input.instructions.emplace_back(
          LoadConstantInstruction{.constant = constant, .output = Reg(field)});
    }
    input.instructions.emplace_back(
        InsertSorterInstruction{.sorter = SorterId(0), .first_value = Reg(0), .value_count = 2});
  }
  const auto rewind = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions.emplace_back(
      RewindSorterInstruction{.sorter = SorterId(0), .empty_target = Address(rewind + 3U)});
  input.instructions.emplace_back(InsertSorterIndexInstruction{.sorter = SorterId(0)});
  input.instructions.emplace_back(
      NextSorterInstruction{.sorter = SorterId(0), .next_target = Address(rewind + 1U)});
  input.instructions.emplace_back(CloseWriteCursorInstruction{.cursor = WriteCursor(0)});
  input.instructions.emplace_back(CloseSorterInstruction{.sorter = SorterId(0)});
  input.instructions.emplace_back(HaltInstruction{});
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] Result<VmStep> ExecuteIndexRefill(
    const BytecodeProgram& program, test::WritePagerFixedVfs& vfs,
    std::optional<TemporaryStorageOptions> temporary_options, VmLimits limits) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to open VM refill-test pager"};
  }
  Pager& execution_pager = *pager;
  TransactionCoordinator coordinator =
      TakeValue(TransactionCoordinator::Open(std::move(pager_database)));
  TransactionStatement statement = TakeValue(coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write, .rollback = StatementRollbackMode::StatementScope}));
  std::optional<TemporaryStorageFactory> temporary;
  if (temporary_options.has_value()) {
    temporary.emplace(
        TakeValue(TemporaryStorageFactory::Create(vfs, execution_pager, *temporary_options)));
  }
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core(), limits));
  RequireStatus(vm.AttachExecutionContext(
      temporary.has_value() ? VmExecutionContext{*statement.writer(), 0, *temporary}
                            : VmExecutionContext{*statement.writer(), 0}));
  Result<VmStep> stepped = vm.Step();
  RequireStatus(vm.DetachExecutionContext());
  if (stepped.has_value()) {
    RequireStatus(statement.Succeed());
  } else {
    RequireStatus(statement.Rollback());
  }
  return stepped;
}

[[nodiscard]] BytecodeProgram TableInsertProgram(SqlValue rowid, SqlValue value, bool not_null) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::Insert;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.mutation_result = MutationResultMetadata{
      .publishes_changes = true,
      .publishes_last_insert_rowid = true,
  };
  input.register_count = 4;
  input.constants.push_back(std::move(rowid));
  input.constants.push_back(std::move(value));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(1),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = true,
                  .rowid_alias = true,
                  .default_value = std::nullopt,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = not_null,
                  .rowid_alias = false,
                  .default_value = std::nullopt,
              },
          },
      .rowid_alias = 0,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)},
      OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
      ResolveInsertRowIdInstruction{
          .cursor = WriteCursor(0),
          .input = Reg(0),
          .output = Reg(1),
      },
      BuildTableRecordInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(1),
          .value_count = 2,
          .output = Reg(3),
      },
      InsertTableInstruction{
          .cursor = WriteCursor(0),
          .rowid = Reg(1),
          .record = Reg(3),
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram TableDeleteProgram(SqlValue rowid) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::Delete;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.mutation_result.publishes_changes = true;
  input.register_count = 1;
  input.constants.push_back(std::move(rowid));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(1),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = true,
                  .rowid_alias = true,
                  .default_value = std::nullopt,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = false,
                  .rowid_alias = false,
                  .default_value = std::nullopt,
              },
          },
      .rowid_alias = 0,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
      DeleteTableInstruction{.cursor = WriteCursor(0), .rowid = Reg(0)},
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram TableDeleteScanProgram() {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::Delete;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.cursors.push_back(ReadCursorDescriptor{
      .root_page = RootPageNumber(1),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields = {},
      .index_columns = {},
  });
  input.instructions = {
      OpenMutationCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{
          .cursor = Cursor(0),
          .empty_target = Address(4),
      },
      DeleteCurrentTableInstruction{
          .cursor = Cursor(0),
          .exhausted_target = Address(4),
      },
      JumpInstruction{.target = Address(2)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram TableUpdateProgram(SqlValue old_rowid, SqlValue new_rowid,
                                                 SqlValue value) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::Update;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.register_count = 4;
  input.constants.push_back(std::move(old_rowid));
  input.constants.push_back(std::move(new_rowid));
  input.constants.push_back(std::move(value));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(1),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = true,
                  .rowid_alias = true,
                  .default_value = std::nullopt,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
                  .rowid_alias = false,
                  .default_value = std::nullopt,
              },
          },
      .rowid_alias = 0,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
      OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
      CheckUpdateRowIdInstruction{
          .cursor = WriteCursor(0),
          .old_rowid = Reg(0),
          .new_rowid = Reg(1),
      },
      BuildTableRecordInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(1),
          .value_count = 2,
          .output = Reg(3),
      },
      UpdateTableInstruction{
          .cursor = WriteCursor(0),
          .old_rowid = Reg(0),
          .new_rowid = Reg(1),
          .record = Reg(3),
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram TableUpdateScanProgram(SqlValue record) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::Update;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.register_count = 1;
  input.constants.push_back(std::move(record));
  input.cursors.push_back(ReadCursorDescriptor{
      .root_page = RootPageNumber(1),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields = {},
      .index_columns = {},
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenMutationCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{
          .cursor = Cursor(0),
          .empty_target = Address(5),
      },
      UpdateCurrentTableInstruction{
          .cursor = Cursor(0),
          .record = Reg(0),
      },
      NextInstruction{
          .cursor = Cursor(0),
          .next_target = Address(3),
      },
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram CreateTablePrimitiveProgram(bool fail_after_cookie) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.statement_kind = ProgramStatementKind::CreateTable;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.register_count = fail_after_cookie ? 3U : 2U;
  if (fail_after_cookie) {
    input.constants.emplace_back();
  }
  input.instructions = {
      EnsureDatabaseInitializedInstruction{},
      CreateTableRootInstruction{.output = Reg(0)},
      IncrementSchemaCookieInstruction{.output = Reg(1)},
  };
  if (fail_after_cookie) {
    input.instructions.emplace_back(
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)});
    input.instructions.emplace_back(MustBeIntegerInstruction{
        .input = Reg(2),
        .output = Reg(2),
    });
  }
  input.instructions.emplace_back(HaltInstruction{});
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] BytecodeProgram TableSeekProgram(SqlValue key, RowIdSeekMode mode) {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
  input.register_count = 2;
  input.constants.push_back(std::move(key));
  input.cursors.push_back(ReadCursorDescriptor{
      .root_page = RootPageNumber(1),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields = {},
      .index_columns = {},
  });
  input.result_columns.push_back(ResultColumnMetadata{
      .name = "rowid",
      .declared_type = "INTEGER",
      .affinity = TypeAffinity::Integer,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekRowIdInstruction{
          .cursor = Cursor(0),
          .key = Reg(0),
          .missing_target = Address(7),
          .mode = mode,
      },
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] std::optional<std::int64_t> ExecuteTableSeek(test::WritePagerFixedVfs& vfs,
                                                           SqlValue key, RowIdSeekMode mode) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error("failed to open rowid seek test pager");
  }
  RequireStatus(pager->BeginRead());
  const BytecodeProgram program = TableSeekProgram(std::move(key), mode);
  Vm vm = TakeValue(Vm::Create(program, VmEnvironment::Core()));
  RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*pager_database, 0}));
  const VmStep first = TakeValue(vm.Step());
  std::optional<std::int64_t> rowid;
  if (first == VmStep::Row) {
    rowid = vm.row()[0].integer_value();
    if (!rowid.has_value() || TakeValue(vm.Step()) != VmStep::Done) {
      throw std::runtime_error("rowid seek test returned an invalid row");
    }
  }
  RequireStatus(vm.DetachExecutionContext());
  RequireStatus(pager->EndRead());
  return rowid;
}

void InsertDirectWriteRow(test::WritePagerFixedVfs& vfs, std::int64_t rowid, std::string value) {
  TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
  TransactionStatement statement = TakeValue(
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Write}));
  TableBtreeWriter table = TakeValue(statement.writer()->OpenTableBtree(PageNumber{1}));
  std::vector<SqlValue> fields;
  fields.emplace_back();
  fields.push_back(SqlValue::Text(std::move(value)));
  const ByteBuffer record = TakeValue(EncodeRecord(fields));
  RequireStatus(table.Insert(rowid, record.view()));
  RequireStatus(statement.Succeed());
}

[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadWriteTableRows(
    test::WritePagerFixedVfs& vfs) {
  std::unique_ptr<BtreeDatabase> pager_database = test::OpenWriteDatabase<BtreeDatabase>(vfs, 64U);
  Pager* pager = pager_database == nullptr ? nullptr : &pager_database->pager();
  if (pager == nullptr) {
    throw std::runtime_error{"failed to reopen VM write-test pager"};
  }
  RequireStatus(pager->BeginRead());
  std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> rows;
  {
    TableBtreeCursor cursor = TakeValue(TableBtreeCursor::Open(*pager_database, PageNumber{1}));
    bool has_row = TakeValue(cursor.First());
    while (has_row) {
      const std::int64_t rowid = TakeValue(cursor.rowid());
      const ByteBuffer payload = TakeValue(cursor.CopyPayload());
      rows.emplace_back(rowid, TakeValue(DecodeRecord(payload.view())));
      has_row = TakeValue(cursor.Next());
    }
  }
  RequireStatus(pager->EndRead());
  return rows;
}

void ExpectInteger(const SqlValue& value, std::int64_t expected) {
  EXPECT_EQ(value.type(), SqlValueType::Integer);
  EXPECT_EQ(value.integer_value(), expected);
}

void ExpectReal(const SqlValue& value, double expected) {
  EXPECT_EQ(value.type(), SqlValueType::Real);
  ASSERT_TRUE(value.real_value().has_value());
  EXPECT_DOUBLE_EQ(*value.real_value(), expected);
}

void ExpectText(const SqlValue& value, std::string_view expected) {
  EXPECT_EQ(value.type(), SqlValueType::Text);
  ASSERT_TRUE(value.text_value().has_value());
  EXPECT_EQ(value.text_value()->bytes(), expected);
}

[[nodiscard]] ReadCursorDescriptor TableDescriptor(std::vector<CursorFieldSource> fields,
                                                   std::uint32_t record_field_count) {
  return ReadCursorDescriptor{
      .root_page = RootPageNumber(2),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = record_field_count,
      .fields = std::move(fields),
      .index_columns = {},
  };
}

[[nodiscard]] ReadCursorDescriptor BinaryIndexDescriptor() {
  return ReadCursorDescriptor{
      .root_page = RootPageNumber(76),
      .storage = CursorStorageKind::Index,
      .record_field_count = 2,
      .fields =
          {
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RecordField,
                  .record_field = 0,
              },
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RecordField,
                  .record_field = 1,
              },
          },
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
      .index_key_field_count = 2,
  };
}

[[nodiscard]] BytecodeProgram PrivateReadSubroutineProgram(const Pager& pager) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager, 0);
  input.register_count = 3;
  input.constants.push_back(SqlValue::Integer(0));
  const ReadCursorDescriptor cursor{
      .root_page = RootPageNumber(1),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields = {},
      .index_columns = {},
  };
  input.cursors = {cursor, cursor};
  input.result_columns = {ResultColumn("callee"), ResultColumn("caller")};
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(7), .end = Address(15), .kind = SubroutineKind::Read});
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(2)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(1)},
      RewindInstruction{.cursor = Cursor(1), .empty_target = Address(12)},
      ReadRowIdInstruction{.cursor = Cursor(1), .output = Reg(1)},
      CloseCursorInstruction{.cursor = Cursor(1)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      CloseCursorInstruction{.cursor = Cursor(1)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] SqlValue EvaluateUnary(BtreeDatabase& database, UnaryOperation operation,
                                     SqlValue input, RegisterId output) {
  Pager& pager = database.pager();
  std::vector<SqlValue> constants;
  constants.push_back(std::move(input));
  const BytecodeProgram program =
      BuildProgram(pager, 2, 0, std::move(constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       UnaryInstruction{.operation = operation, .input = Reg(0), .output = output},
                       ResultRowInstruction{.first = output, .count = 1},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, database, kCatalogGeneration);
  if (TakeValue(vm.Step()) != VmStep::Row) {
    throw std::runtime_error("unary VM program did not yield a row");
  }
  return OnlyRowValue(vm).Clone();
}

[[nodiscard]] SqlValue EvaluateBinary(BtreeDatabase& database, BinaryOperation operation,
                                      SqlValue left, SqlValue right, RegisterId output) {
  Pager& pager = database.pager();
  std::vector<SqlValue> constants;
  constants.push_back(std::move(left));
  constants.push_back(std::move(right));
  const BytecodeProgram program =
      BuildProgram(pager, 3, 0, std::move(constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       BinaryInstruction{
                           .operation = operation,
                           .left = Reg(0),
                           .right = Reg(1),
                           .output = output,
                       },
                       ResultRowInstruction{.first = output, .count = 1},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, database, kCatalogGeneration);
  if (TakeValue(vm.Step()) != VmStep::Row) {
    throw std::runtime_error("binary VM program did not yield a row");
  }
  return OnlyRowValue(vm).Clone();
}

[[nodiscard]] BytecodeProgram ValueCoroutineProgram(const Pager& pager, bool reinitialize) {
  ProgramInput input;
  input.schema_version = CurrentSchema(pager);
  input.register_count = 1;
  input.constants.push_back(SqlValue::Integer(42));
  input.constants.push_back(SqlValue::Integer(43));
  input.result_columns.push_back(ResultColumn());
  if (reinitialize) {
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = Address(9), .end = Address(14), .first_output = Reg(0), .output_count = 1});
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
    };
  } else {
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = Address(5), .end = Address(10), .first_output = Reg(0), .output_count = 1});
    input.instructions = {
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        JumpInstruction{.target = Address(1)},
        HaltInstruction{},
    };
  }
  input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
  input.instructions.emplace_back(YieldCoroutineInstruction{.coroutine = CoroutineId{0}});
  input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)});
  input.instructions.emplace_back(YieldCoroutineInstruction{.coroutine = CoroutineId{0}});
  input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{0}});
  return TakeProgramValue(BytecodeProgram::Create(input));
}

[[nodiscard]] SqlValue EvaluateJump(BtreeDatabase& database, JumpCondition condition,
                                    SqlValue input) {
  Pager& pager = database.pager();
  std::vector<SqlValue> constants;
  constants.push_back(std::move(input));
  constants.push_back(SqlValue::Integer(0));
  constants.push_back(SqlValue::Integer(1));
  const BytecodeProgram program =
      BuildProgram(pager, 2, 0, std::move(constants), {}, {}, {ResultColumn()},
                   {
                       LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
                       LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
                       JumpIfInstruction{
                           .condition = condition,
                           .input = Reg(0),
                           .target = Address(4),
                       },
                       JumpInstruction{.target = Address(5)},
                       LoadConstantInstruction{.constant = Constant(2), .output = Reg(1)},
                       ResultRowInstruction{.first = Reg(1), .count = 1},
                       HaltInstruction{},
                   });
  Vm vm = CreateAttachedVm(program, database, kCatalogGeneration);
  if (TakeValue(vm.Step()) != VmStep::Row) {
    throw std::runtime_error("conditional VM program did not yield a row");
  }
  return OnlyRowValue(vm).Clone();
}

[[nodiscard]] BytecodeProgram TableScanProgram(const Pager& pager) {
  return BuildProgram(
      pager, 2, 0, {}, {},
      {
          TableDescriptor({
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RowId,
                  .record_field = 0,
              },
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RecordField,
                  .record_field = 1,
              },
          }),
      },
      {ResultColumn("id", TypeAffinity::Integer), ResultColumn("binary_key", TypeAffinity::Text)},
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
}

[[nodiscard]] BytecodeProgram SeekFieldProgram(const Pager& pager, CursorFieldSource source,
                                               std::uint32_t record_field_count,
                                               std::vector<SqlValue> constants) {
  return BuildProgram(
      pager, 2, 1, std::move(constants), {},
      {
          TableDescriptor({source}, record_field_count),
      },
      {ResultColumn()},
      {
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          SeekRowIdInstruction{
              .cursor = Cursor(0),
              .key = Reg(0),
              .missing_target = Address(7),
          },
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(1), .count = 1},
          CloseCursorInstruction{.cursor = Cursor(0)},
          JumpInstruction{.target = Address(9)},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          HaltInstruction{},
      });
}

[[nodiscard]] BytecodeProgram RepeatedColumnProgram(const Pager& pager,
                                                    ReadCursorDescriptor descriptor,
                                                    std::vector<std::string> symbols) {
  return BuildProgram(
      pager, 2, 0, {}, std::move(symbols), {std::move(descriptor)},
      {ResultColumn("first"), ResultColumn("second")},
      {
          OpenReadCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)},
          ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
          ResultRowInstruction{.first = Reg(0), .count = 2},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      });
}

void ExpectPeerSavedCurrentMutation(bool erase_current) {
  for (const bool erase_peer : {false, true}) {
    SCOPED_TRACE(erase_peer);
    test::WritePagerFixedVfs vfs{false};
    static_cast<void>(InitializedWriteDatabase(vfs));
    InsertDirectWriteRow(vfs, 1, "original");
    InsertDirectWriteRow(vfs, 3, "other");
    const ByteBuffer peer = TakeValue(EncodeRecord(std::array{SqlValue{}, SqlValue::Text("peer")}));
    const ByteBuffer final =
        TakeValue(EncodeRecord(std::array{SqlValue{}, SqlValue::Text("final")}));
    {
      TransactionCoordinator coordinator = OpenWriteCoordinator(vfs);
      TransactionStatement statement = TakeValue(coordinator.BeginStatement(
          TransactionStatementOptions{.access = StatementAccess::Write,
                                      .rollback = StatementRollbackMode::StatementScope}));
      TableBtreeWriter table = TakeValue(statement.writer()->OpenTableBtree(PageNumber{1}));
      const std::array functions{
          ScalarFunction{"mutate_peer", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                         FunctionCollationUse::None, TablePeerMutationProbe::Invoke},
      };
      const FunctionRegistry registry{functions};
      const std::array<const Collation*, 1> collations{&BinaryCollation()};
      ProgramInput input;
      input.schema_version = SchemaVersionRequirement{.schema_cookie = 0, .generation = 0};
      input.statement_kind =
          erase_current ? ProgramStatementKind::Delete : ProgramStatementKind::Update;
      input.transaction_access = ProgramTransactionAccess::Write;
      input.rollback_mode = ProgramRollbackMode::StatementScope;
      input.mutation_result.publishes_changes = true;
      input.register_count = 2;
      input.constants.push_back(SqlValue::Blob(ByteBuffer::CopyOf(final.view())));
      input.symbols = {"mutate_peer", "BINARY"};
      input.cursors.push_back(ReadCursorDescriptor{
          .root_page = RootPageNumber(1),
          .storage = CursorStorageKind::RowIdTable,
          .record_field_count = 2,
          .fields = {},
          .index_columns = {},
      });
      input.instructions = {
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
          OpenMutationCursorInstruction{.cursor = Cursor(0)},
          RewindInstruction{.cursor = Cursor(0), .empty_target = Address(7)},
          CallScalarInstruction{.function = Symbol(0),
                                .collation = Symbol(1),
                                .first_argument = Reg(0),
                                .argument_count = 0,
                                .output = Reg(1)},
          erase_current
              ? Instruction{DeleteCurrentTableInstruction{.cursor = Cursor(0),
                                                          .exhausted_target = Address(7)}}
              : Instruction{UpdateCurrentTableInstruction{.cursor = Cursor(0), .record = Reg(0)}},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
          CloseCursorInstruction{.cursor = Cursor(0)},
          HaltInstruction{},
      };
      const BytecodeProgram program = TakeProgramValue(BytecodeProgram::Create(input));
      Vm vm = TakeValue(Vm::Create(program, VmEnvironment{registry, collations}));
      RequireStatus(vm.AttachExecutionContext(VmExecutionContext{*statement.writer(), 0}));
      const TablePeerMutationProbe probe{table, peer.view(), erase_peer};
      const auto mutated = vm.Step();
      if (erase_peer) {
        ASSERT_FALSE(mutated.has_value());
        EXPECT_EQ(ErrorCode::NotFound, mutated.error().code());
        EXPECT_EQ(0U, vm.change_count());
        RequireStatus(vm.DetachExecutionContext());
        RequireStatus(statement.Rollback());
      } else {
        ASSERT_TRUE(mutated.has_value()) << mutated.error().ToString();
        EXPECT_EQ(VmStep::Done, *mutated);
        EXPECT_EQ(1U, vm.change_count());
        RequireStatus(vm.DetachExecutionContext());
        RequireStatus(statement.Succeed());
      }
    }
    const auto rows = ReadWriteTableRows(vfs);
    if (erase_current && !erase_peer) {
      ASSERT_EQ(1U, rows.size());
      EXPECT_EQ(3, rows[0].first);
    } else {
      ASSERT_EQ(2U, rows.size());
      EXPECT_EQ(1, rows[0].first);
      ExpectText(rows[0].second[1], erase_peer ? "original" : "final");
      EXPECT_EQ(3, rows[1].first);
    }
    ExpectText(rows.back().second[1], "other");
  }
}

[[nodiscard]] Result<SqlValue> ThrowingFunction(const ScalarFunctionContext&,
                                                std::span<const SqlValue>) {
  throw std::runtime_error("expected scalar callback failure");
}

[[nodiscard]] BytecodeProgram BuildEncodedOrderingProgram(const Pager& pager, bool bounded,
                                                          EncodedOrderingInput input) {
  auto builder = TakeProgramValue(
      ProgramBuilder::Create(CurrentSchema(pager), ProgramResourceCounts{.registers = 4}));
  const auto binary = TakeProgramValue(builder.AddSymbol("BINARY"));
  const auto key = TakeProgramValue(builder.AddConstant(SqlValue::Integer(42)));
  const auto payload = TakeProgramValue(builder.AddConstant(SqlValue::Text("X")));
  const auto bound = TakeProgramValue(builder.AddConstant(SqlValue::Integer(1)));
  const auto empty = TakeProgramValue(builder.CreateLabel());
  const auto drain = TakeProgramValue(builder.CreateLabel());
  const auto row = TakeProgramValue(builder.CreateLabel());
  if (bounded) {
    RequireProgramResult(builder.AddTopN(SorterDescriptor(binary)));
    RequireProgramResult(
        builder.Append(LoadConstantInstruction{.constant = bound, .output = Reg(3)}));
    RequireProgramResult(builder.Append(OpenTopNInstruction{.top_n = TopNId{0}, .bound = Reg(3)}));
  } else {
    RequireProgramResult(builder.AddSorter(SorterDescriptor(binary)));
    RequireProgramResult(builder.Append(OpenSorterInstruction{.sorter = SorterId{0}}));
  }
  RequireProgramResult(builder.Append(LoadConstantInstruction{.constant = key, .output = Reg(0)}));
  RequireProgramResult(
      builder.Append(LoadConstantInstruction{.constant = payload, .output = Reg(1)}));
  if (input == EncodedOrderingInput::Valid) {
    RequireProgramResult(builder.Append(
        EncodeRecordInstruction{.first_value = Reg(0), .value_count = 2, .output = Reg(2)}));
  } else if (input == EncodedOrderingInput::WrongType) {
    RequireProgramResult(
        builder.Append(LoadConstantInstruction{.constant = key, .output = Reg(2)}));
  } else {
    ByteBuffer malformed{ByteCount{1}};
    malformed.mutable_view()[0] = std::byte{0xff};
    const auto record = TakeProgramValue(builder.AddConstant(SqlValue::Blob(std::move(malformed))));
    RequireProgramResult(
        builder.Append(LoadConstantInstruction{.constant = record, .output = Reg(2)}));
  }
  if (bounded) {
    RequireProgramResult(builder.EmitCheckTopN(TopNId{0}, Reg(0), 1, drain));
    RequireProgramResult(
        builder.Append(InsertEncodedTopNInstruction{.top_n = TopNId{0}, .record = Reg(2)}));
  } else {
    RequireProgramResult(
        builder.Append(InsertEncodedSorterInstruction{.sorter = SorterId{0}, .record = Reg(2)}));
  }
  RequireProgramResult(builder.Append(LoadConstantInstruction{.constant = key, .output = Reg(2)}));
  RequireProgramResult(builder.BindLabel(drain));
  RequireProgramResult(bounded ? builder.EmitRewindTopN(TopNId{0}, empty)
                               : builder.EmitRewindSorter(SorterId{0}, empty));
  RequireProgramResult(builder.BindLabel(row));
  for (std::uint32_t field = 0; field < 2U; ++field) {
    RequireProgramResult(builder.Append(
        bounded ? Instruction{ReadTopNFieldInstruction{
                      .top_n = TopNId{0}, .field = field, .output = Reg(field)}}
                : Instruction{ReadSorterFieldInstruction{
                      .sorter = SorterId{0}, .field = field, .output = Reg(field)}}));
  }
  RequireProgramResult(builder.Append(ResultRowInstruction{.first = Reg(0), .count = 2}));
  RequireProgramResult(bounded ? builder.EmitNextTopN(TopNId{0}, row)
                               : builder.EmitNextSorter(SorterId{0}, row));
  RequireProgramResult(builder.BindLabel(empty));
  RequireProgramResult(
      builder.Append(bounded ? Instruction{CloseTopNInstruction{.top_n = TopNId{0}}}
                             : Instruction{CloseSorterInstruction{.sorter = SorterId{0}}}));
  RequireProgramResult(builder.Append(HaltInstruction{}));
  return TakeProgramValue(std::move(builder).Build({ResultColumn("key"), ResultColumn("value")}));
}

[[nodiscard]] ProgramInput SharedInvocationRuntimeInput(const Pager& pager,
                                                        std::initializer_list<Instruction> body) {
  auto input = test_support::InvocationOnceCallableProgramInput();
  input.schema_version = CurrentSchema(pager);
  input.register_count = 5;
  input.parameter_count = 1;
  input.result_columns = {ResultColumn()};
  input.instructions.resize(19);
  input.instructions.insert(input.instructions.end(), body.begin(), body.end());
  const auto returned = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.instructions[18] =
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(returned)};
  input.subroutines[0].end = Address(returned + 1U);
  const auto restart = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions[9] = JumpInstruction{.target = Address(restart)};
  input.instructions.emplace_back(InitCoroutineInstruction{.coroutine = CoroutineId{0}});
  input.instructions.emplace_back(
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                 .exhausted_target = Address(restart + 4U),
                                 .first_destination = Reg(3)});
  input.instructions.emplace_back(ResultRowInstruction{.first = Reg(3), .count = 1});
  input.instructions.emplace_back(CancelCoroutineInstruction{.coroutine = CoroutineId{0}});
  input.instructions.emplace_back(HaltInstruction{});
  return input;
}

}  // namespace modern_sqlite::vm_test_support
