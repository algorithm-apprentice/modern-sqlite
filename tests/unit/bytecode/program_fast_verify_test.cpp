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

TEST(BytecodeProgramTest, RecycledBuilderVerificationPreservesParityAcrossDescriptorsAndErrors) {
  RecycledProgramStorage pool;
  // Valid SELECT exercising cursors (with extra db), sorter, top_n, record_comparison, aggregate,
  // and text constant max_constant_bytes tracking through canonical builder verification.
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
