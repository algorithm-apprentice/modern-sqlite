#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {
namespace {

[[nodiscard]] BytecodeWindowFunctionKind ToBytecodeWindowFunctionKind(
    BoundWindowFunctionKind kind) noexcept {
  switch (kind) {
    case BoundWindowFunctionKind::kAggregate:
      return BytecodeWindowFunctionKind::kAggregate;
    case BoundWindowFunctionKind::kRowNumber:
      return BytecodeWindowFunctionKind::kRowNumber;
    case BoundWindowFunctionKind::kRank:
      return BytecodeWindowFunctionKind::kRank;
    case BoundWindowFunctionKind::kDenseRank:
      return BytecodeWindowFunctionKind::kDenseRank;
    case BoundWindowFunctionKind::kPercentRank:
      return BytecodeWindowFunctionKind::kPercentRank;
    case BoundWindowFunctionKind::kCumeDist:
      return BytecodeWindowFunctionKind::kCumeDist;
    case BoundWindowFunctionKind::kNtile:
      return BytecodeWindowFunctionKind::kNtile;
    case BoundWindowFunctionKind::kFirstValue:
      return BytecodeWindowFunctionKind::kFirstValue;
    case BoundWindowFunctionKind::kLastValue:
      return BytecodeWindowFunctionKind::kLastValue;
    case BoundWindowFunctionKind::kNthValue:
      return BytecodeWindowFunctionKind::kNthValue;
    case BoundWindowFunctionKind::kLag:
      return BytecodeWindowFunctionKind::kLag;
    case BoundWindowFunctionKind::kLead:
      return BytecodeWindowFunctionKind::kLead;
  }
  return BytecodeWindowFunctionKind::kAggregate;
}

[[nodiscard]] BytecodeWindowFrameUnits ToBytecodeWindowFrameUnits(WindowFrameUnits units) noexcept {
  switch (units) {
    case WindowFrameUnits::kRange:
      return BytecodeWindowFrameUnits::kRange;
    case WindowFrameUnits::kRows:
      return BytecodeWindowFrameUnits::kRows;
    case WindowFrameUnits::kGroups:
      return BytecodeWindowFrameUnits::kGroups;
  }
  return BytecodeWindowFrameUnits::kRange;
}

[[nodiscard]] BytecodeWindowFrameBoundKind ToBytecodeWindowFrameBoundKind(
    WindowFrameBoundKind kind) noexcept {
  switch (kind) {
    case WindowFrameBoundKind::kUnboundedPreceding:
      return BytecodeWindowFrameBoundKind::kUnboundedPreceding;
    case WindowFrameBoundKind::kPreceding:
      return BytecodeWindowFrameBoundKind::kPreceding;
    case WindowFrameBoundKind::kCurrentRow:
      return BytecodeWindowFrameBoundKind::kCurrentRow;
    case WindowFrameBoundKind::kFollowing:
      return BytecodeWindowFrameBoundKind::kFollowing;
    case WindowFrameBoundKind::kUnboundedFollowing:
      return BytecodeWindowFrameBoundKind::kUnboundedFollowing;
  }
  return BytecodeWindowFrameBoundKind::kCurrentRow;
}

[[nodiscard]] BytecodeWindowFrameExclude ToBytecodeWindowFrameExclude(
    WindowFrameExclude exclude) noexcept {
  switch (exclude) {
    case WindowFrameExclude::kNoOthers:
      return BytecodeWindowFrameExclude::kNoOthers;
    case WindowFrameExclude::kCurrentRow:
      return BytecodeWindowFrameExclude::kCurrentRow;
    case WindowFrameExclude::kGroup:
      return BytecodeWindowFrameExclude::kGroup;
    case WindowFrameExclude::kTies:
      return BytecodeWindowFrameExclude::kTies;
  }
  return BytecodeWindowFrameExclude::kNoOthers;
}

}  // namespace

LoweringResult<void> PlanLowerer::PrepareWindowLayout() {
  if (auto initialized = BeginExpressionRegisterLayout(); !initialized.has_value()) {
    return initialized;
  }
  const BoundWindowQuery& win = *bound_select_->query().window;
  std::size_t bound_count = 0U;
  for (const BoundWindowInvocation& inv : win.invocations) {
    if (inv.start_offset.has_value()) {
      ++bound_count;
    }
    if (inv.end_offset.has_value()) {
      ++bound_count;
    }
  }
  if (bound_count > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("window frame bound register count overflow"));
  }
  WindowRegisters regs{.bound_count = static_cast<std::uint32_t>(bound_count)};
  if (bound_count > 0U) {
    auto allocated = AllocateRegisters(bound_count);
    if (!allocated.has_value()) {
      return std::unexpected(std::move(allocated.error()));
    }
    regs.first_bound = *allocated;
  }
  window_registers_.emplace(regs);
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::EmitWindowMaterialization(PlanLowerer& parent,
                                                            RelationId output_relation) {
  if (bound_select_ == nullptr || bound_select_->query().window == nullptr ||
      !window_registers_.has_value()) {
    return std::unexpected(InternalFailure("window materialization state is unavailable"));
  }
  const BoundWindowQuery& win = *bound_select_->query().window;
  const WindowRegisters regs = *window_registers_;
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated window query has an invalid lexical parent"));
    }
    lexical_parent_ = parent.CurrentReadEmissionBinding();
  }
  if (win.input_query.value() == 0U || win.input_query.value() > statement_.query_frames.size()) {
    return std::unexpected(InternalFailure("window input query frame is out of range"));
  }

  auto binary = EnsureBinarySymbol();
  if (!binary.has_value()) {
    return std::unexpected(std::move(binary.error()));
  }

  if (!window_resources_.has_value()) {
    OrderingRecordDescriptor input_desc{
        .field_count = win.input_column_count,
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = *binary}},
        .relation_purpose = RelationPurpose::kMaterialized,
    };
    auto added_input =
        ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(input_desc)),
                             "unable to add window input relation descriptor");
    if (!added_input.has_value()) {
      return std::unexpected(std::move(added_input.error()));
    }

    WindowDescriptor win_desc{
        .input_field_count = win.input_column_count,
        .passthrough_count = win.passthrough_count,
        .bound_count = regs.bound_count,
    };
    win_desc.invocations.reserve(win.invocations.size());
    std::uint32_t next_bound_slot = 0U;
    for (const BoundWindowInvocation& inv : win.invocations) {
      auto agg_coll = CollationSymbol(inv.aggregate_collation);
      if (!agg_coll.has_value()) {
        return std::unexpected(std::move(agg_coll.error()));
      }
      std::optional<SymbolId> agg_fn_sym;
      if (inv.kind == BoundWindowFunctionKind::kAggregate) {
        if (!inv.aggregate_function.has_value() ||
            inv.aggregate_function->value() >= aggregate_function_symbols_.size()) {
          return std::unexpected(InternalFailure("aggregate window invocation has no function"));
        }
        agg_fn_sym = aggregate_function_symbols_[inv.aggregate_function->value()];
      }
      WindowInvocationDescriptor inv_desc{
          .kind = ToBytecodeWindowFunctionKind(inv.kind),
          .aggregate_function = agg_fn_sym,
          .aggregate_collation = *agg_coll,
          .argument_fields = inv.argument_fields,
          .filter_field = inv.filter_field,
          .frame_units = ToBytecodeWindowFrameUnits(inv.frame_units),
          .start_kind = ToBytecodeWindowFrameBoundKind(inv.start_kind),
          .end_kind = ToBytecodeWindowFrameBoundKind(inv.end_kind),
          .exclude = ToBytecodeWindowFrameExclude(inv.exclude),
      };
      if (inv.start_offset.has_value()) {
        inv_desc.start_bound_slot = next_bound_slot++;
      }
      if (inv.end_offset.has_value()) {
        inv_desc.end_bound_slot = next_bound_slot++;
      }
      inv_desc.partition_by.reserve(inv.partition_by.size());
      for (const BoundWindowColumnKey& key : inv.partition_by) {
        auto sym = CollationSymbol(key.collation);
        if (!sym.has_value()) {
          return std::unexpected(std::move(sym.error()));
        }
        inv_desc.partition_by.push_back(WindowColumnKeyDescriptor{
            .field_index = key.field_index,
            .collation = *sym,
            .order = key.order == SortOrder::kDescending ? BytecodeSortOrder::kDescending
                                                         : BytecodeSortOrder::kAscending,
            .null_placement = key.null_placement == BoundNullPlacement::kLast
                                  ? BytecodeNullPlacement::kLast
                                  : BytecodeNullPlacement::kFirst,
        });
      }
      inv_desc.order_by.reserve(inv.order_by.size());
      for (const BoundWindowColumnKey& key : inv.order_by) {
        auto sym = CollationSymbol(key.collation);
        if (!sym.has_value()) {
          return std::unexpected(std::move(sym.error()));
        }
        inv_desc.order_by.push_back(WindowColumnKeyDescriptor{
            .field_index = key.field_index,
            .collation = *sym,
            .order = key.order == SortOrder::kDescending ? BytecodeSortOrder::kDescending
                                                         : BytecodeSortOrder::kAscending,
            .null_placement = key.null_placement == BoundNullPlacement::kLast
                                  ? BytecodeNullPlacement::kLast
                                  : BytecodeNullPlacement::kFirst,
        });
      }
      win_desc.invocations.push_back(std::move(inv_desc));
    }

    auto added_win = ConvertProgramResult(AssumeValue(builder_).AddWindow(std::move(win_desc)),
                                          "unable to add window descriptor");
    if (!added_win.has_value()) {
      return std::unexpected(std::move(added_win.error()));
    }
    window_resources_.emplace(WindowResources{
        .input_relation = *added_input,
        .window_id = *added_win,
    });
  }

  const WindowResources resources = *window_resources_;
  if (auto opened = Append(OpenRelationInstruction{.relation = resources.input_relation});
      !opened.has_value()) {
    return opened;
  }
  PlanLowerer& input_frame = *statement_.query_frames[win.input_query.value() - 1U];
  if (auto populated = input_frame.EmitMaterializedQuery(*this, resources.input_relation);
      !populated.has_value()) {
    return populated;
  }
  if (auto sealed = Append(SealRelationInstruction{.relation = resources.input_relation});
      !sealed.has_value()) {
    return sealed;
  }

  if (regs.bound_count > 0U) {
    const RegisterId first = AssumeValue(regs.first_bound);
    std::uint32_t slot = 0U;
    for (const BoundWindowInvocation& inv : win.invocations) {
      if (inv.start_offset.has_value()) {
        if (auto emitted = EmitExpression(*inv.start_offset, RegisterId{first.value() + slot++});
            !emitted.has_value()) {
          return emitted;
        }
      }
      if (inv.end_offset.has_value()) {
        if (auto emitted = EmitExpression(*inv.end_offset, RegisterId{first.value() + slot++});
            !emitted.has_value()) {
          return emitted;
        }
      }
    }
  }

  if (auto evaluated = Append(EvaluateWindowInstruction{
          .window = resources.window_id,
          .input_relation = resources.input_relation,
          .output_relation = output_relation,
          .first_bound = regs.first_bound.value_or(RegisterId{0}),
          .bound_count = regs.bound_count,
      });
      !evaluated.has_value()) {
    return evaluated;
  }
  return Append(CloseRelationInstruction{.relation = resources.input_relation});
}

}  // namespace modern_sqlite::lowering_detail
