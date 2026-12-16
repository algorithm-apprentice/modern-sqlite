#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_

#include <cassert>
#include <cstdint>
#include <expected>
#include <memory>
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

template <typename T>
using LoweringResult = std::expected<T, PlanLoweringError>;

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

[[nodiscard]] inline PlanLoweringError InternalFailure(std::string detail) {
  return PlanLoweringError{
      .code = PlanLoweringErrorCode::InternalInvariant,
      .detail = std::move(detail),
  };
}

[[nodiscard]] inline PlanLoweringError UnsupportedFailure(std::string detail) {
  return PlanLoweringError{
      .code = PlanLoweringErrorCode::UnsupportedPlan,
      .detail = std::move(detail),
  };
}

[[nodiscard]] inline PlanLoweringError ProgramFailure(ProgramError error, std::string detail) {
  return PlanLoweringError{
      .code = error.base_error_code() == ErrorCode::TooLarge
                  ? PlanLoweringErrorCode::ResourceLimit
                  : PlanLoweringErrorCode::InternalInvariant,
      .cause = error,
      .detail = std::move(detail),
  };
}

[[nodiscard]] inline PlanLoweringError BoundValueFailure(PlanLoweringErrorCode code,
                                                         BindError error) {
  std::string detail = error.detail;
  return PlanLoweringError{
      .code = code,
      .cause = std::make_shared<const BindError>(std::move(error)),
      .detail = std::move(detail),
  };
}

template <typename T>
[[nodiscard]] LoweringResult<T> ConvertProgramResult(ProgramResult<T> result,
                                                     std::string_view detail) {
  if (!result.has_value()) [[unlikely]] {
    return std::unexpected(ProgramFailure(result.error(), std::string{detail}));
  }
  if constexpr (std::is_void_v<T>) {
    return {};
  } else {
    return std::move(*result);
  }
}

template <typename T>
[[nodiscard]] LoweringResult<void> ConvertProgramStatus(ProgramResult<T> result,
                                                        std::string_view detail) {
  if (!result.has_value()) [[unlikely]] {
    return std::unexpected(ProgramFailure(result.error(), std::string{detail}));
  }
  return {};
}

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

class ProgramBuilderEmitter {
 protected:
  explicit ProgramBuilderEmitter(ProgramBuilder& builder) noexcept : builder_(builder) {}
  ~ProgramBuilderEmitter() = default;

  [[nodiscard]] LoweringResult<void> Append(Instruction instruction) {
    auto appended = ConvertProgramResult(builder_.Append(instruction),
                                         "unable to append a bytecode instruction");
    if (!appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    return {};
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

[[nodiscard]] inline LoweringResult<RowIdTraversal> ResolveRowIdTraversal(
    const PhysicalRowIdRangeNode& range) {
  if (!range.lower.has_value() && !range.upper.has_value()) {
    return std::unexpected(InternalFailure("rowid range has no bound"));
  }
  RowIdTraversal traversal;
  traversal.reverse = range.direction == PhysicalScanDirection::Reverse;
  if (!traversal.reverse) {
    traversal.start = range.lower.has_value() ? &*range.lower : nullptr;
    traversal.end = range.upper.has_value() ? &*range.upper : nullptr;
    if (traversal.start != nullptr) {
      traversal.start_mode =
          traversal.start->inclusive ? RowIdSeekMode::GreaterOrEqual : RowIdSeekMode::Greater;
    }
    if (traversal.end != nullptr) {
      traversal.end_comparison =
          traversal.end->inclusive ? SqlComparison::Greater : SqlComparison::GreaterEqual;
    }
  } else {
    traversal.start = range.upper.has_value() ? &*range.upper : nullptr;
    traversal.end = range.lower.has_value() ? &*range.lower : nullptr;
    if (traversal.start != nullptr) {
      traversal.start_mode =
          traversal.start->inclusive ? RowIdSeekMode::LessOrEqual : RowIdSeekMode::Less;
    }
    if (traversal.end != nullptr) {
      traversal.end_comparison =
          traversal.end->inclusive ? SqlComparison::Less : SqlComparison::LessEqual;
    }
  }
  return traversal;
}

[[nodiscard]] inline LoweringResult<void> EmitRowIdTraversalEndCheck(
    ProgramBuilder& builder, const RowIdTraversal& traversal, CursorId cursor, RegisterId end_key,
    RegisterId rowid, RegisterId comparison, SymbolId binary, Label end) {
  assert(traversal.end != nullptr);
  constexpr std::string_view kFailure = "unable to append a bytecode instruction";
  auto read = ConvertProgramResult(
      builder.Append(ReadRowIdInstruction{.cursor = cursor, .output = rowid}), kFailure);
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  auto compared = ConvertProgramResult(builder.Append(CompareInstruction{
                                           .comparison = traversal.end_comparison,
                                           .affinity = TypeAffinity::Numeric,
                                           .collation = binary,
                                           .left = rowid,
                                           .right = end_key,
                                           .output = comparison,
                                       }),
                                       kFailure);
  if (!compared.has_value()) {
    return std::unexpected(std::move(compared.error()));
  }
  auto jumped =
      ConvertProgramResult(builder.EmitJumpIf(comparison, JumpCondition::IfTrueOrNull, end),
                           kEmitConditionalJumpFailureDetail);
  if (!jumped.has_value()) {
    return std::unexpected(std::move(jumped.error()));
  }
  return {};
}

[[nodiscard]] inline LoweringResult<IndexTraversal> ResolveIndexTraversal(
    const PhysicalIndexScanNode& index, const CatalogSnapshot& catalog) {
  if (index.two_pass_null_order) {
    if (index.range.has_value() || index.index.value >= catalog.indexes().size()) {
      return std::unexpected(InternalFailure("two-pass index ordering has invalid metadata"));
    }
    const CatalogIndex& definition = catalog.index(index.index);
    if (index.equalities.size() >= definition.terms.size()) {
      return std::unexpected(InternalFailure("two-pass index ordering has no unconstrained key"));
    }
    return IndexTraversal{
        .start = {.implicit_null = true},
        .end = {.implicit_null = true},
        .has_start_key = true,
        .has_end_key = true,
        .nulls_first = (definition.terms[index.equalities.size()].order == SortOrder::Descending) !=
                       (index.direction == PhysicalScanDirection::Reverse),
    };
  }
  IndexTraversalBound forward_start;
  IndexTraversalBound forward_end;
  if (index.range.has_value()) {
    if (index.table.value >= catalog.tables().size()) {
      return std::unexpected(InternalFailure("index range table ID is out of range"));
    }
    const CatalogTable& table = catalog.table(index.table);
    if (!index.range->is_expression && index.range->column.value >= table.columns.size()) {
      return std::unexpected(InternalFailure("index range column ID is out of range"));
    }
    const bool range_nullable =
        index.range->is_expression ||
        (table.rowid_alias != index.range->column &&
         !table.columns[index.range->column.value].effective_not_null_conflict.has_value());
    const IndexTraversalBound lower{
        .expression = index.range->lower.has_value() ? &*index.range->lower : nullptr,
        .implicit_null =
            !index.range->lower.has_value() && index.range->upper.has_value() && range_nullable,
    };
    const IndexTraversalBound upper{
        .expression = index.range->upper.has_value() ? &*index.range->upper : nullptr,
    };
    if (index.range->order == SortOrder::Descending) {
      forward_start = upper;
      forward_end = lower;
    } else {
      forward_start = lower;
      forward_end = upper;
    }
  }
  const bool reverse = index.direction == PhysicalScanDirection::Reverse;
  const IndexTraversalBound start = reverse ? forward_end : forward_start;
  const IndexTraversalBound end = reverse ? forward_start : forward_end;
  return IndexTraversal{
      .start = start,
      .end = end,
      .has_start_key = !index.equalities.empty() || start.has_range_term(),
      .has_end_key = !index.equalities.empty() || end.has_range_term(),
  };
}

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

[[nodiscard]] inline LoweringResult<void> EmitIndexTableLookup(
    ProgramBuilder& builder, CursorId index_cursor, CursorId table_cursor, RegisterId rowid,
    bool open_table = false, std::uint32_t without_rowid_pk_count = 0U) {
  constexpr std::string_view kFailure = "unable to append a bytecode instruction";
  if (without_rowid_pk_count > 0U) {
    for (std::uint32_t field = 0U; field < without_rowid_pk_count; ++field) {
      auto read = ConvertProgramResult(builder.Append(ReadFieldInstruction{
                                           .cursor = index_cursor,
                                           .field = CursorFieldId{field},
                                           .output = RegisterId{rowid.value() + field},
                                       }),
                                       kFailure);
      if (!read.has_value()) {
        return std::unexpected(std::move(read.error()));
      }
    }
    if (open_table) {
      auto opened = ConvertProgramResult(
          builder.Append(OpenReadCursorInstruction{.cursor = table_cursor}), kFailure);
      if (!opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
    }
    auto sought = ConvertProgramResult(builder.Append(SeekTableRowIdInstruction{
                                           .cursor = table_cursor,
                                           .key = rowid,
                                           .without_rowid_pk_count = without_rowid_pk_count,
                                       }),
                                       kFailure);
    if (!sought.has_value()) {
      return std::unexpected(std::move(sought.error()));
    }
    return {};
  }
  auto read = ConvertProgramResult(builder.Append(ReadFieldInstruction{
                                       .cursor = index_cursor,
                                       .field = CursorFieldId{0},
                                       .output = rowid,
                                   }),
                                   kFailure);
  if (!read.has_value()) {
    return std::unexpected(std::move(read.error()));
  }
  if (open_table) {
    auto opened = ConvertProgramResult(
        builder.Append(OpenReadCursorInstruction{.cursor = table_cursor}), kFailure);
    if (!opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
  }
  auto sought = ConvertProgramResult(builder.Append(SeekTableRowIdInstruction{
                                         .cursor = table_cursor,
                                         .key = rowid,
                                     }),
                                     kFailure);
  if (!sought.has_value()) {
    return std::unexpected(std::move(sought.error()));
  }
  return {};
}

}  // namespace modern_sqlite::lowering_internal

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERING_INTERNAL_HPP_
