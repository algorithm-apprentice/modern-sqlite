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

}  // namespace
}  // namespace modern_sqlite
