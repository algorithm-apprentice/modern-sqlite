#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_

#include <cassert>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"

namespace modern_sqlite::lowering_internal {

inline constexpr std::string_view kEmitJumpFailureDetail = "unable to emit a bytecode jump";
inline constexpr std::string_view kEmitConditionalJumpFailureDetail =
    "unable to emit a conditional bytecode jump";

enum class AggregateExpressionSource : std::uint8_t {
  AccessRow,
  SortedRow,
  Representative,
};

struct RowIdRangeEndRegisters {
  RegisterId rowid{0};
  RegisterId comparison{0};
};

struct LoweringErrorSlot {
  std::optional<PlanLoweringError> error{};
};

struct LoweringFailure {};

static_assert(std::is_trivially_copyable_v<LoweringFailure>);
static_assert(std::is_trivially_destructible_v<LoweringFailure>);
static_assert(sizeof(LoweringFailure) == 1U);

template <typename T>
using LoweringResult = std::expected<T, LoweringFailure>;

template <typename Optional>
[[nodiscard]] decltype(auto) AssumeValue(Optional& value) noexcept {
  assert(value.has_value());
  return *value;  // NOLINT(bugprone-unchecked-optional-access)
}

template <typename Optional>
[[nodiscard]] decltype(auto) AssumeValue(const Optional& value) noexcept {
  assert(value.has_value());
  return *value;  // NOLINT(bugprone-unchecked-optional-access)
}

[[nodiscard]] LoweringFailure RecordFailure(LoweringErrorSlot& slot, PlanLoweringError error);
[[nodiscard]] LoweringFailure RecordInternalFailure(LoweringErrorSlot& slot,
                                                    std::string_view detail);
[[nodiscard]] LoweringFailure RecordUnsupportedFailure(LoweringErrorSlot& slot,
                                                       std::string_view detail);
[[nodiscard]] LoweringFailure RecordProgramFailure(LoweringErrorSlot& slot, ProgramError error,
                                                   std::string_view detail);
[[nodiscard]] LoweringFailure RecordBoundValueFailure(LoweringErrorSlot& slot,
                                                      PlanLoweringErrorCode code, BindError error);
[[nodiscard]] PlanLoweringError TakeRecordedFailure(LoweringErrorSlot& slot) noexcept;

[[nodiscard]] inline StrictColumnType ParseStrictColumnType(std::string_view type_name) noexcept {
  if (CatalogNamesEqual(type_name, "INT") || CatalogNamesEqual(type_name, "INTEGER")) {
    return StrictColumnType::Int;
  }
  if (CatalogNamesEqual(type_name, "REAL")) {
    return StrictColumnType::Real;
  }
  if (CatalogNamesEqual(type_name, "TEXT")) {
    return StrictColumnType::Text;
  }
  if (CatalogNamesEqual(type_name, "BLOB")) {
    return StrictColumnType::Blob;
  }
  return StrictColumnType::Any;
}

enum class IndexKeyPhase : std::uint8_t {
  start,
  end,
};

struct IndexTraversalBound {
  const PhysicalRangeBound* expression = nullptr;
  bool implicit_null = false;

  [[nodiscard]] bool has_range_term() const noexcept {
    return expression != nullptr || implicit_null;
  }

  [[nodiscard]] bool inclusive() const noexcept {
    return expression != nullptr ? expression->inclusive : !implicit_null;
  }
};

struct IndexTraversal {
  IndexTraversalBound start;
  IndexTraversalBound end;
  bool has_start_key = false;
  bool has_end_key = false;
  bool nulls_first = false;
};

struct RowIdTraversal {
  const PhysicalRangeBound* start = nullptr;
  const PhysicalRangeBound* end = nullptr;
  RowIdSeekMode start_mode = RowIdSeekMode::Equal;
  SqlComparison end_comparison = SqlComparison::Equal;
  bool reverse = false;
};

[[nodiscard]] LoweringResult<RowIdTraversal> ResolveRowIdTraversal(
    LoweringErrorSlot& error_slot, const PhysicalRowIdRangeNode& range);
[[nodiscard]] LoweringResult<void> EmitRowIdTraversalEndCheck(
    ProgramBuilder& builder, LoweringErrorSlot& error_slot, const RowIdTraversal& traversal,
    CursorId cursor, RegisterId end_key, RegisterId rowid, RegisterId comparison, SymbolId binary,
    Label end);
[[nodiscard]] LoweringResult<IndexTraversal> ResolveIndexTraversal(
    LoweringErrorSlot& error_slot, const PhysicalIndexScanNode& index,
    const CatalogSnapshot& catalog);
[[nodiscard]] inline std::expected<IndexTraversal, PlanLoweringError> ResolveIndexTraversal(
    const PhysicalIndexScanNode& index, const CatalogSnapshot& catalog) {
  LoweringErrorSlot slot{};
  auto resolved = ResolveIndexTraversal(slot, index, catalog);
  if (!resolved.has_value()) {
    return std::unexpected(TakeRecordedFailure(slot));
  }
  return *resolved;
}
struct IndexTableLookupCursors {
  CursorId index;
  CursorId table;
};

[[nodiscard]] LoweringResult<void> EmitIndexTableLookup(ProgramBuilder& builder,
                                                        LoweringErrorSlot& error_slot,
                                                        IndexTableLookupCursors cursors,
                                                        RegisterId rowid, bool open_table = false,
                                                        std::uint32_t without_rowid_pk_count = 0U);

class LoweringErrorContext {
 protected:
  explicit LoweringErrorContext(LoweringErrorSlot& error_slot) noexcept : error_slot_(error_slot) {}
  ~LoweringErrorContext() = default;

  [[nodiscard]] LoweringErrorSlot& error_slot() const noexcept { return error_slot_; }

  [[nodiscard]] LoweringFailure RecordFailure(PlanLoweringError error) const {
    return lowering_internal::RecordFailure(error_slot_, std::move(error));
  }
  [[nodiscard]] LoweringFailure InternalFailure(std::string_view detail) const {
    return lowering_internal::RecordInternalFailure(error_slot_, detail);
  }
  [[nodiscard]] LoweringFailure UnsupportedFailure(std::string_view detail) const {
    return lowering_internal::RecordUnsupportedFailure(error_slot_, detail);
  }
  [[nodiscard]] LoweringFailure ProgramFailure(ProgramError error, std::string_view detail) const {
    return lowering_internal::RecordProgramFailure(error_slot_, error, detail);
  }
  [[nodiscard]] LoweringFailure BoundValueFailure(PlanLoweringErrorCode code,
                                                  BindError error) const {
    return lowering_internal::RecordBoundValueFailure(error_slot_, code, std::move(error));
  }
  [[nodiscard]] PlanLoweringError TakeFailure() const noexcept {
    return lowering_internal::TakeRecordedFailure(error_slot_);
  }

  template <typename T>
  [[nodiscard]] LoweringResult<T> ConvertProgramResult(ProgramResult<T> result,
                                                       std::string_view detail) const {
    if (!result.has_value()) [[unlikely]] {
      return std::unexpected(
          lowering_internal::RecordProgramFailure(error_slot_, result.error(), detail));
    }
    if constexpr (std::is_void_v<T>) {
      return {};
    } else {
      return std::move(*result);
    }
  }

  template <typename T>
  [[nodiscard]] LoweringResult<void> ConvertProgramStatus(ProgramResult<T> result,
                                                          std::string_view detail) const {
    if (!result.has_value()) [[unlikely]] {
      return std::unexpected(
          lowering_internal::RecordProgramFailure(error_slot_, result.error(), detail));
    }
    return {};
  }

  [[nodiscard]] LoweringResult<RowIdTraversal> ResolveRowIdTraversal(
      const PhysicalRowIdRangeNode& range) const {
    return lowering_internal::ResolveRowIdTraversal(error_slot_, range);
  }
  [[nodiscard]] LoweringResult<IndexTraversal> ResolveIndexTraversal(
      const PhysicalIndexScanNode& index, const CatalogSnapshot& catalog) const {
    return lowering_internal::ResolveIndexTraversal(error_slot_, index, catalog);
  }
  [[nodiscard]] LoweringResult<void> EmitRowIdTraversalEndCheck(
      ProgramBuilder& builder, const RowIdTraversal& traversal, CursorId cursor, RegisterId end_key,
      RegisterId rowid, RegisterId comparison, SymbolId binary, Label end) const {
    return lowering_internal::EmitRowIdTraversalEndCheck(builder, error_slot_, traversal, cursor,
                                                         end_key, rowid, comparison, binary, end);
  }
  [[nodiscard]] LoweringResult<void> EmitIndexTableLookup(
      ProgramBuilder& builder, CursorId index_cursor, CursorId table_cursor, RegisterId rowid,
      bool open_table = false, std::uint32_t without_rowid_pk_count = 0U) const {
    return lowering_internal::EmitIndexTableLookup(
        builder, error_slot_, IndexTableLookupCursors{.index = index_cursor, .table = table_cursor},
        rowid, open_table, without_rowid_pk_count);
  }

 private:
  LoweringErrorSlot& error_slot_;
};

class ProgramBuilderEmitter : protected LoweringErrorContext {
 protected:
  ProgramBuilderEmitter(ProgramBuilder& builder, LoweringErrorSlot& error_slot) noexcept
      : LoweringErrorContext(error_slot), builder_(builder) {}
  ~ProgramBuilderEmitter() = default;

  [[nodiscard]] LoweringResult<void> Append(Instruction instruction) {
    return ConvertProgramStatus(builder_.Append(instruction),
                                "unable to append a bytecode instruction");
  }

  template <typename Op>
    requires(!std::is_same_v<std::decay_t<Op>, Instruction> &&
             requires(ProgramBuilder& b, Op&& o) { b.TryAppendSimpleFast(std::forward<Op>(o)); })
  [[nodiscard]] LoweringResult<void> Append(Op&& op) {
    if (builder_.TryAppendSimpleFast(std::forward<Op>(op))) [[likely]] {
      return {};
    }
    return Append(Instruction{std::forward<Op>(op)});
  }

  [[nodiscard]] LoweringResult<Label> CreateLabel() {
    if (auto fast = builder_.TryCreateLabelFast(); fast.has_value()) [[likely]] {
      return *fast;
    }
    return ConvertProgramResult(builder_.CreateLabel(), "unable to create a bytecode label");
  }

  [[nodiscard]] LoweringResult<void> BindLabel(Label label) {
    if (builder_.TryBindLabelFast(label)) [[likely]] {
      return {};
    }
    return ConvertProgramResult(builder_.BindLabel(label), "unable to bind a bytecode label");
  }

  [[nodiscard]] LoweringResult<void> EmitJump(Label target) {
    if (builder_.TryAppendPatchedFast(JumpInstruction{.target = InstructionAddress{0}}, target))
        [[likely]] {
      return {};
    }
    return ConvertProgramStatus(builder_.EmitJump(target), kEmitJumpFailureDetail);
  }

  [[nodiscard]] LoweringResult<void> EmitJumpIf(RegisterId input, JumpCondition condition,
                                                Label target) {
    if (builder_.TryAppendPatchedFast(
            JumpIfInstruction{
                .condition = condition, .input = input, .target = InstructionAddress{0}},
            target)) [[likely]] {
      return {};
    }
    return ConvertProgramStatus(builder_.EmitJumpIf(input, condition, target),
                                kEmitConditionalJumpFailureDetail);
  }

 private:
  ProgramBuilder& builder_;
};

[[nodiscard]] inline IndexSeekMode ResolveIndexSeekMode(PhysicalScanDirection direction,
                                                        bool inclusive) noexcept {
  return direction == PhysicalScanDirection::Reverse
             ? (inclusive ? IndexSeekMode::LessOrEqual : IndexSeekMode::Less)
             : (inclusive ? IndexSeekMode::GreaterOrEqual : IndexSeekMode::Greater);
}

[[nodiscard]] inline IndexRangeEndMode ResolveIndexRangeEndMode(PhysicalScanDirection direction,
                                                                bool inclusive) noexcept {
  return direction == PhysicalScanDirection::Reverse
             ? (inclusive ? IndexRangeEndMode::ReverseInclusive
                          : IndexRangeEndMode::ReverseExclusive)
             : (inclusive ? IndexRangeEndMode::Inclusive : IndexRangeEndMode::Exclusive);
}

[[nodiscard]] inline bool IsUniqueExactIndexLookup(const CatalogSnapshot& catalog,
                                                   const PhysicalIndexScanNode& index) noexcept {
  if (index.range.has_value() || index.two_pass_null_order || index.like_blob_fallback) {
    return false;
  }
  const CatalogIndex& cat_index = catalog.index(index.index);
  if (!cat_index.unique || cat_index.key_term_count == 0U ||
      index.equalities.size() != cat_index.key_term_count) {
    return false;
  }
  for (const PhysicalIndexEquality& eq : index.equalities) {
    if (eq.in_source.has_value()) {
      return false;
    }
    if (!eq.reject_null && !cat_index.unique_not_null) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline ProgramResult<InstructionAddress> EmitIndexTraversalSeek(
    ProgramBuilder& builder, const PhysicalIndexScanNode& index, const IndexTraversal& traversal,
    CursorId cursor, RegisterId first, std::uint32_t count, Label missing) {
  return builder.EmitSeekIndex(cursor, first, count, missing,
                               ResolveIndexSeekMode(index.direction, traversal.start.inclusive()));
}

[[nodiscard]] inline ProgramResult<InstructionAddress> EmitIndexTraversalEndCheck(
    ProgramBuilder& builder, const PhysicalIndexScanNode& index, const IndexTraversal& traversal,
    CursorId cursor, RegisterId first, std::uint32_t count, Label end) {
  return builder.EmitCheckIndexRange(
      cursor, first, count, end,
      ResolveIndexRangeEndMode(index.direction, traversal.end.inclusive()));
}

}  // namespace modern_sqlite::lowering_internal

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_
