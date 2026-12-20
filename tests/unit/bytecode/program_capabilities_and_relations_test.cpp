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

}  // namespace
}  // namespace modern_sqlite
