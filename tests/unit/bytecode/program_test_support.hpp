#ifndef MODERN_SQLITE_TESTS_UNIT_BYTECODE_PROGRAM_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_BYTECODE_PROGRAM_TEST_SUPPORT_HPP

#include <cstdint>
#include <span>
#include <string>
#include <type_traits>

#include "modern_sqlite/bytecode/program.hpp"
#include "tests/support/invocation_once_program.hpp"

namespace modern_sqlite::bytecode_test_support {

using test_support::InvocationOnceCallableProgramInput;

static_assert(!std::is_constructible_v<RecordComparisonDescriptor, OrderingRecordDescriptor>);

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

[[nodiscard]] ResultColumnMetadata IntegerResultColumn(std::string name = "value");
[[nodiscard]] ProgramInput ScalarProgramInput();
[[nodiscard]] ProgramInput StagedRecordProgramInput();
[[nodiscard]] ProgramInput ValueCoroutineProgramInput();
[[nodiscard]] ReadCursorDescriptor RowIdCursorDescriptor();
[[nodiscard]] ProgramInput ReadCoroutineProgramInput();
[[nodiscard]] ProgramInput BorrowingReadCoroutineProgramInput();
[[nodiscard]] ProgramInput NestedRegisterInputProgramInput();
[[nodiscard]] ProgramInput SiblingPrivateInputProgramInput();
[[nodiscard]] ProgramInput PrivateCacheCoroutineProgramInput();
[[nodiscard]] ProgramInput OutOfLineEntryConstants(ProgramInput input);
[[nodiscard]] ProgramInput OutOfLineEntryLoopProgramInput();
[[nodiscard]] ProgramInput MainOnlyInvocationCallableProgramInput();
[[nodiscard]] ProgramInput NestedEndCoroutineProgramInput(std::uint32_t count, bool cancel);
[[nodiscard]] ReadCursorDescriptor IndexCursorDescriptor();
[[nodiscard]] ProgramInput SharedValueSubroutineInput();
[[nodiscard]] ProgramInput PrivateReadSubroutineInput();
[[nodiscard]] WriteCursorDescriptor IndexWriteCursorDescriptor();
[[nodiscard]] OrderingRecordDescriptor OrderingDescriptor();
[[nodiscard]] ProgramInput IndexRefillProgramInput();
[[nodiscard]] ProgramInput PrivateCapabilitySubroutineInput(
    std::span<const Instruction> body, std::span<const Instruction> caller_body = {});
[[nodiscard]] OrderingRecordDescriptor FullOrderingDescriptor();
[[nodiscard]] RecordComparisonDescriptor RecordComparisonFixtureDescriptor();
[[nodiscard]] ProgramErrorCode VerifyError(const ProgramInput& input, ProgramLimits limits = {});
[[nodiscard]] OrderingRecordDescriptor ReusableMembershipDescriptor(bool track_nulls = true);
[[nodiscard]] ProgramInput ReusableMembershipCallInput();
[[nodiscard]] ProgramInput MembershipProbeInput();
[[nodiscard]] OrderingRecordDescriptor LookupRelationDescriptor();
[[nodiscard]] ReadCursorDescriptor LookupCursorDescriptor();
[[nodiscard]] ProgramInput LookupRelationInput();

}  // namespace modern_sqlite::bytecode_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_BYTECODE_PROGRAM_TEST_SUPPORT_HPP
