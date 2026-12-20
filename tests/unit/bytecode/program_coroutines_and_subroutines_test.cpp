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

#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "tests/unit/bytecode/program_test_support.hpp"

namespace modern_sqlite {
namespace {

using namespace bytecode_test_support;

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

TEST(BytecodeProgramTest, KeepsCoroutineStorageAdmissionBehindItsReadCapabilityGate) {
  auto input = ValueCoroutineProgramInput();
  input.cursors.push_back(RowIdCursorDescriptor());
  input.instructions[5] = OpenReadCursorInstruction{.cursor = Cursor(0)};
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::InvalidSubroutineControl, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesReadCoroutineWithOwnedCursorAcrossYield) {
  const auto input = ReadCoroutineProgramInput();
  EXPECT_TRUE(VerifyProgram(input).has_value());
  const auto program = BytecodeProgram::Create(input);
  ASSERT_TRUE(program.has_value());
  EXPECT_EQ(CoroutineId{0}, program->coroutine_owner(Cursor(0)));
  EXPECT_FALSE(program->coroutine_parent(CoroutineId{0}).has_value());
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

TEST(BytecodeProgramTest, RejectsSiblingPrivateInputsEvenWhenConstructedAtEntry) {
  const auto input = SiblingPrivateInputProgramInput();
  const auto rejected = VerifyProgram(input);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(ProgramErrorCode::CoroutineRegisterConflict, rejected.error().code);
}

TEST(BytecodeProgramTest, VerifiesInvocationOwnedOnceCallableAcrossCoroutineCallers) {
  const auto verified = VerifyProgram(InvocationOnceCallableProgramInput());
  ASSERT_TRUE(verified.has_value())
      << "verification error code=" << static_cast<int>(verified.error().code)
      << " detail=" << verified.error().detail;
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

}  // namespace
}  // namespace modern_sqlite
