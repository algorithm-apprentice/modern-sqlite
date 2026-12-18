#ifndef MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_
#define MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_

// Included at the end of plan_lowerer_internal.hpp after class PlanLowerer is complete.
#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

template <typename Emitter>
inline LoweringResult<void> PlanLowerer::EmitOnceGeneration(std::vector<OnceExpressionSite>& sites,
                                                            bool replay, OnceEmissionForm form,
                                                            Emitter&& emit) {
  for (auto* active = statement_.once_generation; active != nullptr; active = active->parent) {
    if (&active->sites == &sites) {
      return std::unexpected(InternalFailure("once definition is recursively emitted"));
    }
  }
  OnceGenerationTraversal traversal{
      .sites = sites, .parent = statement_.once_generation, .replay = replay, .form = form};
  struct RestoreTraversal {
    OnceGenerationTraversal*& current;
    OnceGenerationTraversal* previous;
    ~RestoreTraversal() { current = previous; }
  };
  const RestoreTraversal restore{
      .current = statement_.once_generation,
      .previous = std::exchange(statement_.once_generation, &traversal),
  };
  if (auto emitted = emit(); !emitted.has_value()) {
    return emitted;
  }
  if (traversal.next_site != traversal.sites.size()) {
    return std::unexpected(InternalFailure("once generation count differs"));
  }
  return {};
}

template <NonBranchInstructionOp Op>
inline LoweringResult<void> PlanLowerer::Append(Op&& op) {
  using Decayed = std::decay_t<Op>;
  const bool needs_slow = [&]() noexcept -> bool {
    if constexpr (std::is_same_v<Decayed, OpenReadCursorInstruction> ||
                  std::is_same_v<Decayed, CloseCursorInstruction>) {
      return !materialized_cursors_.empty();
    } else if constexpr (std::is_same_v<Decayed, ResultRowInstruction>) {
      return read_registers_->row_destination.has_value() ||
             (bound_select_ != nullptr &&
              bound_select_->query().destination != BoundQueryDestination::Client);
    } else if constexpr (std::is_same_v<Decayed, HaltInstruction>) {
      return read_registers_->row_destination.has_value() ||
             (bound_select_ != nullptr &&
              bound_select_->query().destination != BoundQueryDestination::Client) ||
             !owned_decorrelated_queries_.empty();
    } else if constexpr (std::is_same_v<Decayed, CallScalarInstruction> ||
                         std::is_same_v<Decayed, CallColumnScalarInstruction> ||
                         std::is_same_v<Decayed, CheckInsertRowIdInstruction> ||
                         std::is_same_v<Decayed, CheckUniqueIndexInstruction> ||
                         std::is_same_v<Decayed, EvaluateWindowInstruction>) {
      return statement_.write_statement;
    } else {
      return false;
    }
  }();
  if (!needs_slow && builder_.has_value() && builder_->CanFastAppendInsn()) [[likely]] {
    const bool appended = builder_->TryAppendSimpleFast(std::forward<Op>(op));
    assert(appended);
    (void)appended;
    return {};
  }
  return Append(Instruction{std::forward<Op>(op)});
}

inline LoweringResult<Label> PlanLowerer::CreateLabel() {
  if (builder_.has_value()) [[likely]] {
    if (auto fast = builder_->TryCreateLabelFast(); fast.has_value()) [[likely]] {
      return *fast;
    }
  }
  return CreateLabelSlow();
}

inline LoweringResult<void> PlanLowerer::BindLabel(Label label) {
  if (builder_.has_value() && builder_->TryBindLabelFast(label)) [[likely]] {
    return {};
  }
  return BindLabelSlow(label);
}

inline LoweringResult<void> PlanLowerer::EmitJump(Label target) {
  if (builder_.has_value() &&
      builder_->TryAppendPatchedFast(JumpInstruction{.target = InstructionAddress{0}}, target))
      [[likely]] {
    return {};
  }
  return EmitJumpSlow(target);
}

inline LoweringResult<void> PlanLowerer::EmitJumpIf(RegisterId input, JumpCondition condition,
                                                    Label target) {
  if (builder_.has_value() &&
      builder_->TryAppendPatchedFast(
          JumpIfInstruction{
              .condition = condition, .input = input, .target = InstructionAddress{0}},
          target)) [[likely]] {
    return {};
  }
  return EmitJumpIfSlow(input, condition, target);
}

inline LoweringResult<RegisterId> PlanLowerer::Home(BoundExpressionId id) {
  if (id.value() < expressions_.size() &&
      expression_register_blocks_.size() == expressions_.size() &&
      std::holds_alternative<std::monostate>(statement_.expression_register_owner)) [[likely]] {
    return RegisterId{id.value()};
  }
  return ExpressionRegister(id, ExpressionRegisterUse::Home);
}

inline std::optional<std::size_t> PlanLowerer::ExpressionArgumentCount(
    const BoundExpression& expression) noexcept {
  if (const auto* call = std::get_if<BoundScalarCallExpression>(&expression.payload);
      call != nullptr) {
    return call->arguments.size();
  }
  if (std::holds_alternative<BoundInExpression>(expression.payload)) {
    return kMembershipScratchRegisters;
  }
  if (std::holds_alternative<BoundBetweenExpression>(expression.payload)) {
    return std::size_t{3U};
  }
  if (std::holds_alternative<BoundCaseExpression>(expression.payload)) {
    return std::size_t{2U};
  }
  return std::nullopt;
}

template <typename RowConsumer>
[[nodiscard]] LoweringResult<void> PlanLowerer::EmitJoinedSourceRows(
    const StreamingCorePlan& core, RowConsumer& consume, bool always_stops,
    std::optional<Label> final_completion, std::optional<RelationId> membership,
    std::optional<TopNId> ordered_top_n) {
  return EmitJoinedSourceRowsImpl(
      core,
      JoinedRowConsumer{
          .context = const_cast<void*>(static_cast<const void*>(std::addressof(consume))),
          .invoke =
              [](void* ctx, const JoinedRowTargets& targets) {
                return (*static_cast<RowConsumer*>(ctx))(targets);
              },
      },
      always_stops, final_completion, membership, ordered_top_n);
}

template <typename Consume>
[[nodiscard]] LoweringResult<void> PlanLowerer::EmitStreamingCursorRows(
    const StreamingCorePlan& core, Label unpositioned_completion,
    std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
    Consume&& consume) {
  using Fn = std::remove_reference_t<Consume>;
  return EmitStreamingCursorRowsImpl(
      core, unpositioned_completion, positioned_completion, consumed_completion,
      StreamingCursorConsumer{
          .context = const_cast<void*>(static_cast<const void*>(std::addressof(consume))),
          .invoke = [](void* ctx, Label rejected) { return (*static_cast<Fn*>(ctx))(rejected); },
      });
}

template <typename Visitor>
[[nodiscard]] LoweringResult<void> PlanLowerer::VisitValuesRows(const BoundValuesCore& values,
                                                                Visitor&& emit_row) {
  const bool first_only =
      BoundValuesGenerateOnlyFirstRow(bound_select_->query(), values.schedule, values.chunks);
  std::size_t next_chunk = 0;
  std::size_t chunk_end = 0;
  auto schedule = values.schedule;
  for (std::size_t row_index = 0; row_index < values.rows.size(); ++row_index) {
    if (!values.chunks.empty() && row_index == chunk_end) {
      if (next_chunk >= values.chunks.size()) {
        return std::unexpected(InternalFailure("VALUES chunks do not cover every row"));
      }
      const BoundValuesChunk& chunk = values.chunks[next_chunk++];
      if (chunk.row_begin != row_index || chunk.row_count == 0U ||
          chunk.row_count > values.rows.size() - row_index) {
        return std::unexpected(InternalFailure("VALUES chunk boundaries are invalid"));
      }
      chunk_end = row_index + chunk.row_count;
      schedule = chunk.schedule;
    }
    if (schedule != BoundValuesEvaluationSchedule::ConsumerFiltered &&
        schedule != BoundValuesEvaluationSchedule::ProducerEager) {
      return std::unexpected(InternalFailure("VALUES chunk schedule is invalid"));
    }
    const std::vector<BoundExpressionId>& row = values.rows[row_index];
    if (row.size() != bound_select_->result_columns().size()) {
      return std::unexpected(InternalFailure("VALUES row width is invalid"));
    }
    if (!first_only || row_index == 0U) {
      if (auto emitted = emit_row(row, schedule); !emitted.has_value()) {
        return emitted;
      }
    }
  }
  if (!values.chunks.empty() && next_chunk != values.chunks.size()) {
    return std::unexpected(InternalFailure("VALUES chunks retain unused rows"));
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail

#endif  // MODERN_SQLITE_SRC_LOWERING_PLAN_LOWERER_STREAMING_TEMPLATES_HPP_
