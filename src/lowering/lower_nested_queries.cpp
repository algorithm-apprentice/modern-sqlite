#include <ranges>

#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::EmitNestedQueryBody() {
  if (read_registers_->active_aggregate_output.has_value()) {
    return std::unexpected(InternalFailure("query emission retains an active output context"));
  }
  read_registers_->limit_initialized = false;
  read_registers_->ordering_runtime = OrderingRuntime::None;
  read_registers_->aggregate_expression_source =
      lowering_internal::AggregateExpressionSource::AccessRow;
  read_registers_->grouped_output_phase = false;
  auto completed = CreateLabel();
  if (!completed.has_value()) {
    return std::unexpected(completed.error());
  }
  subquery_completion_ = *completed;
  const SubqueryCallBinding& call = statement_.subqueries[bound_select_->query().id.value() - 1U];
  if (bound_select_->query().destination != BoundQueryDestination::Membership &&
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    auto initial = bound_select_->query().destination == BoundQueryDestination::Exists
                       ? EnsureZeroConstant()
                       : EnsureNullConstant();
    if (!initial.has_value()) {
      return std::unexpected(initial.error());
    }
    if (auto initialized =
            Append(LoadConstantInstruction{.constant = *initial, .output = call.result});
        !initialized.has_value()) {
      return initialized;
    }
  }
  if (auto opened = EmitOpenDecorrelatedHashJoins(); !opened.has_value()) {
    return opened;
  }
  if (auto emitted = EmitReadPlan(); !emitted.has_value()) {
    return emitted;
  }
  if (auto bound = BindLabel(*completed); !bound.has_value()) {
    return bound;
  }
  return EmitCloseDecorrelatedHashJoins();
}

LoweringResult<void> PlanLowerer::PrepareRecursiveStepDescriptors(PlanLowerer& parent,
                                                                  RelationId working_relation) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    return std::unexpected(InternalFailure("recursive child query has an invalid destination"));
  }
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated recursive child query has an invalid lexical parent"));
    }
    const auto binding = parent.CurrentReadEmissionBinding();
    if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
        *lexical_parent_ != binding) {
      return std::unexpected(
          InternalFailure("native query is reused across different lexical read bindings"));
    }
    lexical_parent_ = binding;
  }
  const std::optional<RelationId> prev_working =
      std::exchange(recursive_working_relation_, working_relation);
  const auto status = AddReadDescriptors();
  recursive_working_relation_ = prev_working;
  return status;
}

bool PlanLowerer::CanUseDirectRecursiveWorkingRow() const noexcept {
  if (bound_select_ == nullptr || read_plan_kind_ != ReadPlanKind::Streaming ||
      streaming_cores_.size() != 1U) {
    return false;
  }
  const StreamingCorePlan& core = streaming_cores_[0];
  if (core.aggregate != nullptr || core.relation.has_value() || core.joined_sources.size() < 2U) {
    return false;
  }
  // Ensure no nested subquery reads this frame's working table asynchronously via
  // EmitSubqueryBodies.
  for (const BoundExpression& expr : bound_select_->expressions()) {
    if (std::holds_alternative<BoundSubqueryExpression>(expr.payload)) {
      return false;
    }
  }
  const JoinedSourcePlan& first = core.joined_sources[0];
  if (first.declaration == nullptr ||
      first.declaration->kind != BoundSourceKind::RecursiveWorkingTable ||
      first.access == nullptr ||
      !std::holds_alternative<PhysicalTableScanNode>(first.access->payload) ||
      first.right_matches.has_value() || first.automatic_relation.has_value() ||
      first.hash_join.has_value() || first.in_relation.has_value()) {
    return false;
  }
  for (std::size_t i = 1U; i < core.joined_sources.size(); ++i) {
    const JoinedSourcePlan& other = core.joined_sources[i];
    if (other.right_matches.has_value() ||
        (other.declaration != nullptr &&
         other.declaration->kind == BoundSourceKind::RecursiveWorkingTable)) {
      return false;
    }
  }
  return true;
}

void PlanLowerer::CollectHoistableRecursiveReadCursors(std::vector<CursorId>& out) const {
  if (bound_select_ == nullptr || read_plan_kind_ != ReadPlanKind::Streaming ||
      streaming_cores_.size() != 1U) {
    return;
  }
  const StreamingCorePlan& core = streaming_cores_[0];
  if (core.joined_sources.empty()) {
    return;
  }
  for (const JoinedSourcePlan& source : core.joined_sources) {
    if (source.declaration == nullptr ||
        source.declaration->kind != BoundSourceKind::CatalogTable ||
        source.automatic_relation.has_value() || source.hash_join.has_value() ||
        source.in_relation.has_value() || source.right_matches.has_value()) {
      continue;
    }
    if (source.cursor.has_value()) {
      out.push_back(*source.cursor);
    }
    if (source.table_cursor.has_value()) {
      out.push_back(*source.table_cursor);
    }
  }
}

LoweringResult<void> PlanLowerer::EmitQueueQuery(PlanLowerer& parent,
                                                 RecursiveQueueTarget queue_target,
                                                 std::optional<RelationId> working_relation,
                                                 std::optional<RegisterId> direct_working_row_base,
                                                 std::span<const CursorId> hoisted_read_cursors) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    return std::unexpected(InternalFailure("recursive child query has an invalid destination"));
  }
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated recursive child query has an invalid lexical parent"));
    }
    const auto binding = parent.CurrentReadEmissionBinding();
    if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
        *lexical_parent_ != binding) {
      return std::unexpected(
          InternalFailure("native query is reused across different lexical read bindings"));
    }
    lexical_parent_ = binding;
  }
  struct RestoreQueueState {
    std::optional<RecursiveQueueTarget>& queue_slot;
    std::optional<RecursiveQueueTarget> previous_queue;
    std::optional<RelationId>& working_slot;
    std::optional<RelationId> previous_working;
    std::optional<RegisterId>& row_base_slot;
    std::optional<RegisterId> previous_row_base;
    std::span<const CursorId>& hoisted_slot;
    std::span<const CursorId> previous_hoisted;
    ~RestoreQueueState() {
      queue_slot = previous_queue;
      working_slot = previous_working;
      row_base_slot = previous_row_base;
      hoisted_slot = previous_hoisted;
    }
  };
  const RestoreQueueState restore{
      .queue_slot = queue_target_,
      .previous_queue = std::exchange(queue_target_, queue_target),
      .working_slot = recursive_working_relation_,
      .previous_working = std::exchange(recursive_working_relation_, working_relation),
      .row_base_slot = recursive_working_row_base_,
      .previous_row_base = std::exchange(recursive_working_row_base_, direct_working_row_base),
      .hoisted_slot = hoisted_read_cursors_,
      .previous_hoisted = std::exchange(hoisted_read_cursors_, hoisted_read_cursors),
  };
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  return EmitNestedQueryBody();
}

LoweringResult<const RecursiveRelations*> PlanLowerer::EnsureRecursiveRelations(
    const BoundRecursiveQuery& rec, std::size_t col_count, SymbolId binary) {
  if (recursive_relations_.has_value()) {
    return &*recursive_relations_;
  }
  const std::size_t order_count = rec.order_by.size();
  OrderingRecordDescriptor queue_desc{
      .field_count = static_cast<std::uint32_t>(order_count + col_count),
      .key_field_count = static_cast<std::uint32_t>(order_count + 1U),
      .key_columns = {},
      .relation_purpose = RelationPurpose::Queue,
  };
  queue_desc.key_columns.reserve(order_count + 1U);
  for (const BoundRecursiveOrderTerm& term : rec.order_by) {
    auto symbol = CollationSymbol(term.collation);
    if (!symbol.has_value()) {
      return std::unexpected(symbol.error());
    }
    queue_desc.key_columns.push_back(OrderingColumnMetadata{
        .collation = *symbol,
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
        .null_placement = term.null_placement == BoundNullPlacement::Last
                              ? BytecodeNullPlacement::Last
                              : BytecodeNullPlacement::First,
    });
  }
  queue_desc.key_columns.push_back(OrderingColumnMetadata{
      .collation = binary,
      .order = BytecodeSortOrder::Ascending,
      .null_placement = BytecodeNullPlacement::First,
  });
  auto added_queue = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(queue_desc)),
                                          "unable to add recursive work-queue relation descriptor");
  if (!added_queue.has_value()) {
    return std::unexpected(added_queue.error());
  }

  std::vector<RelationId> added_curs;
  added_curs.reserve(rec.step_queries.size());
  for (std::size_t k = 0U; k < rec.step_queries.size(); ++k) {
    OrderingRecordDescriptor cur_desc{
        .field_count = static_cast<std::uint32_t>(col_count),
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = binary}},
        .relation_purpose = RelationPurpose::Materialized,
    };
    auto added_cur = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(cur_desc)),
                                          "unable to add recursive working relation descriptor");
    if (!added_cur.has_value()) {
      return std::unexpected(added_cur.error());
    }
    added_curs.push_back(*added_cur);
  }

  std::optional<RelationId> added_seen;
  if (rec.union_distinct) {
    OrderingRecordDescriptor seen_desc{
        .field_count = static_cast<std::uint32_t>(col_count),
        .key_field_count = static_cast<std::uint32_t>(col_count),
        .key_columns = {},
        .relation_purpose = RelationPurpose::Membership,
    };
    seen_desc.key_columns.reserve(col_count);
    for (const BoundCollationId collation : rec.union_collations) {
      auto symbol = CollationSymbol(collation);
      if (!symbol.has_value()) {
        return std::unexpected(symbol.error());
      }
      seen_desc.key_columns.push_back(OrderingColumnMetadata{.collation = *symbol});
    }
    auto seen = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(seen_desc)),
                                     "unable to add recursive deduplication relation descriptor");
    if (!seen.has_value()) {
      return std::unexpected(seen.error());
    }
    added_seen = *seen;
  }
  return &recursive_relations_.emplace(RecursiveRelations{
      .queue_relation = *added_queue,
      .cur_relations = std::move(added_curs),
      .seen_relation = added_seen,
  });
}

LoweringResult<void> PlanLowerer::EmitRecursiveLimitInit(const RecursiveRegisters& regs,
                                                         const BoundLimit& limit, SymbolId binary,
                                                         Label done) {
  const std::optional<BoundExpressionId> offset_expr = limit.offset;
  const RegisterId limit_reg = AssumeValue(regs.limit_reg);
  const RegisterId zero_reg = AssumeValue(regs.zero_reg);
  const RegisterId one_reg = AssumeValue(regs.one_reg);
  const RegisterId cmp_reg = AssumeValue(regs.cmp_reg);
  const RegisterId neg_limit_reg = AssumeValue(regs.neg_limit_reg);
  if (auto emitted = EmitExpression(limit.limit, limit_reg); !emitted.has_value()) {
    return emitted;
  }
  if (auto converted = Append(MustBeIntegerInstruction{.input = limit_reg, .output = limit_reg});
      !converted.has_value()) {
    return converted;
  }
  if (auto zero_jump = EmitJumpIf(limit_reg, JumpCondition::IfFalse, done);
      !zero_jump.has_value()) {
    return zero_jump;
  }
  auto zero_const = EnsureZeroConstant();
  auto one_const = EnsureOneConstant();
  if (!zero_const.has_value()) {
    return std::unexpected(zero_const.error());
  }
  if (!one_const.has_value()) {
    return std::unexpected(one_const.error());
  }
  if (auto loaded = Append(LoadConstantInstruction{.constant = *zero_const, .output = zero_reg});
      !loaded.has_value()) {
    return loaded;
  }
  if (auto loaded = Append(LoadConstantInstruction{.constant = *one_const, .output = one_reg});
      !loaded.has_value()) {
    return loaded;
  }
  if (offset_expr.has_value()) {
    const RegisterId offset_reg = AssumeValue(regs.offset_reg);
    if (auto emitted = EmitExpression(*offset_expr, offset_reg); !emitted.has_value()) {
      return emitted;
    }
    if (auto converted =
            Append(MustBeIntegerInstruction{.input = offset_reg, .output = offset_reg});
        !converted.has_value()) {
      return converted;
    }
    if (auto compared = Append(CompareInstruction{
            .comparison = SqlComparison::Less,
            .affinity = TypeAffinity::Numeric,
            .collation = binary,
            .left = offset_reg,
            .right = zero_reg,
            .output = cmp_reg,
        });
        !compared.has_value()) {
      return compared;
    }
    auto nonnegative = CreateLabel();
    if (!nonnegative.has_value()) {
      return std::unexpected(nonnegative.error());
    }
    if (auto jumped = EmitJumpIf(cmp_reg, JumpCondition::IfFalse, *nonnegative);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto clamped = Append(CopyInstruction{.input = zero_reg, .output = offset_reg});
        !clamped.has_value()) {
      return clamped;
    }
    if (auto bound = BindLabel(*nonnegative); !bound.has_value()) {
      return bound;
    }
  }
  if (auto compared = Append(CompareInstruction{
          .comparison = SqlComparison::Less,
          .affinity = TypeAffinity::Numeric,
          .collation = binary,
          .left = limit_reg,
          .right = zero_reg,
          .output = neg_limit_reg,
      });
      !compared.has_value()) {
    return compared;
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitRecursiveStepArms(
    const BoundRecursiveQuery& rec, const RecursiveRegisters& regs,
    const RecursiveRelations& relations, const RecursiveQueueTarget& queue_sink,
    std::size_t col_count, std::span<const std::uint8_t> direct_working_arms,
    std::span<const std::vector<CursorId>> hoisted_arm_cursors) {
  for (std::size_t k = 0U; k < rec.step_queries.size(); ++k) {
    const RelationId cur_relation = relations.cur_relations[k];
    const BoundQueryId step_query = rec.step_queries[k];
    if (direct_working_arms[k] != 0U) {
      if (auto step_emitted = statement_.query_frames[step_query.value() - 1U]->EmitQueueQuery(
              *this, queue_sink, cur_relation, regs.row_base, hoisted_arm_cursors[k]);
          !step_emitted.has_value()) {
        return step_emitted;
      }
      continue;
    }
    auto cur_inserted = CreateLabel();
    if (!cur_inserted.has_value()) {
      return std::unexpected(cur_inserted.error());
    }
    if (auto ins = ConvertProgramResult(
            AssumeValue(builder_).EmitInsertRelation(
                cur_relation, regs.row_base, static_cast<std::uint32_t>(col_count),
                RelationInsertMode::KeepExisting, *cur_inserted),
            "unable to emit recursive working-row insertion");
        !ins.has_value()) {
      return std::unexpected(ins.error());
    }
    if (auto bound = BindLabel(*cur_inserted); !bound.has_value()) {
      return bound;
    }
    if (auto sealed = Append(SealRelationInstruction{.relation = cur_relation});
        !sealed.has_value()) {
      return sealed;
    }
    if (auto step_emitted = statement_.query_frames[step_query.value() - 1U]->EmitQueueQuery(
            *this, queue_sink, cur_relation, std::nullopt, hoisted_arm_cursors[k]);
        !step_emitted.has_value()) {
      return step_emitted;
    }
    if (auto reset = Append(ResetRelationInstruction{.relation = cur_relation});
        !reset.has_value()) {
      return reset;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitRecursiveMaterialization(PlanLowerer& parent,
                                                               RelationId output_relation) {
  if (bound_select_ == nullptr || bound_select_->query().recursive == nullptr ||
      !recursive_registers_.has_value()) {
    return std::unexpected(InternalFailure("recursive materialization state is unavailable"));
  }
  const RecursiveRegisters regs = *recursive_registers_;
  const BoundRecursiveQuery& rec = *bound_select_->query().recursive;
  const std::optional<BoundLimit> limit = rec.limit;
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated recursive CTE has an invalid lexical parent"));
    }
    lexical_parent_ = parent.CurrentReadEmissionBinding();
  }

  const std::size_t col_count = bound_select_->query().output_columns.size();
  if (rec.base_query.value() == 0U || rec.base_query.value() > statement_.query_frames.size() ||
      rec.step_queries.empty()) {
    return std::unexpected(InternalFailure("recursive CTE child query frame is out of range"));
  }
  for (const BoundQueryId step_query : rec.step_queries) {
    if (step_query.value() == 0U || step_query.value() > statement_.query_frames.size()) {
      return std::unexpected(InternalFailure("recursive CTE child query frame is out of range"));
    }
  }

  auto binary = EnsureBinarySymbol();
  if (!binary.has_value()) {
    return std::unexpected(binary.error());
  }

  // Allocate R_queue, R_cur, and optional R_seen once per recursive frame so multi-site
  // emissions reuse the exact same cur_relation bound into step_query's cursor descriptor.
  auto ensured = EnsureRecursiveRelations(rec, col_count, *binary);
  if (!ensured.has_value()) {
    return std::unexpected(ensured.error());
  }
  const RecursiveRelations& relations = **ensured;
  const RelationId queue_relation = relations.queue_relation;
  const std::optional<RelationId> seen_relation = relations.seen_relation;

  auto done = CreateLabel();
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }

  // Evaluate LIMIT / OFFSET before opening local relations so LIMIT 0 exits cleanly.
  const bool has_limit = limit.has_value();
  const bool has_offset = limit.has_value() && limit->offset.has_value();
  if (limit.has_value()) {
    if (auto lim = EmitRecursiveLimitInit(regs, *limit, *binary, *done); !lim.has_value()) {
      return lim;
    }
  }

  // Open R_queue, per-arm R_cur relations, and optional R_seen.
  if (auto opened = Append(OpenRelationInstruction{.relation = queue_relation});
      !opened.has_value()) {
    return opened;
  }
  for (const RelationId cur_relation : relations.cur_relations) {
    if (auto opened = Append(OpenRelationInstruction{.relation = cur_relation});
        !opened.has_value()) {
      return opened;
    }
  }
  if (seen_relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *seen_relation});
        !opened.has_value()) {
      return opened;
    }
  }

  const RecursiveQueueTarget queue_sink{
      .queue_relation = queue_relation,
      .seen_relation = seen_relation,
      .order_by = rec.order_by,
      .enqueue_base = regs.enqueue_base,
  };

  // Populate queue with base_query rows.
  if (auto base_emitted = statement_.query_frames[rec.base_query.value() - 1U]->EmitQueueQuery(
          *this, queue_sink, std::nullopt);
      !base_emitted.has_value()) {
    return base_emitted;
  }

  // Prepare recursive step descriptors upfront so invariant schema B-tree read cursors can be
  // hoisted outside the recursive loop and 1-row working tables can be bound directly to row_base.
  std::vector<std::uint8_t> direct_working_arms(rec.step_queries.size(), 0U);
  std::vector<std::vector<CursorId>> hoisted_arm_cursors(rec.step_queries.size());
  for (std::size_t k = 0U; k < rec.step_queries.size(); ++k) {
    PlanLowerer& step_frame = *statement_.query_frames[rec.step_queries[k].value() - 1U];
    if (auto prep = step_frame.PrepareRecursiveStepDescriptors(*this, relations.cur_relations[k]);
        !prep.has_value()) {
      return prep;
    }
    direct_working_arms[k] = step_frame.CanUseDirectRecursiveWorkingRow() ? 1U : 0U;
    step_frame.CollectHoistableRecursiveReadCursors(hoisted_arm_cursors[k]);
    for (const CursorId c : hoisted_arm_cursors[k]) {
      if (auto opened = Append(OpenReadCursorInstruction{.cursor = c}); !opened.has_value()) {
        return opened;
      }
    }
  }

  auto loop_top = CreateLabel();
  auto loop_done = CreateLabel();
  if (!loop_top.has_value()) {
    return std::unexpected(loop_top.error());
  }
  if (!loop_done.has_value()) {
    return std::unexpected(loop_done.error());
  }

  if (auto bound = BindLabel(*loop_top); !bound.has_value()) {
    return bound;
  }
  if (auto popped = ConvertProgramResult(
          AssumeValue(builder_).EmitPopRelation(queue_relation, regs.row_base,
                                                static_cast<std::uint32_t>(col_count), *loop_done),
          "unable to emit recursive queue pop");
      !popped.has_value()) {
    return std::unexpected(popped.error());
  }

  auto run_step = CreateLabel();
  if (!run_step.has_value()) {
    return std::unexpected(run_step.error());
  }

  if (has_offset) {
    const RegisterId offset_reg = AssumeValue(regs.offset_reg);
    const RegisterId one_reg = AssumeValue(regs.one_reg);
    auto emit_row = CreateLabel();
    if (!emit_row.has_value()) {
      return std::unexpected(emit_row.error());
    }
    if (auto jumped = EmitJumpIf(offset_reg, JumpCondition::IfFalse, *emit_row);
        !jumped.has_value()) {
      return jumped;
    }
    if (auto dec = Append(BinaryInstruction{
            .operation = BinaryOperation::Subtract,
            .left = offset_reg,
            .right = one_reg,
            .output = offset_reg,
        });
        !dec.has_value()) {
      return dec;
    }
    if (auto skip = EmitJump(*run_step); !skip.has_value()) {
      return skip;
    }
    if (auto bound = BindLabel(*emit_row); !bound.has_value()) {
      return bound;
    }
  }

  // Emit popped row to output_relation.
  auto out_inserted = CreateLabel();
  if (!out_inserted.has_value()) {
    return std::unexpected(out_inserted.error());
  }
  if (auto ins = ConvertProgramResult(
          AssumeValue(builder_).EmitInsertRelation(output_relation, regs.row_base,
                                                   static_cast<std::uint32_t>(col_count),
                                                   RelationInsertMode::KeepExisting, *out_inserted),
          "unable to emit recursive output row insertion");
      !ins.has_value()) {
    return std::unexpected(ins.error());
  }
  if (auto bound = BindLabel(*out_inserted); !bound.has_value()) {
    return bound;
  }

  if (has_limit) {
    const RegisterId limit_reg = AssumeValue(regs.limit_reg);
    const RegisterId one_reg = AssumeValue(regs.one_reg);
    const RegisterId neg_limit_reg = AssumeValue(regs.neg_limit_reg);
    if (auto unlimited = EmitJumpIf(neg_limit_reg, JumpCondition::IfTrue, *run_step);
        !unlimited.has_value()) {
      return unlimited;
    }
    if (auto dec = Append(BinaryInstruction{
            .operation = BinaryOperation::Subtract,
            .left = limit_reg,
            .right = one_reg,
            .output = limit_reg,
        });
        !dec.has_value()) {
      return dec;
    }
    if (auto reached = EmitJumpIf(limit_reg, JumpCondition::IfFalse, *loop_done);
        !reached.has_value()) {
      return reached;
    }
  }

  if (auto bound = BindLabel(*run_step); !bound.has_value()) {
    return bound;
  }

  // For each recursive step arm, either bind regs.row_base directly (zero cur_relation traffic)
  // or populate its dedicated 1-row R_cur, run the arm sinking rows into queue_sink, and reset.
  if (auto stepped = EmitRecursiveStepArms(rec, regs, relations, queue_sink, col_count,
                                           direct_working_arms, hoisted_arm_cursors);
      !stepped.has_value()) {
    return stepped;
  }
  if (auto jumped = EmitJump(*loop_top); !jumped.has_value()) {
    return jumped;
  }

  if (auto bound = BindLabel(*loop_done); !bound.has_value()) {
    return bound;
  }
  for (const auto& arm_cursors : std::views::reverse(hoisted_arm_cursors)) {
    for (const CursorId c : std::views::reverse(arm_cursors)) {
      if (auto closed = Append(CloseCursorInstruction{.cursor = c}); !closed.has_value()) {
        return closed;
      }
    }
  }
  for (const RelationId cur_relation : relations.cur_relations) {
    if (auto closed = Append(CloseRelationInstruction{.relation = cur_relation});
        !closed.has_value()) {
      return closed;
    }
  }
  if (auto closed = Append(CloseRelationInstruction{.relation = queue_relation});
      !closed.has_value()) {
    return closed;
  }
  if (seen_relation.has_value()) {
    if (auto closed = Append(CloseRelationInstruction{.relation = *seen_relation});
        !closed.has_value()) {
      return closed;
    }
  }
  return BindLabel(*done);
}

LoweringResult<void> PlanLowerer::EmitMaterializedQuery(PlanLowerer& parent, RelationId relation) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    return std::unexpected(InternalFailure("materialized query has an invalid destination"));
  }
  if (bound_select_->query().recursive != nullptr) {
    return EmitRecursiveMaterialization(parent, relation);
  }
  if (bound_select_->query().window != nullptr) {
    return EmitWindowMaterialization(parent, relation);
  }
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated derived query has an invalid lexical parent"));
    }
    const auto binding = parent.CurrentReadEmissionBinding();
    if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
        *lexical_parent_ != binding) {
      return std::unexpected(
          InternalFailure("native query is reused across different lexical read bindings"));
    }
    lexical_parent_ = binding;
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  struct RestoreMaterializedTarget {
    std::optional<RelationId>& slot;
    std::optional<RelationId> previous;
    ~RestoreMaterializedTarget() { slot = previous; }
  };
  const RestoreMaterializedTarget restore{
      .slot = materialized_target_,
      .previous = std::exchange(materialized_target_, relation),
  };
  return EmitNestedQueryBody();
}

LoweringResult<void> PlanLowerer::EmitHashJoinBuildQuery(PlanLowerer& parent,
                                                         HashJoinBuildTarget target) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    return std::unexpected(InternalFailure("hash-join build query has an invalid destination"));
  }
  if (bound_select_->query().recursive != nullptr || bound_select_->query().window != nullptr) {
    return std::unexpected(
        InternalFailure("recursive or window query cannot use direct hash-join build"));
  }
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(
          InternalFailure("correlated derived query has an invalid lexical parent"));
    }
    const auto binding = parent.CurrentReadEmissionBinding();
    if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
        *lexical_parent_ != binding) {
      return std::unexpected(
          InternalFailure("native query is reused across different lexical read bindings"));
    }
    lexical_parent_ = binding;
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  struct RestoreHashJoinBuildTarget {
    std::optional<HashJoinBuildTarget>& slot;
    std::optional<HashJoinBuildTarget> previous;
    ~RestoreHashJoinBuildTarget() { slot = previous; }
  };
  const RestoreHashJoinBuildTarget restore{
      .slot = hash_join_build_target_,
      .previous = std::exchange(hash_join_build_target_, target),
  };
  return EmitNestedQueryBody();
}

LoweringResult<void> PlanLowerer::EmitDecorrelatedHashJoinBuild(DecorrelatedBuildTarget target) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Materialized) {
    return std::unexpected(
        InternalFailure("decorrelated hash-join build query has an invalid destination"));
  }
  if (bound_select_->query().recursive != nullptr || bound_select_->query().window != nullptr ||
      !bound_select_->query().captures.empty()) {
    return std::unexpected(
        InternalFailure("decorrelated hash-join build query has unsupported structure"));
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  struct RestoreDecorrelatedBuildTarget {
    std::optional<DecorrelatedBuildTarget>& slot;
    std::optional<DecorrelatedBuildTarget> previous;
    ~RestoreDecorrelatedBuildTarget() { slot = previous; }
  };
  const RestoreDecorrelatedBuildTarget restore{
      .slot = decorrelated_build_target_,
      .previous = std::exchange(decorrelated_build_target_, target),
  };
  return EmitNestedQueryBody();
}

LoweringResult<void> PlanLowerer::EmitMembershipQuery(PlanLowerer& parent, RelationId relation,
                                                      TypeAffinity affinity) {
  if (bound_select_ == nullptr ||
      bound_select_->query().destination != BoundQueryDestination::Membership) {
    return std::unexpected(InternalFailure("membership query has an invalid destination"));
  }
  if (bound_select_->query().output_columns.size() != 1U) {
    return std::unexpected(UnsupportedFailure(
        "sub-select returns " + std::to_string(bound_select_->query().output_columns.size()) +
        " columns - expected 1"));
  }
  if (!bound_select_->query().captures.empty()) {
    if (parent.bound_select_ == nullptr ||
        bound_select_->query().parent != parent.bound_select_->query().id) {
      return std::unexpected(InternalFailure("correlated IN query has an invalid lexical parent"));
    }
    const auto binding = parent.CurrentReadEmissionBinding();
    if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
        *lexical_parent_ != binding) {
      return std::unexpected(
          InternalFailure("native query is reused across different lexical read bindings"));
    }
    lexical_parent_ = binding;
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  struct RestoreMembershipTarget {
    std::optional<MembershipTarget>& slot;
    std::optional<MembershipTarget> previous;
    ~RestoreMembershipTarget() { slot = previous; }
  };
  const RestoreMembershipTarget restore{
      .slot = membership_target_,
      .previous = std::exchange(membership_target_,
                                MembershipTarget{.relation = relation, .affinity = affinity}),
  };
  return EmitNestedQueryBody();
}

LoweringResult<void> PlanLowerer::EmitInlineQuery(PlanLowerer& parent) {
  if (bound_select_->query().parent != parent.bound_select_->query().id) {
    return std::unexpected(InternalFailure("inline query has an invalid lexical parent"));
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  const auto binding = parent.CurrentReadEmissionBinding();
  if (native_compound_root_.has_value() && lexical_parent_.has_value() &&
      *lexical_parent_ != binding) {
    return std::unexpected(
        InternalFailure("native query is reused across different lexical read bindings"));
  }
  lexical_parent_ = binding;
  return EmitNestedQueryBody();
}

}  // namespace modern_sqlite::lowering_detail
