#include "modern_sqlite/bytecode/program.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/bytecode/program_pool.hpp"
#include "tests/support/invocation_once_program.hpp"

namespace modern_sqlite {
namespace {

using test_support::InvocationOnceCallableProgramInput;

[[nodiscard]] constexpr RegisterId Reg(std::uint32_t value) { return RegisterId(value); }
[[nodiscard]] constexpr CursorId Cursor(std::uint32_t value) { return CursorId(value); }
[[nodiscard]] constexpr WriteCursorId WriteCursor(std::uint32_t value) {
  return WriteCursorId(value);
}
[[nodiscard]] constexpr SorterId Sorter(std::uint32_t value) { return SorterId(value); }
[[nodiscard]] constexpr TopNId TopN(std::uint32_t value) { return TopNId(value); }
[[nodiscard]] constexpr RelationId Relation(std::uint32_t value) { return RelationId(value); }
[[nodiscard]] constexpr AggregateId Aggregate(std::uint32_t value) { return AggregateId(value); }
[[nodiscard]] constexpr RecordComparisonId RecordComparison(std::uint32_t value) {
  return RecordComparisonId(value);
}
[[nodiscard]] constexpr ParameterId Parameter(std::uint32_t value) { return ParameterId(value); }
[[nodiscard]] constexpr ConstantId Constant(std::uint32_t value) { return ConstantId(value); }
[[nodiscard]] constexpr SymbolId Symbol(std::uint32_t value) { return SymbolId(value); }
[[nodiscard]] constexpr CursorFieldId Field(std::uint32_t value) { return CursorFieldId(value); }
[[nodiscard]] constexpr InstructionAddress Address(std::uint32_t value) {
  return InstructionAddress(value);
}
[[nodiscard]] constexpr ProgramResourceCounts Resources(std::uint32_t registers,
                                                        std::uint32_t parameters = 0) {
  return ProgramResourceCounts{
      .registers = registers,
      .parameters = parameters,
  };
}

[[nodiscard]] ResultColumnMetadata IntegerResultColumn(std::string name = "value") {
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

TEST(BytecodeProgramTest, VerifiesStagedRecordsAndInitializedMovedFromValues) {
  const auto input = StagedRecordProgramInput();
  EXPECT_TRUE(BytecodeProgram::Create(input).has_value());
  EXPECT_EQ("encode_record", InstructionKindName(InstructionKindOf(input.instructions[1])));
  EXPECT_EQ("move", InstructionKindName(InstructionKindOf(input.instructions[2])));
}

TEST(BytecodeProgramTest, RejectsEmptyOverlappingAndOutOfBoundsRecordMoveRanges) {
  const std::array<Instruction, 6> malformed{
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 0, .output = Reg(1)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 1, .output = Reg(0)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 4, .output = Reg(1)},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(2), .count = 0},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(1), .count = 1},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(2), .count = 2},
  };
  for (const auto& instruction : malformed) {
    auto input = StagedRecordProgramInput();
    input.instructions[std::holds_alternative<MoveInstruction>(instruction) ? 2U : 1U] =
        instruction;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, rejected.error().code);
  }
  auto undefined = StagedRecordProgramInput();
  undefined.instructions[1] = CopyInstruction{.input = Reg(0), .output = Reg(2)};
  const auto rejected = VerifyProgram(undefined);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);
}

TEST(BytecodeProgramTest, SummarizesRecordStageAndMoveWritesThroughValueCalls) {
  auto input = StagedRecordProgramInput();
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(4), .end = Address(7)});
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      HaltInstruction{},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 1, .output = Reg(1)},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(2), .count = 1},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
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

TEST(BytecodeProgramTest, AllowsRecordStagingAndOwnerMovesInValueCoroutines) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 2;
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 1, .output = Reg(1)},
      MoveInstruction{.first_input = Reg(1), .first_output = Reg(0), .count = 1},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, TreatsMoveInputClearingAsACoroutineOwnershipWrite) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 3;
  input.instructions[3] =
      MoveInstruction{.first_input = Reg(0), .first_output = Reg(2), .count = 1};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, OwnsEncodedSorterAccessInReadCoroutines) {
  auto input = ScalarProgramInput();
  input.register_count = 2;
  input.result_columns.clear();
  input.symbols = {"BINARY"};
  input.sorters.push_back(OrderingRecordDescriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
  });
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(3),
      .end = Address(9),
      .first_output = Reg(0),
      .output_count = 0,
      .kind = CoroutineKind::Read,
  });
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(2)},
      HaltInstruction{},
      OpenSorterInstruction{.sorter = Sorter(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      EncodeRecordInstruction{.first_value = Reg(0), .value_count = 1, .output = Reg(1)},
      InsertEncodedSorterInstruction{.sorter = Sorter(0), .record = Reg(1)},
      CloseSorterInstruction{.sorter = Sorter(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, VerifiesValueCoroutineResumeYieldAndExhaustion) {
  auto input = ValueCoroutineProgramInput();
  const auto verified = VerifyProgram(input);
  ASSERT_TRUE(verified.has_value());
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  input.coroutines[0].entry = Address(0);
  ASSERT_EQ(1U, program->coroutines().size());
  EXPECT_EQ(Address(5), program->coroutine(CoroutineId{0}).entry);
}

TEST(BytecodeProgramTest, RejectsMalformedCoroutineRegionsAndControlOwners) {
  for (const auto descriptor : {CoroutineDescriptor{Address(0), Address(10), Reg(0), 1},
                                CoroutineDescriptor{Address(5), Address(5), Reg(0), 1},
                                CoroutineDescriptor{Address(5), Address(11), Reg(0), 1},
                                CoroutineDescriptor{Address(5), Address(10), Reg(1), 1}}) {
    auto input = ValueCoroutineProgramInput();
    input.coroutines[0] = descriptor;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidCoroutineDescriptor, rejected.error().code);
  }
  auto overlap = ValueCoroutineProgramInput();
  overlap.coroutines.push_back(overlap.coroutines[0]);
  const auto overlapping = VerifyProgram(overlap);
  ASSERT_FALSE(overlapping.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCoroutineDescriptor, overlapping.error().code);
  auto outside = ValueCoroutineProgramInput();
  outside.instructions[0] = YieldCoroutineInstruction{.coroutine = CoroutineId{0}};
  const auto yielded = VerifyProgram(outside);
  ASSERT_FALSE(yielded.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCoroutineControl, yielded.error().code);
  auto foreign = ValueCoroutineProgramInput();
  foreign.instructions[6] = YieldCoroutineInstruction{.coroutine = CoroutineId{1}};
  const auto reference = VerifyProgram(foreign);
  ASSERT_FALSE(reference.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCoroutine, reference.error().code);
}

TEST(BytecodeProgramTest, RequiresCoroutineInitializationAndCompleteYieldOutputs) {
  auto uninitialized = ValueCoroutineProgramInput();
  uninitialized.instructions[0] = JumpInstruction{.target = Address(1)};
  const auto resumed = VerifyProgram(uninitialized);
  ASSERT_FALSE(resumed.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedCoroutine, resumed.error().code);
  auto undefined = ValueCoroutineProgramInput();
  undefined.instructions[5] = JumpInstruction{.target = Address(6)};
  const auto missing_output = VerifyProgram(undefined);
  ASSERT_FALSE(missing_output.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, missing_output.error().code);
  auto reinitialized = ValueCoroutineProgramInput();
  reinitialized.coroutines[0].entry = Address(6);
  reinitialized.coroutines[0].end = Address(11);
  reinitialized.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(5)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(2)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto live = VerifyProgram(reinitialized);
  ASSERT_FALSE(live.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineStateConflict, live.error().code);
}

TEST(BytecodeProgramTest, KeepsUninitializedCoroutineAlternativesAtControlMerges) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 2;
  input.coroutines[0].entry = Address(7);
  input.coroutines[0].end = Address(10);
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(1), .target = Address(3)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(6)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(3)},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedCoroutine, rejected.error().code);
}

TEST(BytecodeProgramTest, ProtectsCoroutineOutputsFromCallerWrites) {
  auto input = ValueCoroutineProgramInput();
  input.instructions[3] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  EXPECT_EQ(0U, rejected.error().detail);
}

TEST(BytecodeProgramTest, TracksIndirectCallerWritesToCoroutineOwnedRegisters) {
  auto input = ValueCoroutineProgramInput();
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(10), .end = Address(12)});
  input.instructions[3] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
  input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, RequiresReinitializationAfterCoroutineCancellation) {
  auto input = ValueCoroutineProgramInput();
  input.instructions[0] = CancelCoroutineInstruction{.coroutine = CoroutineId{0}};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedCoroutine, rejected.error().code);
}

TEST(BytecodeProgramTest, RejectsReadingThePreviousYieldAtAnExhaustionTarget) {
  auto input = ValueCoroutineProgramInput();
  input.coroutines[0].end = Address(8);
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(3)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesEndOnlyCoroutineWithoutInventingAYieldingEdge) {
  ProgramInput input;
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(3), .end = Address(4), .first_output = Reg(0), .output_count = 0});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(2)},
      HaltInstruction{},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, KeepsShallowValueCoroutineOwnershipOutOfTheRetainedBudget) {
  ProgramInput input;
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(3), .end = Address(4), .first_output = Reg(0), .output_count = 0});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(2)},
      HaltInstruction{},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  ProgramLimits limits;
  limits.maximum_owned_bytes = sizeof(CoroutineDescriptor) + 4U * sizeof(Instruction);
  EXPECT_TRUE(BytecodeProgram::Create(input, limits).has_value());
}

TEST(BytecodeProgramTest, ChargesCoroutineAnalysisToExistingBudgets) {
  const auto input = ValueCoroutineProgramInput();
  const auto baseline = VerifyProgram(input);
  ASSERT_TRUE(baseline.has_value());
  ProgramLimits memory;
  memory.maximum_analysis_words = baseline->analysis_words - 1U;
  const auto bounded_memory = VerifyProgram(input, memory);
  ASSERT_FALSE(bounded_memory.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, bounded_memory.error().code);
  ProgramLimits work;
  work.maximum_analysis_edge_words = baseline->processed_edge_words - 1U;
  const auto bounded_work = VerifyProgram(input, work);
  ASSERT_FALSE(bounded_work.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, bounded_work.error().code);
}

TEST(BytecodeProgramTest, ResolvesCoroutineLabelsThroughTheCanonicalBuilder) {
  auto builder = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(builder.has_value());
  const auto entry = builder->CreateLabel();
  const auto last = builder->CreateLabel();
  const auto next = builder->CreateLabel();
  const auto exhausted = builder->CreateLabel();
  ASSERT_TRUE(entry && last && next && exhausted);
  const auto coroutine = builder->AddCoroutine(*entry, *last, Reg(0), 1);
  const auto constant = builder->AddConstant(SqlValue::Integer(42));
  ASSERT_TRUE(coroutine && constant);
  ASSERT_TRUE(builder->Append(InitCoroutineInstruction{.coroutine = *coroutine}));
  ASSERT_TRUE(builder->BindLabel(*next));
  ASSERT_TRUE(builder->EmitResumeCoroutine(*coroutine, *exhausted));
  ASSERT_TRUE(builder->Append(ResultRowInstruction{.first = Reg(0), .count = 1}));
  ASSERT_TRUE(builder->EmitJump(*next));
  ASSERT_TRUE(builder->BindLabel(*exhausted));
  ASSERT_TRUE(builder->Append(HaltInstruction{}));
  ASSERT_TRUE(builder->BindLabel(*entry));
  ASSERT_TRUE(builder->Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));
  ASSERT_TRUE(builder->Append(YieldCoroutineInstruction{.coroutine = *coroutine}));
  ASSERT_TRUE(builder->BindLabel(*last));
  ASSERT_TRUE(builder->Append(EndCoroutineInstruction{.coroutine = *coroutine}));
  const auto program = std::move(*builder).Build({IntegerResultColumn()});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(Address(5), program->coroutine(*coroutine).entry);
  EXPECT_EQ(Address(8), program->coroutine(*coroutine).end);
  EXPECT_EQ("resume_coroutine", InstructionKindName(InstructionKind::ResumeCoroutine));
}

TEST(BytecodeProgramTest, ResolvesOwnedCoroutineDestinationsThroughTheCanonicalBuilder) {
  auto builder = ProgramBuilder::Create({}, Resources(2));
  ASSERT_TRUE(builder.has_value());
  const auto entry = builder->CreateLabel();
  const auto last = builder->CreateLabel();
  const auto next = builder->CreateLabel();
  const auto exhausted = builder->CreateLabel();
  ASSERT_TRUE(entry && last && next && exhausted);
  const auto coroutine = builder->AddCoroutine(*entry, *last, Reg(0), 1);
  const auto constant = builder->AddConstant(SqlValue::Integer(42));
  ASSERT_TRUE(coroutine && constant);
  ASSERT_TRUE(builder->Append(InitCoroutineInstruction{.coroutine = *coroutine}));
  ASSERT_TRUE(builder->BindLabel(*next));
  ASSERT_TRUE(builder->EmitResumeCoroutine(*coroutine, *exhausted, Reg(1)));
  ASSERT_TRUE(builder->Append(ResultRowInstruction{.first = Reg(1), .count = 1}));
  ASSERT_TRUE(builder->EmitJump(*next));
  ASSERT_TRUE(builder->BindLabel(*exhausted));
  ASSERT_TRUE(builder->Append(HaltInstruction{}));
  ASSERT_TRUE(builder->BindLabel(*entry));
  ASSERT_TRUE(builder->Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));
  ASSERT_TRUE(builder->Append(YieldCoroutineInstruction{.coroutine = *coroutine}));
  ASSERT_TRUE(builder->BindLabel(*last));
  ASSERT_TRUE(builder->Append(EndCoroutineInstruction{.coroutine = *coroutine}));
  const auto program = std::move(*builder).Build({IntegerResultColumn()});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(Reg(1),
            std::get<ResumeCoroutineInstruction>(program->instructions()[1]).first_destination);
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

TEST(BytecodeProgramTest, KeepsCoroutineStorageAdmissionBehindItsReadCapabilityGate) {
  auto input = ValueCoroutineProgramInput();
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions[5] = OpenReadCursorInstruction{.cursor = Cursor(0)};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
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

TEST(BytecodeProgramTest, VerifiesReadCoroutineWithOwnedCursorAcrossYield) {
  const auto input = ReadCoroutineProgramInput();
  EXPECT_TRUE(VerifyProgram(input).has_value());
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(CoroutineId{0}, program->coroutine_owner(Cursor(0)));
  EXPECT_FALSE(program->coroutine_parent(CoroutineId{0}).has_value());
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

TEST(BytecodeProgramTest, AllowsReadOnlyCoroutineInputsWithoutOwningTheirCursor) {
  const auto input = BorrowingReadCoroutineProgramInput();
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_FALSE(program->coroutine_owner(Cursor(0)).has_value());
}

TEST(BytecodeProgramTest, RequiresPositionedCursorInputsAndForbidsBorrowedMutation) {
  auto unpositioned = BorrowingReadCoroutineProgramInput();
  unpositioned.instructions[1] = NullRowInstruction{.cursor = Cursor(0), .enabled = false};
  const auto missing = VerifyProgram(unpositioned);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, missing.error().code);
  const std::array<Instruction, 4> mutations{
      CloseCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0), .enabled = false},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(11)},
      SeekRowIdInstruction{.cursor = Cursor(0),
                           .key = Reg(0),
                           .missing_target = Address(12),
                           .mode = RowIdSeekMode::Equal},
  };
  for (const Instruction& mutation : mutations) {
    auto input = BorrowingReadCoroutineProgramInput();
    input.instructions[10] = mutation;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, PropagatesBorrowedCursorInputsThroughReadCalls) {
  auto input = BorrowingReadCoroutineProgramInput();
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(13), .end = Address(15), .kind = SubroutineKind::Read});
  input.instructions[10] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
  input.instructions.emplace_back(ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)});
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.instructions[1] = NullRowInstruction{.cursor = Cursor(0), .enabled = false};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, rejected.error().code);
}

TEST(BytecodeProgramTest, DoesNotExportPrivateCursorsToSiblingProducers) {
  auto input = ReadCoroutineProgramInput();
  input.register_count = 2;
  input.coroutines = {
      CoroutineDescriptor{.entry = Address(8),
                          .end = Address(16),
                          .first_output = Reg(0),
                          .output_count = 1,
                          .kind = CoroutineKind::Read},
      CoroutineDescriptor{.entry = Address(16),
                          .end = Address(19),
                          .first_output = Reg(1),
                          .output_count = 1,
                          .kind = CoroutineKind::Read},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(7)},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(7)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(14)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      CloseCursorInstruction{.cursor = Cursor(0)},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, rejected.error().code);
}

TEST(BytecodeProgramTest, AdmitsReadOnlyColumnAndDirectFunctionCursorInputs) {
  auto input = BorrowingReadCoroutineProgramInput();
  input.register_count = 2;
  input.instructions[10] =
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(0)};
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.symbols = {"typeof"};
  input.instructions[10] = CallColumnScalarInstruction{.function = Symbol(0),
                                                       .cursor = Cursor(0),
                                                       .field = Field(0),
                                                       .argument = Reg(1),
                                                       .output = Reg(0)};
  EXPECT_TRUE(VerifyProgram(input).has_value());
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

TEST(BytecodeProgramTest, AllowsReadOnlyAncestorRegisterInputsInNestedCoroutines) {
  EXPECT_TRUE(VerifyProgram(NestedRegisterInputProgramInput()).has_value());
}

TEST(BytecodeProgramTest, RequiresPrivateCaptureOwnershipOnEveryHelperActivationPath) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 3;
  input.coroutines = {
      CoroutineDescriptor{.entry = Address(6),
                          .end = Address(11),
                          .first_output = Reg(0),
                          .output_count = 1,
                          .kind = CoroutineKind::Read},
      CoroutineDescriptor{
          .entry = Address(16), .end = Address(19), .first_output = Reg(2), .output_count = 1},
  };
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(11), .end = Address(16), .kind = SubroutineKind::Read});
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(5)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(15)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      CopyInstruction{.input = Reg(1), .output = Reg(2)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);

  input.instructions[3] = ResultRowInstruction{.first = Reg(0), .count = 1};
  EXPECT_TRUE(VerifyProgram(input).has_value());

  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(19), .end = Address(22), .kind = SubroutineKind::Read});
  input.instructions[8] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
  input.instructions.emplace_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, RejectsWritesToAncestorRegistersFromNestedCoroutines) {
  auto input = NestedRegisterInputProgramInput();
  input.coroutines[1].end = Address(17);
  input.instructions.insert(input.instructions.begin() + 14,
                            LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)});
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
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

TEST(BytecodeProgramTest, RejectsSiblingPrivateInputsEvenWhenConstructedAtEntry) {
  const auto input = SiblingPrivateInputProgramInput();
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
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

TEST(BytecodeProgramTest, VerifiesInvocationOwnedOnceCallableAcrossCoroutineCallers) {
  const auto verified = VerifyProgram(InvocationOnceCallableProgramInput());
  ASSERT_TRUE(verified.has_value())
      << "verification error code=" << static_cast<int>(verified.error().code)
      << " detail=" << verified.error().detail;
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

TEST(BytecodeProgramTest, SharesInvocationStorageWithMainAndOutOfLineConstruction) {
  for (const bool out_of_line : {false, true}) {
    auto input = InvocationOnceCallableProgramInput();
    input.instructions[4] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
    if (out_of_line) {
      input = OutOfLineEntryConstants(std::move(input));
    }
    const auto verified = VerifyProgram(input);
    ASSERT_TRUE(verified.has_value())
        << "verification error code=" << static_cast<int>(verified.error().code);
  }
}

TEST(BytecodeProgramTest, RetainsOrdinaryOwnershipForNonuniqueOrWrongOnceGates) {
  for (const std::size_t variant : {0U, 1U, 2U}) {
    auto input = InvocationOnceCallableProgramInput();
    if (variant == 0U) {
      input.once_site_count = 0;
      input.instructions[18] = JumpInstruction{.target = Address(19)};
    } else if (variant == 1U) {
      input.instructions[4] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(5)};
    } else {
      input.instructions[18] =
          OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(19)};
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsOutsideAndConflictingInvocationWriters) {
  for (const std::size_t variant : {0U, 1U, 2U, 3U, 4U}) {
    auto input = InvocationOnceCallableProgramInput();
    if (variant == 4U) {
      input.instructions[4] =
          MoveInstruction{.first_input = Reg(0), .first_output = Reg(3), .count = 1};
    } else if (variant < 2U) {
      input.instructions[variant == 0U ? 4U : 10U] =
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)};
    } else {
      input.instructions[4] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
      const bool gated = variant == 3U;
      input.subroutines.push_back(
          SubroutineDescriptor{.entry = Address(21), .end = Address(gated ? 24U : 23U)});
      if (gated) {
        input.once_site_count = 2;
        input.instructions.emplace_back(
            OnceInstruction{.site = OnceId{1}, .already_seen_target = Address(23)});
      }
      input.instructions.emplace_back(
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsRowIdListWritesToSharedInvocationStorage) {
  for (const bool main_only : {false, true}) {
    auto input =
        main_only ? MainOnlyInvocationCallableProgramInput() : InvocationOnceCallableProgramInput();
    input.register_count = 5;
    input.constants.push_back(SqlValue::Integer(9));
    input.instructions[1] = JumpInstruction{.target = Address(21)};
    if (main_only) {
      input.instructions[3] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
    }
    input.instructions[4] = JumpInstruction{.target = Address(29)};
    input.instructions.emplace_back(ClearRowIdListInstruction{});
    input.instructions.emplace_back(
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(4)});
    input.instructions.emplace_back(AppendRowIdListInstruction{.input = Reg(4)});
    input.instructions.emplace_back(
        LoadConstantInstruction{.constant = Constant(2), .output = Reg(4)});
    input.instructions.emplace_back(AppendRowIdListInstruction{.input = Reg(4)});
    input.instructions.emplace_back(
        RewindRowIdListInstruction{.output = Reg(4), .empty_target = Address(30)});
    input.instructions.emplace_back(InitCoroutineInstruction{.coroutine = CoroutineId{0}});
    input.instructions.emplace_back(JumpInstruction{.target = Address(2)});
    input.instructions.emplace_back(
        NextRowIdListInstruction{.output = Reg(0), .next_target = Address(31)});
    input.instructions.emplace_back(HaltInstruction{});
    input.instructions.emplace_back(CancelCoroutineInstruction{.coroutine = CoroutineId{0}});
    input.instructions.emplace_back(JumpInstruction{.target = Address(5)});
    const auto verified = VerifyProgram(input);
    ASSERT_EQ(main_only, verified.has_value());
    if (!main_only) {
      EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, verified.error().code);
      EXPECT_EQ(0U, verified.error().detail);
    }
  }
}

TEST(BytecodeProgramTest, RestoresFailedInvocationEffectsThroughOrdinaryCallers) {
  auto input = InvocationOnceCallableProgramInput();
  input.instructions[4] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)};
  input.instructions[10] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(21), .end = Address(23)});
  input.instructions.emplace_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, PreservesLegacyMainOnlyInvocationFallbacks) {
  for (const bool reentry : {false, true}) {
    auto input = MainOnlyInvocationCallableProgramInput();
    if (!reentry) {
      input.instructions[8] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)};
    } else {
      input.register_count = 5;
      input.parameter_count = 1;
      input.instructions[9] = JumpInstruction{.target = Address(21)};
      input.instructions.emplace_back(CancelCoroutineInstruction{.coroutine = CoroutineId{0}});
      input.instructions.emplace_back(
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(4)});
      input.instructions.emplace_back(JumpIfInstruction{
          .condition = JumpCondition::IfTrue, .input = Reg(4), .target = Address(0)});
      input.instructions.emplace_back(HaltInstruction{});
    }
    const auto verified = VerifyProgram(input);
    ASSERT_TRUE(verified.has_value())
        << "verification error code=" << static_cast<int>(verified.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsReentryIntoSharedInvocationConstruction) {
  auto input = InvocationOnceCallableProgramInput();
  input.register_count = 5;
  input.parameter_count = 1;
  input.instructions[9] = JumpInstruction{.target = Address(21)};
  input.instructions.emplace_back(
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(4)});
  input.instructions.emplace_back(
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(4), .target = Address(0)});
  input.instructions.emplace_back(HaltInstruction{});
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, KeepsCoroutineOutputsSeparateFromInvocationStorage) {
  for (const bool overlaps : {false, true}) {
    auto input = InvocationOnceCallableProgramInput();
    input.register_count = 5;
    input.instructions[9] = JumpInstruction{.target = Address(21)};
    input.instructions.emplace_back(InitCoroutineInstruction{.coroutine = CoroutineId{2}});
    input.instructions.emplace_back(
        ResumeCoroutineInstruction{.coroutine = CoroutineId{2}, .exhausted_target = Address(23)});
    input.instructions.emplace_back(HaltInstruction{});
    input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{2}});
    input.coroutines.push_back(CoroutineDescriptor{.entry = Address(24),
                                                   .end = Address(25),
                                                   .first_output = Reg(overlaps ? 0U : 4U),
                                                   .output_count = 1});
    const auto verified = VerifyProgram(input);
    ASSERT_EQ(!overlaps, verified.has_value());
    if (overlaps) {
      EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, verified.error().code);
    }
  }
}

TEST(BytecodeProgramTest, KeepsMovingAndNestedInvocationBodiesUnderOrdinaryOwnership) {
  for (const std::size_t variant : {0U, 1U, 2U}) {
    auto input = InvocationOnceCallableProgramInput();
    if (variant == 0U) {
      input.instructions[19] =
          MoveInstruction{.first_input = Reg(0), .first_output = Reg(3), .count = 1};
    } else if (variant == 1U) {
      input.instructions[19] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
      input.subroutines.push_back(SubroutineDescriptor{.entry = Address(21), .end = Address(23)});
      input.instructions.emplace_back(
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
    } else {
      input.subroutines[0].kind = SubroutineKind::Read;
      input.subroutines[0].end = Address(23);
      input.coroutines[0].kind = CoroutineKind::Read;
      input.coroutines[1].kind = CoroutineKind::Read;
      input.instructions[18] =
          OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(22)};
      input.instructions[19] = InitCoroutineInstruction{.coroutine = CoroutineId{2}};
      input.instructions[20] =
          ResumeCoroutineInstruction{.coroutine = CoroutineId{2}, .exhausted_target = Address(21)};
      input.instructions.emplace_back(
          LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
      input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{2}});
      input.coroutines.push_back(CoroutineDescriptor{
          .entry = Address(23), .end = Address(24), .first_output = Reg(3), .output_count = 0});
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, InvocationOwnershipDoesNotInitializeValuesOrGrantPrivateCaptures) {
  auto undefined = InvocationOnceCallableProgramInput();
  undefined.instructions[0] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(3)};
  const auto missing = VerifyProgram(undefined);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, missing.error().code);

  auto captured = OutOfLineEntryConstants(InvocationOnceCallableProgramInput());
  captured.register_count = 6;
  captured.instructions.insert(captured.instructions.end() - 1,
                               LoadConstantInstruction{.constant = Constant(1), .output = Reg(5)});
  captured.instructions[10] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(5)};
  captured.instructions[19] = CopyInstruction{.input = Reg(5), .output = Reg(0)};
  const auto private_input = VerifyProgram(captured);
  ASSERT_FALSE(private_input.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, private_input.error().code);
}

TEST(BytecodeProgramTest, PreservesPrivateReadCapabilityReturnsForInvocationCallables) {
  auto input = InvocationOnceCallableProgramInput();
  input.subroutines[0].kind = SubroutineKind::Read;
  input.subroutines[0].end = Address(24);
  input.coroutines[0].kind = CoroutineKind::Read;
  input.coroutines[1].kind = CoroutineKind::Read;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions.resize(19);
  input.instructions[18] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(23)};
  input.instructions.emplace_back(OpenReadCursorInstruction{.cursor = Cursor(0)});
  input.instructions.emplace_back(NullRowInstruction{.cursor = Cursor(0)});
  input.instructions.emplace_back(ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)});
  input.instructions.emplace_back(CloseCursorInstruction{.cursor = Cursor(0)});
  input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  ASSERT_TRUE(VerifyProgram(input).has_value());
  input.instructions[22] = CopyInstruction{.input = Reg(0), .output = Reg(0)};
  const auto unclosed = VerifyProgram(input);
  ASSERT_FALSE(unclosed.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorStateConflict, unclosed.error().code);
}

TEST(BytecodeProgramTest, KeepsInvocationSitesAndRegisterEffectsAcrossBitmapWords) {
  auto input = InvocationOnceCallableProgramInput();
  input.register_count = 74;
  input.once_site_count = 66;
  input.instructions[0] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(70)};
  input.instructions[11] = CopyInstruction{.input = Reg(70), .output = Reg(1)};
  input.instructions[15] = CopyInstruction{.input = Reg(70), .output = Reg(2)};
  input.instructions[18] = OnceInstruction{.site = OnceId{65}, .already_seen_target = Address(20)};
  input.instructions[19] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(70)};
  input.instructions[9] = JumpInstruction{.target = Address(21)};
  for (std::uint32_t site = 0; site < 65U; ++site) {
    input.instructions.emplace_back(
        OnceInstruction{.site = OnceId{site}, .already_seen_target = Address(22U + site)});
  }
  input.instructions.emplace_back(HaltInstruction{});
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, ChargesInvocationProofAndOrdinaryFallbackToExistingBudgets) {
  for (const bool fallback : {false, true}) {
    auto input =
        fallback ? MainOnlyInvocationCallableProgramInput() : InvocationOnceCallableProgramInput();
    if (fallback) {
      input.instructions[8] = LoadConstantInstruction{.constant = Constant(1), .output = Reg(0)};
    }
    const auto baseline = VerifyProgram(input);
    ASSERT_TRUE(baseline.has_value());
    ProgramLimits memory;
    memory.maximum_analysis_words = baseline->analysis_words;
    EXPECT_TRUE(VerifyProgram(input, memory).has_value());
    --memory.maximum_analysis_words;
    const auto memory_failure = VerifyProgram(input, memory);
    ASSERT_FALSE(memory_failure.has_value());
    EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, memory_failure.error().code);
    ProgramLimits work;
    work.maximum_analysis_edge_words = baseline->processed_edge_words;
    EXPECT_TRUE(VerifyProgram(input, work).has_value());
    --work.maximum_analysis_edge_words;
    const auto work_failure = VerifyProgram(input, work);
    ASSERT_FALSE(work_failure.has_value());
    EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, work_failure.error().code);
  }
}

TEST(BytecodeProgramTest, ConstructsPrivateCoroutineCacheSlotsAtTheMainEntry) {
  EXPECT_TRUE(VerifyProgram(PrivateCacheCoroutineProgramInput()).has_value());
}

TEST(BytecodeProgramTest, ConstructsPrivateCoroutineCacheSlotsThroughTheEntryJump) {
  const auto input = OutOfLineEntryConstants(PrivateCacheCoroutineProgramInput());
  const auto verified = VerifyProgram(input);
  ASSERT_TRUE(verified.has_value())
      << "verification error code=" << static_cast<int>(verified.error().code);
}

TEST(BytecodeProgramTest, RejectsReentryIntoOutOfLinePrivateConstruction) {
  for (const std::uint32_t target : {0U, 10U, 11U}) {
    SCOPED_TRACE(target);
    auto input = OutOfLineEntryConstants(PrivateCacheCoroutineProgramInput());
    input.instructions.back() = LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)};
    input.instructions.emplace_back(JumpInstruction{.target = Address(1)});
    ASSERT_TRUE(VerifyProgram(input).has_value());
    input.instructions[3] = CancelCoroutineInstruction{.coroutine = CoroutineId{0}};
    input.instructions[4] = JumpInstruction{.target = Address(target)};
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsOutsideFallthroughIntoEntryConstruction) {
  auto body = PrivateCacheCoroutineProgramInput();
  body.instructions.emplace_back(CancelCoroutineInstruction{.coroutine = CoroutineId{0}});
  auto input = OutOfLineEntryConstants(std::move(body));
  input.instructions[4] = JumpInstruction{.target = Address(10)};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, KeepsOutOfLineConstructionWithinPrivateOwnership) {
  for (const bool constructs_output : {false, true}) {
    SCOPED_TRACE(constructs_output);
    auto input = OutOfLineEntryConstants(PrivateCacheCoroutineProgramInput());
    if (constructs_output) {
      std::get<LoadConstantInstruction>(input.instructions[10]).output = Reg(0);
      input.instructions[6] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
    } else {
      input.instructions[3] = ResultRowInstruction{.first = Reg(1), .count = 1};
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
  const auto sibling = VerifyProgram(OutOfLineEntryConstants(SiblingPrivateInputProgramInput()));
  ASSERT_FALSE(sibling.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, sibling.error().code);
}

TEST(BytecodeProgramTest, RequiresConstantConstructionAndTheCanonicalReturn) {
  for (const bool nonconstant : {false, true}) {
    SCOPED_TRACE(nonconstant);
    auto input = OutOfLineEntryLoopProgramInput();
    ASSERT_TRUE(VerifyProgram(input).has_value());
    if (nonconstant) {
      input.parameter_count = 1;
      input.instructions[12] =
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(1)};
    } else {
      input.instructions.back() = JumpInstruction{.target = Address(2)};
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
  auto private_target = OutOfLineEntryLoopProgramInput();
  private_target.instructions[0] = JumpInstruction{.target = private_target.coroutines[0].entry};
  const auto rejected = VerifyProgram(private_target);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
}

TEST(BytecodeProgramTest, ChargesWorkForUnrecognizedOutOfLineCandidates) {
  const auto make_input = [](bool constants) {
    auto input = OutOfLineEntryLoopProgramInput();
    input.parameter_count = 1;
    std::get<LoadConstantInstruction>(input.instructions[9]).output = Reg(0);
    input.instructions.back() = JumpInstruction{.target = Address(2)};
    if (!constants) {
      input.instructions[12] =
          LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(1)};
    }
    return input;
  };
  const auto parameter = make_input(false);
  const auto constants = make_input(true);
  const auto short_inspection = VerifyProgram(parameter);
  const auto long_inspection = VerifyProgram(constants);
  ASSERT_TRUE(short_inspection.has_value());
  ASSERT_TRUE(long_inspection.has_value());
  EXPECT_EQ(short_inspection->processed_edge_words + 2U, long_inspection->processed_edge_words);
  ProgramLimits limits;
  limits.maximum_analysis_edge_words = short_inspection->processed_edge_words;
  EXPECT_TRUE(VerifyProgram(parameter, limits).has_value());
  const auto rejected = VerifyProgram(constants, limits);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, rejected.error().code);
}

TEST(BytecodeProgramTest, ConstructsNestedCoroutineCachesWithoutOutsidePrivateReads) {
  for (const bool calls_helper : {false, true}) {
    SCOPED_TRACE(calls_helper);
    auto input = NestedRegisterInputProgramInput();
    input.register_count = 4;
    input.coroutines[0].entry = Address(6);
    input.coroutines[0].end = Address(14);
    input.coroutines[1].entry = Address(14);
    input.coroutines[1].end = Address(18);
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(3)},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(5)},
        ResultRowInstruction{.first = Reg(0), .count = 1},
        JumpInstruction{.target = Address(2)},
        HaltInstruction{},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        InitCoroutineInstruction{.coroutine = CoroutineId{1}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(13)},
        CopyInstruction{.input = Reg(2), .output = Reg(0)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
        CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
        CopyInstruction{.input = Reg(3), .output = Reg(2)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(3)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
        EndCoroutineInstruction{.coroutine = CoroutineId{1}},
    };
    if (calls_helper) {
      input.subroutines.push_back(SubroutineDescriptor{.entry = Address(18), .end = Address(20)});
      input.instructions[14] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
      input.instructions.emplace_back(CopyInstruction{.input = Reg(3), .output = Reg(2)});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
    }
    EXPECT_TRUE(VerifyProgram(input).has_value());
  }
}

TEST(BytecodeProgramTest, KeepsPrivateCacheConstructionAndReadsInsideTheirLifetime) {
  for (const std::size_t variant : {0U, 1U, 2U, 3U}) {
    auto input = PrivateCacheCoroutineProgramInput();
    if (variant == 0U) {
      std::swap(input.instructions[0], input.instructions[1]);
    } else if (variant == 1U) {
      input.parameter_count = 1;
      input.instructions[0] =
          LoadParameterInstruction{.parameter = ParameterId{0}, .output = Reg(1)};
    } else if (variant == 2U) {
      input.instructions[3] = ResultRowInstruction{.first = Reg(1), .count = 1};
    } else {
      input.instructions[4] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)};
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsReenteringThePrivateConstructorPrologue) {
  auto input = PrivateCacheCoroutineProgramInput();
  input.coroutines[0].entry = Address(7);
  input.coroutines[0].end = Address(11);
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(6)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      JumpInstruction{.target = Address(0)},
      HaltInstruction{},
      CopyInstruction{.input = Reg(1), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, KeepsPublishedOutputsOutOfPrivateConstruction) {
  auto input = PrivateCacheCoroutineProgramInput();
  std::get<LoadConstantInstruction>(input.instructions[0]).output = Reg(0);
  input.instructions[6] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, RejectsOwnedDestinationAliasesAndProducerPrivateWrites) {
  for (const RegisterId destination : {Reg(0), Reg(2)}) {
    auto input = ValueCoroutineProgramInput();
    input.register_count = 2;
    std::get<ResumeCoroutineInstruction>(input.instructions[1]).first_destination = destination;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, rejected.error().code);
  }
  auto private_write = ValueCoroutineProgramInput();
  private_write.register_count = 3;
  std::get<ResumeCoroutineInstruction>(private_write.instructions[1]).first_destination = Reg(2);
  private_write.instructions[7] =
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)};
  const auto rejected = VerifyProgram(private_write);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, NeverResurrectsAnOwnedDestinationAtPrivateExhaustion) {
  for (const bool constant : {false, true}) {
    auto input = ValueCoroutineProgramInput();
    input.register_count = 3;
    input.parameter_count = constant ? 0U : 1U;
    input.coroutines[0].entry = Address(9);
    input.coroutines[0].end = Address(12);
    input.subroutines.push_back(
        SubroutineDescriptor{.entry = Address(4), .end = Address(9), .kind = SubroutineKind::Read});
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(2), .count = 1},
        HaltInstruction{},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                   .exhausted_target = Address(7),
                                   .first_destination = Reg(1)},
        JumpInstruction{.target = Address(5)},
        CopyInstruction{.input = Reg(1), .output = Reg(2)},
        ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
    };
    if (!constant) {
      input.instructions[0] =
          LoadParameterInstruction{.parameter = ParameterId{0}, .output = Reg(1)};
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, KeepsConstructorAssumptionsOutOfReturnedDefinitions) {
  for (const bool reads_receiver : {false, true}) {
    SCOPED_TRACE(reads_receiver);
    auto input = ValueCoroutineProgramInput();
    input.register_count = 3;
    input.coroutines[0].entry = Address(6);
    input.coroutines[0].end = Address(7);
    input.subroutines.push_back(
        SubroutineDescriptor{.entry = Address(7), .end = Address(reads_receiver ? 9U : 8U)});
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                   .exhausted_target = Address(3),
                                   .first_destination = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(reads_receiver ? 2U : 1U), .count = 1},
        HaltInstruction{},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
    };
    if (reads_receiver) {
      input.instructions.emplace_back(CopyInstruction{.input = Reg(1), .output = Reg(2)});
    }
    input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
    const auto rejected = VerifyProgram(input);
    EXPECT_FALSE(rejected.has_value());
    if (!rejected.has_value()) {
      EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);
    }
  }
}

TEST(BytecodeProgramTest, PropagatesReceiverExhaustionThroughOrdinaryCalls) {
  for (const bool nested_call : {false, true}) {
    SCOPED_TRACE(nested_call);
    auto input = ValueCoroutineProgramInput();
    input.register_count = 2;
    input.parameter_count = 1;
    input.coroutines[0].entry = Address(8);
    input.coroutines[0].end = Address(11);
    input.subroutines.push_back(
        SubroutineDescriptor{.entry = Address(4), .end = Address(8), .kind = SubroutineKind::Read});
    input.instructions = {
        LoadParameterInstruction{.parameter = ParameterId{0}, .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(1), .count = 1},
        HaltInstruction{},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                   .exhausted_target = Address(7),
                                   .first_destination = Reg(1)},
        JumpInstruction{.target = Address(5)},
        ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
    };
    if (nested_call) {
      input.subroutines.push_back(SubroutineDescriptor{
          .entry = Address(11), .end = Address(13), .kind = SubroutineKind::Read});
      input.instructions[1] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
      input.instructions.emplace_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
    }
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);

    input.instructions = {
        LoadParameterInstruction{.parameter = ParameterId{0}, .output = Reg(1)},
        CallSubroutineInstruction{.subroutine = SubroutineId{0}},
        ResultRowInstruction{.first = Reg(1), .count = 1},
        HaltInstruction{},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0},
                                   .exhausted_target = Address(7),
                                   .first_destination = Reg(1)},
        JumpInstruction{.target = Address(5)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
    };
    input.subroutines[0].end = Address(9);
    input.coroutines[0].entry = Address(9);
    input.coroutines[0].end = Address(12);
    if (nested_call) {
      input.subroutines[1].entry = Address(12);
      input.subroutines[1].end = Address(14);
      input.instructions[1] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
      input.instructions.emplace_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
      input.instructions.emplace_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
    }
    EXPECT_TRUE(VerifyProgram(input).has_value());
  }
}

TEST(BytecodeProgramTest, KeepsAnEndOnlyOwnedDestinationUndefined) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 2;
  input.coroutines[0].entry = Address(5);
  input.coroutines[0].end = Address(6);
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{
          .coroutine = CoroutineId{0}, .exhausted_target = Address(3), .first_destination = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, rejected.error().code);
}

TEST(BytecodeProgramTest, AllowsAnEmptyOwnedDestinationForAnEndOnlyStream) {
  ProgramInput input;
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(3), .end = Address(4), .first_output = Reg(0), .output_count = 0});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{
          .coroutine = CoroutineId{0}, .exhausted_target = Address(2), .first_destination = Reg(0)},
      HaltInstruction{},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, ChargesRetainedCoroutineCancellationOwnershipToOwnedBytes) {
  const auto input = ReadCoroutineProgramInput();
  const auto baseline = VerifyProgram(input);
  ASSERT_TRUE(baseline.has_value());
  ProgramLimits exact;
  exact.maximum_owned_bytes = baseline->owned_bytes;
  EXPECT_TRUE(BytecodeProgram::Create(input, exact).has_value());
  --exact.maximum_owned_bytes;
  const auto rejected = BytecodeProgram::Create(input, exact);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::OwnedBytesLimitExceeded, rejected.error().code);
}

TEST(BytecodeProgramTest, RejectsCoroutineResourceEscapeAndUnclosedEnd) {
  auto escaped = ReadCoroutineProgramInput();
  escaped.instructions[2] = CloseCursorInstruction{.cursor = Cursor(0)};
  const auto cross_owner = VerifyProgram(escaped);
  ASSERT_FALSE(cross_owner.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, cross_owner.error().code);
  auto open = ReadCoroutineProgramInput();
  open.instructions[10] = JumpInstruction{.target = Address(11)};
  const auto unclosed = VerifyProgram(open);
  ASSERT_FALSE(unclosed.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorStateConflict, unclosed.error().code);
}

TEST(BytecodeProgramTest, ReusesValueCallEffectsInsideCoroutineRegisterOwnership) {
  auto input = ValueCoroutineProgramInput();
  input.coroutines[0].end = Address(8);
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(8), .end = Address(10)});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(4)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.instructions[3] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
  const auto overwritten = VerifyProgram(input);
  ASSERT_FALSE(overwritten.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, overwritten.error().code);
}

TEST(BytecodeProgramTest, RequiresPrivateReadCallsToStopTheirOwnedCoroutines) {
  auto input = ValueCoroutineProgramInput();
  input.register_count = 2;
  input.coroutines[0].entry = Address(10);
  input.coroutines[0].end = Address(13);
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(3), .end = Address(10), .kind = SubroutineKind::Read});
  input.instructions = {
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(9)},
      CopyInstruction{.input = Reg(0), .output = Reg(1)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.instructions[7] = JumpInstruction{.target = Address(8)};
  const auto live = VerifyProgram(input);
  ASSERT_FALSE(live.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineStateConflict, live.error().code);
}

TEST(BytecodeProgramTest, RequiresCoroutineChildrenStoppedAtEndAndOneControlOwner) {
  ProgramInput input;
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(42));
  input.coroutines = {
      CoroutineDescriptor{Address(4), Address(10), Reg(0), 1},
      CoroutineDescriptor{Address(10), Address(13), Reg(1), 1},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(3)},
      JumpInstruction{.target = Address(1)},
      HaltInstruction{},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(9)},
      CopyInstruction{.input = Reg(1), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto live = VerifyProgram(input);
  ASSERT_FALSE(live.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineStateConflict, live.error().code);
  input.instructions[8] = CancelCoroutineInstruction{.coroutine = CoroutineId{1}};
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.instructions[3] = CancelCoroutineInstruction{.coroutine = CoroutineId{1}};
  const auto escaped = VerifyProgram(input);
  ASSERT_FALSE(escaped.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCoroutineControl, escaped.error().code);
}

TEST(BytecodeProgramTest, ValueCoroutineCannotAcquireReadCapabilityIndirectly) {
  auto input = ValueCoroutineProgramInput();
  input.coroutines.push_back(CoroutineDescriptor{
      .entry = Address(10),
      .end = Address(11),
      .first_output = Reg(0),
      .output_count = 0,
      .kind = CoroutineKind::Read,
  });
  input.instructions[5] = InitCoroutineInstruction{.coroutine = CoroutineId{1}};
  input.instructions.emplace_back(EndCoroutineInstruction{.coroutine = CoroutineId{1}});
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCoroutineControl, rejected.error().code);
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

TEST(BytecodeProgramTest, ChargesEveryNestedCoroutineCancellationVisitToAnalysisWork) {
  constexpr std::uint32_t kCoroutineCount = 8;
  const auto cancelled = VerifyProgram(NestedEndCoroutineProgramInput(kCoroutineCount, true));
  const auto ended = VerifyProgram(NestedEndCoroutineProgramInput(kCoroutineCount, false));
  ASSERT_TRUE(cancelled.has_value());
  ASSERT_TRUE(ended.has_value());
  constexpr std::size_t kCancellationVisits = kCoroutineCount * (kCoroutineCount - 1U);
  EXPECT_GE(cancelled->processed_edge_words, ended->processed_edge_words + kCancellationVisits);
}

TEST(BytecodeProgramTest, KeepsCoroutineSubtreesIndependentOfDescriptorOrderAndSiblingRoots) {
  ProgramInput input;
  input.coroutines = {
      CoroutineDescriptor{Address(12), Address(13), Reg(0), 0},
      CoroutineDescriptor{Address(13), Address(14), Reg(0), 0},
      CoroutineDescriptor{Address(5), Address(12), Reg(0), 0},
      CoroutineDescriptor{Address(14), Address(15), Reg(0), 0},
  };
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{2}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{2}, .exhausted_target = Address(2)},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(4)},
      HaltInstruction{},
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(7)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{3}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{3}, .exhausted_target = Address(10)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{3}},
      EndCoroutineInstruction{.coroutine = CoroutineId{2}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
      EndCoroutineInstruction{.coroutine = CoroutineId{3}},
  };
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  for (std::uint32_t parent = 0; parent < input.coroutines.size(); ++parent) {
    for (std::uint32_t child = 0; child < input.coroutines.size(); ++child) {
      EXPECT_EQ(parent == child || (parent == 2U && (child == 0U || child == 3U)),
                program->coroutine_contains(CoroutineId{parent}, CoroutineId{child}));
    }
  }
}

TEST(BytecodeProgramTest, DoesNotTreatOrdinaryReadCalleeCoroutineOwnersAsLexicalDescendants) {
  ProgramInput input;
  input.coroutines = {
      CoroutineDescriptor{Address(3), Address(5), Reg(0), 0, CoroutineKind::Read},
      CoroutineDescriptor{Address(9), Address(10), Reg(0), 0},
  };
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(5), .end = Address(9), .kind = SubroutineKind::Read});
  input.instructions = {
      InitCoroutineInstruction{.coroutine = CoroutineId{0}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(2)},
      HaltInstruction{},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
      InitCoroutineInstruction{.coroutine = CoroutineId{1}},
      ResumeCoroutineInstruction{.coroutine = CoroutineId{1}, .exhausted_target = Address(7)},
      CancelCoroutineInstruction{.coroutine = CoroutineId{1}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{1}},
  };
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_FALSE(program->coroutine_parent(CoroutineId{0}).has_value());
  EXPECT_FALSE(program->coroutine_parent(CoroutineId{1}).has_value());
  EXPECT_FALSE(program->coroutine_contains(CoroutineId{0}, CoroutineId{1}));
  EXPECT_FALSE(program->coroutine_contains(CoroutineId{1}, CoroutineId{0}));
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

TEST(BytecodeProgramTest, VerifiesSharedValueSubroutineWithoutMergingPrivateCallerRegisters) {
  const ProgramInput input = SharedValueSubroutineInput();
  auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(1U, program->subroutines().size());
  EXPECT_EQ(1U, program->verification_metrics().maximum_subroutine_depth);
  EXPECT_EQ(13U, program->verification_metrics().reachable_instruction_count);
}

TEST(BytecodeProgramTest, RejectsMalformedSubroutineRegionsAndReferences) {
  for (const SubroutineDescriptor region :
       {SubroutineDescriptor{.entry = Address(0), .end = Address(13)},
        SubroutineDescriptor{.entry = Address(11), .end = Address(11)},
        SubroutineDescriptor{.entry = Address(12), .end = Address(11)},
        SubroutineDescriptor{.entry = Address(11), .end = Address(14)}}) {
    auto input = SharedValueSubroutineInput();
    input.subroutines[0] = region;
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineDescriptor, rejected.error().code);
  }
  auto overlap = SharedValueSubroutineInput();
  overlap.subroutines.push_back(overlap.subroutines[0]);
  const auto overlapping = BytecodeProgram::Create(overlap);
  ASSERT_FALSE(overlapping.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineDescriptor, overlapping.error().code);
  for (const Instruction instruction :
       {Instruction{CallSubroutineInstruction{.subroutine = SubroutineId{1}}},
        Instruction{ReturnSubroutineInstruction{.subroutine = SubroutineId{1}}}}) {
    auto input = SharedValueSubroutineInput();
    input.instructions[4] = instruction;
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutine, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsCrossRegionControlAndSubroutineCapabilityUse) {
  for (const Instruction instruction :
       {Instruction{JumpInstruction{.target = Address(10)}}, Instruction{HaltInstruction{}},
        Instruction{ResultRowInstruction{.first = Reg(1), .count = 1}},
        Instruction{OpenReadCursorInstruction{.cursor = Cursor(0)}}}) {
    auto input = SharedValueSubroutineInput();
    input.cursors.push_back(RowIdCursorDescriptor());
    input.instructions[11] = instruction;
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
  }
  auto entered = SharedValueSubroutineInput();
  entered.instructions[6] = JumpInstruction{.target = Address(11)};
  const auto cross_entry = BytecodeProgram::Create(entered);
  ASSERT_FALSE(cross_entry.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, cross_entry.error().code);
  auto main_return = SharedValueSubroutineInput();
  main_return.instructions[4] = ReturnSubroutineInstruction{.subroutine = SubroutineId{0}};
  const auto returned = BytecodeProgram::Create(main_return);
  ASSERT_FALSE(returned.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, returned.error().code);
}

TEST(BytecodeProgramTest, RequiresSubroutineInputsAndOnlyPublishesDefiniteOutputs) {
  auto missing = SharedValueSubroutineInput();
  missing.instructions[1] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  const auto input_rejected = BytecodeProgram::Create(missing);
  ASSERT_FALSE(input_rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, input_rejected.error().code);
  EXPECT_EQ(1U, input_rejected.error().detail);

  auto conditional = SharedValueSubroutineInput();
  conditional.subroutines[0].end = Address(15);
  conditional.instructions[11] =
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(14)};
  conditional.instructions[12] = CopyInstruction{.input = Reg(1), .output = Reg(4)};
  conditional.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  conditional.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  ASSERT_TRUE(BytecodeProgram::Create(conditional).has_value());
  conditional.instructions[5] = ResultRowInstruction{.first = Reg(4), .count = 1};
  conditional.instructions[9] = ResultRowInstruction{.first = Reg(4), .count = 1};
  const auto output_rejected = BytecodeProgram::Create(conditional);
  ASSERT_FALSE(output_rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, output_rejected.error().code);
  EXPECT_EQ(4U, output_rejected.error().detail);
}

TEST(BytecodeProgramTest, RejectsRecursiveUncalledAndNonreturningSubroutines) {
  auto recursive = SharedValueSubroutineInput();
  recursive.instructions[11] = CallSubroutineInstruction{.subroutine = SubroutineId{0}};
  const auto cycle = BytecodeProgram::Create(recursive);
  ASSERT_FALSE(cycle.has_value());
  EXPECT_EQ(ProgramErrorCode::RecursiveSubroutine, cycle.error().code);
  auto uncalled = SharedValueSubroutineInput();
  uncalled.instructions[4] = CopyInstruction{.input = Reg(1), .output = Reg(4)};
  uncalled.instructions[8] = CopyInstruction{.input = Reg(1), .output = Reg(4)};
  const auto unused = BytecodeProgram::Create(uncalled);
  ASSERT_FALSE(unused.has_value());
  EXPECT_EQ(ProgramErrorCode::UnreachableInstruction, unused.error().code);
  auto looping = SharedValueSubroutineInput();
  looping.subroutines[0].end = Address(12);
  looping.instructions.pop_back();
  looping.instructions[11] = JumpInstruction{.target = Address(11)};
  const auto no_return = BytecodeProgram::Create(looping);
  ASSERT_FALSE(no_return.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, no_return.error().code);
}

TEST(BytecodeProgramTest, ChargesSubroutineSummariesToExistingAnalysisBudgets) {
  const auto input = SharedValueSubroutineInput();
  const auto baseline = VerifyProgram(input);
  ASSERT_TRUE(baseline.has_value());
  ProgramLimits memory;
  memory.maximum_analysis_words = baseline->analysis_words;
  EXPECT_TRUE(VerifyProgram(input, memory).has_value());
  --memory.maximum_analysis_words;
  const auto exhausted_memory = VerifyProgram(input, memory);
  ASSERT_FALSE(exhausted_memory.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, exhausted_memory.error().code);
  ProgramLimits work;
  work.maximum_analysis_edge_words = baseline->processed_edge_words;
  EXPECT_TRUE(VerifyProgram(input, work).has_value());
  --work.maximum_analysis_edge_words;
  const auto exhausted_work = VerifyProgram(input, work);
  ASSERT_FALSE(exhausted_work.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, exhausted_work.error().code);
}

TEST(BytecodeProgramTest, RejectsMutualCallsAndMismatchedReturns) {
  ProgramInput input;
  input.subroutines = {
      SubroutineDescriptor{.entry = Address(2), .end = Address(4)},
      SubroutineDescriptor{.entry = Address(4), .end = Address(6)},
  };
  input.instructions = {
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      HaltInstruction{},
      CallSubroutineInstruction{.subroutine = SubroutineId{1}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{1}},
  };
  const auto cycle = BytecodeProgram::Create(input);
  ASSERT_FALSE(cycle.has_value());
  EXPECT_EQ(ProgramErrorCode::RecursiveSubroutine, cycle.error().code);
  input.instructions[3] = ReturnSubroutineInstruction{.subroutine = SubroutineId{1}};
  const auto returned = BytecodeProgram::Create(input);
  ASSERT_FALSE(returned.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, returned.error().code);
}

TEST(BytecodeProgramTest, ResolvesSubroutineLabelsWithoutRelaxingBranchOwnership) {
  auto builder = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(builder.has_value());
  const auto entry = builder->CreateLabel();
  const auto last = builder->CreateLabel();
  ASSERT_TRUE(entry.has_value());
  ASSERT_TRUE(last.has_value());
  const auto routine = builder->AddSubroutine(*entry, *last);
  ASSERT_TRUE(routine.has_value());
  const auto constant = builder->AddConstant(SqlValue::Integer(42));
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(builder->Append(CallSubroutineInstruction{.subroutine = *routine}).has_value());
  ASSERT_TRUE(builder->Append(ResultRowInstruction{.first = Reg(0), .count = 1}).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  ASSERT_TRUE(builder->BindLabel(*entry).has_value());
  ASSERT_TRUE(builder->Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)})
                  .has_value());
  ASSERT_TRUE(builder->BindLabel(*last).has_value());
  ASSERT_TRUE(builder->Append(ReturnSubroutineInstruction{.subroutine = *routine}).has_value());
  const auto program = std::move(*builder).Build({IntegerResultColumn()});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ((SubroutineDescriptor{.entry = Address(3), .end = Address(5)}),
            program->subroutine(*routine));
  EXPECT_EQ("call_subroutine", InstructionKindName(InstructionKind::CallSubroutine));
  EXPECT_EQ("return_subroutine", InstructionKindName(InstructionKind::ReturnSubroutine));
  auto foreign_builder = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(foreign_builder.has_value());
  const auto foreign = foreign_builder->CreateLabel();
  ASSERT_TRUE(foreign.has_value());
  const auto rejected = foreign_builder->AddSubroutine(*foreign, *entry);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::ForeignLabel, rejected.error().code);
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

TEST(BytecodeProgramTest, VerifiesPrivateReadSubroutineWithoutChangingCallerCursorState) {
  const auto input = PrivateReadSubroutineInput();
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(1U, program->verification_metrics().maximum_subroutine_depth);
}

TEST(BytecodeProgramTest, VerifiesColumnCallsAsPositionedReadsWithTwoRegisterOutputs) {
  const auto make_input = [] {
    auto input = PrivateReadSubroutineInput();
    input.symbols = {"typeof"};
    input.instructions[9] = CallColumnScalarInstruction{
        .function = Symbol(0),
        .cursor = Cursor(1),
        .field = Field(0),
        .argument = Reg(0),
        .output = Reg(1),
    };
    return input;
  };
  auto input = make_input();
  const auto valid = BytecodeProgram::Create(input);
  ASSERT_TRUE(valid.has_value());
  EXPECT_EQ("call_column_scalar", InstructionKindName(InstructionKindOf(input.instructions[9])));
  auto rejected = make_input();
  std::get<CallColumnScalarInstruction>(rejected.instructions[9]).field = Field(2);
  const auto field = BytecodeProgram::Create(rejected);
  ASSERT_FALSE(field.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidField, field.error().code);
  rejected = make_input();
  std::get<CallColumnScalarInstruction>(rejected.instructions[9]).function = Symbol(1);
  const auto symbol = BytecodeProgram::Create(rejected);
  ASSERT_FALSE(symbol.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSymbol, symbol.error().code);
  rejected = make_input();
  std::get<CallColumnScalarInstruction>(rejected.instructions[9]).argument = Reg(3);
  const auto argument = BytecodeProgram::Create(rejected);
  ASSERT_FALSE(argument.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidRegister, argument.error().code);
  rejected = make_input();
  rejected.instructions[8] = input.instructions[9];
  const auto position = BytecodeProgram::Create(rejected);
  ASSERT_FALSE(position.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, position.error().code);
}

TEST(BytecodeProgramTest, RejectsCrossOwnerCursorUse) {
  for (const std::size_t address : {7U, 9U}) {
    auto input = PrivateReadSubroutineInput();
    input.instructions[address] =
        address == 7U ? Instruction{OpenReadCursorInstruction{.cursor = Cursor(0)}}
                      : Instruction{ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)}};
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
  }
  auto closed_caller = PrivateReadSubroutineInput();
  closed_caller.instructions[4] = CloseCursorInstruction{.cursor = Cursor(1)};
  const auto caller_use = BytecodeProgram::Create(closed_caller);
  ASSERT_FALSE(caller_use.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, caller_use.error().code);
}

TEST(BytecodeProgramTest, RequiresEveryReadSubroutineReturnToCloseItsCursor) {
  for (const std::size_t address : {10U, 13U}) {
    auto input = PrivateReadSubroutineInput();
    input.instructions[address] = CopyInstruction{.input = Reg(1), .output = Reg(1)};
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::CursorStateConflict, rejected.error().code);
  }
  auto unknown = PrivateReadSubroutineInput();
  unknown.subroutines[0].kind = static_cast<SubroutineKind>(255);
  const auto invalid_kind = BytecodeProgram::Create(unknown);
  ASSERT_FALSE(invalid_kind.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, invalid_kind.error().code);
  unknown.subroutines[0].kind = SubroutineKind::Value;
  const auto not_opted_in = BytecodeProgram::Create(unknown);
  ASSERT_FALSE(not_opted_in.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, not_opted_in.error().code);
}

TEST(BytecodeProgramTest, RejectsIndirectReadEffectsThroughValueOnlySubroutines) {
  auto input = PrivateReadSubroutineInput();
  input.subroutines.push_back(SubroutineDescriptor{.entry = Address(15), .end = Address(17)});
  input.instructions[2] = CallSubroutineInstruction{.subroutine = SubroutineId{1}};
  input.instructions.push_back(CallSubroutineInstruction{.subroutine = SubroutineId{0}});
  input.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{1}});
  const auto rejected = BytecodeProgram::Create(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesNullRowsAsLogicalRowsAndRejectsClosedOrDisabledReads) {
  ProgramInput input;
  input.register_count = 1;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(BytecodeProgram::Create(input).has_value());
  EXPECT_EQ("null_row", InstructionKindName(InstructionKind::NullRow));
  input.instructions[1] = NullRowInstruction{.cursor = Cursor(0), .enabled = false};
  const auto disabled = BytecodeProgram::Create(input);
  ASSERT_FALSE(disabled.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, disabled.error().code);
  input.instructions[0] = NullRowInstruction{.cursor = Cursor(0)};
  const auto closed = BytecodeProgram::Create(input);
  ASSERT_FALSE(closed.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotOpen, closed.error().code);
  input.instructions[0] = OpenReadCursorInstruction{.cursor = Cursor(0)};
  input.instructions[1] = NullRowInstruction{.cursor = Cursor(99)};
  const auto invalid = BytecodeProgram::Create(input);
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidCursor, invalid.error().code);
}

TEST(BytecodeProgramTest, RejectsNullPublicationForAnyMutationCursorUse) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Delete;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions = {
      OpenMutationCursorInstruction{.cursor = Cursor(0)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  ASSERT_TRUE(BytecodeProgram::Create(input).has_value());
  input.instructions.insert(input.instructions.begin() + 1,
                            NullRowInstruction{.cursor = Cursor(0)});
  const auto rejected = BytecodeProgram::Create(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, rejected.error().code);
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      OpenMutationCursorInstruction{.cursor = Cursor(1)},
      NullRowInstruction{.cursor = Cursor(0)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      CloseCursorInstruction{.cursor = Cursor(1)},
      HaltInstruction{},
  };
  EXPECT_TRUE(BytecodeProgram::Create(input).has_value());
}

TEST(BytecodeProgramTest, MergesPhysicalAndPublishedNullRowsWithoutWeakeningUnpositionedChecks) {
  ProgramInput input;
  input.register_count = 2;
  input.parameter_count = 1;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      JumpIfInstruction{.condition = JumpCondition::IfNull, .input = Reg(0), .target = Address(6)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(6)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      JumpInstruction{.target = Address(8)},
      NullRowInstruction{.cursor = Cursor(0)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(BytecodeProgram::Create(input).has_value());
  input.instructions[6] = NullRowInstruction{.cursor = Cursor(0), .enabled = false};
  const auto disabled = BytecodeProgram::Create(input);
  ASSERT_FALSE(disabled.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, disabled.error().code);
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
    std::span<const Instruction> body, std::span<const Instruction> caller_body = {}) {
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

TEST(BytecodeProgramTest, AppliesPrivateOwnershipAndClosedReturnToEveryTemporaryCapability) {
  const std::array<std::vector<Instruction>, 6> bodies{
      std::vector<Instruction>{OpenSorterInstruction{.sorter = Sorter(0)},
                               CloseSorterInstruction{.sorter = Sorter(0)}},
      std::vector<Instruction>{OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
                               CloseTopNInstruction{.top_n = TopN(0)}},
      std::vector<Instruction>{OpenRelationInstruction{.relation = Relation(0)},
                               CloseRelationInstruction{.relation = Relation(0)}},
      std::vector<Instruction>{
          OpenAggregateInstruction{.aggregate = Aggregate(0)},
          FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
          CloseAggregateInstruction{.aggregate = Aggregate(0)}},
      std::vector<Instruction>{OpenHashGroupInstruction{.hash_group = HashGroupId{0}},
                               CloseHashGroupInstruction{.hash_group = HashGroupId{0}}},
      std::vector<Instruction>{OpenHashJoinInstruction{.hash_join = HashJoinId{0}},
                               CloseHashJoinInstruction{.hash_join = HashJoinId{0}}},
  };
  for (const auto& body : bodies) {
    SCOPED_TRACE(InstructionKindName(InstructionKindOf(body.front())));
    const auto valid = PrivateCapabilitySubroutineInput(body);
    EXPECT_TRUE(BytecodeProgram::Create(valid).has_value());

    const auto shared = PrivateCapabilitySubroutineInput(body, body);
    const auto cross_owner = BytecodeProgram::Create(shared);
    ASSERT_FALSE(cross_owner.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, cross_owner.error().code);

    const auto unclosed = PrivateCapabilitySubroutineInput(
        std::span<const Instruction>{body}.first(body.size() - 1U));
    const auto retained = BytecodeProgram::Create(unclosed);
    ASSERT_FALSE(retained.has_value());
    EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, retained.error().code);
  }
}

TEST(BytecodeProgramTest, RejectsReadBodyGlobalAndClientControlOperations) {
  for (const Instruction instruction :
       {Instruction{ClearRowIdListInstruction{}}, Instruction{HaltInstruction{}},
        Instruction{ResultRowInstruction{.first = Reg(0), .count = 1}}}) {
    auto input = PrivateReadSubroutineInput();
    input.instructions[9] = instruction;
    if (std::holds_alternative<ResultRowInstruction>(instruction)) {
      input.result_columns.resize(1);
      input.instructions[5] = ResultRowInstruction{.first = Reg(1), .count = 1};
    }
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, ChargesPrivateCapabilityOwnershipToExistingAnalysisLimits) {
  const auto input = PrivateReadSubroutineInput();
  const auto measured = VerifyProgram(input);
  ASSERT_TRUE(measured.has_value());
  ProgramLimits limits;
  limits.maximum_analysis_words = measured->analysis_words;
  EXPECT_TRUE(VerifyProgram(input, limits).has_value());
  --limits.maximum_analysis_words;
  const auto rejected = VerifyProgram(input, limits);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, rejected.error().code);
}

TEST(BytecodeProgramTest, PublishesReadKindThroughBuilderAndDoesNotConsumeInvalidDeclarations) {
  auto builder = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(builder.has_value());
  const auto entry = builder->CreateLabel();
  const auto last = builder->CreateLabel();
  ASSERT_TRUE(entry.has_value());
  ASSERT_TRUE(last.has_value());
  const auto invalid = builder->AddSubroutine(*entry, *last, static_cast<SubroutineKind>(255));
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, invalid.error().code);
  const auto routine = builder->AddSubroutine(*entry, *last, SubroutineKind::Read);
  ASSERT_TRUE(routine.has_value());
  EXPECT_EQ(0U, routine->value());
  ASSERT_TRUE(builder->AddSymbol("BINARY").has_value());
  const auto sorter = builder->AddSorter(OrderingDescriptor());
  ASSERT_TRUE(sorter.has_value());
  ASSERT_TRUE(builder->Append(CallSubroutineInstruction{.subroutine = *routine}).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  ASSERT_TRUE(builder->BindLabel(*entry).has_value());
  ASSERT_TRUE(builder->Append(OpenSorterInstruction{.sorter = *sorter}).has_value());
  ASSERT_TRUE(builder->Append(CloseSorterInstruction{.sorter = *sorter}).has_value());
  ASSERT_TRUE(builder->BindLabel(*last).has_value());
  ASSERT_TRUE(builder->Append(ReturnSubroutineInstruction{.subroutine = *routine}).has_value());
  const auto program = std::move(*builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(SubroutineKind::Read, program->subroutine(*routine).kind);
}

TEST(BytecodeProgramTest, RejectsReadBodyPersistentMutationEvenInAWritableMainProgram) {
  auto input = PrivateReadSubroutineInput();
  input.statement_kind = ProgramStatementKind::Delete;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.result_columns.clear();
  input.instructions[5] = CopyInstruction{.input = Reg(1), .output = Reg(2)};
  input.instructions[7] = OpenMutationCursorInstruction{.cursor = Cursor(1)};
  const auto rejected = BytecodeProgram::Create(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
}

TEST(BytecodeProgramTest, RetainsMainHaltCleanupPolicyOutsidePrivateReadRegions) {
  ProgramInput input;
  input.symbols = {"BINARY"};
  input.sorters = {OrderingDescriptor(), OrderingDescriptor()};
  input.subroutines = {
      SubroutineDescriptor{.entry = Address(3), .end = Address(6), .kind = SubroutineKind::Read}};
  input.instructions = {
      OpenSorterInstruction{.sorter = Sorter(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      HaltInstruction{},
      OpenSorterInstruction{.sorter = Sorter(1)},
      CloseSorterInstruction{.sorter = Sorter(1)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  EXPECT_TRUE(BytecodeProgram::Create(input).has_value());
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

static_assert(!std::is_constructible_v<RecordComparisonDescriptor, OrderingRecordDescriptor>);

[[nodiscard]] ProgramErrorCode VerifyError(const ProgramInput& input, ProgramLimits limits = {}) {
  const auto verified = VerifyProgram(input, limits);
  EXPECT_FALSE(verified.has_value());
  return verified.error().code;
}

TEST(BytecodeProgramTest, OwnsExplicitComparisonFieldsAndRejectsMalformedMappings) {
  ProgramInput input;
  input.symbols = {"BINARY"};
  input.instructions = {HaltInstruction{}};
  input.record_comparisons.push_back(RecordComparisonFixtureDescriptor());
  input.record_comparisons[0].key_columns[0].field_index = 1;
  input.record_comparisons[0].key_columns[1].field_index = 0;
  input.record_comparisons[0].key_columns.push_back(input.record_comparisons[0].key_columns[0]);
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  input.record_comparisons[0].key_columns[0].field_index = 0;
  const auto& stored = program->record_comparison(RecordComparison(0)).key_columns;
  ASSERT_EQ(3U, stored.size());
  EXPECT_EQ(1U, stored[0].field_index);
  EXPECT_EQ(0U, stored[1].field_index);
  EXPECT_EQ(1U, stored[2].field_index);
  for (const std::size_t variant : {0U, 1U, 2U, 3U}) {
    ProgramInput invalid;
    invalid.symbols = input.symbols;
    invalid.instructions = input.instructions;
    invalid.record_comparisons = input.record_comparisons;
    auto& descriptor = invalid.record_comparisons[0];
    if (variant == 0U) {
      descriptor.field_count = 0;
    } else if (variant == 1U) {
      descriptor.key_columns[0].ordering.collation = Symbol(1);
    } else if (variant == 2U) {
      descriptor.key_columns[0].field_index = descriptor.field_count;
    } else {
      descriptor.key_columns.clear();
    }
    EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(invalid));
  }
  const auto baseline = VerifyProgram(input);
  ASSERT_TRUE(baseline.has_value());
  ProgramLimits limits;
  limits.maximum_owned_bytes = baseline->owned_bytes - 1U;
  EXPECT_EQ(ProgramErrorCode::OwnedBytesLimitExceeded, VerifyError(input, limits));
}

TEST(BytecodeProgramTest, ChargesEveryRepeatedComparisonKeyToAnalysisWork) {
  constexpr std::size_t kRepeatedKeyCount = 128;
  constexpr std::size_t kAnalysisWordBudget = kRepeatedKeyCount / 2U;
  ProgramInput input;
  input.register_count = 2;
  input.symbols = {"BINARY"};
  input.constants.push_back(SqlValue::Integer(1));
  input.record_comparisons.push_back(RecordComparisonDescriptor{
      .field_count = 1,
      .key_columns = std::vector<RecordComparisonColumnMetadata>(
          kRepeatedKeyCount,
          RecordComparisonColumnMetadata{.field_index = 0, .ordering = {.collation = Symbol(0)}}),
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      CompareRecordsInstruction{.comparison = RecordComparison(0),
                                .left_first = Reg(0),
                                .right_first = Reg(0),
                                .output = Reg(1)},
      HaltInstruction{},
  };
  ASSERT_TRUE(VerifyProgram(input).has_value());
  ProgramLimits limits;
  limits.maximum_analysis_edge_words = kAnalysisWordBudget;
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, VerifyError(input, limits));
}

[[nodiscard]] OrderingRecordDescriptor ReusableMembershipDescriptor(bool track_nulls = true) {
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

TEST(BytecodeProgramTest, PreservesFrozenMembershipAcrossPrivateReadReturns) {
  const auto input = ReusableMembershipCallInput();
  const auto verified = VerifyProgram(input);
  ASSERT_TRUE(verified.has_value()) << static_cast<int>(verified.error().code);
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_TRUE(program->relation(Relation(0)).track_nulls);
  EXPECT_EQ("check_relation_membership",
            InstructionKindName(InstructionKindOf(input.instructions[5])));
}

TEST(BytecodeProgramTest, RejectsUnpublishedMembershipAndMutationAfterSealing) {
  auto unsealed = ReusableMembershipCallInput();
  unsealed.instructions[7] = CopyInstruction{.input = Reg(0), .output = Reg(0)};
  EXPECT_FALSE(VerifyProgram(unsealed).has_value());
  auto reset = ReusableMembershipCallInput();
  reset.instructions.back() = ResetRelationInstruction{.relation = Relation(0)};
  reset.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  reset.subroutines[0].end = Address(10);
  EXPECT_FALSE(VerifyProgram(reset).has_value());
  auto changed = ReusableMembershipCallInput();
  changed.instructions.back() =
      DeleteRelationInstruction{.relation = Relation(0), .first_key = Reg(0), .key_count = 1};
  changed.instructions.push_back(ReturnSubroutineInstruction{.subroutine = SubroutineId{0}});
  changed.subroutines[0].end = Address(10);
  EXPECT_FALSE(VerifyProgram(changed).has_value());
}

TEST(BytecodeProgramTest, KeepsMembershipOwnershipLexicalAndValueSubroutinesResourceFree) {
  auto value = ReusableMembershipCallInput();
  value.subroutines[0].kind = SubroutineKind::Value;
  EXPECT_FALSE(VerifyProgram(value).has_value());
  auto escaped = ReusableMembershipCallInput();
  escaped.instructions[3] = CloseRelationInstruction{.relation = Relation(0)};
  EXPECT_FALSE(VerifyProgram(escaped).has_value());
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

TEST(BytecodeProgramTest, VerifiesTypedThreeWayMembershipAndCoincidentPredicateDestinations) {
  const auto input = MembershipProbeInput();
  ASSERT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("probe_relation_membership",
            InstructionKindName(InstructionKindOf(input.instructions[4])));
  auto predicate = MembershipProbeInput();
  predicate.relations[0].track_nulls = false;
  std::get<ProbeRelationMembershipInstruction>(predicate.instructions[4]).null_target = Address(7);
  predicate.instructions.erase(predicate.instructions.begin() + 9,
                               predicate.instructions.begin() + 11);
  std::get<JumpInstruction>(predicate.instructions[6]).target = Address(9);
  std::get<JumpInstruction>(predicate.instructions[8]).target = Address(9);
  EXPECT_TRUE(VerifyProgram(predicate).has_value());
}

TEST(BytecodeProgramTest, RejectsMembershipWithoutReadinessTrackingOrInitializedBorrowedKey) {
  auto input = MembershipProbeInput();
  input.relations[0].track_nulls = false;
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  input.instructions[3] = CopyInstruction{.input = Reg(0), .output = Reg(0)};
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  std::get<ProbeRelationMembershipInstruction>(input.instructions[4]).key = Reg(1);
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  std::get<ProbeRelationMembershipInstruction>(input.instructions[4]).relation = Relation(1);
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  std::get<ProbeRelationMembershipInstruction>(input.instructions[4]).null_target = Address(99);
  EXPECT_FALSE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, RejectsWrongPurposeAndNoncanonicalReusableMembershipShape) {
  for (const RelationPurpose purpose : {RelationPurpose::Membership, RelationPurpose::Lookup}) {
    auto input = MembershipProbeInput();
    input.relations[0].relation_purpose = purpose;
    input.relations[0].track_nulls = false;
    EXPECT_FALSE(VerifyProgram(input).has_value());
  }
  auto input = MembershipProbeInput();
  input.relations[0].field_count = 2;
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  input.relations[0].key_columns[0].order = BytecodeSortOrder::Descending;
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  input.relations[0].key_columns[0].null_placement = BytecodeNullPlacement::Last;
  EXPECT_FALSE(VerifyProgram(input).has_value());
  input = MembershipProbeInput();
  input.sorters.push_back(input.relations[0]);
  EXPECT_FALSE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, RequiresMembershipPublicationBeforeCoroutineYieldAndEnd) {
  auto input = ScalarProgramInput();
  input.register_count = 2;
  input.symbols = {"BINARY"};
  input.relations.push_back(ReusableMembershipDescriptor());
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
      CancelCoroutineInstruction{.coroutine = CoroutineId{0}},
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      CheckRelationMembershipInstruction{.relation = Relation(0), .ready_target = Address(9)},
      InsertRelationInstruction{.relation = Relation(0),
                                .first_value = Reg(1),
                                .value_count = 1,
                                .duplicate_target = Address(8)},
      SealRelationInstruction{.relation = Relation(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
      EndCoroutineInstruction{.coroutine = CoroutineId{0}},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  input.instructions[8] = CopyInstruction{.input = Reg(1), .output = Reg(1)};
  std::get<CheckRelationMembershipInstruction>(input.instructions[6]).ready_target = Address(11);
  const auto pending_yield = VerifyProgram(input);
  ASSERT_FALSE(pending_yield.has_value());
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, pending_yield.error().code);
  EXPECT_EQ(10U, pending_yield.error().instruction);
  input.instructions[10] = CopyInstruction{.input = Reg(0), .output = Reg(0)};
  EXPECT_FALSE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, ResolvesOwnedMembershipLabelsAndRejectsForeignOrNumericTargets) {
  auto first = ProgramBuilder::Create({}, Resources(1));
  auto second = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  const auto ready = first->CreateLabel();
  const auto inserted = first->CreateLabel();
  const auto done = first->CreateLabel();
  const auto foreign = second->CreateLabel();
  ASSERT_TRUE(ready.has_value());
  ASSERT_TRUE(inserted.has_value());
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(foreign.has_value());
  EXPECT_FALSE(first->EmitCheckRelationMembership(Relation(0), *foreign).has_value());
  EXPECT_FALSE(
      first->EmitProbeRelationMembership(Relation(0), Reg(0), *foreign, *done, *done).has_value());
  EXPECT_FALSE(
      first->EmitProbeRelationMembership(Relation(0), Reg(0), *done, *foreign, *done).has_value());
  EXPECT_FALSE(
      first->EmitProbeRelationMembership(Relation(0), Reg(0), *done, *done, *foreign).has_value());
  EXPECT_FALSE(first
                   ->Append(CheckRelationMembershipInstruction{.relation = Relation(0),
                                                               .ready_target = Address(0)})
                   .has_value());
  EXPECT_FALSE(first
                   ->Append(ProbeRelationMembershipInstruction{.relation = Relation(0),
                                                               .key = Reg(0),
                                                               .found_target = Address(0),
                                                               .missing_target = Address(0),
                                                               .null_target = Address(0)})
                   .has_value());
  ASSERT_TRUE(first->AddSymbol("BINARY").has_value());
  ASSERT_TRUE(first->AddConstant(SqlValue::Integer(3)).has_value());
  ASSERT_TRUE(first->AddRelation(ReusableMembershipDescriptor()).has_value());
  ASSERT_TRUE(first->Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)}));
  ASSERT_TRUE(first->EmitCheckRelationMembership(Relation(0), *ready));
  ASSERT_TRUE(first->EmitInsertRelation(Relation(0), Reg(0), 1, RelationInsertMode::KeepExisting,
                                        *inserted));
  ASSERT_TRUE(first->BindLabel(*inserted));
  ASSERT_TRUE(first->Append(SealRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(first->BindLabel(*ready));
  ASSERT_TRUE(first->EmitProbeRelationMembership(Relation(0), Reg(0), *done, *done, *done));
  ASSERT_TRUE(first->BindLabel(*done));
  ASSERT_TRUE(first->Append(HaltInstruction{}));
  const auto program = std::move(*first).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(Address(4),
            std::get<CheckRelationMembershipInstruction>(program->instructions()[1]).ready_target);
  EXPECT_EQ(Address(5),
            std::get<ProbeRelationMembershipInstruction>(program->instructions()[4]).found_target);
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

TEST(BytecodeProgramTest, DoesNotRequirePersistentSnapshotForLookupOnlyProgram) {
  auto program = BytecodeProgram::Create(LookupRelationInput());
  ASSERT_TRUE(program.has_value());
  EXPECT_FALSE(program->requires_database_snapshot());
  EXPECT_EQ(RelationPurpose::Lookup, program->relation(Relation(0)).relation_purpose);
  EXPECT_EQ(Relation(0), program->cursor(Cursor(0)).relation);
  EXPECT_EQ(Cursor(0), program->relation_borrower(Relation(0)));
  EXPECT_EQ("check_relation_lookup", InstructionKindName(InstructionKind::CheckRelationLookup));
  EXPECT_EQ("seal_relation", InstructionKindName(InstructionKind::SealRelation));
  EXPECT_EQ("seek_relation_prefix", InstructionKindName(InstructionKind::SeekRelationPrefix));
  EXPECT_EQ("next_relation_prefix", InstructionKindName(InstructionKind::NextRelationPrefix));
}

TEST(BytecodeProgramTest, KeepsBorrowedLookupDescriptorsAndCapabilitiesConsistent) {
  const auto reject = [](const ProgramInput& input) {
    const auto rejected = BytecodeProgram::Create(input);
    EXPECT_FALSE(rejected.has_value());
  };
  auto duplicate = LookupRelationInput();
  duplicate.cursors.push_back(LookupCursorDescriptor());
  reject(duplicate);

  auto root = LookupRelationInput();
  root.cursors[0].root_page = RootPageNumber(2);
  reject(root);

  auto owner = LookupRelationInput();
  owner.cursors[0].relation = Relation(1);
  reject(owner);
  owner.cursors[0].relation.reset();
  reject(owner);

  auto shape = LookupRelationInput();
  shape.cursors[0].record_field_count = 3;
  reject(shape);

  auto rowid = LookupRelationInput();
  rowid.cursors[0].fields[1].kind = CursorFieldSourceKind::RowId;
  rowid.cursors[0].fields[1].record_field = 0;
  reject(rowid);

  auto metadata = LookupRelationInput();
  metadata.cursors[0].index_columns.push_back(
      IndexColumnMetadata{.collation = Symbol(0), .order = BytecodeSortOrder::Ascending});
  reject(metadata);

  auto purpose = LookupRelationInput();
  purpose.relations[0].relation_purpose = RelationPurpose::Membership;
  reject(purpose);
  purpose.relations[0].relation_purpose = static_cast<RelationPurpose>(255);
  reject(purpose);

  auto prefix_only = LookupRelationInput();
  prefix_only.relations[0].key_field_count = 1;
  prefix_only.relations[0].key_columns.pop_back();
  reject(prefix_only);

  for (const CursorStorageKind kind : {CursorStorageKind::RowIdTable, CursorStorageKind::Index}) {
    auto persistent = LookupRelationInput();
    persistent.cursors[0] =
        kind == CursorStorageKind::RowIdTable ? RowIdCursorDescriptor() : IndexCursorDescriptor();
    persistent.cursors[0].relation = Relation(0);
    reject(persistent);
  }
  for (std::size_t kind = 0; kind < 3U; ++kind) {
    ProgramInput misplaced;
    misplaced.symbols.emplace_back("BINARY");
    misplaced.instructions = {HaltInstruction{}};
    if (kind == 0U) {
      misplaced.sorters.push_back(LookupRelationDescriptor());
    } else if (kind == 1U) {
      misplaced.top_ns.push_back(LookupRelationDescriptor());
    } else {
      auto comparison = RecordComparisonFixtureDescriptor();
      comparison.key_columns.clear();
      misplaced.record_comparisons.push_back(std::move(comparison));
    }
    reject(misplaced);
  }
}

TEST(BytecodeProgramTest, RejectsUnsafeBorrowedLookupOperationsAndUninitializedKeys) {
  const std::array<std::pair<Instruction, ProgramErrorCode>, 10> invalid{
      std::pair{Instruction{ResetRelationInstruction{.relation = Relation(0)}},
                ProgramErrorCode::CursorStateConflict},
      std::pair{Instruction{CloseRelationInstruction{.relation = Relation(0)}},
                ProgramErrorCode::CursorStateConflict},
      std::pair{Instruction{SealRelationInstruction{.relation = Relation(0)}},
                ProgramErrorCode::CapabilityNotWriting},
      std::pair{Instruction{ContainsRelationInstruction{.relation = Relation(0),
                                                        .first_key = Reg(0),
                                                        .key_count = 2,
                                                        .found_target = Address(12)}},
                ProgramErrorCode::CapabilityNotWriting},
      std::pair{Instruction{DeleteRelationInstruction{
                    .relation = Relation(0), .first_key = Reg(0), .key_count = 2}},
                ProgramErrorCode::CapabilityNotWriting},
      std::pair{Instruction{RewindRelationInstruction{.relation = Relation(0),
                                                      .empty_target = Address(12)}},
                ProgramErrorCode::InvalidOrderingDescriptor},
      std::pair{Instruction{RewindInstruction{.cursor = Cursor(0), .empty_target = Address(12)}},
                ProgramErrorCode::InvalidCursorDescriptor},
      std::pair{Instruction{
                    ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)}},
                ProgramErrorCode::CursorNotPositioned},
      std::pair{
          Instruction{NextRelationPrefixInstruction{
              .cursor = Cursor(0), .first_key = Reg(0), .key_count = 1, .next_target = Address(9)}},
          ProgramErrorCode::CursorNotPositioned},
      std::pair{Instruction{SeekRelationPrefixInstruction{.cursor = Cursor(0),
                                                          .first_key = Reg(2),
                                                          .key_count = 1,
                                                          .missing_target = Address(12)}},
                ProgramErrorCode::UninitializedRegister},
  };
  for (const auto& [instruction, expected] : invalid) {
    SCOPED_TRACE(InstructionKindName(InstructionKindOf(instruction)));
    auto input = LookupRelationInput();
    input.instructions[8] = instruction;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(expected, rejected.error().code);
  }
  for (const std::uint32_t width : {0U, 3U}) {
    auto input = LookupRelationInput();
    std::get<SeekRelationPrefixInstruction>(input.instructions[8]).key_count = width;
    const auto rejected = VerifyProgram(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, rejected.error().code);
  }
  auto before_owner = LookupRelationInput();
  std::swap(before_owner.instructions[2], before_owner.instructions[3]);
  const auto rejected = VerifyProgram(before_owner);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CapabilityNotOpen, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesWritingLookupNullRowsAndRequiresOnePrivateOwner) {
  const std::array<Instruction, 7> body{
      OpenRelationInstruction{.relation = Relation(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0)},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(0)},
      NullRowInstruction{.cursor = Cursor(0), .enabled = false},
      CloseCursorInstruction{.cursor = Cursor(0)},
      CloseRelationInstruction{.relation = Relation(0)},
  };
  auto valid = PrivateCapabilitySubroutineInput(body);
  valid.relations[0] = LookupRelationDescriptor();
  valid.cursors.push_back(LookupCursorDescriptor());
  EXPECT_TRUE(BytecodeProgram::Create(valid).has_value());

  const std::array<Instruction, 2> relation{
      OpenRelationInstruction{.relation = Relation(0)},
      CloseRelationInstruction{.relation = Relation(0)},
  };
  const std::array<Instruction, 2> cursor{
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      CloseCursorInstruction{.cursor = Cursor(0)},
  };
  for (const bool caller_owns_relation : {false, true}) {
    auto input = caller_owns_relation ? PrivateCapabilitySubroutineInput(cursor, relation)
                                      : PrivateCapabilitySubroutineInput(relation, cursor);
    input.relations[0] = LookupRelationDescriptor();
    input.cursors.push_back(LookupCursorDescriptor());
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, ChargesBorrowerMapAndLookupFlowToExistingAnalysisLimits) {
  const ProgramInput input = LookupRelationInput();
  const auto measured = VerifyProgram(input);
  ASSERT_TRUE(measured.has_value());
  ProgramLimits memory;
  memory.maximum_analysis_words = measured->analysis_words;
  EXPECT_TRUE(VerifyProgram(input, memory).has_value());
  --memory.maximum_analysis_words;
  EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, VerifyError(input, memory));
  ProgramLimits work;
  work.maximum_analysis_edge_words = measured->processed_edge_words;
  EXPECT_TRUE(VerifyProgram(input, work).has_value());
  --work.maximum_analysis_edge_words;
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, VerifyError(input, work));
}

TEST(BytecodeProgramTest, BuilderResolvesLookupBranchesWithoutAcceptingNumericTargets) {
  auto builder = ProgramBuilder::Create({}, Resources(3));
  ASSERT_TRUE(builder.has_value());
  ASSERT_TRUE(builder->AddSymbol("BINARY").has_value());
  ASSERT_TRUE(builder->AddRelation(LookupRelationDescriptor()).has_value());
  ASSERT_TRUE(builder->AddCursor(LookupCursorDescriptor()).has_value());
  ASSERT_TRUE(builder->AddConstant(SqlValue::Integer(1)).has_value());
  const auto check = builder->CreateLabel();
  const auto inserted = builder->CreateLabel();
  const auto ready = builder->CreateLabel();
  const auto row = builder->CreateLabel();
  const auto done = builder->CreateLabel();
  ASSERT_TRUE(check.has_value() && inserted.has_value() && ready.has_value() && row.has_value() &&
              done.has_value());
  ASSERT_TRUE(builder->Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)}));
  ASSERT_TRUE(builder->Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)}));
  ASSERT_TRUE(builder->Append(OpenRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(builder->Append(OpenReadCursorInstruction{.cursor = Cursor(0)}));
  ASSERT_TRUE(builder->BindLabel(*check));
  ASSERT_TRUE(builder->EmitCheckRelationLookup(Relation(0), *ready, *done));
  ASSERT_TRUE(builder->EmitInsertRelation(Relation(0), Reg(0), 2, RelationInsertMode::KeepExisting,
                                          *inserted));
  ASSERT_TRUE(builder->BindLabel(*inserted));
  ASSERT_TRUE(builder->Append(SealRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(builder->EmitJump(*check));
  ASSERT_TRUE(builder->BindLabel(*ready));
  ASSERT_TRUE(builder->EmitSeekRelationPrefix(Cursor(0), Reg(0), 1, *done));
  ASSERT_TRUE(builder->BindLabel(*row));
  ASSERT_TRUE(builder->Append(
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)}));
  ASSERT_TRUE(builder->EmitNextRelationPrefix(Cursor(0), Reg(0), 1, *row));
  ASSERT_TRUE(builder->BindLabel(*done));
  ASSERT_TRUE(builder->Append(CloseCursorInstruction{.cursor = Cursor(0)}));
  ASSERT_TRUE(builder->Append(CloseRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(builder->Append(HaltInstruction{}));
  auto program = std::move(*builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_FALSE(program->requires_database_snapshot());
  const auto& checked = std::get<CheckRelationLookupInstruction>(program->instructions()[4]);
  EXPECT_EQ(Address(8), checked.ready_target);
  EXPECT_EQ(Address(11), checked.empty_target);
  EXPECT_EQ(Address(11),
            std::get<SeekRelationPrefixInstruction>(program->instructions()[8]).missing_target);
  EXPECT_EQ(Address(9),
            std::get<NextRelationPrefixInstruction>(program->instructions()[10]).next_target);

  for (const Instruction instruction :
       {Instruction{CheckRelationLookupInstruction{
            .relation = Relation(0), .ready_target = Address(0), .empty_target = Address(0)}},
        Instruction{SeekRelationPrefixInstruction{.cursor = Cursor(0),
                                                  .first_key = Reg(0),
                                                  .key_count = 1,
                                                  .missing_target = Address(0)}},
        Instruction{NextRelationPrefixInstruction{.cursor = Cursor(0),
                                                  .first_key = Reg(0),
                                                  .key_count = 1,
                                                  .next_target = Address(0)}}}) {
    auto numeric = ProgramBuilder::Create({}, Resources(1));
    ASSERT_TRUE(numeric.has_value());
    const auto rejected = numeric->Append(instruction);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::BranchRequiresLabel, rejected.error().code);
  }
}

TEST(BytecodeProgramTest, UsesStrongIdsAndStableInstructionMetadata) {
  static_assert(!std::is_convertible_v<std::uint32_t, RegisterId>);
  static_assert(!std::is_convertible_v<RegisterId, CursorId>);
  static_assert(!std::is_convertible_v<AggregateId, RelationId>);
  static_assert(sizeof(Instruction) <= 32);

  const std::array<Instruction, 25> instructions = {
      HaltInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      CopyInstruction{.input = Reg(0), .output = Reg(1)},
      UnaryInstruction{
          .operation = UnaryOperation::Negate,
          .input = Reg(0),
          .output = Reg(1),
      },
      BinaryInstruction{
          .operation = BinaryOperation::Add,
          .left = Reg(0),
          .right = Reg(1),
          .output = Reg(2),
      },
      ApplyAffinityInstruction{
          .input = Reg(0),
          .affinity = TypeAffinity::Numeric,
          .output = Reg(1),
      },
      MustBeIntegerInstruction{.input = Reg(0), .output = Reg(1)},
      RealAffinityInstruction{.input = Reg(0), .output = Reg(1)},
      RealStorageAffinityInstruction{.input = Reg(0), .output = Reg(1)},
      CastInstruction{
          .input = Reg(0),
          .target = CastTarget::Text,
          .output = Reg(1),
      },
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(1)},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(1)},
      LastInstruction{.cursor = Cursor(0), .empty_target = Address(1)},
      PreviousInstruction{.cursor = Cursor(0), .previous_target = Address(1)},
      SeekRowIdInstruction{
          .cursor = Cursor(0),
          .key = Reg(0),
          .missing_target = Address(1),
      },
      ReadFieldInstruction{
          .cursor = Cursor(0),
          .field = Field(0),
          .output = Reg(0),
      },
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      CompareInstruction{
          .comparison = SqlComparison::Equal,
          .affinity = TypeAffinity::Numeric,
          .collation = Symbol(0),
          .left = Reg(0),
          .right = Reg(1),
          .output = Reg(2),
      },
      CallScalarInstruction{
          .function = Symbol(0),
          .collation = Symbol(1),
          .first_argument = Reg(0),
          .argument_count = 2,
          .output = Reg(2),
      },
      JumpInstruction{.target = Address(1)},
      JumpIfInstruction{
          .condition = JumpCondition::IfTrue,
          .input = Reg(0),
          .target = Address(1),
      },
      ResultRowInstruction{.first = Reg(0), .count = 1},
  };
  const std::array<std::string_view, 25> names = {
      "halt",           "load_constant",
      "load_parameter", "copy",
      "unary",          "binary",
      "apply_affinity", "must_be_integer",
      "real_affinity",  "real_storage_affinity",
      "cast",           "open_read",
      "close",          "rewind",
      "next",           "last",
      "previous",       "seek_rowid",
      "read_field",     "read_rowid",
      "compare",        "call_scalar",
      "jump",           "jump_if",
      "result_row",
  };

  for (std::size_t index = 0; index < instructions.size(); ++index) {
    EXPECT_EQ(InstructionKindName(InstructionKindOf(instructions[index])), names[index]);
  }
}

TEST(BytecodeProgramTest, VerifiesTypedTableInsertInstructions) {
  const std::array<Instruction, 5> instructions{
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
  };
  const std::array<std::string_view, 5> names{
      "open_write", "resolve_insert_rowid", "build_table_record", "insert_table", "close_write",
  };
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    EXPECT_EQ(names[index], InstructionKindName(InstructionKindOf(instructions[index])));
  }

  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Insert;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.mutation_result = MutationResultMetadata{
      .publishes_changes = true,
      .publishes_last_insert_rowid = true,
  };
  input.register_count = 4;
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(2),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = false,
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
  input.constants.emplace_back();
  input.constants.push_back(SqlValue::Text("value"));
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(2)},
      instructions[0],
      instructions[1],
      instructions[2],
      instructions[3],
      instructions[4],
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());

  input.instructions[2] = OpenWriteCursorInstruction{.cursor = WriteCursor(1)};
  EXPECT_EQ(ProgramErrorCode::InvalidCursor, VerifyError(input));
  input.instructions[2] = instructions[0];

  std::get<BuildTableRecordInstruction>(input.instructions[4]).value_count = 1;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));
  input.instructions[4] = instructions[2];

  std::get<BuildTableRecordInstruction>(input.instructions[4]).affinity_mode =
      static_cast<TableRecordAffinityMode>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
  input.instructions[4] = instructions[2];

  std::get<ResolveInsertRowIdInstruction>(input.instructions[3]).input = Reg(3);
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, VerifyError(input));
  input.instructions[3] = instructions[1];

  input.instructions.erase(input.instructions.begin() + 2);
  EXPECT_EQ(ProgramErrorCode::CursorNotOpen, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesTypedTableDeleteAndRowidSeekModes) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Delete;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.mutation_result.publishes_changes = true;
  input.register_count = 1;
  input.constants.push_back(SqlValue::Integer(7));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(2),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = false,
                  .rowid_alias = false,
                  .default_value = std::nullopt,
              },
          },
      .rowid_alias = std::nullopt,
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
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("delete_table", InstructionKindName(InstructionKindOf(input.instructions[2])));

  input.instructions.erase(input.instructions.begin() + 1);
  EXPECT_EQ(ProgramErrorCode::CursorNotOpen, VerifyError(input));

  ProgramInput scan;
  scan.statement_kind = ProgramStatementKind::Delete;
  scan.transaction_access = ProgramTransactionAccess::Write;
  scan.rollback_mode = ProgramRollbackMode::StatementScope;
  scan.mutation_result.publishes_changes = true;
  scan.cursors.push_back(RowIdCursorDescriptor());
  scan.instructions = {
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
  EXPECT_TRUE(VerifyProgram(scan).has_value());
  EXPECT_EQ("open_mutation", InstructionKindName(InstructionKindOf(scan.instructions[0])));
  EXPECT_EQ("delete_current_table", InstructionKindName(InstructionKindOf(scan.instructions[2])));

  scan.instructions.erase(scan.instructions.begin() + 1);
  std::get<DeleteCurrentTableInstruction>(scan.instructions[1]).exhausted_target = Address(3);
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, VerifyError(scan));

  ProgramInput seek;
  seek.register_count = 1;
  seek.constants.push_back(SqlValue::Integer(7));
  seek.cursors.push_back(RowIdCursorDescriptor());
  seek.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekRowIdInstruction{
          .cursor = Cursor(0),
          .key = Reg(0),
          .missing_target = Address(5),
          .mode = RowIdSeekMode::Greater,
      },
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  constexpr std::array modes{
      RowIdSeekMode::Equal,       RowIdSeekMode::GreaterOrEqual, RowIdSeekMode::Greater,
      RowIdSeekMode::LessOrEqual, RowIdSeekMode::Less,
  };
  for (const RowIdSeekMode mode : modes) {
    std::get<SeekRowIdInstruction>(seek.instructions[2]).mode = mode;
    EXPECT_TRUE(VerifyProgram(seek).has_value());
  }

  std::get<SeekRowIdInstruction>(seek.instructions[2]).mode =
      static_cast<RowIdSeekMode>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(seek));
}

TEST(BytecodeProgramTest, VerifiesTypedTableUpdateInstruction) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Update;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result.publishes_changes = true;
  input.register_count = 3;
  input.constants.push_back(SqlValue::Integer(7));
  input.constants.push_back(SqlValue::Integer(8));
  const std::array record_bytes{std::byte{2}, std::byte{0}};
  input.constants.push_back(SqlValue::Blob(ByteBuffer::CopyOf(record_bytes)));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(2),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = false,
                  .rowid_alias = true,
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
      UpdateTableInstruction{
          .cursor = WriteCursor(0),
          .old_rowid = Reg(0),
          .new_rowid = Reg(1),
          .record = Reg(2),
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("check_update_rowid", InstructionKindName(InstructionKindOf(input.instructions[4])));
  EXPECT_EQ("update_table", InstructionKindName(InstructionKindOf(input.instructions[5])));

  input.instructions.erase(input.instructions.begin() + 3);
  EXPECT_EQ(ProgramErrorCode::CursorNotOpen, VerifyError(input));

  ProgramInput scan;
  scan.statement_kind = ProgramStatementKind::Update;
  scan.transaction_access = ProgramTransactionAccess::Write;
  scan.rollback_mode = ProgramRollbackMode::StatementScope;
  scan.mutation_result.publishes_changes = true;
  scan.register_count = 1;
  scan.constants.push_back(SqlValue::Blob(ByteBuffer::CopyOf(record_bytes)));
  scan.cursors.push_back(RowIdCursorDescriptor());
  scan.instructions = {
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
  EXPECT_TRUE(VerifyProgram(scan).has_value());
  EXPECT_EQ("update_current_table", InstructionKindName(InstructionKindOf(scan.instructions[3])));

  scan.instructions.erase(scan.instructions.begin() + 2);
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, VerifyError(scan));
}

TEST(BytecodeProgramTest, VerifiesTypedIndexWriteInstructions) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Insert;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.mutation_result = MutationResultMetadata{
      .publishes_changes = true,
      .publishes_last_insert_rowid = true,
  };
  input.register_count = 2;
  input.constants.push_back(SqlValue::Text("key"));
  input.constants.push_back(SqlValue::Integer(7));
  input.symbols.emplace_back("BINARY");
  input.write_cursors.push_back(IndexWriteCursorDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
      CheckUniqueIndexInstruction{
          .cursor = WriteCursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .ignored_rowid = std::nullopt,
      },
      InsertIndexInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(0),
          .value_count = 2,
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("check_unique_index", InstructionKindName(InstructionKindOf(input.instructions[3])));
  EXPECT_EQ("insert_index", InstructionKindName(InstructionKindOf(input.instructions[4])));

  std::get<CheckUniqueIndexInstruction>(input.instructions[3]).key_count = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));
  std::get<CheckUniqueIndexInstruction>(input.instructions[3]).key_count = 1;
  std::get<InsertIndexInstruction>(input.instructions[4]).value_count = 1;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));

  ProgramInput deletion;
  deletion.statement_kind = ProgramStatementKind::Delete;
  deletion.transaction_access = ProgramTransactionAccess::Write;
  deletion.rollback_mode = ProgramRollbackMode::StatementScope;
  deletion.mutation_result.publishes_changes = true;
  deletion.register_count = 2;
  deletion.constants.push_back(SqlValue::Text("key"));
  deletion.constants.push_back(SqlValue::Integer(7));
  deletion.symbols.emplace_back("BINARY");
  deletion.write_cursors.push_back(IndexWriteCursorDescriptor());
  deletion.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      OpenWriteCursorInstruction{.cursor = WriteCursor(0)},
      DeleteIndexInstruction{
          .cursor = WriteCursor(0),
          .first_value = Reg(0),
          .value_count = 2,
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(deletion).has_value());
  EXPECT_EQ("delete_index", InstructionKindName(InstructionKindOf(deletion.instructions[3])));
}

TEST(BytecodeProgramTest, VerifiesTypedIndexSeekAndRangeInstructions) {
  ProgramInput input;
  input.register_count = 3;
  input.constants.push_back(SqlValue::Text("bin-05"));
  input.symbols.emplace_back("BINARY");
  auto descriptor = IndexCursorDescriptor();
  descriptor.fields.push_back(CursorFieldSource{
      .kind = CursorFieldSourceKind::RecordField,
      .record_field = 1,
  });
  input.cursors.push_back(std::move(descriptor));
  input.result_columns = {
      IntegerResultColumn("key"),
      IntegerResultColumn("rowid"),
  };
  input.instructions = {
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
          .mode = IndexRangeEndMode::Inclusive,
      },
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(2)},
      ResultRowInstruction{.first = Reg(1), .count = 2},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(3)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("seek_index", InstructionKindName(InstructionKindOf(input.instructions[2])));
  EXPECT_EQ("check_index_range", InstructionKindName(InstructionKindOf(input.instructions[3])));

  for (const std::uint32_t count : {0U, 3U, 65'535U}) {
    input.cursors[0].index_key_field_count = count;
    EXPECT_EQ(ProgramErrorCode::InvalidCursorDescriptor, VerifyError(input));
  }
  input.cursors[0].index_key_field_count = 1U;
  const auto owned = BytecodeProgram::Create(input);
  ASSERT_TRUE(owned.has_value());
  EXPECT_EQ(1U, owned->cursor(Cursor(0)).index_key_field_count);
  EXPECT_EQ(2U, owned->cursor(Cursor(0)).index_columns.size());
  input.cursors[0].index_key_field_count = 2U;

  std::get<ReadFieldInstruction>(input.instructions[4]).missing_value_affinity =
      static_cast<TypeAffinity>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
  std::get<ReadFieldInstruction>(input.instructions[4]).missing_value_affinity = std::nullopt;

  std::get<SeekIndexInstruction>(input.instructions[2]).key_count = 0;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));
  std::get<SeekIndexInstruction>(input.instructions[2]).key_count = 3;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));
  std::get<SeekIndexInstruction>(input.instructions[2]).key_count = 1;
  std::get<SeekIndexInstruction>(input.instructions[2]).mode =
      static_cast<IndexSeekMode>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
  std::get<SeekIndexInstruction>(input.instructions[2]).mode = IndexSeekMode::GreaterOrEqual;
  std::get<CheckIndexRangeInstruction>(input.instructions[3]).key_count = 3;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(input));
  std::get<CheckIndexRangeInstruction>(input.instructions[3]).key_count = 1;
  std::get<CheckIndexRangeInstruction>(input.instructions[3]).mode =
      static_cast<IndexRangeEndMode>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
  std::get<CheckIndexRangeInstruction>(input.instructions[3]).mode = IndexRangeEndMode::Inclusive;

  input.instructions.erase(input.instructions.begin() + 2);
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, VerifyError(input));
}

TEST(BytecodeProgramTest, TreatsIndexRangeEndAsUnpositioned) {
  ProgramInput invalid;
  invalid.register_count = 2;
  invalid.constants.push_back(SqlValue::Text("bin-05"));
  invalid.symbols.emplace_back("BINARY");
  invalid.cursors.push_back(IndexCursorDescriptor());
  invalid.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NullRowInstruction{.cursor = Cursor(0)},
      CheckIndexRangeInstruction{
          .cursor = Cursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .end_target = Address(6),
          .mode = IndexRangeEndMode::Inclusive,
      },
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  const auto rejected = VerifyProgram(invalid);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CursorNotPositioned, rejected.error().code);

  ProgramInput merged;
  merged.register_count = 2;
  merged.constants.push_back(SqlValue::Text("bin-05"));
  merged.symbols.emplace_back("BINARY");
  merged.cursors.push_back(IndexCursorDescriptor());
  merged.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekIndexInstruction{
          .cursor = Cursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .missing_target = Address(7),
          .mode = IndexSeekMode::GreaterOrEqual,
      },
      CheckIndexRangeInstruction{
          .cursor = Cursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .end_target = Address(7),
          .mode = IndexRangeEndMode::Inclusive,
      },
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(1)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
      NullRowInstruction{.cursor = Cursor(0), .enabled = false},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(merged).has_value());
}

TEST(BytecodeProgramTest, VerifiesIndexRowidTableLookupInstructions) {
  ProgramInput input;
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  auto index = IndexCursorDescriptor();
  index.fields.push_back(CursorFieldSource{
      .kind = CursorFieldSourceKind::RecordField,
      .record_field = 1,
  });
  input.cursors.push_back(std::move(index));
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{
          .cursor = Cursor(0),
          .empty_target = Address(8),
      },
      ReadFieldInstruction{.cursor = Cursor(0), .field = Field(1), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(1)},
      SeekTableRowIdInstruction{.cursor = Cursor(1), .key = Reg(0)},
      ReadRowIdInstruction{.cursor = Cursor(1), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("seek_table_rowid", InstructionKindName(InstructionKindOf(input.instructions[4])));

  std::get<SeekTableRowIdInstruction>(input.instructions[4]).cursor = Cursor(0);
  EXPECT_EQ(ProgramErrorCode::RowIdOperationRequiresRowIdTable, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesRowidListLifecycleAndBranches) {
  ProgramInput input;
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(7));
  input.instructions = {
      ClearRowIdListInstruction{},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      AppendRowIdListInstruction{.input = Reg(0)},
      RewindRowIdListInstruction{
          .output = Reg(1),
          .empty_target = Address(6),
      },
      NextRowIdListInstruction{
          .output = Reg(1),
          .next_target = Address(4),
      },
      HaltInstruction{},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("clear_rowid_list", InstructionKindName(InstructionKindOf(input.instructions[0])));
  EXPECT_EQ("append_rowid_list", InstructionKindName(InstructionKindOf(input.instructions[2])));
  EXPECT_EQ("rewind_rowid_list", InstructionKindName(InstructionKindOf(input.instructions[3])));
  EXPECT_EQ("next_rowid_list", InstructionKindName(InstructionKindOf(input.instructions[4])));

  input.instructions[0] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  EXPECT_EQ(ProgramErrorCode::CursorNotOpen, VerifyError(input));

  ProgramInput conflict;
  conflict.register_count = 1;
  conflict.constants.push_back(SqlValue::Integer(1));
  conflict.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      JumpIfInstruction{
          .condition = JumpCondition::IfTrue,
          .input = Reg(0),
          .target = Address(3),
      },
      ClearRowIdListInstruction{},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CursorStateConflict, VerifyError(conflict));
}

TEST(BytecodeProgramTest, VerifiesCreateTableStorageInstructions) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::CreateTable;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.register_count = 2;
  input.instructions = {
      EnsureDatabaseInitializedInstruction{},
      CreateTableRootInstruction{.output = Reg(0)},
      IncrementSchemaCookieInstruction{.output = Reg(1)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("ensure_database_initialized",
            InstructionKindName(InstructionKindOf(input.instructions[0])));
  EXPECT_EQ("create_table_root", InstructionKindName(InstructionKindOf(input.instructions[1])));
  EXPECT_EQ("increment_schema_cookie",
            InstructionKindName(InstructionKindOf(input.instructions[2])));

  input.statement_kind = ProgramStatementKind::Select;
  input.transaction_access = ProgramTransactionAccess::Read;
  input.rollback_mode = ProgramRollbackMode::TransactionScope;
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesDynamicCreateIndexRootInstruction) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::CreateIndex;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.register_count = 1;
  input.symbols.emplace_back("BINARY");
  auto descriptor = IndexWriteCursorDescriptor();
  descriptor.root_page = RootPageNumber(0);
  descriptor.pending_root = true;
  input.write_cursors.push_back(std::move(descriptor));
  input.instructions = {
      CreateIndexRootInstruction{
          .cursor = WriteCursor(0),
          .output = Reg(0),
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  auto created = BytecodeProgram::Create(input);
  ASSERT_TRUE(created.has_value());
  EXPECT_EQ("create_index_root",
            InstructionKindName(InstructionKindOf(created->instructions()[0])));
  EXPECT_TRUE(created->write_cursor(WriteCursor(0)).pending_root);

  input.write_cursors[0].pending_root = false;
  EXPECT_EQ(ProgramErrorCode::InvalidRootPage, VerifyError(input));
  input.write_cursors[0].pending_root = true;
  input.write_cursors[0].root_page = RootPageNumber(3);
  EXPECT_EQ(ProgramErrorCode::InvalidRootPage, VerifyError(input));
  input.write_cursors[0].root_page = RootPageNumber(0);
  input.instructions[0] = OpenWriteCursorInstruction{.cursor = WriteCursor(0)};
  EXPECT_EQ(ProgramErrorCode::InvalidCursorDescriptor, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesTypedAnalyzeInstructions) {
  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Analyze;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.register_count = 3;
  input.constants.push_back(SqlValue::Text("Items"));
  input.symbols.emplace_back("BINARY");
  input.cursors.push_back(IndexCursorDescriptor());
  input.cursors.push_back(RowIdCursorDescriptor());
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(0),
      .columns =
          {
              WriteColumnDescriptor{.affinity = TypeAffinity::Blob},
              WriteColumnDescriptor{.affinity = TypeAffinity::Blob},
              WriteColumnDescriptor{.affinity = TypeAffinity::Blob},
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = true,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      CreateTableRootInstruction{
          .cursor = WriteCursor(0),
          .output = Reg(1),
      },
      ClearStat1Instruction{
          .cursor = WriteCursor(0),
          .scope = Stat1ClearScope::Table,
          .name = Reg(0),
      },
      ComputeIndexStat1Instruction{
          .cursor = Cursor(0),
          .key_term_count = 1,
          .emit_empty = false,
          .output = Reg(2),
      },
      ComputeTableStat1Instruction{
          .cursor = Cursor(1),
          .output = Reg(2),
      },
      CloseWriteCursorInstruction{.cursor = WriteCursor(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(input).has_value());
  EXPECT_EQ("clear_stat1", InstructionKindName(InstructionKindOf(input.instructions[2])));
  EXPECT_EQ("compute_index_stat1", InstructionKindName(InstructionKindOf(input.instructions[3])));
  EXPECT_EQ("compute_table_stat1", InstructionKindName(InstructionKindOf(input.instructions[4])));

  for (const auto policy :
       {Stat1IndexPolicy::Ordinary, Stat1IndexPolicy::UniqueNullable,
        Stat1IndexPolicy::UniqueNotNull, Stat1IndexPolicy::PrimaryWithoutRowid}) {
    std::get<ComputeIndexStat1Instruction>(input.instructions[3]).policy = policy;
    EXPECT_TRUE(VerifyProgram(input).has_value());
  }
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  std::get<ComputeIndexStat1Instruction>(input.instructions[3]).policy =
      static_cast<Stat1IndexPolicy>(255);
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
  std::get<ComputeIndexStat1Instruction>(input.instructions[3]).policy = Stat1IndexPolicy::Ordinary;
  std::get<ClearStat1Instruction>(input.instructions[2]).scope =
      static_cast<Stat1ClearScope>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesSorterBackedIndexRefillAssociationAndAppendPhase) {
  const ProgramInput input = IndexRefillProgramInput();
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(std::optional{WriteCursor(0)}, program->sorter(Sorter(0)).index_refill_cursor);
  EXPECT_EQ("insert_sorter_index", InstructionKindName(InstructionKindOf(input.instructions[6])));
  EXPECT_TRUE(program->write_effects().multi_write);
  EXPECT_TRUE(program->write_effects().may_abort);
}

TEST(BytecodeProgramTest, RejectsRefillAssociationsOutsideOneMatchingPendingIndex) {
  const auto rejects = [](const auto& mutate) {
    ProgramInput input = IndexRefillProgramInput();
    mutate(input);
    EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(input));
  };
  rejects([](ProgramInput& input) { input.sorters[0].index_refill_cursor = WriteCursor(1); });
  rejects([](ProgramInput& input) {
    input.write_cursors[0].pending_root = false;
    input.write_cursors[0].root_page = RootPageNumber(3);
  });
  rejects([](ProgramInput& input) { input.sorters[0].field_count = 3; });
  rejects([](ProgramInput& input) {
    input.symbols.emplace_back("NOCASE");
    input.sorters[0].key_columns[0].collation = Symbol(1);
  });
  rejects([](ProgramInput& input) {
    input.sorters[0].key_columns[0].order = BytecodeSortOrder::Descending;
    input.sorters[0].key_columns[0].null_placement = BytecodeNullPlacement::Last;
  });
  rejects([](ProgramInput& input) {
    input.sorters[0].key_columns[0].null_placement = BytecodeNullPlacement::Last;
  });
  rejects([](ProgramInput& input) {
    input.write_cursors[0].index_columns.back().order = BytecodeSortOrder::Descending;
  });
  rejects([](ProgramInput& input) { input.sorters.push_back(input.sorters[0]); });
  rejects([](ProgramInput& input) { input.top_ns.push_back(input.sorters[0]); });
  rejects([](ProgramInput& input) { input.relations.push_back(input.sorters[0]); });
  rejects([](ProgramInput& input) {
    auto comparison = RecordComparisonFixtureDescriptor();
    comparison.key_columns[0].field_index = comparison.field_count;
    input.record_comparisons.push_back(std::move(comparison));
    input.sorters.clear();
  });
  rejects([](ProgramInput& input) { input.statement_kind = ProgramStatementKind::Analyze; });
  rejects([](ProgramInput& input) { input.write_effects.multi_write = false; });
  rejects([](ProgramInput& input) { input.write_effects.may_abort = false; });
}

TEST(BytecodeProgramTest, RejectsIndexRefillSorterAndWriterPhaseViolations) {
  const auto rejects = [](ProgramErrorCode expected, const auto& mutate) {
    ProgramInput input = IndexRefillProgramInput();
    mutate(input);
    EXPECT_EQ(expected, VerifyError(input));
  };
  rejects(ProgramErrorCode::InvalidOrderingDescriptor,
          [](ProgramInput& input) { input.sorters[0].index_refill_cursor.reset(); });
  rejects(ProgramErrorCode::CursorNotOpen, [](ProgramInput& input) {
    input.instructions[0] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  });
  rejects(ProgramErrorCode::CapabilityNotPositioned, [](ProgramInput& input) {
    input.instructions[5] = InsertSorterIndexInstruction{.sorter = Sorter(0)};
  });
  rejects(ProgramErrorCode::CursorStateConflict, [](ProgramInput& input) {
    input.instructions[6] =
        InsertIndexInstruction{.cursor = WriteCursor(0), .first_value = Reg(0), .value_count = 2};
  });
  rejects(ProgramErrorCode::CursorStateConflict, [](ProgramInput& input) {
    input.instructions[6] =
        CheckUniqueIndexInstruction{.cursor = WriteCursor(0), .first_key = Reg(0), .key_count = 1};
  });
  rejects(ProgramErrorCode::CursorStateConflict, [](ProgramInput& input) {
    input.instructions[6] = ResetSorterInstruction{.sorter = Sorter(0)};
  });
  rejects(ProgramErrorCode::CursorStateConflict, [](ProgramInput& input) {
    input.instructions[6] = CloseWriteCursorInstruction{.cursor = WriteCursor(0)};
    input.instructions[7] = InsertSorterIndexInstruction{.sorter = Sorter(0)};
  });
}

TEST(BytecodeProgramTest, RejectsPrivateSorterRefillOfAnOuterIndexWriter) {
  ProgramInput input = IndexRefillProgramInput();
  input.subroutines.push_back(
      SubroutineDescriptor{.entry = Address(3), .end = Address(8), .kind = SubroutineKind::Read});
  input.instructions = {
      CreateIndexRootInstruction{.cursor = WriteCursor(0), .output = Reg(0)},
      CallSubroutineInstruction{.subroutine = SubroutineId{0}},
      HaltInstruction{},
      OpenSorterInstruction{.sorter = Sorter(0)},
      RewindSorterInstruction{.sorter = Sorter(0), .empty_target = Address(6)},
      NextSorterInstruction{.sorter = Sorter(0), .next_target = Address(5)},
      CloseSorterInstruction{.sorter = Sorter(0)},
      ReturnSubroutineInstruction{.subroutine = SubroutineId{0}},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, VerifyError(input));
}

TEST(BytecodeProgramTest, VerifiesTypedSorterLifecycleAndDataflow) {
  ProgramInput input;
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Text("payload"));
  input.sorters.push_back(OrderingDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      OpenSorterInstruction{.sorter = Sorter(0)},
      InsertSorterInstruction{.sorter = Sorter(0), .first_value = Reg(0), .value_count = 2},
      RewindSorterInstruction{.sorter = Sorter(0), .empty_target = Address(7)},
      ReadSorterFieldInstruction{.sorter = Sorter(0), .field = 0, .output = Reg(0)},
      NextSorterInstruction{.sorter = Sorter(0), .next_target = Address(5)},
      ResetSorterInstruction{.sorter = Sorter(0)},
      CloseSorterInstruction{.sorter = Sorter(0)},
      HaltInstruction{},
  };

  ASSERT_TRUE(VerifyProgram(input).has_value());
  const auto created = BytecodeProgram::Create(input);
  ASSERT_TRUE(created.has_value());
  EXPECT_FALSE(created->requires_database_snapshot());
  const std::array<std::string_view, 7> names{
      "open_sorter", "insert_sorter", "rewind_sorter", "read_sorter_field",
      "next_sorter", "reset_sorter",  "close_sorter",
  };
  for (std::size_t index = 0; index < names.size(); ++index) {
    EXPECT_EQ(names[index], InstructionKindName(InstructionKindOf(input.instructions[index + 2U])));
  }
}

TEST(BytecodeProgramTest, VerifiesTypedAggregateLifecycleAndDataflow) {
  ProgramInput input;
  input.register_count = 3;
  input.symbols.emplace_back("sum");
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(2));
  input.aggregates.push_back(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(1),
      .argument_count = 1,
  });
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      StepAggregateInstruction{
          .aggregate = Aggregate(0),
          .first_argument = Reg(0),
          .effect_output = Reg(0),
      },
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(2)},
      ResetAggregateInstruction{.aggregate = Aggregate(0)},
      StepAggregateInstruction{
          .aggregate = Aggregate(0),
          .first_argument = Reg(0),
          .effect_output = std::nullopt,
      },
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(2)},
      CloseAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };

  ASSERT_TRUE(VerifyProgram(input).has_value());
  const std::array<std::string_view, 5> names{
      "open_aggregate",  "step_aggregate",  "finalize_aggregate",
      "reset_aggregate", "close_aggregate",
  };
  EXPECT_EQ(names[0], InstructionKindName(InstructionKindOf(input.instructions[1])));
  EXPECT_EQ(names[1], InstructionKindName(InstructionKindOf(input.instructions[2])));
  EXPECT_EQ(names[2], InstructionKindName(InstructionKindOf(input.instructions[3])));
  EXPECT_EQ(names[3], InstructionKindName(InstructionKindOf(input.instructions[4])));
  EXPECT_EQ(names[1], InstructionKindName(InstructionKindOf(input.instructions[5])));
  EXPECT_EQ(names[2], InstructionKindName(InstructionKindOf(input.instructions[6])));
  EXPECT_EQ(names[4], InstructionKindName(InstructionKindOf(input.instructions[7])));

  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  ASSERT_TRUE(builder.AddSymbol("count").has_value());
  ASSERT_TRUE(builder.AddSymbol("BINARY").has_value());
  const auto aggregate = builder.AddAggregate(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(1),
      .argument_count = 0,
  });
  ASSERT_TRUE(aggregate.has_value());
  ASSERT_TRUE(builder.Append(OpenAggregateInstruction{.aggregate = *aggregate}).has_value());
  ASSERT_TRUE(builder
                  .Append(FinalizeAggregateInstruction{
                      .aggregate = *aggregate,
                      .output = Reg(0),
                  })
                  .has_value());
  ASSERT_TRUE(builder.Append(CloseAggregateInstruction{.aggregate = *aggregate}).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  auto built = std::move(builder).Build({});
  ASSERT_TRUE(built.has_value());
  EXPECT_EQ(0U, built->aggregate(*aggregate).argument_count);
}

TEST(BytecodeProgramTest, RejectsInvalidAggregateDescriptorsRangesAndLifecycle) {
  ProgramInput invalid_descriptor;
  invalid_descriptor.symbols.emplace_back("count");
  invalid_descriptor.aggregates.push_back(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(1),
      .argument_count = 0,
  });
  invalid_descriptor.instructions = {HaltInstruction{}};
  EXPECT_EQ(ProgramErrorCode::InvalidAggregateDescriptor, VerifyError(invalid_descriptor));

  ProgramInput invalid_id;
  invalid_id.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidAggregate, VerifyError(invalid_id));

  ProgramInput uninitialized;
  uninitialized.register_count = 1;
  uninitialized.symbols = {"sum", "BINARY"};
  uninitialized.aggregates.push_back(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(1),
      .argument_count = 1,
  });
  uninitialized.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      StepAggregateInstruction{
          .aggregate = Aggregate(0),
          .first_argument = Reg(0),
      },
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, VerifyError(uninitialized));

  ProgramInput zero_argument;
  zero_argument.register_count = 1;
  zero_argument.symbols = {"count", "BINARY"};
  zero_argument.aggregates.push_back(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(1),
      .argument_count = 0,
  });
  zero_argument.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      StepAggregateInstruction{
          .aggregate = Aggregate(0),
          .first_argument = Reg(1),
      },
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
      CloseAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(zero_argument).has_value());

  const auto lifecycle_input = [] {
    ProgramInput input;
    input.register_count = 1;
    input.symbols = {"count", "BINARY"};
    input.aggregates.push_back(AggregateDescriptor{
        .function = Symbol(0),
        .collation = Symbol(1),
        .argument_count = 0,
    });
    return input;
  };

  ProgramInput reset_accumulating = lifecycle_input();
  reset_accumulating.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      ResetAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(reset_accumulating));

  ProgramInput close_accumulating = lifecycle_input();
  close_accumulating.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      CloseAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(close_accumulating));

  ProgramInput halt_accumulating = lifecycle_input();
  halt_accumulating.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(halt_accumulating));

  ProgramInput step_finalized = lifecycle_input();
  step_finalized.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
      StepAggregateInstruction{
          .aggregate = Aggregate(0),
          .first_argument = Reg(1),
      },
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(step_finalized));

  ProgramInput branch_conflict = lifecycle_input();
  branch_conflict.constants.push_back(SqlValue::Integer(1));
  branch_conflict.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      JumpIfInstruction{
          .condition = JumpCondition::IfTrue,
          .input = Reg(0),
          .target = Address(5),
      },
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
      JumpInstruction{.target = Address(6)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(branch_conflict));

  ProgramInput finalized_halt = lifecycle_input();
  finalized_halt.instructions = {
      OpenAggregateInstruction{.aggregate = Aggregate(0)},
      FinalizeAggregateInstruction{.aggregate = Aggregate(0), .output = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_TRUE(VerifyProgram(finalized_halt).has_value());
}

TEST(BytecodeProgramTest, VerifiesTypedTopNLifecyclePendingCandidateAndBranches) {
  ProgramInput input;
  input.register_count = 3;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(4));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Text("payload"));
  input.top_ns.push_back(OrderingDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
      OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
      CheckTopNInstruction{
          .top_n = TopN(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(6),
      },
      InsertTopNInstruction{.top_n = TopN(0), .first_value = Reg(1), .value_count = 2},
      RewindTopNInstruction{.top_n = TopN(0), .empty_target = Address(9)},
      ReadTopNFieldInstruction{.top_n = TopN(0), .field = 1, .output = Reg(2)},
      NextTopNInstruction{.top_n = TopN(0), .next_target = Address(7)},
      ResetTopNInstruction{.top_n = TopN(0)},
      CloseTopNInstruction{.top_n = TopN(0)},
      HaltInstruction{},
  };

  ASSERT_TRUE(VerifyProgram(input).has_value());
  const std::array<std::string_view, 8> names{
      "open_top_n",       "check_top_n", "insert_top_n", "rewind_top_n",
      "read_top_n_field", "next_top_n",  "reset_top_n",  "close_top_n",
  };
  for (std::size_t index = 0; index < names.size(); ++index) {
    EXPECT_EQ(names[index], InstructionKindName(InstructionKindOf(input.instructions[index + 3U])));
  }
}

TEST(BytecodeProgramTest, RequiresAnInitializedValidResidualBoundForTopNBlockReset) {
  ProgramInput input;
  input.register_count = 2;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(2));
  input.top_ns.push_back(OrderingDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
      ResetTopNInstruction{.top_n = TopN(0), .residual_bound = Reg(1)},
      CloseTopNInstruction{.top_n = TopN(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, VerifyError(input));
  input.instructions[2] = ResetTopNInstruction{.top_n = TopN(0), .residual_bound = Reg(2)};
  EXPECT_EQ(ProgramErrorCode::InvalidRegister, VerifyError(input));
  input.instructions[2] = ResetTopNInstruction{.top_n = TopN(0), .residual_bound = Reg(0)};
  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, VerifiesTypedRelationLifecycleBranchesAndRecordComparison) {
  ProgramInput input;
  input.register_count = 5;
  input.symbols.emplace_back("BINARY");
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(10));
  input.constants.push_back(SqlValue::Integer(2));
  input.constants.push_back(SqlValue::Integer(20));
  input.relations.push_back(OrderingDescriptor());
  input.record_comparisons.push_back(RecordComparisonFixtureDescriptor());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
      LoadConstantInstruction{.constant = Constant(3), .output = Reg(3)},
      OpenRelationInstruction{.relation = Relation(0)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(6),
      },
      ContainsRelationInstruction{
          .relation = Relation(0),
          .first_key = Reg(0),
          .key_count = 1,
          .found_target = Address(7),
      },
      DeleteRelationInstruction{
          .relation = Relation(0),
          .first_key = Reg(0),
          .key_count = 1,
      },
      RewindRelationInstruction{.relation = Relation(0), .empty_target = Address(11)},
      ReadRelationFieldInstruction{.relation = Relation(0), .field = 0, .output = Reg(4)},
      NextRelationInstruction{.relation = Relation(0), .next_target = Address(9)},
      ResetRelationInstruction{.relation = Relation(0)},
      CloseRelationInstruction{.relation = Relation(0)},
      CompareRecordsInstruction{
          .comparison = RecordComparison(0),
          .left_first = Reg(0),
          .right_first = Reg(2),
          .output = Reg(4),
      },
      HaltInstruction{},
  };

  ASSERT_TRUE(VerifyProgram(input).has_value());
  const std::array expected_names{
      std::string_view{"open_relation"},     std::string_view{"insert_relation"},
      std::string_view{"contains_relation"}, std::string_view{"delete_relation"},
      std::string_view{"rewind_relation"},   std::string_view{"read_relation_field"},
      std::string_view{"next_relation"},     std::string_view{"reset_relation"},
      std::string_view{"close_relation"},    std::string_view{"compare_records"},
  };
  for (std::size_t index = 0; index < expected_names.size(); ++index) {
    EXPECT_EQ(expected_names[index],
              InstructionKindName(InstructionKindOf(input.instructions[index + 4U])));
  }
}

TEST(BytecodeProgramTest, RejectsInvalidRelationDescriptorsRangesEnumsAndLifecycle) {
  ProgramInput invalid_relation;
  invalid_relation.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidRelation, VerifyError(invalid_relation));

  ProgramInput invalid_comparison;
  invalid_comparison.register_count = 1;
  invalid_comparison.instructions = {
      CompareRecordsInstruction{
          .comparison = RecordComparison(0),
          .left_first = Reg(0),
          .right_first = Reg(0),
          .output = Reg(0),
      },
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidRecordComparison, VerifyError(invalid_comparison));

  ProgramInput malformed_comparison;
  malformed_comparison.symbols.emplace_back("BINARY");
  malformed_comparison.record_comparisons.push_back(RecordComparisonFixtureDescriptor());
  malformed_comparison.record_comparisons.back().key_columns[0].field_index = 2;
  malformed_comparison.instructions = {HaltInstruction{}};
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(malformed_comparison));

  ProgramInput invalid_mode;
  invalid_mode.register_count = 2;
  invalid_mode.symbols.emplace_back("BINARY");
  invalid_mode.constants.push_back(SqlValue::Integer(1));
  invalid_mode.relations.push_back(OrderingDescriptor());
  invalid_mode.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenRelationInstruction{.relation = Relation(0)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = static_cast<RelationInsertMode>(255),  // NOLINT
          .duplicate_target = Address(4),
      },
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(invalid_mode));

  ProgramInput read_before_rewind;
  read_before_rewind.register_count = 1;
  read_before_rewind.symbols.emplace_back("BINARY");
  read_before_rewind.relations.push_back(OrderingDescriptor());
  read_before_rewind.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      ReadRelationFieldInstruction{.relation = Relation(0), .field = 0, .output = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityNotPositioned, VerifyError(read_before_rewind));

  ProgramInput write_after_rewind;
  write_after_rewind.register_count = 2;
  write_after_rewind.symbols.emplace_back("BINARY");
  write_after_rewind.constants.push_back(SqlValue::Integer(1));
  write_after_rewind.relations.push_back(OrderingDescriptor());
  write_after_rewind.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenRelationInstruction{.relation = Relation(0)},
      RewindRelationInstruction{.relation = Relation(0), .empty_target = Address(5)},
      InsertRelationInstruction{
          .relation = Relation(0),
          .first_value = Reg(0),
          .value_count = 2,
          .mode = RelationInsertMode::KeepExisting,
          .duplicate_target = Address(5),
      },
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityNotWriting, VerifyError(write_after_rewind));

  ProgramInput state_conflict;
  state_conflict.symbols.emplace_back("BINARY");
  state_conflict.relations.push_back(OrderingDescriptor());
  state_conflict.instructions = {
      OpenRelationInstruction{.relation = Relation(0)},
      RewindRelationInstruction{.relation = Relation(0), .empty_target = Address(3)},
      ResetRelationInstruction{.relation = Relation(0)},
      CloseRelationInstruction{.relation = Relation(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(state_conflict));
}

TEST(BytecodeProgramTest, RejectsInvalidOrderingDescriptorsAndIds) {
  ProgramInput invalid_descriptor;
  invalid_descriptor.symbols.emplace_back("BINARY");
  invalid_descriptor.sorters.push_back(OrderingRecordDescriptor{});
  invalid_descriptor.instructions = {HaltInstruction{}};
  EXPECT_EQ(VerifyError(invalid_descriptor), ProgramErrorCode::InvalidOrderingDescriptor);

  ProgramInput invalid_column;
  invalid_column.symbols.emplace_back("BINARY");
  auto descriptor = OrderingDescriptor();
  descriptor.key_columns[0].null_placement = static_cast<BytecodeNullPlacement>(2);  // NOLINT
  invalid_column.top_ns.push_back(std::move(descriptor));
  invalid_column.instructions = {HaltInstruction{}};
  EXPECT_EQ(VerifyError(invalid_column), ProgramErrorCode::InvalidOrderingDescriptor);

  ProgramInput invalid_sorter;
  invalid_sorter.instructions = {
      OpenSorterInstruction{.sorter = Sorter(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(invalid_sorter), ProgramErrorCode::InvalidSorter);

  ProgramInput invalid_top_n;
  invalid_top_n.register_count = 1;
  invalid_top_n.constants.push_back(SqlValue::Integer(1));
  invalid_top_n.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(invalid_top_n), ProgramErrorCode::InvalidTopN);
}

TEST(BytecodeProgramTest, RejectsSorterAndTopNRegisterAndLifecycleViolations) {
  ProgramInput uninitialized_sorter;
  uninitialized_sorter.register_count = 2;
  uninitialized_sorter.symbols.emplace_back("BINARY");
  uninitialized_sorter.sorters.push_back(OrderingDescriptor());
  uninitialized_sorter.instructions = {
      OpenSorterInstruction{.sorter = Sorter(0)},
      InsertSorterInstruction{.sorter = Sorter(0), .first_value = Reg(0), .value_count = 2},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(uninitialized_sorter), ProgramErrorCode::UninitializedRegister);

  ProgramInput wrong_sorter_range;
  wrong_sorter_range.register_count = 2;
  wrong_sorter_range.symbols.emplace_back("BINARY");
  wrong_sorter_range.sorters.push_back(OrderingDescriptor());
  wrong_sorter_range.constants.push_back(SqlValue::Integer(1));
  wrong_sorter_range.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenSorterInstruction{.sorter = Sorter(0)},
      InsertSorterInstruction{.sorter = Sorter(0), .first_value = Reg(0), .value_count = 1},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(wrong_sorter_range), ProgramErrorCode::InvalidRegisterRange);

  ProgramInput read_before_rewind;
  read_before_rewind.register_count = 1;
  read_before_rewind.symbols.emplace_back("BINARY");
  read_before_rewind.sorters.push_back(OrderingDescriptor());
  read_before_rewind.instructions = {
      OpenSorterInstruction{.sorter = Sorter(0)},
      ReadSorterFieldInstruction{.sorter = Sorter(0), .field = 0, .output = Reg(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(read_before_rewind), ProgramErrorCode::CapabilityNotPositioned);

  ProgramInput pending_required;
  pending_required.register_count = 3;
  pending_required.symbols.emplace_back("BINARY");
  pending_required.constants.push_back(SqlValue::Integer(1));
  pending_required.top_ns.push_back(OrderingDescriptor());
  pending_required.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
      OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
      InsertTopNInstruction{.top_n = TopN(0), .first_value = Reg(1), .value_count = 2},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(pending_required), ProgramErrorCode::TopNCandidateRequired);

  ProgramInput pending_conflict = std::move(pending_required);
  pending_conflict.instructions[4] = CheckTopNInstruction{
      .top_n = TopN(0),
      .first_key = Reg(1),
      .key_count = 1,
      .rejected_target = Address(6),
  };
  pending_conflict.instructions[5] = JumpInstruction{.target = Address(6)};
  pending_conflict.instructions.emplace_back(HaltInstruction{});
  EXPECT_EQ(VerifyError(pending_conflict), ProgramErrorCode::CapabilityStateConflict);

  ProgramInput sorter_open_twice;
  sorter_open_twice.symbols.emplace_back("BINARY");
  sorter_open_twice.sorters.push_back(OrderingDescriptor());
  sorter_open_twice.instructions = {
      OpenSorterInstruction{.sorter = Sorter(0)},
      OpenSorterInstruction{.sorter = Sorter(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(sorter_open_twice), ProgramErrorCode::CapabilityAlreadyOpen);

  ProgramInput sorter_close_closed;
  sorter_close_closed.symbols.emplace_back("BINARY");
  sorter_close_closed.sorters.push_back(OrderingDescriptor());
  sorter_close_closed.instructions = {
      CloseSorterInstruction{.sorter = Sorter(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(sorter_close_closed), ProgramErrorCode::CapabilityAlreadyClosed);

  ProgramInput top_n_pending;
  top_n_pending.register_count = 2;
  top_n_pending.symbols.emplace_back("BINARY");
  top_n_pending.constants.push_back(SqlValue::Integer(1));
  top_n_pending.top_ns.push_back(OrderingDescriptor());
  top_n_pending.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)},
      CheckTopNInstruction{
          .top_n = TopN(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(5),
      },
      CheckTopNInstruction{
          .top_n = TopN(0),
          .first_key = Reg(1),
          .key_count = 1,
          .rejected_target = Address(5),
      },
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(top_n_pending), ProgramErrorCode::TopNCandidatePending);
}

TEST(BytecodeProgramTest, BuilderResolvesSorterAndTopNBranchLabels) {
  auto sorter_created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(sorter_created.has_value());
  ProgramBuilder sorter_builder = std::move(*sorter_created);
  ASSERT_TRUE(sorter_builder.AddSymbol("BINARY").has_value());
  ASSERT_TRUE(sorter_builder.AddSorter(OrderingDescriptor()).has_value());
  const auto empty_sorter = sorter_builder.CreateLabel();
  const auto next_sorter = sorter_builder.CreateLabel();
  ASSERT_TRUE(empty_sorter.has_value());
  ASSERT_TRUE(next_sorter.has_value());
  ASSERT_TRUE(sorter_builder.Append(OpenSorterInstruction{.sorter = Sorter(0)}).has_value());
  ASSERT_TRUE(sorter_builder.EmitRewindSorter(Sorter(0), *empty_sorter).has_value());
  ASSERT_TRUE(sorter_builder.BindLabel(*next_sorter).has_value());
  ASSERT_TRUE(sorter_builder.EmitNextSorter(Sorter(0), *next_sorter).has_value());
  ASSERT_TRUE(sorter_builder.BindLabel(*empty_sorter).has_value());
  ASSERT_TRUE(sorter_builder.Append(ResetSorterInstruction{.sorter = Sorter(0)}).has_value());
  ASSERT_TRUE(sorter_builder.Append(CloseSorterInstruction{.sorter = Sorter(0)}).has_value());
  ASSERT_TRUE(sorter_builder.Append(HaltInstruction{}).has_value());

  auto sorter_program = std::move(sorter_builder).Build({});
  ASSERT_TRUE(sorter_program.has_value());
  EXPECT_EQ(Address(3),
            std::get<RewindSorterInstruction>(sorter_program->instructions()[1]).empty_target);
  EXPECT_EQ(Address(2),
            std::get<NextSorterInstruction>(sorter_program->instructions()[2]).next_target);

  auto top_n_created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(top_n_created.has_value());
  ProgramBuilder top_n_builder = std::move(*top_n_created);
  ASSERT_TRUE(top_n_builder.AddSymbol("BINARY").has_value());
  OrderingRecordDescriptor top_n_descriptor = OrderingDescriptor();
  top_n_descriptor.field_count = 1;
  ASSERT_TRUE(top_n_builder.AddTopN(std::move(top_n_descriptor)).has_value());
  ASSERT_TRUE(top_n_builder.AddConstant(SqlValue::Integer(1)).has_value());
  const auto rejected = top_n_builder.CreateLabel();
  const auto empty_top_n = top_n_builder.CreateLabel();
  const auto next_top_n = top_n_builder.CreateLabel();
  ASSERT_TRUE(rejected.has_value());
  ASSERT_TRUE(empty_top_n.has_value());
  ASSERT_TRUE(next_top_n.has_value());
  ASSERT_TRUE(
      top_n_builder.Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)}));
  ASSERT_TRUE(top_n_builder.Append(OpenTopNInstruction{.top_n = TopN(0), .bound = Reg(0)}));
  ASSERT_TRUE(top_n_builder.EmitCheckTopN(TopN(0), Reg(0), 1, *rejected).has_value());
  ASSERT_TRUE(top_n_builder.Append(
      InsertTopNInstruction{.top_n = TopN(0), .first_value = Reg(0), .value_count = 1}));
  ASSERT_TRUE(top_n_builder.BindLabel(*rejected).has_value());
  ASSERT_TRUE(top_n_builder.EmitRewindTopN(TopN(0), *empty_top_n).has_value());
  ASSERT_TRUE(top_n_builder.BindLabel(*next_top_n).has_value());
  ASSERT_TRUE(top_n_builder.EmitNextTopN(TopN(0), *next_top_n).has_value());
  ASSERT_TRUE(top_n_builder.BindLabel(*empty_top_n).has_value());
  ASSERT_TRUE(top_n_builder.Append(ResetTopNInstruction{.top_n = TopN(0)}).has_value());
  ASSERT_TRUE(top_n_builder.Append(CloseTopNInstruction{.top_n = TopN(0)}).has_value());
  ASSERT_TRUE(top_n_builder.Append(HaltInstruction{}).has_value());

  auto top_n_program = std::move(top_n_builder).Build({});
  ASSERT_TRUE(top_n_program.has_value());
  EXPECT_EQ(Address(4),
            std::get<CheckTopNInstruction>(top_n_program->instructions()[2]).rejected_target);
  EXPECT_EQ(Address(6),
            std::get<RewindTopNInstruction>(top_n_program->instructions()[4]).empty_target);
  EXPECT_EQ(Address(5),
            std::get<NextTopNInstruction>(top_n_program->instructions()[5]).next_target);
}

TEST(BytecodeProgramTest, BuilderResolvesRelationBranchLabelsAndDescriptors) {
  auto created = ProgramBuilder::Create({}, Resources(2));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  ASSERT_TRUE(builder.AddSymbol("BINARY").has_value());
  ASSERT_TRUE(builder.AddRelation(OrderingDescriptor()).has_value());
  ASSERT_TRUE(builder.AddRecordComparison(RecordComparisonFixtureDescriptor()).has_value());
  ASSERT_TRUE(builder.AddConstant(SqlValue::Integer(1)).has_value());
  const auto duplicate = builder.CreateLabel();
  const auto found = builder.CreateLabel();
  const auto empty = builder.CreateLabel();
  const auto next = builder.CreateLabel();
  ASSERT_TRUE(duplicate.has_value());
  ASSERT_TRUE(found.has_value());
  ASSERT_TRUE(empty.has_value());
  ASSERT_TRUE(next.has_value());
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)}));
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)}));
  ASSERT_TRUE(builder.Append(OpenRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(
      builder
          .EmitInsertRelation(Relation(0), Reg(0), 2, RelationInsertMode::KeepExisting, *duplicate)
          .has_value());
  ASSERT_TRUE(builder.BindLabel(*duplicate).has_value());
  ASSERT_TRUE(builder.EmitContainsRelation(Relation(0), Reg(0), 1, *found).has_value());
  ASSERT_TRUE(builder.BindLabel(*found).has_value());
  ASSERT_TRUE(builder.EmitRewindRelation(Relation(0), *empty).has_value());
  ASSERT_TRUE(builder.BindLabel(*next).has_value());
  ASSERT_TRUE(builder.EmitNextRelation(Relation(0), *next).has_value());
  ASSERT_TRUE(builder.BindLabel(*empty).has_value());
  ASSERT_TRUE(builder.Append(ResetRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(builder.Append(CloseRelationInstruction{.relation = Relation(0)}));
  ASSERT_TRUE(builder.Append(CompareRecordsInstruction{
      .comparison = RecordComparison(0),
      .left_first = Reg(0),
      .right_first = Reg(0),
      .output = Reg(0),
  }));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(Address(4),
            std::get<InsertRelationInstruction>(program->instructions()[3]).duplicate_target);
  EXPECT_EQ(Address(5),
            std::get<ContainsRelationInstruction>(program->instructions()[4]).found_target);
  EXPECT_EQ(Address(7),
            std::get<RewindRelationInstruction>(program->instructions()[5]).empty_target);
  EXPECT_EQ(Address(6), std::get<NextRelationInstruction>(program->instructions()[6]).next_target);
  EXPECT_EQ(2U, program->relation(Relation(0)).field_count);
  EXPECT_EQ(2U, program->record_comparison(RecordComparison(0)).field_count);
}

TEST(BytecodeProgramTest, PublishesDirectInputAsImmutableContiguousStorage) {
  auto created = BytecodeProgram::Create(ScalarProgramInput());
  ASSERT_TRUE(created.has_value());

  const BytecodeProgram& program = *created;
  EXPECT_EQ(program.schema_version().schema_cookie, 7U);
  EXPECT_EQ(program.schema_version().generation, 11U);
  EXPECT_EQ(program.register_count(), 1U);
  EXPECT_EQ(program.parameter_count(), 0U);
  EXPECT_FALSE(program.requires_database_snapshot());
  EXPECT_EQ(program.constants().size(), 1U);
  EXPECT_EQ(program.instructions().size(), 3U);
  EXPECT_EQ(program.result_columns().front().name, "value");
  const auto integer = program.constant(Constant(0)).integer_value();
  EXPECT_EQ(integer.value_or(0), 42);
  EXPECT_EQ(InstructionKindOf(program.instruction(Address(1))), InstructionKind::ResultRow);
  EXPECT_GT(program.verification_metrics().owned_bytes, 0U);
  static_assert(std::is_same_v<decltype(program.instructions()), std::span<const Instruction>>);
}

TEST(BytecodeProgramTest, PublishesExecutionAndWriteMetadata) {
  static_assert(!std::is_convertible_v<CursorId, WriteCursorId>);

  ProgramInput input;
  input.statement_kind = ProgramStatementKind::Update;
  input.transaction_access = ProgramTransactionAccess::Write;
  input.rollback_mode = ProgramRollbackMode::StatementScope;
  input.write_effects = {.multi_write = true, .may_abort = true};
  input.mutation_result = MutationResultMetadata{
      .publishes_changes = true,
      .publishes_last_insert_rowid = false,
  };
  input.constants.push_back(SqlValue::Text("default"));
  input.write_cursors.push_back(WriteCursorDescriptor{
      .root_page = RootPageNumber(2),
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
                  .default_value = Constant(0),
              },
          },
      .rowid_alias = 0,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  input.instructions = {HaltInstruction{}};

  auto created = BytecodeProgram::Create(input);
  ASSERT_TRUE(created.has_value());
  const BytecodeProgram& program = *created;
  EXPECT_EQ(ProgramStatementKind::Update, program.statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, program.transaction_access());
  EXPECT_EQ(ProgramRollbackMode::StatementScope, program.rollback_mode());
  EXPECT_EQ(input.write_effects, program.write_effects());
  EXPECT_TRUE(program.uses_statement_journal());
  EXPECT_TRUE(program.requires_database_snapshot());
  EXPECT_TRUE(program.mutation_result().publishes_changes);
  ASSERT_EQ(1U, program.write_cursors().size());
  EXPECT_EQ(RootPageNumber(2), program.write_cursor(WriteCursor(0)).root_page);

  input.statement_kind = ProgramStatementKind::Select;
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));

  input.statement_kind = ProgramStatementKind::Update;
  input.write_cursors.front().columns[1].default_value = Constant(1);
  EXPECT_EQ(ProgramErrorCode::InvalidCursorDescriptor, VerifyError(input));

  input.write_cursors.front().columns[1].default_value = Constant(0);
  input.transaction_access = static_cast<ProgramTransactionAccess>(255);  // NOLINT
  EXPECT_EQ(ProgramErrorCode::InvalidEnumValue, VerifyError(input));
}

TEST(BytecodeProgramTest, RequiresCanonicalMutationResultMetadataForEachStatementKind) {
  const auto input_for = [](ProgramStatementKind kind, MutationResultMetadata mutation_result) {
    ProgramInput input;
    input.statement_kind = kind;
    input.transaction_access = kind == ProgramStatementKind::Select
                                   ? ProgramTransactionAccess::Read
                                   : ProgramTransactionAccess::Write;
    input.mutation_result = mutation_result;
    input.instructions.emplace_back(HaltInstruction{});
    return input;
  };

  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::Select, {})).has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::Insert,
                                      MutationResultMetadata{
                                          .publishes_changes = true,
                                          .publishes_last_insert_rowid = true,
                                      }))
                  .has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::Update,
                                      MutationResultMetadata{
                                          .publishes_changes = true,
                                          .publishes_last_insert_rowid = false,
                                      }))
                  .has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::Delete,
                                      MutationResultMetadata{
                                          .publishes_changes = true,
                                          .publishes_last_insert_rowid = false,
                                      }))
                  .has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::CreateTable, {})).has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::CreateIndex, {})).has_value());
  EXPECT_TRUE(VerifyProgram(input_for(ProgramStatementKind::Analyze, {})).has_value());

  EXPECT_EQ(
      ProgramErrorCode::InvalidExecutionMetadata,
      VerifyError(input_for(ProgramStatementKind::Select, MutationResultMetadata{
                                                              .publishes_changes = true,
                                                              .publishes_last_insert_rowid = false,
                                                          })));
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata,
            VerifyError(input_for(ProgramStatementKind::Insert, {})));
  EXPECT_EQ(
      ProgramErrorCode::InvalidExecutionMetadata,
      VerifyError(input_for(ProgramStatementKind::Update, MutationResultMetadata{
                                                              .publishes_changes = true,
                                                              .publishes_last_insert_rowid = true,
                                                          })));
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata,
            VerifyError(input_for(ProgramStatementKind::Delete, {})));
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata,
            VerifyError(input_for(ProgramStatementKind::CreateTable,
                                  MutationResultMetadata{
                                      .publishes_changes = true,
                                      .publishes_last_insert_rowid = false,
                                  })));
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata,
            VerifyError(input_for(ProgramStatementKind::CreateIndex,
                                  MutationResultMetadata{
                                      .publishes_changes = true,
                                      .publishes_last_insert_rowid = false,
                                  })));
  EXPECT_EQ(
      ProgramErrorCode::InvalidExecutionMetadata,
      VerifyError(input_for(ProgramStatementKind::Analyze, MutationResultMetadata{
                                                               .publishes_changes = true,
                                                               .publishes_last_insert_rowid = false,
                                                           })));
}

TEST(BytecodeProgramTest, AdmitsNonReadOnlyDdlWithReadSnapshotAccess) {
  for (const auto kind : {ProgramStatementKind::CreateTable, ProgramStatementKind::CreateIndex}) {
    auto builder = ProgramBuilder::Create({}, Resources(0));
    ASSERT_TRUE(builder.has_value());
    ASSERT_TRUE(builder
                    ->SetExecutionMetadata(kind, ProgramTransactionAccess::Read,
                                           ProgramRollbackMode::StatementScope)
                    .has_value());
    ASSERT_TRUE(builder->RequireDatabaseSnapshot().has_value());
    ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
    auto program = std::move(*builder).Build({});
    ASSERT_TRUE(program.has_value());
    EXPECT_FALSE(program->read_only());
    EXPECT_EQ(ProgramTransactionAccess::Read, program->transaction_access());
    EXPECT_TRUE(program->requires_database_snapshot());
    EXPECT_FALSE(program->uses_statement_journal());
    EXPECT_TRUE(program->write_cursors().empty());
  }
  auto ordinary = BytecodeProgram::Create(ScalarProgramInput());
  ASSERT_TRUE(ordinary.has_value());
  EXPECT_TRUE(ordinary->read_only());
}

TEST(BytecodeProgramTest, RejectsReadDdlWithoutItsVerifiedSnapshotContract) {
  for (const auto kind : {ProgramStatementKind::CreateTable, ProgramStatementKind::CreateIndex}) {
    ProgramInput input;
    input.statement_kind = kind;
    input.rollback_mode = ProgramRollbackMode::StatementScope;
    input.instructions.emplace_back(HaltInstruction{});
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
    input.requires_database_snapshot = true;
    ASSERT_TRUE(VerifyProgram(input).has_value());
    input.write_effects.multi_write = true;
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
    input.write_effects = {};
    input.write_effects.may_abort = true;
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
    input.write_effects = {};
    input.rollback_mode = ProgramRollbackMode::TransactionScope;
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
    input.rollback_mode = ProgramRollbackMode::StatementScope;
    input.register_count = 1U;
    input.instructions = {
        IncrementSchemaCookieInstruction{.output = Reg(0)},
        HaltInstruction{},
    };
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
  }
}

TEST(BytecodeProgramTest, RejectsInstructionsOutsideTheirStatementFamily) {
  const auto expect_rejected = [](ProgramStatementKind kind, MutationResultMetadata mutation_result,
                                  Instruction instruction) {
    ProgramInput input;
    input.statement_kind = kind;
    input.transaction_access = kind == ProgramStatementKind::Select
                                   ? ProgramTransactionAccess::Read
                                   : ProgramTransactionAccess::Write;
    input.mutation_result = mutation_result;
    input.register_count = 4;
    input.instructions.push_back(instruction);
    EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(input));
  };
  const MutationResultMetadata kInsertResults{
      .publishes_changes = true,
      .publishes_last_insert_rowid = true,
  };
  const MutationResultMetadata kMutationResults{
      .publishes_changes = true,
      .publishes_last_insert_rowid = false,
  };

  expect_rejected(ProgramStatementKind::Delete, kMutationResults,
                  ResolveInsertRowIdInstruction{
                      .cursor = WriteCursor(0),
                      .input = Reg(0),
                      .output = Reg(1),
                  });
  expect_rejected(ProgramStatementKind::Delete, kMutationResults,
                  CheckUpdateRowIdInstruction{
                      .cursor = WriteCursor(0),
                      .old_rowid = Reg(0),
                      .new_rowid = Reg(1),
                  });
  expect_rejected(ProgramStatementKind::Insert, kInsertResults,
                  CreateIndexRootInstruction{
                      .cursor = WriteCursor(0),
                      .output = Reg(0),
                  });
  expect_rejected(ProgramStatementKind::Select, {},
                  BuildTableRecordInstruction{
                      .cursor = WriteCursor(0),
                      .first_value = Reg(0),
                      .value_count = 1,
                      .output = Reg(1),
                  });
  expect_rejected(ProgramStatementKind::Update, kMutationResults,
                  InsertTableInstruction{
                      .cursor = WriteCursor(0),
                      .rowid = Reg(0),
                      .record = Reg(1),
                  });
  expect_rejected(ProgramStatementKind::Insert, kInsertResults,
                  DeleteTableInstruction{.cursor = WriteCursor(0), .rowid = Reg(0)});
  expect_rejected(ProgramStatementKind::Delete, kMutationResults,
                  UpdateTableInstruction{
                      .cursor = WriteCursor(0),
                      .old_rowid = Reg(0),
                      .new_rowid = Reg(1),
                      .record = Reg(2),
                  });
  expect_rejected(ProgramStatementKind::Update, kMutationResults,
                  ResultRowInstruction{.first = Reg(0), .count = 1});
}

TEST(BytecodeProgramTest, CanonicalizesCallerStorageBeforePublication) {
  ProgramInput input = ScalarProgramInput();
  input.instructions.reserve(1024);
  input.symbols.emplace_back("BINARY");
  input.cursors.push_back(RowIdCursorDescriptor());
  const Instruction* source_instructions = input.instructions.data();
  const CursorFieldSource* source_fields = input.cursors.front().fields.data();

  auto created = BytecodeProgram::Create(input);
  ASSERT_TRUE(created.has_value());
  ASSERT_EQ(created->cursors().size(), 1U);
  EXPECT_TRUE(created->requires_database_snapshot());
  EXPECT_NE(created->instructions().data(), source_instructions);
  EXPECT_NE(created->cursors().front().fields.data(), source_fields);

  input.instructions.front() = JumpInstruction{.target = Address(99)};
  input.constants.front() = SqlValue::Integer(99);
  input.symbols.front() = "changed";
  input.cursors.front().root_page = RootPageNumber(99);
  EXPECT_EQ(InstructionKindOf(created->instructions().front()), InstructionKind::LoadConstant);
  EXPECT_EQ(created->cursors().front().root_page, RootPageNumber(2));
  EXPECT_EQ(created->constant(Constant(0)).integer_value().value_or(0), 42);
  EXPECT_EQ(created->symbol(Symbol(0)), "BINARY");
}

TEST(BytecodeProgramTest, CanonicalizationDropsExcessCallerCapacity) {
  ProgramInput input;
  input.instructions.reserve(1024);
  input.instructions.emplace_back(HaltInstruction{});

  ProgramLimits limits;
  limits.maximum_owned_bytes = sizeof(Instruction) * 8;
  EXPECT_EQ(VerifyError(input, limits), ProgramErrorCode::OwnedBytesLimitExceeded);

  auto created = BytecodeProgram::Create(input, limits);
  ASSERT_TRUE(created.has_value());
  EXPECT_LE(created->verification_metrics().owned_bytes, limits.maximum_owned_bytes);
}

TEST(BytecodeProgramTest, BuilderResolvesOwnedForwardAndBackwardLabels) {
  auto created = ProgramBuilder::Create(
      SchemaVersionRequirement{.schema_cookie = 2, .generation = 3}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto constant = builder.AddConstant(SqlValue::Integer(1));
  auto loop = builder.CreateLabel();
  auto done = builder.CreateLabel();
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(loop.has_value());
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(builder.BindLabel(*loop).has_value());
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));
  ASSERT_TRUE(builder.EmitJumpIf(Reg(0), JumpCondition::IfTrue, *done));
  ASSERT_TRUE(builder.EmitJump(*loop));
  ASSERT_TRUE(builder.BindLabel(*done).has_value());
  ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = Reg(0), .count = 1}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({IntegerResultColumn()});
  ASSERT_TRUE(program.has_value());
  ASSERT_EQ(program->instructions().size(), 5U);
  EXPECT_EQ(std::get<JumpIfInstruction>(program->instructions()[1]).target, Address(3));
  EXPECT_EQ(std::get<JumpInstruction>(program->instructions()[2]).target, Address(0));
}

TEST(BytecodeProgramTest, BuilderPublishesExplicitDatabaseSnapshotRequirement) {
  auto created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  ASSERT_TRUE(builder.RequireDatabaseSnapshot().has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());

  auto program = std::move(builder).Build({});

  ASSERT_TRUE(program.has_value());
  EXPECT_TRUE(program->requires_database_snapshot());
}

TEST(BytecodeProgramTest, BuilderPublishesWriteExecutionMetadata) {
  auto created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  auto default_value = builder.AddConstant(SqlValue::Text("default"));
  ASSERT_TRUE(default_value.has_value());
  ASSERT_TRUE(builder
                  .SetExecutionMetadata(ProgramStatementKind::Insert,
                                        ProgramTransactionAccess::Write,
                                        ProgramRollbackMode::TransactionScope,
                                        MutationResultMetadata{
                                            .publishes_changes = true,
                                            .publishes_last_insert_rowid = true,
                                        },
                                        ProgramWriteEffects{
                                            .multi_write = true,
                                        })
                  .has_value());
  ASSERT_TRUE(builder.MarkMayAbort().has_value());
  auto cursor = builder.AddWriteCursor(WriteCursorDescriptor{
      .root_page = RootPageNumber(2),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = false,
                  .rowid_alias = false,
                  .default_value = *default_value,
              },
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .storage = WriteCursorStorageKind::RowIdTable,
  });
  ASSERT_TRUE(cursor.has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(WriteCursorId(0), *cursor);
  EXPECT_EQ(ProgramStatementKind::Insert, program->statement_kind());
  EXPECT_EQ(ProgramTransactionAccess::Write, program->transaction_access());
  EXPECT_TRUE(program->requires_database_snapshot());
  EXPECT_EQ(1U, program->write_cursors().size());
}

TEST(BytecodeProgramTest, BuilderRejectsDirectNumericBranchesAndForeignLabels) {
  auto first = ProgramBuilder::Create({}, Resources(0));
  auto second = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  auto label = first->CreateLabel();
  ASSERT_TRUE(label.has_value());
  auto direct = first->Append(JumpInstruction{.target = Address(0)});
  ASSERT_FALSE(direct.has_value());
  EXPECT_EQ(direct.error().code, ProgramErrorCode::BranchRequiresLabel);
  auto direct_index = first->Append(SeekIndexInstruction{
      .cursor = Cursor(0),
      .first_key = Reg(0),
      .key_count = 1,
      .missing_target = Address(0),
      .mode = IndexSeekMode::Equal,
  });
  ASSERT_FALSE(direct_index.has_value());
  EXPECT_EQ(direct_index.error().code, ProgramErrorCode::BranchRequiresLabel);
  auto direct_index_range = first->Append(CheckIndexRangeInstruction{
      .cursor = Cursor(0),
      .first_key = Reg(0),
      .key_count = 1,
      .end_target = Address(0),
  });
  ASSERT_FALSE(direct_index_range.has_value());
  EXPECT_EQ(direct_index_range.error().code, ProgramErrorCode::BranchRequiresLabel);
  const auto direct_last =
      first->Append(LastInstruction{.cursor = Cursor(0), .empty_target = Address(0)});
  ASSERT_FALSE(direct_last.has_value());
  EXPECT_EQ(direct_last.error().code, ProgramErrorCode::BranchRequiresLabel);
  const auto direct_previous =
      first->Append(PreviousInstruction{.cursor = Cursor(0), .previous_target = Address(0)});
  ASSERT_FALSE(direct_previous.has_value());
  EXPECT_EQ(direct_previous.error().code, ProgramErrorCode::BranchRequiresLabel);
  const auto direct_sorter =
      first->Append(RewindSorterInstruction{.sorter = Sorter(0), .empty_target = Address(0)});
  ASSERT_FALSE(direct_sorter.has_value());
  EXPECT_EQ(direct_sorter.error().code, ProgramErrorCode::BranchRequiresLabel);
  const auto direct_top_n = first->Append(CheckTopNInstruction{
      .top_n = TopN(0),
      .first_key = Reg(0),
      .key_count = 1,
      .rejected_target = Address(0),
  });
  ASSERT_FALSE(direct_top_n.has_value());
  EXPECT_EQ(direct_top_n.error().code, ProgramErrorCode::BranchRequiresLabel);

  auto foreign = second->EmitJump(*label);
  ASSERT_FALSE(foreign.has_value());
  EXPECT_EQ(foreign.error().code, ProgramErrorCode::ForeignLabel);
}

TEST(BytecodeProgramTest, BuilderRejectsDoubleBoundAndUnboundLabels) {
  auto created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto bound = builder.CreateLabel();
  const auto unbound = builder.CreateLabel();
  ASSERT_TRUE(bound.has_value());
  ASSERT_TRUE(unbound.has_value());
  ASSERT_TRUE(builder.BindLabel(*bound).has_value());
  auto rebound = builder.BindLabel(*bound);
  ASSERT_FALSE(rebound.has_value());
  EXPECT_EQ(rebound.error().code, ProgramErrorCode::LabelAlreadyBound);
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_FALSE(program.has_value());
  EXPECT_EQ(program.error().code, ProgramErrorCode::UnboundLabel);
}

TEST(BytecodeProgramTest, MovingBuilderTransfersAndInvalidatesLabelOwner) {
  auto created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder source = std::move(*created);
  auto label = source.CreateLabel();
  ASSERT_TRUE(label.has_value());

  ProgramBuilder destination = std::move(source);
  // Moved-from rejection is part of the public builder contract.
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  auto source_label = source.CreateLabel();
  ASSERT_FALSE(source_label.has_value());
  EXPECT_EQ(source_label.error().code, ProgramErrorCode::InvalidBuilder);
  auto source_append = source.Append(HaltInstruction{});
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(source_append.has_value());
  EXPECT_EQ(source_append.error().code, ProgramErrorCode::InvalidBuilder);

  ASSERT_TRUE(destination.BindLabel(*label).has_value());
  ASSERT_TRUE(destination.Append(HaltInstruction{}));
  EXPECT_TRUE(std::move(destination).Build({}).has_value());
}

TEST(BytecodeProgramTest, BuilderResolvesCursorControlFlowLabels) {
  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto cursor = builder.AddCursor(RowIdCursorDescriptor());
  auto loop = builder.CreateLabel();
  auto done = builder.CreateLabel();
  ASSERT_TRUE(cursor.has_value());
  ASSERT_TRUE(loop.has_value());
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(builder.Append(OpenReadCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.EmitRewind(*cursor, *done));
  ASSERT_TRUE(builder.BindLabel(*loop).has_value());
  ASSERT_TRUE(builder.Append(ReadRowIdInstruction{.cursor = *cursor, .output = Reg(0)}));
  ASSERT_TRUE(builder.EmitNext(*cursor, *loop));
  ASSERT_TRUE(builder.BindLabel(*done).has_value());
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(std::get<RewindInstruction>(program->instructions()[1]).empty_target, Address(4));
  EXPECT_EQ(std::get<NextInstruction>(program->instructions()[3]).next_target, Address(2));
}

TEST(BytecodeProgramTest, BuilderResolvesReverseCursorControlFlowLabels) {
  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto cursor = builder.AddCursor(RowIdCursorDescriptor());
  auto loop = builder.CreateLabel();
  auto done = builder.CreateLabel();
  ASSERT_TRUE(cursor.has_value());
  ASSERT_TRUE(loop.has_value());
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(builder.Append(OpenReadCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.EmitLast(*cursor, *done));
  ASSERT_TRUE(builder.BindLabel(*loop).has_value());
  ASSERT_TRUE(builder.Append(ReadRowIdInstruction{.cursor = *cursor, .output = Reg(0)}));
  ASSERT_TRUE(builder.EmitPrevious(*cursor, *loop));
  ASSERT_TRUE(builder.BindLabel(*done).has_value());
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(std::get<LastInstruction>(program->instructions()[1]).empty_target, Address(4));
  EXPECT_EQ(std::get<PreviousInstruction>(program->instructions()[3]).previous_target, Address(2));
}

TEST(BytecodeProgramTest, BuilderResolvesSeekSuccessAndMissingPaths) {
  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto constant = builder.AddConstant(SqlValue::Integer(1));
  auto cursor = builder.AddCursor(RowIdCursorDescriptor());
  auto missing = builder.CreateLabel();
  auto done = builder.CreateLabel();
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(cursor.has_value());
  ASSERT_TRUE(missing.has_value());
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));
  ASSERT_TRUE(builder.Append(OpenReadCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.EmitSeekRowId(*cursor, Reg(0), *missing, RowIdSeekMode::Greater));
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.EmitJump(*done));
  ASSERT_TRUE(builder.BindLabel(*missing).has_value());
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.EmitJump(*done));
  ASSERT_TRUE(builder.BindLabel(*done).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(std::get<SeekRowIdInstruction>(program->instructions()[2]).missing_target, Address(5));
  EXPECT_EQ(std::get<SeekRowIdInstruction>(program->instructions()[2]).mode,
            RowIdSeekMode::Greater);
}

TEST(BytecodeProgramTest, BuilderResolvesIndexRangeControlFlow) {
  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  auto key = builder.AddConstant(SqlValue::Text("bin-05"));
  const auto binary = builder.AddSymbol("BINARY");
  ASSERT_TRUE(key.has_value());
  ASSERT_TRUE(binary.has_value());
  auto cursor = builder.AddCursor(IndexCursorDescriptor());
  auto loop = builder.CreateLabel();
  auto positioned_done = builder.CreateLabel();
  auto unpositioned_done = builder.CreateLabel();
  ASSERT_TRUE(cursor.has_value());
  ASSERT_TRUE(loop.has_value());
  ASSERT_TRUE(positioned_done.has_value());
  ASSERT_TRUE(unpositioned_done.has_value());

  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *key, .output = Reg(0)}));
  ASSERT_TRUE(builder.Append(OpenReadCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(
      builder.EmitSeekIndex(*cursor, Reg(0), 1, *unpositioned_done, IndexSeekMode::GreaterOrEqual));
  ASSERT_TRUE(builder.BindLabel(*loop));
  ASSERT_TRUE(builder.EmitCheckIndexRange(*cursor, Reg(0), 1, *positioned_done,
                                          IndexRangeEndMode::Inclusive));
  ASSERT_TRUE(builder.EmitNext(*cursor, *loop));
  ASSERT_TRUE(builder.BindLabel(*unpositioned_done));
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));
  ASSERT_TRUE(builder.BindLabel(*positioned_done));
  ASSERT_TRUE(builder.Append(CloseCursorInstruction{.cursor = *cursor}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  ASSERT_EQ(9U, program->instructions().size());
  const auto& seek = std::get<SeekIndexInstruction>(program->instructions()[2]);
  EXPECT_EQ(Address(5), seek.missing_target);
  EXPECT_EQ(IndexSeekMode::GreaterOrEqual, seek.mode);
  const auto& range = std::get<CheckIndexRangeInstruction>(program->instructions()[3]);
  EXPECT_EQ(Address(7), range.end_target);
  EXPECT_EQ(IndexRangeEndMode::Inclusive, range.mode);
}

TEST(BytecodeProgramTest, BuilderResolvesRowidListIterationLabels) {
  auto created = ProgramBuilder::Create({}, Resources(2));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  auto constant = builder.AddConstant(SqlValue::Integer(7));
  auto empty = builder.CreateLabel();
  auto loop = builder.CreateLabel();
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(empty.has_value());
  ASSERT_TRUE(loop.has_value());
  ASSERT_TRUE(builder.Append(ClearRowIdListInstruction{}));
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));
  ASSERT_TRUE(builder.Append(AppendRowIdListInstruction{.input = Reg(0)}));
  ASSERT_TRUE(builder.EmitRewindRowIdList(Reg(1), *empty));
  ASSERT_TRUE(builder.BindLabel(*loop).has_value());
  ASSERT_TRUE(builder.EmitNextRowIdList(Reg(1), *loop));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));
  ASSERT_TRUE(builder.BindLabel(*empty).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(Address(6),
            std::get<RewindRowIdListInstruction>(program->instructions()[3]).empty_target);
  EXPECT_EQ(Address(4), std::get<NextRowIdListInstruction>(program->instructions()[4]).next_target);
}

TEST(BytecodeProgramTest, VerifiesPositionedCursorScanAcrossLoopEdges) {
  ProgramInput input;
  input.register_count = 1;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(5)},
      ReadFieldInstruction{
          .cursor = Cursor(0),
          .field = Field(0),
          .output = Reg(0),
      },
      ResultRowInstruction{.first = Reg(0), .count = 1},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(2)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };

  auto verified = VerifyProgram(input);
  ASSERT_TRUE(verified.has_value());
  EXPECT_EQ(verified->reachable_instruction_count, input.instructions.size());
  EXPECT_GT(verified->processed_edge_words, 0U);
}

TEST(BytecodeProgramTest, RejectsReadFromUnpositionedCursor) {
  ProgramInput input;
  input.register_count = 1;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(0)},
      HaltInstruction{},
  };

  EXPECT_EQ(VerifyError(input), ProgramErrorCode::CursorNotPositioned);
}

TEST(BytecodeProgramTest, RejectsIncompatibleCursorStatesAtControlFlowJoin) {
  ProgramInput input;
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(3)},
      JumpInstruction{.target = Address(3)},
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };

  EXPECT_EQ(VerifyError(input), ProgramErrorCode::CursorStateConflict);
}

TEST(BytecodeProgramTest, MergesRegisterInitializationByIntersection) {
  ProgramInput input;
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(1));
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      JumpIfInstruction{
          .condition = JumpCondition::IfTrue,
          .input = Reg(0),
          .target = Address(3),
      },
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(1), .count = 1},
      HaltInstruction{},
  };

  EXPECT_EQ(VerifyError(input), ProgramErrorCode::UninitializedRegister);
}

TEST(BytecodeProgramTest, RejectsInvalidDescriptorAndStorageSpecificOperations) {
  ProgramInput bad_root = ScalarProgramInput();
  auto root_zero = RowIdCursorDescriptor();
  root_zero.root_page = RootPageNumber(0);
  bad_root.cursors.push_back(std::move(root_zero));
  EXPECT_EQ(VerifyError(bad_root), ProgramErrorCode::InvalidRootPage);

  ProgramInput bad_descriptor = ScalarProgramInput();
  bad_descriptor.symbols.emplace_back("BINARY");
  auto descriptor = IndexCursorDescriptor();
  descriptor.index_columns.pop_back();
  bad_descriptor.cursors.push_back(std::move(descriptor));
  EXPECT_EQ(VerifyError(bad_descriptor), ProgramErrorCode::InvalidCursorDescriptor);

  ProgramInput missing_constant = ScalarProgramInput();
  auto constant_descriptor = RowIdCursorDescriptor();
  constant_descriptor.fields[0].missing_value_kind = MissingFieldValueKind::Constant;
  missing_constant.cursors.push_back(std::move(constant_descriptor));
  EXPECT_EQ(VerifyError(missing_constant), ProgramErrorCode::InvalidCursorDescriptor);

  ProgramInput forbidden_rowid_default = ScalarProgramInput();
  auto rowid_descriptor = RowIdCursorDescriptor();
  rowid_descriptor.fields[1].missing_value_kind = MissingFieldValueKind::Unsupported;
  forbidden_rowid_default.cursors.push_back(std::move(rowid_descriptor));
  EXPECT_EQ(VerifyError(forbidden_rowid_default), ProgramErrorCode::InvalidCursorDescriptor);

  ProgramInput bad_seek;
  bad_seek.register_count = 1;
  bad_seek.symbols.emplace_back("BINARY");
  bad_seek.cursors.push_back(IndexCursorDescriptor());
  bad_seek.constants.push_back(SqlValue::Integer(1));
  bad_seek.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekRowIdInstruction{
          .cursor = Cursor(0),
          .key = Reg(0),
          .missing_target = Address(4),
      },
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(bad_seek), ProgramErrorCode::RowIdOperationRequiresRowIdTable);

  ProgramInput bad_index_seek;
  bad_index_seek.register_count = 1;
  bad_index_seek.constants.push_back(SqlValue::Integer(1));
  bad_index_seek.cursors.push_back(RowIdCursorDescriptor());
  bad_index_seek.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      SeekIndexInstruction{
          .cursor = Cursor(0),
          .first_key = Reg(0),
          .key_count = 1,
          .missing_target = Address(4),
      },
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(bad_index_seek), ProgramErrorCode::IndexOperationRequiresIndex);

  bad_index_seek.instructions[2] = CheckIndexRangeInstruction{
      .cursor = Cursor(0),
      .first_key = Reg(0),
      .key_count = 1,
      .end_target = Address(4),
  };
  EXPECT_EQ(VerifyError(bad_index_seek), ProgramErrorCode::IndexOperationRequiresIndex);
}

TEST(BytecodeProgramTest, RejectsInvalidOperandsResultShapeAndText) {
  auto invalid_register = ScalarProgramInput();
  invalid_register.instructions[0] =
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)};
  EXPECT_EQ(VerifyError(invalid_register), ProgramErrorCode::InvalidRegister);

  auto invalid_target = ScalarProgramInput();
  invalid_target.instructions[0] = JumpInstruction{.target = Address(9)};
  EXPECT_EQ(VerifyError(invalid_target), ProgramErrorCode::InvalidBranchTarget);

  auto invalid_condition = ScalarProgramInput();
  invalid_condition.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      JumpIfInstruction{
          .condition = static_cast<JumpCondition>(0xff),
          .input = Reg(0),
          .target = Address(3),
      },
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(invalid_condition), ProgramErrorCode::InvalidEnumValue);

  auto invalid_shape = ScalarProgramInput();
  invalid_shape.instructions[1] = ResultRowInstruction{.first = Reg(0), .count = 0};
  EXPECT_EQ(VerifyError(invalid_shape), ProgramErrorCode::ResultShapeMismatch);

  auto invalid_symbol = ScalarProgramInput();
  invalid_symbol.symbols.emplace_back("bad\0symbol", 10);
  EXPECT_EQ(VerifyError(invalid_symbol), ProgramErrorCode::InvalidText);
}

TEST(BytecodeProgramTest, RejectsUnreachableAndFallthroughPastEndInstructions) {
  ProgramInput unreachable;
  unreachable.instructions = {
      JumpInstruction{.target = Address(2)},
      HaltInstruction{},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(unreachable), ProgramErrorCode::UnreachableInstruction);

  ProgramInput fallthrough;
  fallthrough.constants.push_back(SqlValue::Integer(1));
  fallthrough.instructions = {LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)}};
  fallthrough.register_count = 1;
  EXPECT_EQ(VerifyError(fallthrough), ProgramErrorCode::FallthroughPastEnd);
}

TEST(BytecodeProgramTest, EnforcesBuilderCountAndOwnedByteLimitsIncrementally) {
  ProgramLimits limits;
  limits.maximum_instructions = 1;
  limits.maximum_symbols = 1;
  limits.maximum_labels = 1;
  limits.maximum_owned_bytes = sizeof(Instruction) + sizeof(std::string) + 3;

  auto created = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);

  ASSERT_TRUE(builder.AddSymbol("bin").has_value());
  auto second_symbol = builder.AddSymbol("more");
  ASSERT_FALSE(second_symbol.has_value());
  EXPECT_EQ(second_symbol.error().code, ProgramErrorCode::SymbolLimitExceeded);

  ASSERT_TRUE(builder.CreateLabel().has_value());
  auto second_label = builder.CreateLabel();
  ASSERT_FALSE(second_label.has_value());
  EXPECT_EQ(second_label.error().code, ProgramErrorCode::LabelLimitExceeded);

  ASSERT_TRUE(builder.Append(HaltInstruction{}));
  auto second_instruction = builder.Append(HaltInstruction{});
  ASSERT_FALSE(second_instruction.has_value());
  EXPECT_EQ(second_instruction.error().code, ProgramErrorCode::InstructionLimitExceeded);

  ProgramLimits ordering_limits;
  ordering_limits.maximum_sorters = 0;
  ordering_limits.maximum_top_ns = 0;
  ordering_limits.maximum_relations = 0;
  ordering_limits.maximum_record_comparisons = 0;
  ordering_limits.maximum_aggregates = 0;
  auto ordering_created = ProgramBuilder::Create({}, Resources(0), ordering_limits);
  ASSERT_TRUE(ordering_created.has_value());
  ProgramBuilder ordering_builder = std::move(*ordering_created);
  const auto sorter_limit = ordering_builder.AddSorter(OrderingDescriptor());
  const auto top_n_limit = ordering_builder.AddTopN(OrderingDescriptor());
  const auto relation_limit = ordering_builder.AddRelation(OrderingDescriptor());
  const auto comparison_limit =
      ordering_builder.AddRecordComparison(RecordComparisonFixtureDescriptor());
  const auto aggregate_limit = ordering_builder.AddAggregate(AggregateDescriptor{
      .function = Symbol(0),
      .collation = Symbol(0),
      .argument_count = 0,
  });
  ASSERT_FALSE(sorter_limit.has_value());
  ASSERT_FALSE(top_n_limit.has_value());
  EXPECT_EQ(sorter_limit.error().code, ProgramErrorCode::SorterLimitExceeded);
  EXPECT_EQ(top_n_limit.error().code, ProgramErrorCode::TopNLimitExceeded);
  EXPECT_EQ(relation_limit.error().code, ProgramErrorCode::RelationLimitExceeded);
  EXPECT_EQ(comparison_limit.error().code, ProgramErrorCode::RecordComparisonLimitExceeded);
  EXPECT_EQ(aggregate_limit.error().code, ProgramErrorCode::AggregateLimitExceeded);
}

TEST(BytecodeProgramTest, ReservesEmissionStorageWithoutPublishingResources) {
  ProgramLimits limits;
  limits.maximum_instructions = 8;
  limits.maximum_labels = 4;
  limits.maximum_owned_bytes = sizeof(Instruction);
  auto created = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  ASSERT_TRUE(builder.ReserveInstructionCapacity(limits.maximum_instructions).has_value());
  ASSERT_TRUE(builder.ReserveLabelCapacity(limits.maximum_labels).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  const auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(1U, program->instructions().size());
  EXPECT_EQ(sizeof(Instruction), program->verification_metrics().owned_bytes);
}

TEST(BytecodeProgramTest, HintEmissionCapacityRespectsTightLimitsAndMovedBuilders) {
  ProgramLimits limits;
  limits.maximum_instructions = 4;
  limits.maximum_labels = 4;
  limits.maximum_owned_bytes = sizeof(Instruction) * 2U;
  auto created = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  builder.HintEmissionCapacity(EmissionCapacityHint{.instructions = 1024U, .labels = 1024U});
  auto target = builder.CreateLabel();
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(builder.EmitJump(*target).has_value());
  ASSERT_TRUE(builder.BindLabel(*target).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  const auto program = std::move(builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(2U, program->instructions().size());
  EXPECT_LE(program->verification_metrics().owned_bytes, limits.maximum_owned_bytes);

  // Calling HintEmissionCapacity on a moved-from builder is a harmless no-op.
  builder.HintEmissionCapacity(EmissionCapacityHint{.instructions = 16U, .labels = 8U});
}

TEST(BytecodeProgramTest, CreateMoveEnforcesLogicalBytesForInlineAndBorrowedConstants) {
  const SqlValue inline_text = SqlValue::Text("short_text");
  ASSERT_EQ(0U, inline_text.owned_capacity_bytes());  // Inline 10-byte text has 0 heap capacity.

  ProgramInput input;
  input.instructions.push_back(HaltInstruction{});
  input.constants.push_back(inline_text.Clone());
  input.constants.shrink_to_fit();
  input.instructions.shrink_to_fit();

  // Limit allows RetainedCapacity (sizeof(SqlValue) + sizeof(Instruction)) but rejects
  // LogicalSize (which adds the 10-byte inline text length).
  ProgramLimits limits;
  limits.maximum_owned_bytes = sizeof(SqlValue) + sizeof(Instruction);
  const auto created = BytecodeProgram::Create(std::move(input), limits);
  ASSERT_FALSE(created.has_value());
  EXPECT_EQ(ProgramErrorCode::OwnedBytesLimitExceeded, created.error().code);
}

TEST(BytecodeProgramTest, RejectsInvalidEmissionCapacityAndMovedBuilders) {
  ProgramLimits limits;
  limits.maximum_instructions = 2;
  limits.maximum_labels = 2;
  auto created = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  const auto instructions = builder.ReserveInstructionCapacity(3);
  ASSERT_FALSE(instructions.has_value());
  EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, instructions.error().code);
  const auto labels = builder.ReserveLabelCapacity(3);
  ASSERT_FALSE(labels.has_value());
  EXPECT_EQ(ProgramErrorCode::LabelLimitExceeded, labels.error().code);
  ASSERT_TRUE(builder.ReserveInstructionCapacity(2).has_value());
  ASSERT_TRUE(builder.ReserveLabelCapacity(2).has_value());
  ProgramBuilder moved = std::move(builder);
  const auto invalid_instructions = builder.ReserveInstructionCapacity(0);
  ASSERT_FALSE(invalid_instructions.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidBuilder, invalid_instructions.error().code);
  const auto invalid_labels = builder.ReserveLabelCapacity(0);
  ASSERT_FALSE(invalid_labels.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidBuilder, invalid_labels.error().code);
  ASSERT_TRUE(moved.ReserveInstructionCapacity(0).has_value());
  ASSERT_TRUE(moved.ReserveLabelCapacity(0).has_value());

  limits.maximum_instructions = std::numeric_limits<std::size_t>::max();
  limits.maximum_labels = std::numeric_limits<std::size_t>::max();
  auto wide = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(wide.has_value());
  const auto too_many_instructions =
      wide->ReserveInstructionCapacity(std::numeric_limits<std::size_t>::max());
  ASSERT_FALSE(too_many_instructions.has_value());
  EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, too_many_instructions.error().code);
  const auto too_many_labels = wide->ReserveLabelCapacity(std::numeric_limits<std::size_t>::max());
  ASSERT_FALSE(too_many_labels.has_value());
  EXPECT_EQ(ProgramErrorCode::LabelLimitExceeded, too_many_labels.error().code);
}

TEST(BytecodeProgramTest, EnforcesOwnedAndAnalysisMemoryForDirectInput) {
  const auto owned = ScalarProgramInput();
  ProgramLimits owned_limits;
  owned_limits.maximum_owned_bytes = 1;
  EXPECT_EQ(VerifyError(owned, owned_limits), ProgramErrorCode::OwnedBytesLimitExceeded);

  const auto analysis = ScalarProgramInput();
  ProgramLimits analysis_limits;
  analysis_limits.maximum_analysis_words = 1;
  EXPECT_EQ(VerifyError(analysis, analysis_limits), ProgramErrorCode::AnalysisLimitExceeded);

  const auto work = ScalarProgramInput();
  ProgramLimits work_limits;
  work_limits.maximum_analysis_edge_words = 1;
  EXPECT_EQ(VerifyError(work, work_limits), ProgramErrorCode::AnalysisWorkLimitExceeded);

  ProgramInput maximum_register_id;
  maximum_register_id.register_count = std::numeric_limits<std::uint32_t>::max();
  maximum_register_id.constants.push_back(SqlValue::Integer(1));
  maximum_register_id.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      HaltInstruction{},
  };
  ProgramLimits overflow_limits;
  overflow_limits.maximum_registers = std::numeric_limits<std::uint32_t>::max();
  overflow_limits.maximum_analysis_words = 3;
  EXPECT_EQ(VerifyError(maximum_register_id, overflow_limits),
            ProgramErrorCode::AnalysisLimitExceeded);
}

TEST(BytecodeProgramTest, MapsResourceAndValidationFailuresToBaseErrors) {
  EXPECT_EQ(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded}.base_error_code(),
            ErrorCode::TooLarge);
  EXPECT_EQ(ProgramError{.code = ProgramErrorCode::AggregateLimitExceeded}.base_error_code(),
            ErrorCode::TooLarge);
  EXPECT_EQ(ProgramError{.code = ProgramErrorCode::UninitializedRegister}.base_error_code(),
            ErrorCode::Misuse);
  EXPECT_EQ(ProgramError{.code = ProgramErrorCode::InvalidExecutionMetadata}.base_error_code(),
            ErrorCode::Misuse);
  EXPECT_EQ(ProgramError{.code = ProgramErrorCode::InvalidAggregate}.base_error_code(),
            ErrorCode::Misuse);
}

TEST(BytecodeProgramTest, CarriesAffinityAndSelectedCollationInOperations) {
  ProgramInput input;
  input.register_count = 3;
  input.symbols = {"NOCASE", "lower"};
  input.constants.push_back(SqlValue::Text("A"));
  input.constants.push_back(SqlValue::Text("a"));
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      CompareInstruction{
          .comparison = SqlComparison::Equal,
          .affinity = TypeAffinity::Text,
          .collation = Symbol(0),
          .left = Reg(0),
          .right = Reg(1),
          .output = Reg(2),
      },
      CallScalarInstruction{
          .function = Symbol(1),
          .collation = Symbol(0),
          .first_argument = Reg(0),
          .argument_count = 1,
          .output = Reg(0),
      },
      ResultRowInstruction{.first = Reg(2), .count = 1},
      HaltInstruction{},
  };

  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, VerifiesParameterAndScalarExpressionOperations) {
  ProgramInput input;
  input.register_count = 6;
  input.parameter_count = 1;
  input.symbols = {"BINARY", "scalar"};
  input.constants.push_back(SqlValue::Integer(2));
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      LoadParameterInstruction{.parameter = Parameter(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
      UnaryInstruction{
          .operation = UnaryOperation::Negate,
          .input = Reg(1),
          .output = Reg(2),
      },
      BinaryInstruction{
          .operation = BinaryOperation::Add,
          .left = Reg(0),
          .right = Reg(2),
          .output = Reg(3),
      },
      ApplyAffinityInstruction{
          .input = Reg(3),
          .affinity = TypeAffinity::Numeric,
          .output = Reg(3),
      },
      CastInstruction{
          .input = Reg(3),
          .target = CastTarget::Integer,
          .output = Reg(4),
      },
      CompareInstruction{
          .comparison = SqlComparison::Greater,
          .affinity = TypeAffinity::Numeric,
          .collation = Symbol(0),
          .left = Reg(4),
          .right = Reg(1),
          .output = Reg(5),
      },
      CallScalarInstruction{
          .function = Symbol(1),
          .collation = Symbol(0),
          .first_argument = Reg(0),
          .argument_count = 2,
          .output = Reg(4),
      },
      ResultRowInstruction{.first = Reg(5), .count = 1},
      HaltInstruction{},
  };

  EXPECT_TRUE(VerifyProgram(input).has_value());
}

TEST(BytecodeProgramTest, PreservesAbsentAndEmptyDeclaredTypes) {
  ProgramInput input;
  input.register_count = 2;
  input.constants.push_back(SqlValue::Integer(1));
  input.constants.push_back(SqlValue::Integer(2));
  input.result_columns = {
      ResultColumnMetadata{
          .name = "absent",
          .declared_type = std::nullopt,
          .affinity = TypeAffinity::None,
      },
      ResultColumnMetadata{
          .name = "empty",
          .declared_type = std::string{},
          .affinity = TypeAffinity::None,
      },
  };
  input.instructions = {
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
      ResultRowInstruction{.first = Reg(0), .count = 2},
      HaltInstruction{},
  };

  auto created = BytecodeProgram::Create(input);
  ASSERT_TRUE(created.has_value());
  EXPECT_FALSE(created->result_columns()[0].declared_type.has_value());
  EXPECT_TRUE(created->result_columns()[1]
                  .declared_type.transform([](const std::string& value) { return value.empty(); })
                  .value_or(false));
}

TEST(BytecodeProgramTest, RejectsInvalidCursorLifetimeTransitions) {
  ProgramInput close_closed;
  close_closed.cursors.push_back(RowIdCursorDescriptor());
  close_closed.instructions = {
      CloseCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(close_closed), ProgramErrorCode::CursorAlreadyClosed);

  ProgramInput open_twice;
  open_twice.cursors.push_back(RowIdCursorDescriptor());
  open_twice.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(open_twice), ProgramErrorCode::CursorAlreadyOpen);

  ProgramInput rewind_closed;
  rewind_closed.cursors.push_back(RowIdCursorDescriptor());
  rewind_closed.instructions = {
      RewindInstruction{.cursor = Cursor(0), .empty_target = Address(1)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(rewind_closed), ProgramErrorCode::CursorNotOpen);

  ProgramInput next_unpositioned;
  next_unpositioned.cursors.push_back(RowIdCursorDescriptor());
  next_unpositioned.instructions = {
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      NextInstruction{.cursor = Cursor(0), .next_target = Address(1)},
      HaltInstruction{},
  };
  EXPECT_EQ(VerifyError(next_unpositioned), ProgramErrorCode::CursorNotPositioned);
}

TEST(BytecodeProgramTest, AllocatesRegistersAfterInstructionEmission) {
  auto created = ProgramBuilder::Create({}, Resources(1));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  const auto constant = builder.AddConstant(SqlValue::Integer(7));
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *constant, .output = Reg(0)}));

  const auto first = builder.AllocateRegisters(2);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(Reg(1), *first);
  ASSERT_TRUE(builder.Append(CopyInstruction{.input = Reg(0), .output = *first}));
  ASSERT_TRUE(builder.Append(CopyInstruction{.input = *first, .output = Reg(first->value() + 1U)}));
  ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = *first, .count = 2}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  const auto program =
      std::move(builder).Build({IntegerResultColumn("first"), IntegerResultColumn("second")});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(3U, program->register_count());
  EXPECT_EQ(Reg(0), std::get<LoadConstantInstruction>(program->instructions().front()).output);
}

TEST(BytecodeProgramTest, RejectsRegisterGrowthWithoutConsumingTheRange) {
  ProgramLimits limits;
  limits.maximum_registers = 3;
  auto builder = ProgramBuilder::Create({}, Resources(1), limits);
  ASSERT_TRUE(builder.has_value());
  const auto overflow = builder->AllocateRegisters(std::numeric_limits<std::size_t>::max());
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, overflow.error().code);
  const auto empty = builder->AllocateRegisters(0);
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(Reg(1), *empty);
  const auto remaining = builder->AllocateRegisters(2);
  ASSERT_TRUE(remaining.has_value());
  EXPECT_EQ(Reg(1), *remaining);
  const auto exhausted = builder->AllocateRegisters(1);
  ASSERT_FALSE(exhausted.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, exhausted.error().code);
  ASSERT_TRUE(builder->Append(HaltInstruction{}));
  const auto program = std::move(*builder).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(3U, program->register_count());

  limits.maximum_registers = std::numeric_limits<std::size_t>::max();
  constexpr std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max();
  auto wide = ProgramBuilder::Create({}, Resources(maximum - 1U), limits);
  ASSERT_TRUE(wide.has_value());
  const auto beyond_identity = wide->AllocateRegisters(2);
  ASSERT_FALSE(beyond_identity.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, beyond_identity.error().code);
  const auto final_register = wide->AllocateRegisters(1);
  ASSERT_TRUE(final_register.has_value());
  EXPECT_EQ(Reg(maximum - 1U), *final_register);
  const auto wrapped = wide->AllocateRegisters(1);
  ASSERT_FALSE(wrapped.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, wrapped.error().code);
  const auto end = wide->AllocateRegisters(0);
  ASSERT_TRUE(end.has_value());
  EXPECT_EQ(Reg(maximum), *end);
}

TEST(BytecodeProgramTest, PreservesRegisterGrowthAcrossBuilderMovesAndVerification) {
  auto created = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(created.has_value());
  const auto first = created->AllocateRegisters(1);
  ASSERT_TRUE(first.has_value());
  ProgramBuilder builder = std::move(*created);
  const auto invalid = created->AllocateRegisters(0);
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidBuilder, invalid.error().code);
  const auto second = builder.AllocateRegisters(1);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(Reg(1), *second);
  const auto constant = builder.AddConstant(SqlValue::Integer(7));
  ASSERT_TRUE(constant.has_value());
  ASSERT_TRUE(builder.Append(LoadConstantInstruction{.constant = *constant, .output = *first}));
  ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = *second, .count = 1}));
  ASSERT_TRUE(builder.Append(HaltInstruction{}));

  const auto program = std::move(builder).Build({IntegerResultColumn()});
  ASSERT_FALSE(program.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, program.error().code);
}

TEST(BytecodeProgramTest, PreservesBoundedOnceSitesAndLabelOwnershipAcrossBuilderMoves) {
  ProgramLimits limits;
  limits.maximum_instructions = 2;
  auto created = ProgramBuilder::Create({}, Resources(0), limits);
  ASSERT_TRUE(created.has_value());
  const auto first = created->AddOnceSite();
  const auto done = created->CreateLabel();
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(done.has_value());
  EXPECT_EQ(OnceId{0}, *first);

  ProgramBuilder moved = std::move(*created);
  const auto invalid = created->AddOnceSite();
  ASSERT_FALSE(invalid.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidBuilder, invalid.error().code);
  const auto invalid_emit = created->EmitOnce(*first, *done);
  ASSERT_FALSE(invalid_emit.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidBuilder, invalid_emit.error().code);
  const auto second = moved.AddOnceSite();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(OnceId{1}, *second);
  const auto exhausted = moved.AddOnceSite();
  ASSERT_FALSE(exhausted.has_value());
  EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, exhausted.error().code);

  auto destination = ProgramBuilder::Create({}, Resources(0));
  ASSERT_TRUE(destination.has_value());
  const auto foreign = destination->CreateLabel();
  ASSERT_TRUE(foreign.has_value());
  *destination = std::move(moved);
  const auto rejected_label = destination->EmitOnce(*second, *foreign);
  ASSERT_FALSE(rejected_label.has_value());
  EXPECT_EQ(ProgramErrorCode::ForeignLabel, rejected_label.error().code);
  const auto numeric =
      destination->Append(OnceInstruction{.site = *second, .already_seen_target = Address(1)});
  ASSERT_FALSE(numeric.has_value());
  EXPECT_EQ(ProgramErrorCode::BranchRequiresLabel, numeric.error().code);

  ASSERT_TRUE(destination->EmitOnce(*second, *done).has_value());
  ASSERT_TRUE(destination->BindLabel(*done).has_value());
  ASSERT_TRUE(destination->Append(HaltInstruction{}).has_value());
  const auto program = std::move(*destination).Build({});
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(2U, program->once_site_count());
  const auto& gate = std::get<OnceInstruction>(program->instructions().front());
  EXPECT_EQ(*second, gate.site);
  EXPECT_EQ(Address(1), gate.already_seen_target);
}

TEST(BytecodeProgramTest, RejectsInvalidOnceSitesCountsAndTargetsBeforePublication) {
  ProgramInput input;
  input.once_site_count = 1;
  for (const std::uint32_t site : {1U, std::numeric_limits<std::uint32_t>::max()}) {
    input.instructions = {
        OnceInstruction{.site = OnceId{site}, .already_seen_target = Address(1)},
        HaltInstruction{},
    };
    const auto rejected = BytecodeProgram::Create(input);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidOnceSite, rejected.error().code);
    EXPECT_EQ(site, rejected.error().detail);
  }
  input.instructions[0] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(2)};
  EXPECT_EQ(ProgramErrorCode::InvalidBranchTarget, VerifyError(input));
  input.instructions[0] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(1)};
  input.once_site_count = 0;
  EXPECT_EQ(ProgramErrorCode::InvalidOnceSite, VerifyError(input));
  input.once_site_count = std::numeric_limits<std::uint32_t>::max();
  EXPECT_EQ(ProgramErrorCode::InvalidOnceSite, VerifyError(input));
}

TEST(BytecodeProgramTest, KeepsOnceBranchesConservativeForValuesResourcesAndPrivateRegions) {
  ProgramInput input;
  input.register_count = 1;
  input.once_site_count = 1;
  input.constants.push_back(SqlValue::Integer(42));
  input.result_columns.push_back(IntegerResultColumn());
  input.instructions = {
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(2)},
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
      ResultRowInstruction{.first = Reg(0), .count = 1},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, VerifyError(input));

  ProgramInput cursor;
  cursor.once_site_count = 1;
  cursor.cursors.push_back(RowIdCursorDescriptor());
  cursor.instructions = {
      OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(2)},
      OpenReadCursorInstruction{.cursor = Cursor(0)},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::CursorStateConflict, VerifyError(cursor));

  auto scoped = SharedValueSubroutineInput();
  scoped.once_site_count = 1;
  scoped.instructions[11] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(12)};
  ASSERT_TRUE(VerifyProgram(scoped).has_value());
  scoped.instructions[11] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(10)};
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, VerifyError(scoped));
  auto entered = SharedValueSubroutineInput();
  entered.once_site_count = 1;
  entered.instructions[6] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(11)};
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, VerifyError(entered));
}

TEST(BytecodeProgramTest, ChargesBothOnceSuccessorsToTheExistingAnalysisBudget) {
  ProgramInput input;
  input.instructions = {JumpInstruction{.target = Address(1)}, HaltInstruction{}};
  const auto linear = VerifyProgram(input);
  ASSERT_TRUE(linear.has_value());
  input.once_site_count = 1;
  input.instructions[0] = OnceInstruction{.site = OnceId{0}, .already_seen_target = Address(1)};
  const auto branched = VerifyProgram(input);
  ASSERT_TRUE(branched.has_value());
  EXPECT_EQ(linear->processed_edge_words + 1U, branched->processed_edge_words);
  ProgramLimits limits;
  limits.maximum_analysis_edge_words = linear->processed_edge_words;
  EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, VerifyError(input, limits));
  limits.maximum_analysis_edge_words = branched->processed_edge_words;
  EXPECT_TRUE(VerifyProgram(input, limits).has_value());
}

TEST(BytecodeProgramTest, VerifiesMaterializedTableCursorsAndRejectsInvalidLifecycles) {
  auto make_materialized = []() {
    ProgramInput input;
    input.register_count = 3;
    input.constants.push_back(SqlValue::Integer(42));
    input.symbols.emplace_back("BINARY");
    input.relations.push_back(OrderingRecordDescriptor{
        .field_count = 1,
        .key_field_count = 1,
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .relation_purpose = RelationPurpose::Materialized,
    });
    input.cursors.push_back(ReadCursorDescriptor{
        .root_page = RootPageNumber(0),
        .storage = CursorStorageKind::EphemeralTable,
        .record_field_count = 2,
        .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                     .record_field = 1}},
        .index_columns = {},
        .relation = Relation(0),
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        OpenRelationInstruction{.relation = Relation(0)},
        InsertRelationInstruction{.relation = Relation(0),
                                  .first_value = Reg(0),
                                  .value_count = 1,
                                  .mode = RelationInsertMode::KeepExisting,
                                  .duplicate_target = Address(3)},
        SealRelationInstruction{.relation = Relation(0)},
        OpenReadCursorInstruction{.cursor = Cursor(0)},
        RewindInstruction{.cursor = Cursor(0), .empty_target = Address(9)},
        ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
        NextInstruction{.cursor = Cursor(0), .next_target = Address(6)},
        CloseCursorInstruction{.cursor = Cursor(0)},
        CloseRelationInstruction{.relation = Relation(0)},
        HaltInstruction{},
    };
    return input;
  };

  const auto program = BytecodeProgram::Create(make_materialized());
  ASSERT_TRUE(program.has_value());
  EXPECT_FALSE(program->requires_database_snapshot());

  // Rewind before SealRelation must be rejected.
  auto unsealed = make_materialized();
  unsealed.instructions[3] = LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(unsealed));

  // Mismatched cursor record_field_count (must equal owner.field_count + 1) must be rejected.
  auto bad_width = make_materialized();
  bad_width.cursors[0].record_field_count = 1;
  bad_width.cursors[0].fields[0].record_field = 0;
  EXPECT_EQ(ProgramErrorCode::InvalidCursorDescriptor, VerifyError(bad_width));

  // ContainsRelation on a kMaterialized relation must be rejected.
  auto bad_contains = make_materialized();
  bad_contains.instructions[2] = ContainsRelationInstruction{
      .relation = Relation(0), .first_key = Reg(0), .key_count = 1, .found_target = Address(3)};
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(bad_contains));

  // InsertRelation with kReplaceExisting on a kMaterialized relation must be rejected.
  auto bad_mode = make_materialized();
  std::get<InsertRelationInstruction>(bad_mode.instructions[2]).mode =
      RelationInsertMode::ReplaceExisting;
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(bad_mode));
}

TEST(BytecodeProgramTest, VerifiesQueueRelationsAndPopRelationDataflow) {
  auto make_queue = []() {
    ProgramInput input;
    input.register_count = 4;
    input.constants.push_back(SqlValue::Integer(10));
    input.constants.push_back(SqlValue::Integer(99));
    input.symbols.emplace_back("BINARY");
    // 1 order key (DESC NULLS LAST) + trailing seq ASC, 1 payload field -> field_count = 2.
    input.relations.push_back(OrderingRecordDescriptor{
        .field_count = 2,
        .key_field_count = 2,
        .key_columns =
            {
                OrderingColumnMetadata{.collation = Symbol(0),
                                       .order = BytecodeSortOrder::Descending,
                                       .null_placement = BytecodeNullPlacement::Last},
                OrderingColumnMetadata{.collation = Symbol(0),
                                       .order = BytecodeSortOrder::Ascending,
                                       .null_placement = BytecodeNullPlacement::First},
            },
        .relation_purpose = RelationPurpose::Queue,
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        OpenRelationInstruction{.relation = Relation(0)},
        InsertRelationInstruction{.relation = Relation(0),
                                  .first_value = Reg(0),
                                  .value_count = 2,
                                  .mode = RelationInsertMode::KeepExisting,
                                  .duplicate_target = Address(4)},
        PopRelationInstruction{.relation = Relation(0),
                               .first_output = Reg(2),
                               .output_count = 1,
                               .empty_target = Address(6)},
        CopyInstruction{.input = Reg(2), .output = Reg(3)},
        CloseRelationInstruction{.relation = Relation(0)},
        HaltInstruction{},
    };
    return input;
  };

  const auto program = BytecodeProgram::Create(make_queue());
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ("pop_relation", InstructionKindName(InstructionKindOf(program->instructions()[4])));

  // Wrong output_count must be rejected.
  auto bad_output_count = make_queue();
  std::get<PopRelationInstruction>(bad_output_count.instructions[4]).output_count = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(bad_output_count));

  // PopRelation on non-queue relation must be rejected.
  auto bad_purpose = make_queue();
  bad_purpose.relations[0].relation_purpose = RelationPurpose::Materialized;
  bad_purpose.relations[0].key_field_count = 1;
  bad_purpose.relations[0].key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}};
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(bad_purpose));

  // ContainsRelation on kQueue must be rejected.
  auto bad_contains = make_queue();
  bad_contains.instructions[3] = ContainsRelationInstruction{
      .relation = Relation(0), .first_key = Reg(0), .key_count = 2, .found_target = Address(4)};
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(bad_contains));

  // Trailing sequence key with DESC order must be rejected.
  auto bad_seq = make_queue();
  bad_seq.relations[0].key_columns.back().order = BytecodeSortOrder::Descending;
  EXPECT_EQ(ProgramErrorCode::InvalidOrderingDescriptor, VerifyError(bad_seq));
}

TEST(BytecodeProgramTest, MoveCreateMatchesCopyCreateAndNormalizesSnapshotRequirement) {
  auto make_input = [] {
    ProgramInput input{};
    input.schema_version = SchemaVersionRequirement{.schema_cookie = 7, .generation = 3};
    input.register_count = 2;
    input.parameter_count = 1;
    input.requires_database_snapshot = false;
    input.constants.push_back(SqlValue::Text("hello"));
    input.symbols.emplace_back("BINARY");
    input.cursors.push_back(ReadCursorDescriptor{
        .root_page = RootPageNumber(2),
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = 1,
        .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0}},
        .index_columns = {},
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        HaltInstruction{},
    };
    input.result_columns.push_back(ResultColumnMetadata{
        .name = "c0",
        .declared_type = std::nullopt,
        .affinity = TypeAffinity::None,
    });
    return input;
  };

  const ProgramInput copy_src = make_input();
  const auto from_copy = BytecodeProgram::Create(copy_src);
  ASSERT_TRUE(from_copy.has_value());

  ProgramInput move_src = make_input();
  const auto from_move = BytecodeProgram::Create(std::move(move_src));
  ASSERT_TRUE(from_move.has_value());

  EXPECT_TRUE(from_copy->requires_database_snapshot());
  EXPECT_TRUE(from_move->requires_database_snapshot());
  EXPECT_EQ(from_copy->instructions().size(), from_move->instructions().size());
  EXPECT_EQ(from_copy->verification_metrics(), from_move->verification_metrics());
  EXPECT_EQ(from_copy->constant(Constant(0)).text_value()->bytes(),
            from_move->constant(Constant(0)).text_value()->bytes());
  EXPECT_EQ(from_copy->symbol(Symbol(0)), from_move->symbol(Symbol(0)));

  ProgramInput invalid{};
  const auto rejected = BytecodeProgram::Create(std::move(invalid));
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::EmptyProgram, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesHashGroupLifecycleAndRejectsMalformedPrograms) {
  const auto make_valid = []() {
    ProgramInput input;
    input.register_count = 4;
    input.constants.push_back(SqlValue::Integer(10));
    input.constants.push_back(SqlValue::Integer(1));
    input.constants.push_back(SqlValue::Integer(5));
    input.symbols = {"BINARY", "sum"};
    input.hash_groups.push_back(HashGroupDescriptor{
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .representative_count = 0,
        .aggregates = {AggregateDescriptor{
            .function = Symbol(1),
            .collation = Symbol(0),
            .argument_count = 1,
        }},
        .aggregate_has_filter = {std::uint8_t{1U}},
        .step_value_count = 3,
    });
    input.result_columns = {IntegerResultColumn("k"), IntegerResultColumn("s")};
    input.instructions = {
        OpenHashGroupInstruction{.hash_group = HashGroupId{0}},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        LoadConstantInstruction{.constant = Constant(2), .output = Reg(2)},
        StepHashGroupInstruction{
            .hash_group = HashGroupId{0}, .first_value = Reg(0), .value_count = 3},
        RewindHashGroupInstruction{.hash_group = HashGroupId{0}, .empty_target = Address(10)},
        ReadHashGroupFieldInstruction{.hash_group = HashGroupId{0}, .field = 0, .output = Reg(2)},
        ReadHashGroupFieldInstruction{.hash_group = HashGroupId{0}, .field = 1, .output = Reg(3)},
        ResultRowInstruction{.first = Reg(2), .count = 2},
        NextHashGroupInstruction{.hash_group = HashGroupId{0}, .next_target = Address(6)},
        CloseHashGroupInstruction{.hash_group = HashGroupId{0}},
        HaltInstruction{},
    };
    return input;
  };

  const auto valid = BytecodeProgram::Create(make_valid());
  ASSERT_TRUE(valid.has_value());
  EXPECT_EQ(1U, valid->hash_groups().size());
  EXPECT_EQ(3U, valid->hash_group(HashGroupId{0}).step_value_count);
  EXPECT_EQ("open_hash_group", InstructionKindName(InstructionKindOf(valid->instructions()[0])));
  EXPECT_EQ("step_hash_group", InstructionKindName(InstructionKindOf(valid->instructions()[4])));
  EXPECT_EQ("rewind_hash_group", InstructionKindName(InstructionKindOf(valid->instructions()[5])));
  EXPECT_EQ("read_hash_group_field",
            InstructionKindName(InstructionKindOf(valid->instructions()[6])));
  EXPECT_EQ("next_hash_group", InstructionKindName(InstructionKindOf(valid->instructions()[9])));
  EXPECT_EQ("close_hash_group", InstructionKindName(InstructionKindOf(valid->instructions()[10])));

  auto empty_keys = make_valid();
  empty_keys.hash_groups[0].key_columns.clear();
  EXPECT_EQ(ProgramErrorCode::InvalidHashGroupDescriptor, VerifyError(empty_keys));

  auto bad_step_count = make_valid();
  bad_step_count.hash_groups[0].step_value_count = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidHashGroupDescriptor, VerifyError(bad_step_count));

  auto bad_filter_len = make_valid();
  bad_filter_len.hash_groups[0].aggregate_has_filter.clear();
  EXPECT_EQ(ProgramErrorCode::InvalidHashGroupDescriptor, VerifyError(bad_filter_len));

  auto step_before_open = make_valid();
  step_before_open.instructions[0] =
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)};
  EXPECT_EQ(ProgramErrorCode::CapabilityNotWriting, VerifyError(step_before_open));

  auto double_open = make_valid();
  double_open.instructions.insert(double_open.instructions.begin() + 1,
                                  OpenHashGroupInstruction{.hash_group = HashGroupId{0}});
  std::get<RewindHashGroupInstruction>(double_open.instructions[6]).empty_target = Address(11);
  std::get<NextHashGroupInstruction>(double_open.instructions[10]).next_target = Address(7);
  EXPECT_EQ(ProgramErrorCode::CapabilityAlreadyOpen, VerifyError(double_open));

  auto field_oob = make_valid();
  std::get<ReadHashGroupFieldInstruction>(field_oob.instructions[7]).field = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidField, VerifyError(field_oob));

  auto state_conflict = make_valid();
  std::get<RewindHashGroupInstruction>(state_conflict.instructions[5]).empty_target = Address(6);
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(state_conflict));

  auto close_when_closed = make_valid();
  close_when_closed.instructions.insert(close_when_closed.instructions.begin() + 11,
                                        CloseHashGroupInstruction{.hash_group = HashGroupId{0}});
  EXPECT_EQ(ProgramErrorCode::CapabilityAlreadyClosed, VerifyError(close_when_closed));

  // Also test ProgramBuilder hash-group helpers.
  auto created = ProgramBuilder::Create({}, Resources(4));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  const auto bin = builder.AddSymbol("BINARY");
  const auto cnt = builder.AddSymbol("count");
  const auto c0 = builder.AddConstant(SqlValue::Integer(1));
  ASSERT_TRUE(bin.has_value() && cnt.has_value() && c0.has_value());
  const auto hg = builder.AddHashGroup(HashGroupDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = *bin}},
      .representative_count = 0,
      .aggregates = {AggregateDescriptor{
          .function = *cnt,
          .collation = *bin,
          .argument_count = 0,
      }},
      .aggregate_has_filter = {std::uint8_t{0U}},
      .step_value_count = 1,
  });
  ASSERT_TRUE(hg.has_value());
  const auto empty_label = builder.CreateLabel();
  const auto row_label = builder.CreateLabel();
  ASSERT_TRUE(empty_label.has_value() && row_label.has_value());
  ASSERT_TRUE(builder.Append(OpenHashGroupInstruction{.hash_group = *hg}).has_value());
  ASSERT_TRUE(
      builder.Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
  ASSERT_TRUE(builder
                  .Append(StepHashGroupInstruction{
                      .hash_group = *hg, .first_value = Reg(0), .value_count = 1})
                  .has_value());
  ASSERT_TRUE(builder.EmitRewindHashGroup(*hg, *empty_label).has_value());
  ASSERT_TRUE(builder.BindLabel(*row_label).has_value());
  ASSERT_TRUE(
      builder.Append(ReadHashGroupFieldInstruction{.hash_group = *hg, .field = 0, .output = Reg(1)})
          .has_value());
  ASSERT_TRUE(
      builder.Append(ReadHashGroupFieldInstruction{.hash_group = *hg, .field = 1, .output = Reg(2)})
          .has_value());
  ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = Reg(1), .count = 2}).has_value());
  ASSERT_TRUE(builder.EmitNextHashGroup(*hg, *row_label).has_value());
  ASSERT_TRUE(builder.BindLabel(*empty_label).has_value());
  ASSERT_TRUE(builder.Append(CloseHashGroupInstruction{.hash_group = *hg}).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  const auto built = std::move(builder).Build({IntegerResultColumn("k"), IntegerResultColumn("c")});
  ASSERT_TRUE(built.has_value());
  EXPECT_EQ(1U, built->hash_groups().size());
}

TEST(BytecodeProgramTest, VerifiesHashJoinLifecycleAndRejectsMalformedPrograms) {
  const auto make_valid = []() {
    ProgramInput input;
    input.register_count = 4;
    input.constants.push_back(SqlValue::Integer(10));
    input.constants.push_back(SqlValue::Integer(99));
    input.symbols = {"BINARY"};
    input.hash_joins.push_back(HashJoinDescriptor{
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .key_reject_null = {std::uint8_t{1U}},
        .payload_field_count = 1,
    });
    input.result_columns = {IntegerResultColumn("k"), IntegerResultColumn("p")};
    input.instructions = {
        OpenHashJoinInstruction{.hash_join = HashJoinId{0}},
        CheckHashJoinInstruction{
            .hash_join = HashJoinId{0}, .ready_target = Address(7), .empty_target = Address(12)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        BuildHashJoinInstruction{
            .hash_join = HashJoinId{0}, .first_value = Reg(0), .value_count = 2},
        SealHashJoinInstruction{.hash_join = HashJoinId{0}},
        JumpInstruction{.target = Address(1)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(2)},
        ProbeHashJoinInstruction{.hash_join = HashJoinId{0},
                                 .first_key = Reg(2),
                                 .key_count = 1,
                                 .missing_target = Address(12)},
        ReadHashJoinFieldInstruction{.hash_join = HashJoinId{0}, .field = 1, .output = Reg(3)},
        ResultRowInstruction{.first = Reg(2), .count = 2},
        NextHashJoinInstruction{.hash_join = HashJoinId{0}, .next_target = Address(9)},
        CloseHashJoinInstruction{.hash_join = HashJoinId{0}},
        HaltInstruction{},
    };
    return input;
  };

  const auto valid = BytecodeProgram::Create(make_valid());
  ASSERT_TRUE(valid.has_value());
  EXPECT_EQ(1U, valid->hash_joins().size());
  EXPECT_EQ(2U, valid->hash_join(HashJoinId{0}).total_field_count());
  EXPECT_EQ("open_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[0])));
  EXPECT_EQ("check_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[1])));
  EXPECT_EQ("build_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[4])));
  EXPECT_EQ("seal_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[5])));
  EXPECT_EQ("probe_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[8])));
  EXPECT_EQ("read_hash_join_field",
            InstructionKindName(InstructionKindOf(valid->instructions()[9])));
  EXPECT_EQ("next_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[11])));
  EXPECT_EQ("close_hash_join", InstructionKindName(InstructionKindOf(valid->instructions()[12])));

  auto empty_keys = make_valid();
  empty_keys.hash_joins[0].key_columns.clear();
  EXPECT_EQ(ProgramErrorCode::InvalidHashJoinDescriptor, VerifyError(empty_keys));

  auto bad_reject_len = make_valid();
  bad_reject_len.hash_joins[0].key_reject_null.clear();
  EXPECT_EQ(ProgramErrorCode::InvalidHashJoinDescriptor, VerifyError(bad_reject_len));

  auto bad_reject_val = make_valid();
  bad_reject_val.hash_joins[0].key_reject_null[0] = 2U;
  EXPECT_EQ(ProgramErrorCode::InvalidHashJoinDescriptor, VerifyError(bad_reject_val));

  auto bad_build_count = make_valid();
  std::get<BuildHashJoinInstruction>(bad_build_count.instructions[4]).value_count = 1;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(bad_build_count));

  auto bad_probe_count = make_valid();
  std::get<ProbeHashJoinInstruction>(bad_probe_count.instructions[8]).key_count = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(bad_probe_count));

  auto field_oob = make_valid();
  std::get<ReadHashJoinFieldInstruction>(field_oob.instructions[9]).field = 2;
  EXPECT_EQ(ProgramErrorCode::InvalidField, VerifyError(field_oob));

  auto double_open = make_valid();
  double_open.instructions.insert(double_open.instructions.begin() + 1,
                                  OpenHashJoinInstruction{.hash_join = HashJoinId{0}});
  std::get<CheckHashJoinInstruction>(double_open.instructions[2]).ready_target = Address(8);
  std::get<CheckHashJoinInstruction>(double_open.instructions[2]).empty_target = Address(13);
  std::get<JumpInstruction>(double_open.instructions[7]).target = Address(2);
  std::get<ProbeHashJoinInstruction>(double_open.instructions[9]).missing_target = Address(13);
  std::get<NextHashJoinInstruction>(double_open.instructions[12]).next_target = Address(10);
  EXPECT_EQ(ProgramErrorCode::CapabilityAlreadyOpen, VerifyError(double_open));

  auto close_twice = make_valid();
  close_twice.instructions.insert(close_twice.instructions.begin() + 13,
                                  CloseHashJoinInstruction{.hash_join = HashJoinId{0}});
  EXPECT_EQ(ProgramErrorCode::CapabilityAlreadyClosed, VerifyError(close_twice));

  // Verify ProgramBuilder helpers & BranchRequiresLabel enforcement.
  auto created = ProgramBuilder::Create({}, Resources(4));
  ASSERT_TRUE(created.has_value());
  ProgramBuilder builder = std::move(*created);
  const auto bin = builder.AddSymbol("BINARY");
  const auto c0 = builder.AddConstant(SqlValue::Integer(1));
  ASSERT_TRUE(bin.has_value() && c0.has_value());
  const auto hj = builder.AddHashJoin(HashJoinDescriptor{
      .key_columns = {OrderingColumnMetadata{.collation = *bin}},
      .key_reject_null = {std::uint8_t{1U}},
      .payload_field_count = 0,
  });
  ASSERT_TRUE(hj.has_value());
  EXPECT_EQ(ProgramErrorCode::BranchRequiresLabel,
            builder
                .Append(CheckHashJoinInstruction{
                    .hash_join = *hj, .ready_target = Address(0), .empty_target = Address(0)})
                .error()
                .code);
  EXPECT_EQ(
      ProgramErrorCode::BranchRequiresLabel,
      builder
          .Append(ProbeHashJoinInstruction{
              .hash_join = *hj, .first_key = Reg(0), .key_count = 1, .missing_target = Address(0)})
          .error()
          .code);
  EXPECT_EQ(ProgramErrorCode::BranchRequiresLabel,
            builder.Append(NextHashJoinInstruction{.hash_join = *hj, .next_target = Address(0)})
                .error()
                .code);

  const auto check = builder.CreateLabel();
  const auto ready = builder.CreateLabel();
  const auto row = builder.CreateLabel();
  const auto done = builder.CreateLabel();
  ASSERT_TRUE(check.has_value() && ready.has_value() && row.has_value() && done.has_value());
  ASSERT_TRUE(builder.Append(OpenHashJoinInstruction{.hash_join = *hj}).has_value());
  ASSERT_TRUE(builder.BindLabel(*check).has_value());
  ASSERT_TRUE(builder.EmitCheckHashJoin(*hj, *ready, *done).has_value());
  ASSERT_TRUE(
      builder.Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
  ASSERT_TRUE(builder
                  .Append(BuildHashJoinInstruction{
                      .hash_join = *hj, .first_value = Reg(0), .value_count = 1})
                  .has_value());
  ASSERT_TRUE(builder.Append(SealHashJoinInstruction{.hash_join = *hj}).has_value());
  ASSERT_TRUE(builder.EmitJump(*check).has_value());
  ASSERT_TRUE(builder.BindLabel(*ready).has_value());
  ASSERT_TRUE(
      builder.Append(LoadConstantInstruction{.constant = *c0, .output = Reg(1)}).has_value());
  ASSERT_TRUE(builder.EmitProbeHashJoin(*hj, Reg(1), 1, *done).has_value());
  ASSERT_TRUE(builder.BindLabel(*row).has_value());
  ASSERT_TRUE(
      builder.Append(ReadHashJoinFieldInstruction{.hash_join = *hj, .field = 0, .output = Reg(2)})
          .has_value());
  ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = Reg(2), .count = 1}).has_value());
  ASSERT_TRUE(builder.EmitNextHashJoin(*hj, *row).has_value());
  ASSERT_TRUE(builder.BindLabel(*done).has_value());
  ASSERT_TRUE(
      builder.Append(NullHashJoinInstruction{.hash_join = *hj, .enabled = true}).has_value());
  ASSERT_TRUE(
      builder.Append(ReadHashJoinFieldInstruction{.hash_join = *hj, .field = 0, .output = Reg(3)})
          .has_value());
  ASSERT_TRUE(
      builder.Append(NullHashJoinInstruction{.hash_join = *hj, .enabled = false}).has_value());
  ASSERT_TRUE(builder.Append(CloseHashJoinInstruction{.hash_join = *hj}).has_value());
  ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  const auto built_hj = std::move(builder).Build({IntegerResultColumn("k")});
  ASSERT_TRUE(built_hj.has_value());
  EXPECT_EQ(1U, built_hj->hash_joins().size());
}

TEST(BytecodeProgramTest, VerifiesCrossCoroutineReadHashJoinFieldCapture) {
  const auto make_capture = []() {
    ProgramInput input;
    input.register_count = 4;
    input.constants.push_back(SqlValue::Integer(7));
    input.symbols = {"BINARY"};
    input.hash_joins.push_back(HashJoinDescriptor{
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .key_reject_null = {std::uint8_t{1U}},
        .payload_field_count = 0,
    });
    input.result_columns = {IntegerResultColumn("k")};
    input.coroutines.push_back(CoroutineDescriptor{
        .entry = Address(15),
        .end = Address(18),
        .first_output = Reg(3),
        .output_count = 1,
        .kind = CoroutineKind::Read,
    });
    input.instructions = {
        OpenHashJoinInstruction{.hash_join = HashJoinId{0}},
        CheckHashJoinInstruction{
            .hash_join = HashJoinId{0}, .ready_target = Address(6), .empty_target = Address(13)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        BuildHashJoinInstruction{
            .hash_join = HashJoinId{0}, .first_value = Reg(0), .value_count = 1},
        SealHashJoinInstruction{.hash_join = HashJoinId{0}},
        JumpInstruction{.target = Address(1)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        ProbeHashJoinInstruction{.hash_join = HashJoinId{0},
                                 .first_key = Reg(1),
                                 .key_count = 1,
                                 .missing_target = Address(13)},
        InitCoroutineInstruction{.coroutine = CoroutineId{0}},
        ResumeCoroutineInstruction{.coroutine = CoroutineId{0}, .exhausted_target = Address(12)},
        ResultRowInstruction{.first = Reg(3), .count = 1},
        JumpInstruction{.target = Address(9)},
        NextHashJoinInstruction{.hash_join = HashJoinId{0}, .next_target = Address(8)},
        CloseHashJoinInstruction{.hash_join = HashJoinId{0}},
        HaltInstruction{},
        // Coroutine 0 body (reads outer HashJoinId{0} via ReadHashJoinField):
        ReadHashJoinFieldInstruction{.hash_join = HashJoinId{0}, .field = 0, .output = Reg(3)},
        YieldCoroutineInstruction{.coroutine = CoroutineId{0}},
        EndCoroutineInstruction{.coroutine = CoroutineId{0}},
    };
    return input;
  };

  // Valid: HashJoinId{0} is Positioned at ResumeCoroutine.
  EXPECT_TRUE(VerifyProgram(make_capture()).has_value());

  // Rejected: ResumeCoroutine reached when HashJoinId{0} is NOT Positioned (missing_target = 8).
  auto unpositioned = make_capture();
  std::get<ProbeHashJoinInstruction>(unpositioned.instructions[7]).missing_target = Address(8);
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, VerifyError(unpositioned));

  // Rejected: Coroutine attempts to mutate outer HashJoinId{0} via NextHashJoin.
  auto cross_mutate = make_capture();
  cross_mutate.instructions[16] =
      NextHashJoinInstruction{.hash_join = HashJoinId{0}, .next_target = Address(15)};
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, VerifyError(cross_mutate));
}

TEST(BytecodeProgramTest, VerifiesPackedCapabilitiesAcrossWordBoundariesAndLargeCursorNullRow) {
  const auto make_twenty_sorters = []() {
    ProgramInput input;
    input.register_count = 1;
    input.symbols = {"BINARY"};
    for (std::uint32_t i = 0; i < 20U; ++i) {
      input.sorters.push_back(OrderingRecordDescriptor{
          .field_count = 1,
          .key_field_count = 1,
          .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
      });
    }
    return input;
  };
  // 20 sorters cross the 16-capability 4-bit packing word boundary.
  ProgramInput cap_input = make_twenty_sorters();
  for (std::uint32_t i = 0; i < 20U; ++i) {
    cap_input.instructions.emplace_back(OpenSorterInstruction{.sorter = SorterId{i}});
  }
  for (std::uint32_t i = 0; i < 20U; ++i) {
    cap_input.instructions.emplace_back(CloseSorterInstruction{.sorter = SorterId{i}});
  }
  cap_input.instructions.emplace_back(HaltInstruction{});
  ASSERT_TRUE(VerifyProgram(cap_input).has_value());

  // Introduce a capability state conflict specifically on sorter 17 (word 1, nibble 1).
  ProgramInput conflict_input = make_twenty_sorters();
  conflict_input.constants.push_back(SqlValue::Integer(1));
  conflict_input.instructions.emplace_back(
      LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
  conflict_input.instructions.emplace_back(
      JumpIfInstruction{.condition = JumpCondition::IfTrue, .input = Reg(0), .target = Address(3)});
  conflict_input.instructions.emplace_back(OpenSorterInstruction{.sorter = SorterId{17}});
  conflict_input.instructions.emplace_back(HaltInstruction{});
  const auto conflict = VerifyProgram(conflict_input);
  ASSERT_FALSE(conflict.has_value());
  EXPECT_EQ(ProgramErrorCode::CapabilityStateConflict, conflict.error().code);
  EXPECT_EQ(17U, conflict.error().detail);

  // 70 cursors cross the 64-cursor inline bitmask boundary in CheckInstructions' NullRow check.
  const auto make_seventy_cursors = []() {
    ProgramInput input;
    input.register_count = 1;
    for (std::uint32_t i = 0; i < 70U; ++i) {
      input.cursors.push_back(ReadCursorDescriptor{
          .root_page = RootPageNumber{2U + i},
          .storage = CursorStorageKind::RowIdTable,
          .record_field_count = 1,
          .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0}},
          .index_columns = {},
      });
    }
    return input;
  };
  ProgramInput cursor_input = make_seventy_cursors();
  cursor_input.instructions = {
      OpenReadCursorInstruction{.cursor = CursorId{68}},
      NullRowInstruction{.cursor = CursorId{68}, .enabled = true},
      CloseCursorInstruction{.cursor = CursorId{68}},
      HaltInstruction{},
  };
  ASSERT_TRUE(VerifyProgram(cursor_input).has_value());

  ProgramInput bad_mut = make_seventy_cursors();
  bad_mut.statement_kind = ProgramStatementKind::Delete;
  bad_mut.transaction_access = ProgramTransactionAccess::Write;
  bad_mut.mutation_result.publishes_changes = true;
  bad_mut.instructions = {
      OpenMutationCursorInstruction{.cursor = CursorId{68}},
      NullRowInstruction{.cursor = CursorId{68}, .enabled = true},
      CloseCursorInstruction{.cursor = CursorId{68}},
      HaltInstruction{},
  };
  EXPECT_EQ(ProgramErrorCode::InvalidExecutionMetadata, VerifyError(bad_mut));
}

TEST(BytecodeProgramTest, FastVerifierMatchesCanonicalAcrossInstructionTiersAndBoundaries) {
  const auto make_linear = [](std::size_t load_count, std::uint32_t reg_count) {
    ProgramInput input;
    input.register_count = reg_count;
    input.constants.push_back(SqlValue::Integer(1));
    input.instructions.reserve(load_count + 1U);
    for (std::size_t i = 0U; i < load_count; ++i) {
      input.instructions.emplace_back(LoadConstantInstruction{
          .constant = Constant(0),
          .output = Reg(static_cast<std::uint32_t>(i % reg_count)),
      });
    }
    input.instructions.emplace_back(HaltInstruction{});
    return input;
  };

  // Exercises <= 64 tier (10, 64), 65..256 tier (72, 256), > 256 fallback (257),
  // and 64-register boundary + 65-register fallback.
  for (const auto& [loads, regs] : std::array<std::pair<std::size_t, std::uint32_t>, 6>{{
           {9U, 8U},
           {63U, 64U},
           {71U, 64U},
           {255U, 64U},
           {256U, 64U},
           {65U, 65U},
       }}) {
    SCOPED_TRACE(loads);
    const ProgramInput copy_src = make_linear(loads, regs);
    const auto canonical = BytecodeProgram::Create(copy_src);
    ASSERT_TRUE(canonical.has_value());

    ProgramInput move_src = make_linear(loads, regs);
    const auto fast = BytecodeProgram::Create(std::move(move_src));
    ASSERT_TRUE(fast.has_value());
    EXPECT_EQ(canonical->verification_metrics(), fast->verification_metrics());

    const auto verified = VerifyProgram(copy_src);
    ASSERT_TRUE(verified.has_value());
    EXPECT_EQ(canonical->verification_metrics().analysis_words, verified->analysis_words);
    EXPECT_EQ(canonical->verification_metrics().processed_edge_words,
              verified->processed_edge_words);
    EXPECT_EQ(canonical->verification_metrics().reachable_instruction_count,
              verified->reachable_instruction_count);

    ProgramLimits tight{};
    tight.maximum_analysis_edge_words = verified->processed_edge_words - 1U;
    const auto tight_err = VerifyProgram(copy_src, tight);
    ASSERT_FALSE(tight_err.has_value());
    EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, tight_err.error().code);
  }

  // Full 64-register boundary with RegRangeMask(0, 64) via ResultRow.
  {
    const auto make_full64 = [&]() {
      ProgramInput full64 = make_linear(64U, 64U);
      full64.instructions.pop_back();
      full64.result_columns.reserve(64U);
      for (std::uint32_t i = 0U; i < 64U; ++i) {
        full64.result_columns.push_back(IntegerResultColumn("c"));
      }
      full64.instructions.emplace_back(ResultRowInstruction{.first = Reg(0), .count = 64U});
      full64.instructions.emplace_back(HaltInstruction{});
      full64.instructions.shrink_to_fit();
      return full64;
    };
    const ProgramInput copy_full64 = make_full64();
    const auto canonical = BytecodeProgram::Create(copy_full64);
    ASSERT_TRUE(canonical.has_value());
    ProgramInput move_full64 = make_full64();
    const auto fast = BytecodeProgram::Create(std::move(move_full64));
    ASSERT_TRUE(fast.has_value());
    EXPECT_EQ(canonical->verification_metrics(), fast->verification_metrics());
  }

  // EncodeRecord overlapping output must be rejected identically on the fast path.
  {
    ProgramInput overlap{};
    overlap.register_count = 4U;
    overlap.constants.push_back(SqlValue::Integer(1));
    overlap.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        EncodeRecordInstruction{.first_value = Reg(0), .value_count = 2U, .output = Reg(1)},
        HaltInstruction{},
    };
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(overlap));
    const auto move_rejected = BytecodeProgram::Create(std::move(overlap));
    ASSERT_FALSE(move_rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, move_rejected.error().code);
  }

  // Move overlapping ranges must be rejected identically on the fast path.
  {
    ProgramInput move_overlap{};
    move_overlap.register_count = 4U;
    move_overlap.constants.push_back(SqlValue::Integer(1));
    move_overlap.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)},
        MoveInstruction{.first_input = Reg(0), .first_output = Reg(1), .count = 2U},
        HaltInstruction{},
    };
    EXPECT_EQ(ProgramErrorCode::InvalidRegisterRange, VerifyError(move_overlap));
  }
}

TEST(BytecodeProgramTest, BuilderEmplaceIntoAndBuildSharedMatchesBuild) {
  const auto populate = [](ProgramBuilder& builder) {
    const auto c0 = builder.AddConstant(SqlValue::Integer(42));
    ASSERT_TRUE(c0.has_value());
    const auto sym = builder.AddSymbol("BINARY");
    ASSERT_TRUE(sym.has_value());
    ASSERT_TRUE(
        builder.Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
    ASSERT_TRUE(builder.Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
    ASSERT_TRUE(builder.Append(HaltInstruction{}).has_value());
  };

  std::optional<ProgramBuilder> b1;
  ASSERT_TRUE(
      ProgramBuilder::EmplaceInto(b1, SchemaVersionRequirement{.schema_cookie = 5, .generation = 2},
                                  ProgramResourceCounts{.registers = 2U})
          .has_value());
  ASSERT_TRUE(b1.has_value());
  populate(*b1);
  const auto built_val = std::move(*b1).Build({IntegerResultColumn("v")});
  ASSERT_TRUE(built_val.has_value());

  std::optional<ProgramBuilder> b2;
  ASSERT_TRUE(
      ProgramBuilder::EmplaceInto(b2, SchemaVersionRequirement{.schema_cookie = 5, .generation = 2},
                                  ProgramResourceCounts{.registers = 2U})
          .has_value());
  ASSERT_TRUE(b2.has_value());
  populate(*b2);
  const auto built_shared = std::move(*b2).BuildShared({IntegerResultColumn("v")});
  ASSERT_TRUE(built_shared.has_value());
  ASSERT_NE(nullptr, *built_shared);

  EXPECT_EQ(built_val->instructions().size(), (*built_shared)->instructions().size());
  EXPECT_EQ(built_val->verification_metrics(), (*built_shared)->verification_metrics());
  EXPECT_EQ(built_val->schema_version(), (*built_shared)->schema_version());
  EXPECT_EQ(built_val->constant(Constant(0)).integer_value(),
            (*built_shared)->constant(Constant(0)).integer_value());

  // EmplaceInto error path leaves target empty.
  std::optional<ProgramBuilder> invalid_builder;
  const auto failed = ProgramBuilder::EmplaceInto(invalid_builder, SchemaVersionRequirement{},
                                                  ProgramResourceCounts{.registers = 10U},
                                                  ProgramLimits{.maximum_registers = 4U});
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, failed.error().code);
  EXPECT_FALSE(invalid_builder.has_value());

  // Builders from Create() and EmplaceInto() share a single owner sequence (ForeignLabel check).
  auto created = ProgramBuilder::Create(SchemaVersionRequirement{}, ProgramResourceCounts{1U});
  ASSERT_TRUE(created.has_value());
  std::optional<ProgramBuilder> emplaced;
  ASSERT_TRUE(
      ProgramBuilder::EmplaceInto(emplaced, SchemaVersionRequirement{}, ProgramResourceCounts{1U})
          .has_value());
  const auto foreign_label = created->CreateLabel();
  ASSERT_TRUE(foreign_label.has_value());
  const auto bound_foreign = emplaced->BindLabel(*foreign_label);
  ASSERT_FALSE(bound_foreign.has_value());
  EXPECT_EQ(ProgramErrorCode::ForeignLabel, bound_foreign.error().code);

  // SqlValue::Pointer constants must be accounted for identically in move Create().
  int dummy_target = 0;
  const auto make_pointer_prog = [&]() {
    ProgramInput input{};
    input.register_count = 1U;
    input.constants.push_back(SqlValue::Pointer(&dummy_target, "test_ptr", nullptr));
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        HaltInstruction{},
    };
    return input;
  };
  const ProgramInput copy_ptr = make_pointer_prog();
  const auto canonical_ptr = BytecodeProgram::Create(copy_ptr);
  ASSERT_TRUE(canonical_ptr.has_value());
  ProgramInput move_ptr = make_pointer_prog();
  const auto fast_ptr = BytecodeProgram::Create(std::move(move_ptr));
  ASSERT_TRUE(fast_ptr.has_value());
  EXPECT_EQ(canonical_ptr->verification_metrics(), fast_ptr->verification_metrics());
}

TEST(BytecodeProgramTest, SinglePassFastVerifierMatchesCanonicalAcrossBackEdgeRegShrinkAnd128Tier) {
  // Construct a loop whose back-edge shrinks the initialized register set at pc=3 (r1 is defined
  // on entry path before loop, r2 is defined only inside the loop after pc=3, and r3 is defined
  // only on entry before pc=3 vs not on a conditional branch — forcing worklist re-execution).
  const auto make_prog = [](std::size_t extra_nops) {
    ProgramInput input{};
    input.statement_kind = ProgramStatementKind::Select;
    input.transaction_access = ProgramTransactionAccess::Read;
    input.register_count = 4U;
    input.constants.push_back(SqlValue::Integer(1));
    input.constants.push_back(SqlValue::Integer(0));
    ResultColumnMetadata col{};
    col.name = "v";
    input.result_columns.push_back(std::move(col));
    // pc 0: r0 = 1; pc 1: r1 = 0; pc 2: JumpIf(r0, IfFalse, 4)
    // pc 3: r2 = 1 (defined on fallthrough only)
    // pc 4 (merge target): JumpIf(r0, IfTrue, 6 + extra_nops)
    // pc 5..5+extra_nops: copy r0 -> r0; back-edge Jump(4) with r2 NOT set if came from pc 2!
    input.instructions.reserve(8U + extra_nops);
    const auto loop_hdr = InstructionAddress{4U};
    const auto exit_pc = InstructionAddress{static_cast<std::uint32_t>(6U + extra_nops)};
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{0U}, .output = RegisterId{0U}});
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{1U}, .output = RegisterId{1U}});
    input.instructions.push_back(JumpIfInstruction{
        .condition = JumpCondition::IfFalse, .input = RegisterId{0U}, .target = loop_hdr});
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{0U}, .output = RegisterId{2U}});
    // pc 4: loop header
    input.instructions.push_back(JumpIfInstruction{
        .condition = JumpCondition::IfTrue, .input = RegisterId{0U}, .target = exit_pc});
    for (std::size_t i = 0U; i < extra_nops; ++i) {
      input.instructions.push_back(
          CopyInstruction{.input = RegisterId{0U}, .output = RegisterId{3U}});
    }
    input.instructions.push_back(JumpInstruction{.target = loop_hdr});
    // exit_pc: emit r1 and halt
    input.instructions.push_back(ResultRowInstruction{.first = RegisterId{1U}, .count = 1U});
    input.instructions.push_back(HaltInstruction{});
    return input;
  };

  // Exercise <64, 65..128, and 129..256 tiers and confirm bit-for-bit metrics parity.
  for (const std::size_t extra_nops : {std::size_t{4U}, std::size_t{75U}, std::size_t{140U}}) {
    const ProgramInput canonical_in = make_prog(extra_nops);
    const auto canonical = BytecodeProgram::Create(canonical_in);
    ASSERT_TRUE(canonical.has_value()) << "extra_nops=" << extra_nops;
    ProgramInput fast_in = make_prog(extra_nops);
    const auto fast = BytecodeProgram::Create(std::move(fast_in));
    ASSERT_TRUE(fast.has_value()) << "extra_nops=" << extra_nops;
    EXPECT_EQ(canonical->verification_metrics(), fast->verification_metrics())
        << "extra_nops=" << extra_nops;
  }

  // Exact split-state LIFO edge-order parity test (Rewind explores empty_target BEFORE pc+1 so
  // st_regs[6] = {r0, r1} first, then pc 3..4 shrinks st_regs[6] -> {r0} and re-explores 6..8,
  // exercising both revisited straight-line blocks and exact processed_edge_words = 22).
  const auto make_rewind_shrink = []() {
    ProgramInput input{};
    input.statement_kind = ProgramStatementKind::Select;
    input.transaction_access = ProgramTransactionAccess::Read;
    input.register_count = 2U;
    input.constants.push_back(SqlValue::Integer(1));
    input.cursors.push_back(ReadCursorDescriptor{
        .root_page = RootPageNumber{2U},
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = 1U,
        .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0U}},
        .index_columns = {},
    });
    ResultColumnMetadata col{};
    col.name = "v";
    input.result_columns.push_back(std::move(col));
    input.instructions.reserve(9U);
    input.instructions.push_back(OpenReadCursorInstruction{.cursor = CursorId{0U}});
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{0U}, .output = RegisterId{0U}});
    input.instructions.push_back(
        RewindInstruction{.cursor = CursorId{0U}, .empty_target = InstructionAddress{5U}});
    input.instructions.push_back(NullRowInstruction{.cursor = CursorId{0U}, .enabled = false});
    input.instructions.push_back(JumpInstruction{.target = InstructionAddress{6U}});
    input.instructions.push_back(
        LoadConstantInstruction{.constant = ConstantId{0U}, .output = RegisterId{1U}});
    input.instructions.push_back(ResultRowInstruction{.first = RegisterId{0U}, .count = 1U});
    input.instructions.push_back(CloseCursorInstruction{.cursor = CursorId{0U}});
    input.instructions.push_back(HaltInstruction{});
    return input;
  };
  {
    const ProgramInput canonical_in = make_rewind_shrink();
    const auto canonical = BytecodeProgram::Create(canonical_in);
    ASSERT_TRUE(canonical.has_value());
    ProgramInput fast_in = make_rewind_shrink();
    const auto fast = BytecodeProgram::Create(std::move(fast_in));
    ASSERT_TRUE(fast.has_value());
    EXPECT_EQ(canonical->verification_metrics(), fast->verification_metrics());
    EXPECT_EQ(22U, fast->verification_metrics().processed_edge_words);

    // Tight work budget (20 < 22) must reject on BOTH canonical and fast paths.
    ProgramLimits tight{};
    tight.maximum_analysis_edge_words = 20U;
    const ProgramInput tight_can = make_rewind_shrink();
    EXPECT_FALSE(BytecodeProgram::Create(tight_can, tight).has_value());
    ProgramInput tight_fast = make_rewind_shrink();
    EXPECT_FALSE(BytecodeProgram::Create(std::move(tight_fast), tight).has_value());
  }
}

TEST(BytecodeProgramTest, ExecutionSummaryAndRecycledInPlaceBuilderHandleOverflowLabelsAndReuse) {
  RecycledProgramStorage pool;

  // 1. Build a single-row RowId seek program with a Compare instruction and a 12-byte text const.
  std::optional<ProgramBuilder> builder;
  ASSERT_TRUE(pool.EmplaceBuilder(builder, {}, Resources(3)).has_value());
  const auto c_key = builder->AddConstant(SqlValue::Integer(42));
  const auto c_txt = builder->AddConstant(SqlValue::Text("twelve_bytes"));
  const auto sym_bin = builder->AddSymbol("BINARY");
  const auto cur = builder->AddCursor(RowIdCursorDescriptor());
  ASSERT_TRUE(c_key && c_txt && sym_bin && cur);
  const auto missing = builder->CreateLabel();
  const auto done = builder->CreateLabel();
  ASSERT_TRUE(missing.has_value() && done.has_value());
  ASSERT_TRUE(builder->Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
  ASSERT_TRUE(
      builder->Append(LoadConstantInstruction{.constant = *c_key, .output = Reg(0)}).has_value());
  ASSERT_TRUE(
      builder->Append(LoadConstantInstruction{.constant = *c_txt, .output = Reg(1)}).has_value());
  ASSERT_TRUE(builder->EmitSeekRowId(*cur, Reg(0), *missing, RowIdSeekMode::Equal).has_value());
  ASSERT_TRUE(builder
                  ->Append(CompareInstruction{
                      .comparison = SqlComparison::Equal,
                      .affinity = TypeAffinity::None,
                      .collation = *sym_bin,
                      .left = Reg(0),
                      .right = Reg(1),
                      .output = Reg(2),
                  })
                  .has_value());
  ASSERT_TRUE(builder->Append(CloseCursorInstruction{.cursor = *cur}).has_value());
  ASSERT_TRUE(builder->EmitJump(*done).has_value());
  ASSERT_TRUE(builder->BindLabel(*missing).has_value());
  ASSERT_TRUE(builder->Append(CloseCursorInstruction{.cursor = *cur}).has_value());
  ASSERT_TRUE(builder->BindLabel(*done).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  auto p1 = pool.BuildShared(std::move(*builder), {});
  ASSERT_TRUE(p1.has_value());
  const ProgramExecutionSummary& s1 = (*p1)->execution_summary();
  EXPECT_TRUE(s1.instruction_summary_valid);
  EXPECT_TRUE(s1.has_max_constant_bytes);
  EXPECT_EQ(12U, s1.max_constant_bytes);
  EXPECT_EQ(1ULL, s1.peek_single_row_cursor_mask);
  EXPECT_EQ(1ULL << sym_bin->value(), s1.compare_collation_mask);
  EXPECT_FALSE(s1.has_scalar_calls);
  EXPECT_FALSE(s1.compare_collation_overflow);

  // Recycle p1 and verify in-place reuse returns the exact same BytecodeProgram allocation.
  const BytecodeProgram* const p1_addr = p1->get();
  pool.TryRecycle(*p1);
  EXPECT_EQ(nullptr, *p1);
  EXPECT_FALSE(pool.empty());

  // 2. Build a second program in-place with > 32 labels (spilling to ColdState) + Rewind
  //    (disqualifying peek_single_row_cursor_mask) + CallScalar (setting has_scalar_calls).
  builder.reset();
  ASSERT_TRUE(pool.EmplaceBuilder(builder, {}, Resources(2)).has_value());
  const auto cur2 = builder->AddCursor(RowIdCursorDescriptor());
  const auto sym_fn = builder->AddSymbol("abs");
  const auto sym_col = builder->AddSymbol("BINARY");
  const auto c_val = builder->AddConstant(SqlValue::Integer(-5));
  ASSERT_TRUE(cur2 && sym_fn && sym_col && c_val);
  std::vector<Label> labels;
  labels.reserve(41U);
  for (int i = 0; i < 41; ++i) {
    auto lbl = builder->CreateLabel();
    ASSERT_TRUE(lbl.has_value());
    labels.push_back(*lbl);
  }
  const Label empty_lbl = labels[39];
  const Label done_lbl = labels[40];
  ASSERT_TRUE(builder->Append(OpenReadCursorInstruction{.cursor = *cur2}).has_value());
  ASSERT_TRUE(builder->EmitRewind(*cur2, empty_lbl).has_value());
  for (std::size_t i = 0; i < 39U; ++i) {
    ASSERT_TRUE(builder->EmitJump(labels[i]).has_value());
    ASSERT_TRUE(builder->BindLabel(labels[i]).has_value());
  }
  ASSERT_TRUE(
      builder->Append(LoadConstantInstruction{.constant = *c_val, .output = Reg(0)}).has_value());
  ASSERT_TRUE(builder
                  ->Append(CallScalarInstruction{
                      .function = *sym_fn,
                      .collation = *sym_col,
                      .first_argument = Reg(0),
                      .argument_count = 1U,
                      .output = Reg(1),
                  })
                  .has_value());
  ASSERT_TRUE(builder->Append(CloseCursorInstruction{.cursor = *cur2}).has_value());
  ASSERT_TRUE(builder->EmitJump(done_lbl).has_value());
  ASSERT_TRUE(builder->BindLabel(empty_lbl).has_value());
  ASSERT_TRUE(builder->Append(CloseCursorInstruction{.cursor = *cur2}).has_value());
  ASSERT_TRUE(builder->BindLabel(done_lbl).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  auto p2 = pool.BuildShared(std::move(*builder), {});
  ASSERT_TRUE(p2.has_value());
  EXPECT_EQ(p1_addr, p2->get());
  const ProgramExecutionSummary& s2 = (*p2)->execution_summary();
  EXPECT_TRUE(s2.instruction_summary_valid);
  EXPECT_EQ(0ULL, s2.peek_single_row_cursor_mask);
  EXPECT_TRUE(s2.has_scalar_calls);
  EXPECT_EQ(0U, s2.max_constant_bytes);

  // 3. Abandoning a borrowed builder without calling BuildShared must leave pool safely reusable.
  pool.TryRecycle(*p2);
  builder.reset();
  ASSERT_TRUE(pool.EmplaceBuilder(builder, {}, Resources(1)).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  builder.reset();
  ASSERT_TRUE(pool.EmplaceBuilder(builder, {}, Resources(1)).has_value());
  ASSERT_TRUE(builder->Append(HaltInstruction{}).has_value());
  auto p3 = pool.BuildShared(std::move(*builder), {});
  ASSERT_TRUE(p3.has_value());

  // 4. Invalid resource limits in EmplaceBuilder must retain the recycled slot.
  pool.TryRecycle(*p3);
  EXPECT_FALSE(pool.empty());
  ProgramLimits tiny_limits{};
  tiny_limits.maximum_registers = 0U;
  std::optional<ProgramBuilder> rejected_builder;
  const auto rejected_emplace =
      pool.EmplaceBuilder(rejected_builder, {}, Resources(2), tiny_limits);
  ASSERT_FALSE(rejected_emplace.has_value());
  EXPECT_EQ(ProgramErrorCode::RegisterLimitExceeded, rejected_emplace.error().code);
  EXPECT_FALSE(pool.empty());

  // 5. Post-Build / post-BuildShared / post-RecycledProgramStorage::BuildShared builders must
  //    cleanly reject EmitJump (AppendPatched), EmitOnce, Append, and repeated Build calls.
  {
    auto b = ProgramBuilder::Create({}, Resources(1));
    ASSERT_TRUE(b.has_value());
    const auto lbl = b->CreateLabel();
    const auto once = b->AddOnceSite();
    ASSERT_TRUE(lbl.has_value() && once.has_value());
    ASSERT_TRUE(b->BindLabel(*lbl).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    const auto built = std::move(*b).Build({});
    ASSERT_TRUE(built.has_value());
    const auto jmp_after = b->EmitJump(*lbl);
    ASSERT_FALSE(jmp_after.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, jmp_after.error().code);
    const auto once_after = b->EmitOnce(*once, *lbl);
    ASSERT_FALSE(once_after.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, once_after.error().code);
    const auto append_after = b->Append(HaltInstruction{});
    ASSERT_FALSE(append_after.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, append_after.error().code);
    const auto rebuild = std::move(*b).Build({});
    ASSERT_FALSE(rebuild.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, rebuild.error().code);
  }
  {
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(1)).has_value());
    const auto lbl = b->CreateLabel();
    ASSERT_TRUE(lbl.has_value());
    ASSERT_TRUE(b->BindLabel(*lbl).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    auto built = pool.BuildShared(std::move(*b), {});
    ASSERT_TRUE(built.has_value());
    const auto jmp_after = b->EmitJump(*lbl);
    ASSERT_FALSE(jmp_after.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, jmp_after.error().code);
    const auto rebuild = pool.BuildShared(std::move(*b), {});
    ASSERT_FALSE(rebuild.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, rebuild.error().code);
  }
  {
    // Non-borrowed fallback path in RecycledProgramStorage::BuildShared must also invalidate.
    auto b = ProgramBuilder::Create({}, Resources(1));
    ASSERT_TRUE(b.has_value());
    const auto lbl = b->CreateLabel();
    ASSERT_TRUE(lbl.has_value());
    ASSERT_TRUE(b->BindLabel(*lbl).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    auto built = pool.BuildShared(std::move(*b), {});
    ASSERT_TRUE(built.has_value());
    const auto jmp_after = b->EmitJump(*lbl);
    ASSERT_FALSE(jmp_after.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidBuilder, jmp_after.error().code);
  }
}

TEST(BytecodeProgramTest, FastVerifierMatchesCanonicalForRelationsAndEphemeralCursors) {
  const auto check_parity = [](auto make_input) {
    const ProgramInput copy_in = make_input();
    const auto canonical = BytecodeProgram::Create(copy_in);
    ASSERT_TRUE(canonical.has_value());
    ProgramInput move_in = make_input();
    const auto fast = BytecodeProgram::Create(std::move(move_in));
    ASSERT_TRUE(fast.has_value());
    EXPECT_TRUE(fast->execution_summary().instruction_summary_valid);
    EXPECT_EQ(canonical->verification_metrics(), fast->verification_metrics());
  };

  // 1. Materialized relation + EphemeralTable cursor (CTE materialization pattern).
  const auto make_materialized = []() {
    ProgramInput input{};
    input.register_count = 3U;
    input.constants.push_back(SqlValue::Integer(42));
    input.symbols.emplace_back("BINARY");
    input.relations.push_back(OrderingRecordDescriptor{
        .field_count = 1U,
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .relation_purpose = RelationPurpose::Materialized,
    });
    input.cursors.push_back(ReadCursorDescriptor{
        .root_page = RootPageNumber(0),
        .storage = CursorStorageKind::EphemeralTable,
        .record_field_count = 2U,
        .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                     .record_field = 1U}},
        .index_columns = {},
        .relation = Relation(0),
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        OpenRelationInstruction{.relation = Relation(0)},
        InsertRelationInstruction{.relation = Relation(0),
                                  .first_value = Reg(0),
                                  .value_count = 1U,
                                  .mode = RelationInsertMode::KeepExisting,
                                  .duplicate_target = Address(3)},
        SealRelationInstruction{.relation = Relation(0)},
        OpenReadCursorInstruction{.cursor = Cursor(0)},
        RewindInstruction{.cursor = Cursor(0), .empty_target = Address(9)},
        ReadRowIdInstruction{.cursor = Cursor(0), .output = Reg(1)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
        NextInstruction{.cursor = Cursor(0), .next_target = Address(6)},
        CloseCursorInstruction{.cursor = Cursor(0)},
        CloseRelationInstruction{.relation = Relation(0)},
        HaltInstruction{},
    };
    return input;
  };
  check_parity(make_materialized);

  // Closing a relation while its borrowing cursor is still open must be rejected identically.
  {
    auto close_while_borrowed = make_materialized();
    close_while_borrowed.instructions[9] = CloseRelationInstruction{.relation = Relation(0)};
    close_while_borrowed.instructions[10] = CloseCursorInstruction{.cursor = Cursor(0)};
    const auto can_err = BytecodeProgram::Create(close_while_borrowed);
    ASSERT_FALSE(can_err.has_value());
    EXPECT_EQ(ProgramErrorCode::CursorStateConflict, can_err.error().code);
    const auto fast_err = BytecodeProgram::Create(std::move(close_while_borrowed));
    ASSERT_FALSE(fast_err.has_value());
    EXPECT_EQ(ProgramErrorCode::CursorStateConflict, fast_err.error().code);
  }

  // 2. Lookup relation + EphemeralIndex SeekRelationPrefix / NextRelationPrefix.
  const auto make_lookup_prefix = []() {
    ProgramInput input{};
    input.register_count = 3U;
    input.constants.push_back(SqlValue::Integer(7));
    input.constants.push_back(SqlValue::Integer(99));
    input.symbols.emplace_back("BINARY");
    input.relations.push_back(LookupRelationDescriptor());
    input.cursors.push_back(LookupCursorDescriptor());
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        LoadConstantInstruction{.constant = Constant(1), .output = Reg(1)},
        OpenRelationInstruction{.relation = Relation(0)},
        InsertRelationInstruction{.relation = Relation(0),
                                  .first_value = Reg(0),
                                  .value_count = 2U,
                                  .mode = RelationInsertMode::KeepExisting,
                                  .duplicate_target = Address(4)},
        SealRelationInstruction{.relation = Relation(0)},
        OpenReadCursorInstruction{.cursor = Cursor(0)},
        SeekRelationPrefixInstruction{.cursor = Cursor(0),
                                      .first_key = Reg(0),
                                      .key_count = 1U,
                                      .missing_target = Address(9)},
        ReadFieldInstruction{.cursor = Cursor(0), .field = Field(0), .output = Reg(2)},
        NextRelationPrefixInstruction{
            .cursor = Cursor(0), .first_key = Reg(0), .key_count = 1U, .next_target = Address(7)},
        CloseCursorInstruction{.cursor = Cursor(0)},
        CloseRelationInstruction{.relation = Relation(0)},
        HaltInstruction{},
    };
    return input;
  };
  check_parity(make_lookup_prefix);

  // 3. Membership relation (ContainsRelation / DeleteRelation / RewindRelation /
  // ReadRelationField).
  const auto make_membership = []() {
    ProgramInput input{};
    input.register_count = 2U;
    input.constants.push_back(SqlValue::Integer(5));
    input.symbols.emplace_back("BINARY");
    input.relations.push_back(OrderingRecordDescriptor{
        .field_count = 1U,
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = Symbol(0)}},
        .relation_purpose = RelationPurpose::Membership,
    });
    input.instructions = {
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)},
        OpenRelationInstruction{.relation = Relation(0)},
        InsertRelationInstruction{.relation = Relation(0),
                                  .first_value = Reg(0),
                                  .value_count = 1U,
                                  .mode = RelationInsertMode::KeepExisting,
                                  .duplicate_target = Address(3)},
        ContainsRelationInstruction{.relation = Relation(0),
                                    .first_key = Reg(0),
                                    .key_count = 1U,
                                    .found_target = Address(5)},
        DeleteRelationInstruction{.relation = Relation(0), .first_key = Reg(0), .key_count = 1U},
        RewindRelationInstruction{.relation = Relation(0), .empty_target = Address(8)},
        ReadRelationFieldInstruction{.relation = Relation(0), .field = 0U, .output = Reg(1)},
        NextRelationInstruction{.relation = Relation(0), .next_target = Address(6)},
        CloseRelationInstruction{.relation = Relation(0)},
        HaltInstruction{},
    };
    return input;
  };
  check_parity(make_membership);
}

TEST(ProgramTest, SinglePassVerifyCoversAllBufferTiersAndErrorFallback) {
  const auto make_linear = [](std::size_t total_insns, bool break_uninit_reg,
                              bool break_unreachable) {
    ProgramInput input{};
    input.register_count = 3U;
    input.constants.push_back(SqlValue::Integer(42));
    input.instructions.reserve(total_insns);
    input.instructions.push_back(
        LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
    const std::size_t copies = total_insns > 2U ? total_insns - 2U : 0U;
    for (std::size_t i = 0; i < copies; ++i) {
      input.instructions.push_back(CopyInstruction{
          .input = (break_uninit_reg && i + 1U == copies) ? Reg(2) : Reg(0),
          .output = Reg(1),
      });
    }
    if (break_unreachable && total_insns >= 4U) {
      input.instructions[total_insns - 3U] =
          JumpInstruction{.target = Address(static_cast<std::uint32_t>(total_insns - 1U))};
    }
    input.instructions.push_back(HaltInstruction{});
    return input;
  };

  for (const std::size_t n :
       {std::size_t{12U}, std::size_t{64U}, std::size_t{65U}, std::size_t{128U}, std::size_t{129U},
        std::size_t{256U}, std::size_t{270U}}) {
    const ProgramInput valid = make_linear(n, false, false);
    auto verified = VerifyProgram(valid);
    ASSERT_TRUE(verified.has_value()) << "n=" << n;
    EXPECT_EQ(verified->reachable_instruction_count, n) << "n=" << n;

    const ProgramInput uninit = make_linear(n, true, false);
    auto uninit_res = VerifyProgram(uninit);
    ASSERT_FALSE(uninit_res.has_value()) << "n=" << n;
    EXPECT_EQ(uninit_res.error().code, ProgramErrorCode::UninitializedRegister) << "n=" << n;

    const ProgramInput unreach = make_linear(n, false, true);
    auto unreach_res = VerifyProgram(unreach);
    ASSERT_FALSE(unreach_res.has_value()) << "n=" << n;
    EXPECT_EQ(unreach_res.error().code, ProgramErrorCode::UnreachableInstruction) << "n=" << n;
  }
}

TEST(BytecodeProgramTest, SwarIsValidTextAndExtraDatabasesSummary) {
  // 1. SWAR 8-byte IsValidText: NUL rejection at every byte offset 0..16 in symbols
  // (allow_nul=false)
  //    and valid/invalid UTF-8 at exact 8-byte, 16-byte, and tail positions.
  for (std::size_t pos = 0U; pos < 17U; ++pos) {
    std::string with_nul(17U, 'a');
    with_nul[pos] = '\0';
    ProgramInput inp;
    inp.symbols = {with_nul};
    inp.instructions = {HaltInstruction{}};
    const auto res = BytecodeProgram::Create(inp);
    ASSERT_FALSE(res.has_value()) << "NUL at pos=" << pos;
    EXPECT_EQ(ProgramErrorCode::InvalidText, res.error().code) << "NUL at pos=" << pos;
  }
  // Empty symbol is rejected (allow_empty=false); empty result column name is accepted.
  {
    ProgramInput empty_sym;
    empty_sym.symbols = {""};
    empty_sym.instructions = {HaltInstruction{}};
    const auto res = BytecodeProgram::Create(empty_sym);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidText, res.error().code);

    ProgramInput empty_col;
    empty_col.result_columns = {IntegerResultColumn("")};
    empty_col.instructions = {HaltInstruction{}};
    EXPECT_TRUE(BytecodeProgram::Create(empty_col).has_value());
  }
  for (std::size_t len : {std::size_t{1U}, std::size_t{7U}, std::size_t{8U}, std::size_t{9U},
                          std::size_t{16U}, std::size_t{23U}}) {
    ProgramInput ok_inp;
    ok_inp.symbols = {std::string(len, 'x')};
    ok_inp.result_columns = {IntegerResultColumn(std::string(len, 'y'))};
    ok_inp.instructions = {HaltInstruction{}};
    EXPECT_TRUE(BytecodeProgram::Create(ok_inp).has_value()) << "len=" << len;
  }
  for (std::size_t pos : {std::size_t{0U}, std::size_t{7U}, std::size_t{8U}, std::size_t{15U}}) {
    std::string bad_utf8(16U, 'a');
    bad_utf8[pos] = static_cast<char>(0xFFU);
    ProgramInput inp;
    inp.symbols = {bad_utf8};
    inp.instructions = {HaltInstruction{}};
    const auto res = BytecodeProgram::Create(inp);
    ASSERT_FALSE(res.has_value()) << "bad UTF-8 at pos=" << pos;
    EXPECT_EQ(ProgramErrorCode::InvalidText, res.error().code);
  }
  // Valid multi-byte UTF-8 across SWAR boundaries is accepted; embedded NUL in result column is
  // rejected.
  {
    ProgramInput utf8_inp;
    utf8_inp.symbols = {"\xC3\xA9_utf8_01234567"};
    utf8_inp.result_columns = {IntegerResultColumn("01234567_\xC3\xA9")};
    utf8_inp.instructions = {HaltInstruction{}};
    EXPECT_TRUE(BytecodeProgram::Create(utf8_inp).has_value());

    std::string nul_col = "col_01234567";
    nul_col[8] = '\0';
    ProgramInput nul_inp;
    nul_inp.result_columns = {IntegerResultColumn(nul_col)};
    nul_inp.instructions = {HaltInstruction{}};
    const auto res = BytecodeProgram::Create(nul_inp);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidText, res.error().code);
  }

  // 2. Cached ProgramExecutionSummary::uses_extra_databases across const-ref Create, move Create,
  //    Builder, and Pool reuse.
  auto make_read_cursor = [](std::uint16_t db_idx) {
    ReadCursorDescriptor desc = RowIdCursorDescriptor();
    desc.database_index = db_idx;
    return desc;
  };
  {
    ProgramInput main_only;
    main_only.cursors = {make_read_cursor(0U)};
    main_only.instructions = {HaltInstruction{}};
    const auto prog_copy = BytecodeProgram::Create(main_only);
    ASSERT_TRUE(prog_copy.has_value());
    EXPECT_FALSE(prog_copy->uses_extra_databases());
    const auto prog_move = BytecodeProgram::Create(std::move(main_only));
    ASSERT_TRUE(prog_move.has_value());
    EXPECT_FALSE(prog_move->uses_extra_databases());
  }
  {
    ProgramInput attached_read;
    attached_read.cursors = {make_read_cursor(0U), make_read_cursor(1U)};
    attached_read.instructions = {HaltInstruction{}};
    const auto prog_copy = BytecodeProgram::Create(attached_read);
    ASSERT_TRUE(prog_copy.has_value());
    EXPECT_TRUE(prog_copy->uses_extra_databases());
    const auto prog_move = BytecodeProgram::Create(std::move(attached_read));
    ASSERT_TRUE(prog_move.has_value());
    EXPECT_TRUE(prog_move->uses_extra_databases());
  }
  {
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b1;
    ASSERT_TRUE(pool.EmplaceBuilder(b1, SchemaVersionRequirement{}, ProgramResourceCounts{}, {})
                    .has_value());
    ASSERT_TRUE(b1->AddCursor(make_read_cursor(2U)).has_value());
    ASSERT_TRUE(b1->Append(HaltInstruction{}).has_value());
    auto p1 = pool.BuildShared(std::move(*b1), {});
    ASSERT_TRUE(p1.has_value());
    EXPECT_TRUE((*p1)->uses_extra_databases());
    pool.TryRecycle(*p1);

    // Reusing the pooled slot for a main-only program must reset uses_extra_databases to false.
    std::optional<ProgramBuilder> b2;
    ASSERT_TRUE(pool.EmplaceBuilder(b2, SchemaVersionRequirement{}, ProgramResourceCounts{}, {})
                    .has_value());
    ASSERT_TRUE(b2->AddCursor(make_read_cursor(0U)).has_value());
    ASSERT_TRUE(b2->Append(HaltInstruction{}).has_value());
    auto p2 = pool.BuildShared(std::move(*b2), {});
    ASSERT_TRUE(p2.has_value());
    EXPECT_FALSE((*p2)->uses_extra_databases());
  }
  {
    // Attached write cursor (database_index != 0) must set uses_extra_databases=true and
    // writes_main_database=false when main is not written.
    WriteCursorDescriptor wdesc{
        .root_page = RootPageNumber(2),
        .columns = {WriteColumnDescriptor{.affinity = TypeAffinity::Integer}},
        .index_columns = {},
        .storage = WriteCursorStorageKind::RowIdTable,
        .database_index = 1U,
    };
    ProgramInput attached_write;
    attached_write.statement_kind = ProgramStatementKind::Insert;
    attached_write.transaction_access = ProgramTransactionAccess::Write;
    attached_write.mutation_result.publishes_changes = true;
    attached_write.mutation_result.publishes_last_insert_rowid = true;
    attached_write.write_cursors = {wdesc};
    attached_write.instructions = {HaltInstruction{}};
    const auto prog_w = BytecodeProgram::Create(attached_write);
    ASSERT_TRUE(prog_w.has_value());
    EXPECT_TRUE(prog_w->uses_extra_databases());
    EXPECT_FALSE(prog_w->writes_main_database());
    const auto prog_wm = BytecodeProgram::Create(std::move(attached_write));
    ASSERT_TRUE(prog_wm.has_value());
    EXPECT_TRUE(prog_wm->uses_extra_databases());
    EXPECT_FALSE(prog_wm->writes_main_database());
  }
}

TEST(BytecodeProgramTest, FastVerifierBitSetMatchesAcross64InstructionBoundaryAndUnreachableCheck) {
  for (const std::size_t total_insns : std::array<std::size_t, 3>{63U, 64U, 65U}) {
    const std::size_t halt_pc = total_insns - 1U;
    const auto make_input = [&](bool make_unreachable) {
      ProgramInput input;
      input.register_count = 4;
      input.constants.push_back(SqlValue::Integer(1));
      input.symbols.emplace_back("BINARY");
      input.record_comparisons.push_back(RecordComparisonDescriptor{
          .field_count = 1,
          .key_columns = {RecordComparisonColumnMetadata{
              .field_index = 0,
              .ordering =
                  OrderingColumnMetadata{
                      .collation = Symbol(0),
                      .order = BytecodeSortOrder::Ascending,
                      .null_placement = BytecodeNullPlacement::First,
                  },
          }},
      });
      // Populate straight-line loads + CompareRecords + forward branch + straight-line tail + Halt
      // to hit exact 63, 64 (1-word BitSet max), and 65 (4-word BitSet min) instruction counts.
      input.instructions.push_back(
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(0)});
      input.instructions.push_back(
          LoadConstantInstruction{.constant = Constant(0), .output = Reg(1)});
      input.instructions.push_back(CompareRecordsInstruction{
          .comparison = RecordComparisonId{0},
          .left_first = Reg(0),
          .right_first = Reg(1),
          .output = Reg(2),
      });
      input.instructions.push_back(JumpIfInstruction{
          .condition = JumpCondition::IfTrue,
          .input = Reg(2),
          .target = Address(static_cast<std::uint32_t>(halt_pc)),
      });
      while (input.instructions.size() < halt_pc) {
        input.instructions.push_back(CopyInstruction{.input = Reg(0), .output = Reg(3)});
      }
      input.instructions.push_back(HaltInstruction{});
      if (make_unreachable) {
        input.instructions[4] = JumpInstruction{
            .target = Address(static_cast<std::uint32_t>(halt_pc)),
        };
      }
      return input;
    };

    const ProgramInput input = make_input(false);
    ASSERT_EQ(total_insns, input.instructions.size());

    const auto verified = VerifyProgram(input);
    ASSERT_TRUE(verified.has_value()) << "total_insns=" << total_insns;
    EXPECT_EQ(total_insns, verified->reachable_instruction_count);

    // Exact work-limit boundary must match between BitSet<1U> and BitSet<4U>.
    ProgramLimits tight_work;
    tight_work.maximum_analysis_edge_words = verified->processed_edge_words;
    EXPECT_TRUE(VerifyProgram(input, tight_work).has_value()) << "total_insns=" << total_insns;
    --tight_work.maximum_analysis_edge_words;
    EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, VerifyError(input, tight_work))
        << "total_insns=" << total_insns;

    // Replacing an interior instruction with an unconditional jump over its successor must reject
    // unreachable code on both sides of the 64-instruction boundary.
    const ProgramInput unreachable = make_input(true);
    EXPECT_EQ(ProgramErrorCode::UnreachableInstruction, VerifyError(unreachable))
        << "total_insns=" << total_insns;
  }
}

TEST(BytecodeProgramTest, FastAppendBudgetTracksLimitsMovesAndOwnedBytes) {
  // 1. Instruction count limit must stop fast append cleanly and report InstructionLimitExceeded.
  {
    ProgramLimits lim{};
    lim.maximum_instructions = 3U;
    auto b = ProgramBuilder::Create({}, Resources(2), lim);
    ASSERT_TRUE(b.has_value());
    b->HintEmissionCapacity(EmissionCapacityHint{.instructions = 3U, .labels = 2U});
    const auto lbl = b->CreateLabel();
    ASSERT_TRUE(lbl.has_value());
    EXPECT_TRUE(b->CanFastAppendInsn());
    ASSERT_TRUE(b->EmitJump(*lbl).has_value());
    ASSERT_TRUE(b->BindLabel(*lbl).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    EXPECT_FALSE(b->CanFastAppendInsn());
    const auto over = b->Append(HaltInstruction{});
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(ProgramErrorCode::InstructionLimitExceeded, over.error().code);
  }

  // 2. Owned-bytes limit must shrink fast_insn_remaining_ immediately when AddConstant consumes
  //    bytes mid-stream, and reject the next instruction cleanly.
  {
    ProgramLimits lim{};
    lim.maximum_owned_bytes = sizeof(SqlValue) + (2U * sizeof(Instruction)) + 16U;
    auto b = ProgramBuilder::Create({}, Resources(2), lim);
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(b->ReserveInstructionCapacity(4U).has_value());
    EXPECT_TRUE(b->CanFastAppendInsn());
    const auto c0 = b->AddConstant(SqlValue::Text("0123456789abcdef"));
    ASSERT_TRUE(c0.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    EXPECT_FALSE(b->CanFastAppendInsn());
    const auto over = b->Append(HaltInstruction{});
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(ProgramErrorCode::OwnedBytesLimitExceeded, over.error().code);
  }

  // 3. Moving a builder transfers fast_insn_remaining_ and leaves the moved-from builder inert.
  {
    auto b1 = ProgramBuilder::Create({}, Resources(1));
    ASSERT_TRUE(b1.has_value());
    b1->HintEmissionCapacity(EmissionCapacityHint{.instructions = 4U, .labels = 1U});
    EXPECT_TRUE(b1->CanFastAppendInsn());
    ProgramBuilder b2 = std::move(*b1);
    EXPECT_FALSE(b1->CanFastAppendInsn());
    EXPECT_TRUE(b2.CanFastAppendInsn());
    const auto lbl = b2.CreateLabel();
    ASSERT_TRUE(lbl.has_value());
    ASSERT_TRUE(b2.EmitJump(*lbl).has_value());
    ASSERT_TRUE(b2.BindLabel(*lbl).has_value());
    ASSERT_TRUE(b2.Append(HaltInstruction{}).has_value());
    const auto built = std::move(b2).Build({});
    ASSERT_TRUE(built.has_value());
    EXPECT_FALSE(b2.CanFastAppendInsn());
  }
}

TEST(BytecodeProgramTest, Stage4UnifiedFastVerifyHandlesMediumProgramsAndLoopHeaderShrinkFallback) {
  // 1. Medium-sized program (71 instructions, 65..256 bucket) via BuildShared with bound labels.
  {
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(4)).has_value());
    const auto c0 = b->AddConstant(SqlValue::Integer(1));
    ASSERT_TRUE(c0.has_value());
    const auto skip = b->CreateLabel();
    ASSERT_TRUE(skip.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->EmitJumpIf(Reg(0), JumpCondition::IfFalse, *skip).has_value());
    for (int i = 0; i < 66; ++i) {
      ASSERT_TRUE(b->Append(CopyInstruction{.input = Reg(0), .output = Reg(1)}).has_value());
    }
    ASSERT_TRUE(b->BindLabel(*skip).has_value());
    ASSERT_TRUE(b->Append(CopyInstruction{.input = Reg(0), .output = Reg(2)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(2), .count = 1U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    ResultColumnMetadata col{};
    col.name = "x";
    col.affinity = TypeAffinity::Integer;
    auto built = pool.BuildShared(std::move(*b), {col});
    ASSERT_TRUE(built.has_value());
    EXPECT_EQ(71U, (*built)->instructions().size());
    EXPECT_EQ(71U, (*built)->verification_metrics().reachable_instruction_count);
    pool.TryRecycle(*built);
  }

  // 2. Valid & invalid loop-header register-shrink paths routed through
  // RecycledProgramStorage::BuildShared (has_known_targets == true):
  // Entry falls through into header with {r0, r1} initialized; an alternate path jumps to header
  // with only {r0} initialized, shrinking header's register mask and forcing a revisit through
  // straight-line non-target PCs immediately after header (triggering the known_jump_targets
  // revisit fallback to canonical verification).
  const auto run_header_shrink_case = [](bool read_shrunk_r1) {
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b;
    const auto emplaced = pool.EmplaceBuilder(b, {}, Resources(3));
    EXPECT_TRUE(emplaced.has_value());
    const auto c0 = b->AddConstant(SqlValue::Integer(1));
    EXPECT_TRUE(c0.has_value());
    const auto header = b->CreateLabel();
    const auto skip_r1 = b->CreateLabel();
    const auto done = b->CreateLabel();
    EXPECT_TRUE(header && skip_r1 && done);
    EXPECT_TRUE(b->Append(LoadConstantInstruction{.constant = *c0, .output = Reg(0)}).has_value());
    EXPECT_TRUE(b->EmitJumpIf(Reg(0), JumpCondition::IfTrue, *skip_r1).has_value());
    EXPECT_TRUE(b->Append(LoadConstantInstruction{.constant = *c0, .output = Reg(1)}).has_value());
    EXPECT_TRUE(b->BindLabel(*header).has_value());
    // Straight-line non-target PC immediately after header.
    EXPECT_TRUE(b->Append(CopyInstruction{.input = Reg(0), .output = Reg(2)}).has_value());
    if (read_shrunk_r1) {
      EXPECT_TRUE(b->Append(CopyInstruction{.input = Reg(1), .output = Reg(2)}).has_value());
    } else {
      EXPECT_TRUE(b->Append(CopyInstruction{.input = Reg(2), .output = Reg(0)}).has_value());
    }
    EXPECT_TRUE(b->EmitJump(*done).has_value());
    EXPECT_TRUE(b->BindLabel(*skip_r1).has_value());
    EXPECT_TRUE(b->EmitJump(*header).has_value());
    EXPECT_TRUE(b->BindLabel(*done).has_value());
    EXPECT_TRUE(b->Append(HaltInstruction{}).has_value());
    return pool.BuildShared(std::move(*b), {});
  };

  auto valid_shrink = run_header_shrink_case(false);
  ASSERT_TRUE(valid_shrink.has_value());
  EXPECT_EQ(8U, (*valid_shrink)->instructions().size());
  EXPECT_EQ(8U, (*valid_shrink)->verification_metrics().reachable_instruction_count);

  // Verify exact parity against BytecodeProgram::Create (has_known_targets == false).
  {
    ProgramInput canonical_in;
    canonical_in.register_count = 3U;
    canonical_in.constants.push_back(SqlValue::Integer(1));
    canonical_in.instructions.assign((*valid_shrink)->instructions().begin(),
                                     (*valid_shrink)->instructions().end());
    auto canonical = BytecodeProgram::Create(std::move(canonical_in));
    ASSERT_TRUE(canonical.has_value());
    EXPECT_EQ(canonical->verification_metrics().processed_edge_words,
              (*valid_shrink)->verification_metrics().processed_edge_words);
    EXPECT_EQ(canonical->verification_metrics().reachable_instruction_count,
              (*valid_shrink)->verification_metrics().reachable_instruction_count);
  }

  auto invalid_shrink = run_header_shrink_case(true);
  ASSERT_FALSE(invalid_shrink.has_value());
  EXPECT_EQ(ProgramErrorCode::UninitializedRegister, invalid_shrink.error().code);
}

TEST(BytecodeProgramTest, Stage4SimpleReadFrontDoorPreservesParityAcrossDescriptorsAndErrors) {
  RecycledProgramStorage pool;
  // Valid SELECT exercising cursors (with extra db), sorter, top_n, record_comparison, aggregate,
  // and text constant max_constant_bytes tracking through the fused front-door.
  {
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(3)).has_value());
    b->HintEmissionCapacity(EmissionCapacityHint{
        .instructions = 32U,
        .labels = 8U,
        .constants = 4U,
        .symbols = 4U,
        .cursors = 2U,
        .write_cursors = 0U,
        .aggregates = 1U,
    });
    const auto binary = b->AddSymbol("BINARY");
    const auto sum_fn = b->AddSymbol("sum");
    const auto text_c = b->AddConstant(SqlValue::Text("hello_stage4"));
    const auto int_c = b->AddConstant(SqlValue::Integer(5));
    ASSERT_TRUE(binary && sum_fn && text_c && int_c);

    ReadCursorDescriptor cur = RowIdCursorDescriptor();
    cur.database_index = 1U;
    ASSERT_TRUE(b->AddCursor(std::move(cur)).has_value());
    ASSERT_TRUE(b->AddSorter(OrderingDescriptor()).has_value());
    ASSERT_TRUE(b->AddTopN(OrderingDescriptor()).has_value());
    ASSERT_TRUE(b
                    ->AddRecordComparison(RecordComparisonDescriptor{
                        .field_count = 2U,
                        .key_columns =
                            {
                                RecordComparisonColumnMetadata{
                                    .field_index = 0U,
                                    .ordering =
                                        OrderingColumnMetadata{
                                            .collation = *binary,
                                            .order = BytecodeSortOrder::Ascending,
                                            .null_placement = BytecodeNullPlacement::First,
                                        },
                                },
                            },
                    })
                    .has_value());
    ASSERT_TRUE(b->AddAggregate(AggregateDescriptor{.function = *sum_fn, .collation = *binary})
                    .has_value());
    ASSERT_TRUE(
        b->Append(LoadConstantInstruction{.constant = *text_c, .output = Reg(0)}).has_value());
    ASSERT_TRUE(
        b->Append(LoadConstantInstruction{.constant = *int_c, .output = Reg(1)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(0), .count = 2U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());

    ResultColumnMetadata c1{};
    c1.name = "msg";
    c1.declared_type = "TEXT";
    c1.affinity = TypeAffinity::Text;
    ResultColumnMetadata c2{};
    c2.name = "val";
    c2.affinity = TypeAffinity::Integer;
    auto shared = pool.BuildShared(std::move(*b), {c1, c2});
    ASSERT_TRUE(shared.has_value());
    EXPECT_TRUE((*shared)->uses_extra_databases());
    EXPECT_EQ(12U, (*shared)->execution_summary().max_constant_bytes);
    EXPECT_TRUE((*shared)->execution_summary().has_max_constant_bytes);
    pool.TryRecycle(*shared);
  }

  // Steady-state HintEmissionCapacity early-out on recycled pool + invalid result column fallback.
  {
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(1)).has_value());
    b->HintEmissionCapacity(
        EmissionCapacityHint{.instructions = 8U, .labels = 4U, .constants = 1U});
    const auto c = b->AddConstant(SqlValue::Integer(7));
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());

    ResultColumnMetadata bad_col{};
    bad_col.name = std::string("\xFF\xFE", 2U);
    bad_col.affinity = TypeAffinity::Integer;
    auto rejected = pool.BuildShared(std::move(*b), {bad_col});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidText, rejected.error().code);
  }
}

TEST(ProgramTest, TrustedInternalReleaseSummaryAndFallbackParity) {
  const auto compare_modes = [](auto&& emit_fn, std::vector<ResultColumnMetadata> cols,
                                ProgramResourceCounts resources, ProgramLimits limits = {},
                                bool expect_trusted_skip = true) {
    RecycledProgramStorage full_pool;
    RecycledProgramStorage trusted_pool;
    std::optional<ProgramBuilder> b_full;
    std::optional<ProgramBuilder> b_trusted;
    ASSERT_TRUE(full_pool.EmplaceBuilder(b_full, {}, resources, limits).has_value());
    ASSERT_TRUE(trusted_pool.EmplaceBuilder(b_trusted, {}, resources, limits).has_value());
    emit_fn(*b_full);
    emit_fn(*b_trusted);

    // Exercise ProgramBuilder move-construction and non-empty move-assignment (1->0 summary bit
    // overwrite) preserving tracked summary state.
    ProgramBuilder moved_trusted = std::move(*b_trusted);
    auto dirty_trusted = ProgramBuilder::Create({}, Resources(2), limits);
    ASSERT_TRUE(dirty_trusted.has_value());
    const auto dirty_cur = dirty_trusted->AddCursor(RowIdCursorDescriptor());
    const auto dirty_sym = dirty_trusted->AddSymbol("BINARY");
    const auto dirty_fn = dirty_trusted->AddSymbol("abs");
    const auto dirty_lbl = dirty_trusted->CreateLabel();
    ASSERT_TRUE(dirty_cur && dirty_sym && dirty_fn && dirty_lbl);
    ASSERT_TRUE(dirty_trusted->EmitRewind(*dirty_cur, *dirty_lbl).has_value());
    ASSERT_TRUE(dirty_trusted
                    ->Append(CompareInstruction{.comparison = SqlComparison::Equal,
                                                .affinity = TypeAffinity::Numeric,
                                                .collation = *dirty_sym,
                                                .left = Reg(0),
                                                .right = Reg(0),
                                                .output = Reg(1)})
                    .has_value());
    ASSERT_TRUE(dirty_trusted
                    ->Append(CallScalarInstruction{.function = *dirty_fn,
                                                   .collation = *dirty_sym,
                                                   .first_argument = Reg(0),
                                                   .argument_count = 1U,
                                                   .output = Reg(1)})
                    .has_value());
    ProgramBuilder reassigned_trusted = std::move(*dirty_trusted);
    reassigned_trusted = std::move(moved_trusted);

    auto full_prog = full_pool.BuildShared(std::move(*b_full), cols, ProgramVerificationMode::Full);
    auto trusted_prog = trusted_pool.BuildShared(std::move(reassigned_trusted), std::move(cols),
                                                 ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_TRUE(full_prog.has_value());
    ASSERT_TRUE(trusted_prog.has_value());

    EXPECT_EQ((*full_prog)->execution_summary(), (*trusted_prog)->execution_summary());
    EXPECT_EQ((*full_prog)->requires_database_snapshot(),
              (*trusted_prog)->requires_database_snapshot());
    EXPECT_EQ((*full_prog)->uses_extra_databases(), (*trusted_prog)->uses_extra_databases());
    EXPECT_EQ((*full_prog)->verification_metrics().owned_bytes,
              (*trusted_prog)->verification_metrics().owned_bytes);
    EXPECT_EQ((*full_prog)->verification_metrics().reachable_instruction_count,
              (*trusted_prog)->verification_metrics().reachable_instruction_count);
    EXPECT_EQ((*full_prog)->verification_metrics().maximum_subroutine_depth,
              (*trusted_prog)->verification_metrics().maximum_subroutine_depth);
    if constexpr (TrustedInternalReleaseBypassCompiledIn()) {
      if (expect_trusted_skip) {
        EXPECT_EQ(0U, (*trusted_prog)->verification_metrics().analysis_words);
        EXPECT_EQ(0U, (*trusted_prog)->verification_metrics().processed_edge_words);
      } else {
        EXPECT_GT((*trusted_prog)->verification_metrics().analysis_words, 0U);
      }
    } else {
      (void)expect_trusted_skip;
      EXPECT_GT((*trusted_prog)->verification_metrics().analysis_words, 0U);
    }
  };

  const auto make_col = [](std::string name, TypeAffinity aff) {
    ResultColumnMetadata col{};
    col.name = std::move(name);
    col.affinity = aff;
    return col;
  };

  // Case 1: Single-row PK lookup (SeekRowId Equal) + Compare + Text constant -> peek eligible.
  compare_modes(
      [](ProgramBuilder& b) {
        const auto cur = b.AddCursor(RowIdCursorDescriptor());
        ASSERT_TRUE(cur.has_value());
        const auto bin = b.AddSymbol("BINARY");
        ASSERT_TRUE(bin.has_value());
        const auto key = b.AddConstant(SqlValue::Integer(42));
        const auto txt = b.AddConstant(SqlValue::Text("abcdefghijk"));
        ASSERT_TRUE(key.has_value());
        ASSERT_TRUE(txt.has_value());
        const auto done = b.CreateLabel();
        ASSERT_TRUE(done.has_value());
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *key, .output = Reg(0)}).has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *txt, .output = Reg(1)}).has_value());
        ASSERT_TRUE(b.EmitSeekRowId(*cur, Reg(0), *done, RowIdSeekMode::Equal).has_value());
        ASSERT_TRUE(
            b.Append(ReadFieldInstruction{.cursor = *cur, .field = Field(0), .output = Reg(2)})
                .has_value());
        ASSERT_TRUE(b.Append(CompareInstruction{.comparison = SqlComparison::Equal,
                                                .affinity = TypeAffinity::Blob,
                                                .collation = *bin,
                                                .left = Reg(2),
                                                .right = Reg(1),
                                                .output = Reg(3)})
                        .has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(2), .count = 1U}).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
        ASSERT_TRUE(b.BindLabel(*done).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("c0", TypeAffinity::Text)}, Resources(4));

  // Case 2: Rewind/Next scan + CallScalar + attached DB cursor -> peek disqualified, scalar & extra
  // DB set.
  compare_modes(
      [](ProgramBuilder& b) {
        ReadCursorDescriptor desc = RowIdCursorDescriptor();
        desc.database_index = 2U;
        const auto cur = b.AddCursor(std::move(desc));
        ASSERT_TRUE(cur.has_value());
        const auto bin = b.AddSymbol("BINARY");
        const auto fn = b.AddSymbol("abs");
        ASSERT_TRUE(bin.has_value());
        ASSERT_TRUE(fn.has_value());
        const auto loop = b.CreateLabel();
        const auto done = b.CreateLabel();
        ASSERT_TRUE(loop.has_value());
        ASSERT_TRUE(done.has_value());
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.EmitRewind(*cur, *done).has_value());
        ASSERT_TRUE(b.BindLabel(*loop).has_value());
        ASSERT_TRUE(
            b.Append(ReadFieldInstruction{.cursor = *cur, .field = Field(0), .output = Reg(0)})
                .has_value());
        ASSERT_TRUE(b.Append(CallScalarInstruction{.function = *fn,
                                                   .collation = *bin,
                                                   .first_argument = Reg(0),
                                                   .argument_count = 1U,
                                                   .output = Reg(1)})
                        .has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(1), .count = 1U}).has_value());
        ASSERT_TRUE(b.EmitNext(*cur, *loop).has_value());
        ASSERT_TRUE(b.BindLabel(*done).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("v", TypeAffinity::Integer)}, Resources(2));

  // Case 3: SeekRowId Greater (non-Equal) disqualifies peek_single_row_cursor_mask.
  compare_modes(
      [](ProgramBuilder& b) {
        const auto cur = b.AddCursor(RowIdCursorDescriptor());
        ASSERT_TRUE(cur.has_value());
        const auto key = b.AddConstant(SqlValue::Integer(10));
        ASSERT_TRUE(key.has_value());
        const auto done = b.CreateLabel();
        ASSERT_TRUE(done.has_value());
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *key, .output = Reg(0)}).has_value());
        ASSERT_TRUE(b.EmitSeekRowId(*cur, Reg(0), *done, RowIdSeekMode::Greater).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
        ASSERT_TRUE(b.BindLabel(*done).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {}, Resources(1));

  // Case 4: Compare collation symbol index >= 64 sets compare_collation_overflow.
  compare_modes(
      [](ProgramBuilder& b) {
        for (int i = 0; i < 65; ++i) {
          ASSERT_TRUE(b.AddSymbol("S" + std::to_string(i)).has_value());
        }
        const auto c = b.AddConstant(SqlValue::Integer(1));
        ASSERT_TRUE(c.has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
        ASSERT_TRUE(b.Append(CompareInstruction{.comparison = SqlComparison::Equal,
                                                .affinity = TypeAffinity::Numeric,
                                                .collation = SymbolId{64},
                                                .left = Reg(0),
                                                .right = Reg(0),
                                                .output = Reg(1)})
                        .has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {}, Resources(2));

  // Case 5: Tight custom limits fall back to canonical full verification even under
  // TrustedInternalRelease.
  ProgramLimits tight{};
  tight.maximum_owned_bytes = 32'768U;
  compare_modes(
      [](ProgramBuilder& b) {
        const auto c = b.AddConstant(SqlValue::Integer(5));
        ASSERT_TRUE(c.has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("x", TypeAffinity::Integer)}, Resources(1), tight,
      /*expect_trusted_skip=*/false);

  // Case 6: Last / Previous + CallColumnScalar + CurrentTime parity.
  compare_modes(
      [](ProgramBuilder& b) {
        const auto cur = b.AddCursor(RowIdCursorDescriptor());
        const auto fn = b.AddSymbol("abs");
        ASSERT_TRUE(cur && fn);
        const auto loop = b.CreateLabel();
        const auto done = b.CreateLabel();
        ASSERT_TRUE(loop && done);
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(
            b.Append(CurrentTimeInstruction{.kind = CurrentTimeKind::Timestamp, .output = Reg(2)})
                .has_value());
        ASSERT_TRUE(b.EmitLast(*cur, *done).has_value());
        ASSERT_TRUE(b.BindLabel(*loop).has_value());
        ASSERT_TRUE(b.Append(CallColumnScalarInstruction{.function = *fn,
                                                         .cursor = *cur,
                                                         .field = Field(0),
                                                         .argument = Reg(0),
                                                         .output = Reg(1)})
                        .has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(1), .count = 2U}).has_value());
        ASSERT_TRUE(b.EmitPrevious(*cur, *loop).has_value());
        ASSERT_TRUE(b.BindLabel(*done).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("v", TypeAffinity::Integer), make_col("ts", TypeAffinity::Text)}, Resources(3));

  // Case 7: SeekTableRowId on RowIdTable (without_rowid_pk_count == 0 preserves peek).
  compare_modes(
      [](ProgramBuilder& b) {
        const auto cur = b.AddCursor(RowIdCursorDescriptor());
        const auto key = b.AddConstant(SqlValue::Integer(1));
        ASSERT_TRUE(cur && key);
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *key, .output = Reg(0)}).has_value());
        ASSERT_TRUE(b.Append(SeekTableRowIdInstruction{
                                 .cursor = *cur, .key = Reg(0), .without_rowid_pk_count = 0U})
                        .has_value());
        ASSERT_TRUE(
            b.Append(ReadFieldInstruction{.cursor = *cur, .field = Field(0), .output = Reg(1)})
                .has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(1), .count = 1U}).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("v", TypeAffinity::Integer)}, Resources(2));

  // Case 7b: SeekTableRowId on WITHOUT ROWID index cursor (without_rowid_pk_count == 1).
  compare_modes(
      [](ProgramBuilder& b) {
        const auto bin = b.AddSymbol("BINARY");
        ASSERT_TRUE(bin.has_value());
        ReadCursorDescriptor idx{
            .root_page = RootPageNumber{4U},
            .storage = CursorStorageKind::Index,
            .record_field_count = 1U,
            .fields = {CursorFieldSource{.kind = CursorFieldSourceKind::RecordField,
                                         .record_field = 0U}},
            .index_columns = {IndexColumnMetadata{
                .collation = *bin,
                .order = BytecodeSortOrder::Ascending,
            }},
            .index_key_field_count = 1U,
        };
        const auto cur = b.AddCursor(std::move(idx));
        const auto key = b.AddConstant(SqlValue::Integer(1));
        ASSERT_TRUE(cur && key);
        ASSERT_TRUE(b.Append(OpenReadCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(
            b.Append(LoadConstantInstruction{.constant = *key, .output = Reg(0)}).has_value());
        ASSERT_TRUE(b.Append(SeekTableRowIdInstruction{
                                 .cursor = *cur, .key = Reg(0), .without_rowid_pk_count = 1U})
                        .has_value());
        ASSERT_TRUE(
            b.Append(ReadFieldInstruction{.cursor = *cur, .field = Field(0), .output = Reg(1)})
                .has_value());
        ASSERT_TRUE(b.Append(ResultRowInstruction{.first = Reg(1), .count = 1U}).has_value());
        ASSERT_TRUE(b.Append(CloseCursorInstruction{.cursor = *cur}).has_value());
        ASSERT_TRUE(b.Append(HaltInstruction{}).has_value());
      },
      {make_col("k", TypeAffinity::Integer)}, Resources(2));

  // Case 8: Invalid UTF-8 result column name is rejected identically under TrustedInternalRelease.
  {
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(1)).has_value());
    const auto c = b->AddConstant(SqlValue::Integer(1));
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    auto rejected = pool.BuildShared(std::move(*b),
                                     {make_col(std::string("\xFF\xFE", 2U), TypeAffinity::Integer)},
                                     ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::InvalidText, rejected.error().code);
  }

  // Case 9: Tight analysis limits are never bypassed under TrustedInternalRelease.
  {
    ProgramLimits tight_analysis{};
    tight_analysis.maximum_analysis_words = 1U;
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(1), tight_analysis).has_value());
    const auto c = b->AddConstant(SqlValue::Integer(1));
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    auto rejected = pool.BuildShared(std::move(*b), {make_col("x", TypeAffinity::Integer)},
                                     ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::AnalysisLimitExceeded, rejected.error().code);
  }
  {
    ProgramLimits tight_edges{};
    tight_edges.maximum_analysis_edge_words = 1U;
    RecycledProgramStorage pool;
    std::optional<ProgramBuilder> b;
    ASSERT_TRUE(pool.EmplaceBuilder(b, {}, Resources(1), tight_edges).has_value());
    const auto c = b->AddConstant(SqlValue::Integer(1));
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(b->Append(LoadConstantInstruction{.constant = *c, .output = Reg(0)}).has_value());
    ASSERT_TRUE(b->Append(ResultRowInstruction{.first = Reg(0), .count = 1U}).has_value());
    ASSERT_TRUE(b->Append(HaltInstruction{}).has_value());
    auto rejected = pool.BuildShared(std::move(*b), {make_col("x", TypeAffinity::Integer)},
                                     ProgramVerificationMode::TrustedInternalRelease);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(ProgramErrorCode::AnalysisWorkLimitExceeded, rejected.error().code);
  }
}

}  // namespace
}  // namespace modern_sqlite
