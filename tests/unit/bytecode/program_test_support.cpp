#include "tests/unit/bytecode/program_test_support.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace modern_sqlite::bytecode_test_support {

[[nodiscard]] ResultColumnMetadata IntegerResultColumn(std::string name) {
  return ResultColumnMetadata{
      .name = std::move(name),
      .declared_type = "INTEGER",
      .affinity = TypeAffinity::Integer,
  };
}

[[nodiscard]] ProgramInput ScalarProgramInput() {
  ProgramInput input;
  input.schema_version = SchemaVersionRequirement{.schema_cookie = 7, .generation = 11};
  input.register_count = 1;
  input.constants.push_back(SqlValue::Integer(42));
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  return input;
}

[[nodiscard]] ProgramInput StagedRecordProgramInput() {
  auto input = ScalarProgramInput();
  input.register_count = 3;
  input.result_columns.push_back(IntegerResultColumn("record"));
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 1, .output = Reg(1)},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(2), .count = 1},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      HaltInstruction{},
  };
  return input;
}

[[nodiscard]] ProgramInput ValueCoroutineProgramInput() {
  ProgramInput input = ScalarProgramInput();
  input.constants.push_back(SqlValue::Integer(43));
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(5),
      .end = Address(10),
      .first_output = Reg(0),
      .output_count = 1,
  });
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  return input;
}

[[nodiscard]] ReadCursorDescriptor RowIdCursorDescriptor() {
  return ReadCursorDescriptor{
      .root_page = RootPageNumber(2),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 2,
      .fields =
          {
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RecordField,
                  .record_field = 0,
              },
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RowId,
                  .record_field = 0,
              },
          },
      .index_columns = {},
  };
}

[[nodiscard]] ProgramInput ReadCoroutineProgramInput() {
  ProgramInput input;
  input.register_count = 1;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns.push_back(IntegerResultColumn());
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(5),
      .end = Address(14),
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
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(12)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(7)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  return input;
}

[[nodiscard]] ProgramInput BorrowingReadCoroutineProgramInput() {
  auto input = ReadCoroutineProgramInput();
  input.coroutines[0] = CoroutineDescriptor{
      .entry = Address(10),
      .end = Address(13),
      .first_output = Reg(0),
      .output_count = 1,
      .kind = CoroutineKind::Read,
  };
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  return input;
}

[[nodiscard]] ProgramInput NestedRegisterInputProgramInput() {
  auto input = ScalarProgramInput();
  input.register_count = 3;
  input.coroutines = {
      CoroutineDescriptor{
          .entry = Address(5), .end = Address(13), .first_output = Reg(0), .output_count = 1},
      CoroutineDescriptor{
          .entry = Address(13), .end = Address(16), .first_output = Reg(2), .output_count = 1},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(12)},
      CopyInstruction{.input = Reg(2), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CopyInstruction{.input = Reg(1), .output = Reg(2)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  return input;
}

[[nodiscard]] ProgramInput SiblingPrivateInputProgramInput() {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 3;
  input.coroutines = {
      CoroutineDescriptor{
          .entry = Address(9), .end = Address(13), .first_output = Reg(0), .output_count = 1},
      CoroutineDescriptor{
          .entry = Address(13), .end = Address(16), .first_output = Reg(1), .output_count = 1},
  };
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(8)},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(8)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)},
      CopyInstruction{.input = Reg(2), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CopyInstruction{.input = Reg(2), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  return input;
}

[[nodiscard]] ProgramInput PrivateCacheCoroutineProgramInput() {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 2;
  input.coroutines[0].entry = Address(6);
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(5)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(2)},
      HaltInstruction{},
      CopyInstruction{.input = Reg(1), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  return input;
}

[[nodiscard]] ProgramInput OutOfLineEntryConstants(ProgramInput input) {
  const Instruction construction = input.instructions.front();
  const auto entry = Address(static_cast<std::uint32_t>(input.instructions.size()));
  input.instructions.front() = JumpInstruction{.target = entry};
  input.instructions.push_back(construction);
  input.instructions.emplace_back(JumpInstruction{.target = Address(1)});
  return input;
}

[[nodiscard]] ProgramInput OutOfLineEntryLoopProgramInput() {
  auto input = PrivateCacheCoroutineProgramInput();
  input.register_count = 3;
  input.coroutines[0].entry = Address(8);
  input.coroutines[0].end = Address(12);
  input.instructions = {
      JumpInstruction{.target = Address(12)},
      JumpInstruction{.target = Address(2)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(6)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(2), .target = Address(1)},
      HaltInstruction{},
      CopyInstruction{.input = Reg(1), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
      JumpInstruction{.target = Address(1)},
  };
  return input;
}

[[nodiscard]] ProgramInput MainOnlyInvocationCallableProgramInput() {
  auto input = InvocationOnceCallableProgramInput();
  input.instructions[4] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
  input.instructions[10] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)};
  input.instructions[11] = CopyInstruction{.input = Reg(1), .output = Reg(1)};
  input.instructions[14] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)};
  input.instructions[15] = CopyInstruction{.input = Reg(2), .output = Reg(2)};
  return input;
}

[[nodiscard]] ProgramInput NestedEndCoroutineProgramInput(std::uint32_t count, bool cancel) {
  ProgramInput input;
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(2)},
      HaltInstruction{},
  };
  for (std::uint32_t index = 0; index < count; ++index) {
    const auto entry = static_cast<std::uint32_t>(input.instructions.size());
    if (index + 1U < count) {
      const CoroutineId child{index + 1U};
      input.instructions.emplace_back(InitCoroutineInstruction{.coroutine = child});
      input.instructions.emplace_back(
          ResumeCoroutineInstruction{.coroutine = child, .exhausted_target = Address(entry + 2U)});
      if (cancel) {
        input.instructions.emplace_back(CancelCoroutineInstruction{.coroutine = child});
      } else {
        input.instructions.emplace_back(JumpInstruction{.target = Address(entry + 3U)});
      }
    }
    input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{index}});
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = Address(entry),
        .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
        .first_output = Reg(0),
        .output_count = 0,
    });
  }
  return input;
}

[[nodiscard]] ReadCursorDescriptor IndexCursorDescriptor() {
  return ReadCursorDescriptor{
      .root_page = RootPageNumber(3),
      .storage = CursorStorageKind::Index,
      .record_field_count = 2,
      .fields =
          {
              CursorFieldSource{
                  .kind = CursorFieldSourceKind::RecordField,
                  .record_field = 0,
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
                  .order = BytecodeSortOrder::Descending,
              },
          },
      .index_key_field_count = 2,
  };
}

[[nodiscard]] ProgramInput SharedValueSubroutineInput() {
  ProgramInput input;
  input.register_count = 5;
  input.parameter_count = 1;
  input.constants.push_back(SqlValue::Integer(42));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(2));
  input.result_columns.push_back(IntegerResultColumn());
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(11), .end = Address(13)});
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(7)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(2), .count = 1},
      JumpInstruction{.target = Address(10)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(3)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(3), .count = 1},
      HaltInstruction{},
      CopyInstruction{.input = Reg(1), .output = Reg(4)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  return input;
}

[[nodiscard]] ProgramInput PrivateReadSubroutineInput() {
  ProgramInput input;
  input.register_count = 3;
  input.constants.push_back(SqlValue::Integer(0));
  input.cursors.push_back(RowIdCursorDescriptor());
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns = {IntegerResultColumn("callee"), IntegerResultColumn("caller")};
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
  return input;
}

[[nodiscard]] WriteCursorDescriptor IndexWriteCursorDescriptor() {
  return WriteCursorDescriptor{
      .root_page = RootPageNumber(3),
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
  };
}

[[nodiscard]] OrderingRecordDescriptor OrderingDescriptor() {
  return OrderingRecordDescriptor{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns =
          {
              OrderingColumnMetadata{
                  .collation = Symbol(0),
                  .order = BytecodeSortOrder::Ascending,
                  .null_placement = BytecodeNullPlacement::First,
              },
          },
  };
}

[[nodiscard]] ProgramInput IndexRefillProgramInput() {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::CreateIndex;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.write_effects = ProgramWriteEffects{.multi_write = true, .may_abort = true};
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(7));
  input.constants.push_back(SqlValue::Integer(1));
  WriteCursorDescriptor index = IndexWriteCursorDescriptor();
  index.root_page = RootPageNumber(0);
  index.pending_root = true;
  input.write_cursors.push_back(std::move(index));
  OrderingRecordDescriptor sorter = OrderingDescriptor();
  sorter.index_refill_cursor = WriteCursor(0);
  input.sorters.push_back(std::move(sorter));
  input.instructions = {
      CreateIndexRootInstruction{.cursor = WriteCursor(0), .output = Reg(0)},
      OpenSorterInstruction{.sorter = Sorter(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      InsertSorterInstruction{.sorter = Sorter(0), .first_value = Reg(0), .value_count = 2},
      RewindSorterInstruction{.sorter = Sorter(0), .empty_target = Address(8)},
      InsertSorterIndexInstruction{.sorter = Sorter(0)},
      NextSorterInstruction{.sorter = Sorter(0), .next_target = Address(6)},
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      CloseSorterInstruction{.sorter = Sorter(0)},
      HaltInstruction{},
  };
  return input;
}

[[nodiscard]] ProgramInput PrivateCapabilitySubroutineInput(
    std::span<const Instruction> body, std::span<const Instruction> caller_body) {
  ProgramInput input;
  input.register_count = 1;
  input.constants.push_back(SqlValue::Integer(1));
  input.symbols = {"BINARY", "count"};
  input.sorters.push_back(OrderingDescriptor());
  input.top_ns.push_back(OrderingDescriptor());
  input.relations.push_back(OrderingDescriptor());
  input.aggregates.push_back(
      AggregateDescriptor{.function = Symbol(1), .collation = Symbol(0), .argument_count = 0});
  input.hash_groups.push_back(HashGroupDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
      .representative_count = 0,
      .aggregates = {AggregateDescriptor{
          .function = Symbol(1), .collation = Symbol(0), .argument_count = 0}},
      .aggregate_has_filter = {std::uint8_t{0U}},
      .step_value_count = 1,
  });
  input.hash_joins.push_back(HashJoinDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
      .key_reject_null = {std::uint8_t{1U}},
      .payload_field_count = 0,
  });
  input.instructions.reserve(4U + caller_body.size() + body.size());
  input.instructions.push_back(LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
  input.instructions.insert(input.instructions.end(), caller_body.begin(), caller_body.end());
  input.instructions.push_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.instructions.push_back(HaltInstruction{});
  const auto entry = static_cast<std::uint32_t>(input.instructions.size());
  input.instructions.insert(input.instructions.end(), body.begin(), body.end());
  input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.subroutines.push_back(SubroutineDescriptor{
      .entry = Address(entry),
      .end = Address(static_cast<std::uint32_t>(input.instructions.size())),
      .kind = SubroutineKind::Read,
  });
  return input;
}

[[nodiscard]] OrderingRecordDescriptor FullOrderingDescriptor() {
  OrderingRecordDescriptor descriptor = OrderingDescriptor();
  descriptor.key_field_count = 2;
  descriptor.key_columns.push_back(OrderingColumnMetadata{
      .collation = Symbol(0),
      .order = BytecodeSortOrder::Descending,
      .null_placement = BytecodeNullPlacement::Last,
  });
  return descriptor;
}

[[nodiscard]] RecordComparisonDescriptor RecordComparisonFixtureDescriptor() {
  RecordComparisonDescriptor descriptor{
      .field_count = 2,
      .key_columns = {},
  };
  for (const auto& column : FullOrderingDescriptor().key_columns) {
    descriptor.key_columns.push_back(RecordComparisonColumnMetadata{
        .field_index = static_cast<std::uint32_t>(descriptor.key_columns.size()),
        .ordering = column});
  }
  return descriptor;
}

[[nodiscard]] ProgramErrorCode VerifyError(const ProgramInput& input, ProgramLimits limits) {
  const auto verified = VerifyProgram(input, limits);
  EXPECT_FALSE(verified.has_value());
  return verified.error().code;
}

[[nodiscard]] OrderingRecordDescriptor ReusableMembershipDescriptor(bool track_nulls) {
  return OrderingRecordDescriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {{.collation = Symbol(0)}},
      .relation_purpose = RelationPurpose::ReusableMembership,
      .track_nulls = track_nulls,
  };
}

[[nodiscard]] ProgramInput ReusableMembershipCallInput() {
  auto input = ScalarProgramInput();
  input.symbols = {"BINARY"};
  input.relations.push_back(ReusableMembershipDescriptor());
  input.subroutines.push_back(SubroutineDescriptor{
      .entry = Address(5),
      .end = Address(9),
      .kind = SubroutineKind::Read,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      CheckRelationMembershipInstruction{.relation = Relation(0), .ready_target = Address(8)},
      InsertRelationInstruction{.relation = Relation(0),
                                .first_value = Reg(0),
                                .value_count = 1,
                                .duplicate_target = Address(7)},
      SealRelationInstruction{.relation = Relation(0)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  return input;
}

[[nodiscard]] ProgramInput MembershipProbeInput() {
  auto input = ScalarProgramInput();
  input.register_count = 2;
  input.constants.clear();
  input.constants.push_back(SqlValue::Integer(3));
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(0));
  input.constants.emplace_back();
  input.symbols = {"BINARY"};
  input.relations.push_back(ReusableMembershipDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      CheckRelationMembershipInstruction{.relation = Relation(0), .ready_target = Address(4)},
      InsertRelationInstruction{.relation = Relation(0),
                                .first_value = Reg(0),
                                .value_count = 1,
                                .duplicate_target = Address(3)},
      SealRelationInstruction{.relation = Relation(0)},
      ProbeRelationMembershipInstruction{.relation = Relation(0),
                                         .key = Reg(0),
                                         .found_target = Address(5),
                                         .missing_target = Address(7),
                                         .null_target = Address(9)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      JumpInstruction{.target = Address(11)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(1)},
      JumpInstruction{.target = Address(11)},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(1)},
      JumpInstruction{.target = Address(11)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
  };
  return input;
}

[[nodiscard]] OrderingRecordDescriptor LookupRelationDescriptor() {
  OrderingRecordDescriptor descriptor = FullOrderingDescriptor();
  descriptor.relation_purpose = RelationPurpose::Lookup;
  return descriptor;
}

[[nodiscard]] ReadCursorDescriptor LookupCursorDescriptor() {
  return ReadCursorDescriptor{
      .root_page = RootPageNumber(0),
      .storage = CursorStorageKind::EphemeralIndex,
      .record_field_count = 2,
      .fields =
          {
              CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 0},
              CursorFieldSource{.kind = CursorFieldSourceKind::RecordField, .record_field = 1},
          },
      .index_columns = {},
      .relation = Relation(0),
  };
}

[[nodiscard]] ProgramInput LookupRelationInput() {
  ProgramInput input;
  input.register_count = 3;
  input.constants.push_back(SqlValue::Integer(1));
  input.symbols.emplace_back("BINARY");
  input.relations.push_back(LookupRelationDescriptor());
  input.cursors.push_back(LookupCursorDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenRelationInstruction{.relation = Relation(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      CheckRelationLookupInstruction{
          .relation = Relation(0), .ready_target = Address(8), .empty_target = Address(12)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(6),
      },
      SealRelationInstruction{.relation = Relation(0)},
      JumpInstruction{.target = Address(4)},
      SeekRelationPrefixInstruction{
          .cursor = Cursor(0), .first_key = Reg(0), .key_count = 1, .missing_target = Address(12)},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)},
      NextRelationPrefixInstruction{
          .cursor = Cursor(0), .first_key = Reg(0), .key_count = 1, .next_target = Address(9)},
      JumpInstruction{.target = Address(4)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      CloseRelationInstruction{.relation = Relation(0)},
      HaltInstruction{},
  };
  return input;
}

}  // namespace modern_sqlite::bytecode_test_support
