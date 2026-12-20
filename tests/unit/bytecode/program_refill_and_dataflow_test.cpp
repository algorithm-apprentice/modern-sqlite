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

}  // namespace
}  // namespace modern_sqlite
