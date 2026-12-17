#include <ranges>

#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_internal {

LoweringFailure RecordFailure(LoweringErrorSlot& slot, PlanLoweringError error) {
  slot.error = std::move(error);
  return LoweringFailure{};
}

LoweringFailure RecordInternalFailure(LoweringErrorSlot& slot, std::string_view detail) {
  slot.error = PlanLoweringError{
      .code = PlanLoweringErrorCode::InternalInvariant,
      .detail = std::string{detail},
  };
  return LoweringFailure{};
}

LoweringFailure RecordUnsupportedFailure(LoweringErrorSlot& slot, std::string_view detail) {
  slot.error = PlanLoweringError{
      .code = PlanLoweringErrorCode::UnsupportedPlan,
      .detail = std::string{detail},
  };
  return LoweringFailure{};
}

LoweringFailure RecordProgramFailure(LoweringErrorSlot& slot, ProgramError error,
                                     std::string_view detail) {
  slot.error = PlanLoweringError{
      .code = error.base_error_code() == ErrorCode::TooLarge
                  ? PlanLoweringErrorCode::ResourceLimit
                  : PlanLoweringErrorCode::InternalInvariant,
      .cause = error,
      .detail = std::string{detail},
  };
  return LoweringFailure{};
}

LoweringFailure RecordBoundValueFailure(LoweringErrorSlot& slot, PlanLoweringErrorCode code,
                                        BindError error) {
  std::string detail = error.detail;
  slot.error = PlanLoweringError{
      .code = code,
      .cause = std::make_shared<const BindError>(std::move(error)),
      .detail = std::move(detail),
  };
  return LoweringFailure{};
}

PlanLoweringError TakeRecordedFailure(LoweringErrorSlot& slot) noexcept {
  assert(slot.error.has_value());
  if (slot.error.has_value()) {
    PlanLoweringError out = std::move(*slot.error);
    slot.error.reset();
    return out;
  }
  return PlanLoweringError{
      .code = PlanLoweringErrorCode::InternalInvariant,
  };
}

LoweringResult<RowIdTraversal> ResolveRowIdTraversal(LoweringErrorSlot& error_slot,
                                                     const PhysicalRowIdRangeNode& range) {
  if (!range.lower.has_value() && !range.upper.has_value()) {
    return std::unexpected(RecordInternalFailure(error_slot, "rowid range has no bound"));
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

LoweringResult<void> EmitRowIdTraversalEndCheck(ProgramBuilder& builder,
                                                LoweringErrorSlot& error_slot,
                                                const RowIdTraversal& traversal, CursorId cursor,
                                                RegisterId end_key, RegisterId rowid,
                                                RegisterId comparison, SymbolId binary, Label end) {
  assert(traversal.end != nullptr);
  constexpr std::string_view kFailure = "unable to append a bytecode instruction";
  if (auto read = builder.Append(ReadRowIdInstruction{.cursor = cursor, .output = rowid});
      !read.has_value()) [[unlikely]] {
    return std::unexpected(RecordProgramFailure(error_slot, read.error(), kFailure));
  }
  if (auto compared = builder.Append(CompareInstruction{
          .comparison = traversal.end_comparison,
          .affinity = TypeAffinity::Numeric,
          .collation = binary,
          .left = rowid,
          .right = end_key,
          .output = comparison,
      });
      !compared.has_value()) [[unlikely]] {
    return std::unexpected(RecordProgramFailure(error_slot, compared.error(), kFailure));
  }
  if (auto jumped = builder.EmitJumpIf(comparison, JumpCondition::IfTrueOrNull, end);
      !jumped.has_value()) [[unlikely]] {
    return std::unexpected(
        RecordProgramFailure(error_slot, jumped.error(), kEmitConditionalJumpFailureDetail));
  }
  return {};
}

LoweringResult<IndexTraversal> ResolveIndexTraversal(LoweringErrorSlot& error_slot,
                                                     const PhysicalIndexScanNode& index,
                                                     const CatalogSnapshot& catalog) {
  if (index.two_pass_null_order) {
    if (index.range.has_value() || index.index.value >= catalog.indexes().size()) {
      return std::unexpected(
          RecordInternalFailure(error_slot, "two-pass index ordering has invalid metadata"));
    }
    const CatalogIndex& definition = catalog.index(index.index);
    if (index.equalities.size() >= definition.terms.size()) {
      return std::unexpected(
          RecordInternalFailure(error_slot, "two-pass index ordering has no unconstrained key"));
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
      return std::unexpected(
          RecordInternalFailure(error_slot, "index range table ID is out of range"));
    }
    const CatalogTable& table = catalog.table(index.table);
    if (!index.range->is_expression && index.range->column.value >= table.columns.size()) {
      return std::unexpected(
          RecordInternalFailure(error_slot, "index range column ID is out of range"));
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

LoweringResult<void> EmitIndexTableLookup(ProgramBuilder& builder, LoweringErrorSlot& error_slot,
                                          IndexTableLookupCursors cursors, RegisterId rowid,
                                          bool open_table, std::uint32_t without_rowid_pk_count) {
  const CursorId index_cursor = cursors.index;
  const CursorId table_cursor = cursors.table;
  constexpr std::string_view kFailure = "unable to append a bytecode instruction";
  if (without_rowid_pk_count > 0U) {
    for (std::uint32_t field = 0U; field < without_rowid_pk_count; ++field) {
      if (auto read = builder.Append(ReadFieldInstruction{
              .cursor = index_cursor,
              .field = CursorFieldId{field},
              .output = RegisterId{rowid.value() + field},
          });
          !read.has_value()) [[unlikely]] {
        return std::unexpected(RecordProgramFailure(error_slot, read.error(), kFailure));
      }
    }
    if (open_table) {
      if (auto opened = builder.Append(OpenReadCursorInstruction{.cursor = table_cursor});
          !opened.has_value()) [[unlikely]] {
        return std::unexpected(RecordProgramFailure(error_slot, opened.error(), kFailure));
      }
    }
    if (auto sought = builder.Append(SeekTableRowIdInstruction{
            .cursor = table_cursor,
            .key = rowid,
            .without_rowid_pk_count = without_rowid_pk_count,
        });
        !sought.has_value()) [[unlikely]] {
      return std::unexpected(RecordProgramFailure(error_slot, sought.error(), kFailure));
    }
    return {};
  }
  if (auto read = builder.Append(ReadFieldInstruction{
          .cursor = index_cursor,
          .field = CursorFieldId{0},
          .output = rowid,
      });
      !read.has_value()) [[unlikely]] {
    return std::unexpected(RecordProgramFailure(error_slot, read.error(), kFailure));
  }
  if (open_table) {
    if (auto opened = builder.Append(OpenReadCursorInstruction{.cursor = table_cursor});
        !opened.has_value()) [[unlikely]] {
      return std::unexpected(RecordProgramFailure(error_slot, opened.error(), kFailure));
    }
  }
  if (auto sought = builder.Append(SeekTableRowIdInstruction{
          .cursor = table_cursor,
          .key = rowid,
      });
      !sought.has_value()) [[unlikely]] {
    return std::unexpected(RecordProgramFailure(error_slot, sought.error(), kFailure));
  }
  return {};
}

}  // namespace modern_sqlite::lowering_internal

namespace modern_sqlite::lowering_detail {

PlanLowerer::PlanLowerer(const PhysicalPlan& plan, ProgramLimits limits,
                         StatementLoweringState& state, BoundQueryId query) noexcept
    : PlanLowerer(PhysicalQueryView{plan, query}, limits, state) {
  read_owner_ = &plan;
}

PlanLowerer::PlanLowerer(PhysicalQueryView plan, ProgramLimits limits,
                         StatementLoweringState& state) noexcept
    : LoweringErrorContext(state.error_slot),
      read_query_(plan),
      logical_query_(plan.logical_plan()),
      bound_query_(logical_query_->bound_select()),
      read_plan_(&*read_query_),
      logical_plan_(&*logical_query_),
      bound_select_(&*bound_query_),
      expressions_(bound_select_->expressions()),
      parameters_(bound_select_->parameters()),
      collations_(bound_select_->collations()),
      functions_(bound_select_->functions()),
      aggregate_functions_(bound_select_->aggregate_functions()),
      aggregate_invocations_(bound_select_->aggregate_invocations()),
      source_columns_(bound_select_->source_columns()),
      limits_(limits),
      statement_(state),
      next_register_(state.next_register),
      expression_register_blocks_(state.expression_register_blocks),
      builder_(state.builder),
      literal_constants_(state.literal_constants),
      null_constant_(state.null_constant),
      zero_constant_(state.zero_constant),
      one_constant_(state.one_constant),
      maximum_integer_constant_(state.maximum_integer_constant),
      collation_symbols_(state.collation_symbols),
      function_symbols_(state.function_symbols),
      aggregate_function_symbols_(state.aggregate_function_symbols),
      binary_symbol_(state.binary_symbol) {
  if (!bound_select_->query_cores().empty()) {
    if (const auto* core = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
        core != nullptr) {
      active_source_column_begin_ = core->source_column_begin;
      active_source_column_count_ = core->source_column_count;
    }
  }
}

PlanLowerer::PlanLowerer(const PhysicalMutationPlan& plan, ProgramLimits limits,
                         StatementLoweringState& state, MutationDdlState& mutation_state) noexcept
    : LoweringErrorContext(state.error_slot),
      mutation_plan_(&plan),
      limits_(limits),
      statement_(state),
      next_register_(state.next_register),
      expression_register_blocks_(state.expression_register_blocks),
      builder_(state.builder),
      literal_constants_(state.literal_constants),
      null_constant_(state.null_constant),
      zero_constant_(state.zero_constant),
      one_constant_(state.one_constant),
      maximum_integer_constant_(state.maximum_integer_constant),
      collation_symbols_(state.collation_symbols),
      function_symbols_(state.function_symbols),
      aggregate_function_symbols_(state.aggregate_function_symbols),
      binary_symbol_(state.binary_symbol),
      mut_(&mutation_state) {
  statement_.write_statement = true;
  if (const BoundSelect* owner = plan.logical_plan().query_owner(); owner != nullptr) {
    aggregate_functions_ = owner->aggregate_functions();
    aggregate_invocations_ = owner->aggregate_invocations();
  }
  bound_insert_ = std::get_if<BoundInsert>(&plan.logical_plan().bound_statement());
  if (bound_insert_ != nullptr) {
    expressions_ = bound_insert_->expressions();
    parameters_ = bound_insert_->parameters();
    collations_ = bound_insert_->collations();
    functions_ = bound_insert_->functions();
    source_columns_ = bound_insert_->source_columns();
    return;
  }
  bound_delete_ = std::get_if<BoundDelete>(&plan.logical_plan().bound_statement());
  if (bound_delete_ != nullptr) {
    expressions_ = bound_delete_->expressions();
    parameters_ = bound_delete_->parameters();
    collations_ = bound_delete_->collations();
    functions_ = bound_delete_->functions();
    source_columns_ = bound_delete_->source_columns();
    return;
  }
  bound_update_ = std::get_if<BoundUpdate>(&plan.logical_plan().bound_statement());
  if (bound_update_ != nullptr) {
    expressions_ = bound_update_->expressions();
    parameters_ = bound_update_->parameters();
    collations_ = bound_update_->collations();
    functions_ = bound_update_->functions();
    source_columns_ = bound_update_->source_columns();
    return;
  }
  bound_create_ = std::get_if<BoundCreateTable>(&plan.logical_plan().bound_statement());
  bound_create_index_ = std::get_if<BoundCreateIndex>(&plan.logical_plan().bound_statement());
  if (bound_create_index_ != nullptr && bound_create_index_->query_owner() != nullptr) {
    const BoundSelect& owner = *bound_create_index_->query_owner();
    expressions_ = owner.expressions();
    parameters_ = owner.parameters();
    collations_ = owner.collations();
    functions_ = owner.functions();
    source_columns_ = owner.source_columns();
  }
  bound_schema_ddl_ = std::get_if<BoundSchemaDdl>(&plan.logical_plan().bound_statement());
  bound_analyze_ = std::get_if<BoundAnalyze>(&plan.logical_plan().bound_statement());
}

LowerPlanResult PlanLowerer::Run() {
  auto built = read_plan_ != nullptr ? RunRead() : RunMutation();
  if (!built.has_value()) {
    return std::unexpected(TakeFailure());
  }
  return std::move(*built);
}

LoweringResult<void> PlanLowerer::PrepareReadLayout() {
  if (bound_select_->catalog() == nullptr) {
    return std::unexpected(InternalFailure("bound SELECT does not retain a catalog"));
  }
  if (const auto& recursive = bound_select_->query().recursive; recursive != nullptr) {
    if (auto initialized = BeginExpressionRegisterLayout(); !initialized.has_value()) {
      return initialized;
    }
    const std::size_t col_count = bound_select_->query().output_columns.size();
    const std::size_t order_count = recursive->order_by.size();
    if (col_count == 0U || order_count + col_count >= kMaximumRecordFieldCount) {
      return std::unexpected(InternalFailure("recursive CTE column layout is invalid"));
    }
    auto row_base = AllocateRegisters(col_count);
    if (!row_base.has_value()) {
      return std::unexpected(row_base.error());
    }
    RecursiveRegisters regs{.row_base = *row_base};
    if (order_count > 0U) {
      auto enqueue_base = AllocateRegisters(order_count + col_count);
      if (!enqueue_base.has_value()) {
        return std::unexpected(enqueue_base.error());
      }
      regs.enqueue_base = *enqueue_base;
    }
    if (recursive->limit.has_value()) {
      auto limit_reg = AllocateRegisters(1);
      auto zero_reg = AllocateRegisters(1);
      auto one_reg = AllocateRegisters(1);
      auto cmp_reg = AllocateRegisters(1);
      auto neg_limit_reg = AllocateRegisters(1);
      if (!limit_reg.has_value()) {
        return std::unexpected(limit_reg.error());
      }
      if (!zero_reg.has_value()) {
        return std::unexpected(zero_reg.error());
      }
      if (!one_reg.has_value()) {
        return std::unexpected(one_reg.error());
      }
      if (!cmp_reg.has_value()) {
        return std::unexpected(cmp_reg.error());
      }
      if (!neg_limit_reg.has_value()) {
        return std::unexpected(neg_limit_reg.error());
      }
      regs.limit_reg = *limit_reg;
      regs.zero_reg = *zero_reg;
      regs.one_reg = *one_reg;
      regs.cmp_reg = *cmp_reg;
      regs.neg_limit_reg = *neg_limit_reg;
      if (recursive->limit->offset.has_value()) {
        auto offset_reg = AllocateRegisters(1);
        if (!offset_reg.has_value()) {
          return std::unexpected(offset_reg.error());
        }
        regs.offset_reg = *offset_reg;
      }
    }
    recursive_registers_.emplace(regs);
    return FinishRegisterLayout();
  }
  if (bound_select_->query().window != nullptr) {
    return PrepareWindowLayout();
  }
  std::optional<PhysicalNodeId> compound_root;
  bool native = false;
  for (std::size_t index = 0; index < read_plan_->nodes().size(); ++index) {
    if (const auto* compound =
            std::get_if<PhysicalCompoundNode>(&read_plan_->nodes()[index].payload)) {
      compound_root = PhysicalNodeId{static_cast<std::uint32_t>(index)};
      native = native || compound->strategy == PhysicalCompoundStrategy::OrderedMerge;
    }
  }
  if (native) {
    native_compound_root_ = compound_root;
  }
  const bool has_aggregate = std::ranges::any_of(read_plan_->nodes(), [](const PhysicalNode& node) {
    return std::holds_alternative<PhysicalAggregateNode>(node.payload);
  });
  const bool advanced_aggregate =
      has_aggregate &&
      (bound_select_->query_cores().size() != 1U || !bound_select_->compound_operators().empty() ||
       (std::holds_alternative<BoundSelectCore>(bound_select_->query_cores().front()) &&
        (std::get<BoundSelectCore>(bound_select_->query_cores().front()).quantifier ==
             SelectQuantifier::Distinct ||
         std::get<BoundSelectCore>(bound_select_->query_cores().front()).table_sources.size() >
             1U)));
  LoweringResult<void> inspected =
      has_aggregate && !advanced_aggregate ? InspectAggregatePlan() : InspectPlan();
  if (!inspected.has_value()) {
    return std::unexpected(inspected.error());
  }
  if (!native_compound_root_.has_value() && !streaming_cores_.empty() &&
      !bound_select_->order_by().empty()) {
    if (streaming_cores_.size() != 1U) {
      return std::unexpected(InternalFailure("ordered compound has no native producer tree"));
    }
    const StreamingCorePlan& core = streaming_cores_.front();
    if (core.projection != nullptr) {
      native_compound_root_ = PhysicalNodeId{core.projection->logical_projection.value()};
    } else if (core.values != nullptr && core.leaf != nullptr) {
      native_compound_root_ =
          PhysicalNodeId{static_cast<std::uint32_t>(core.leaf - read_plan_->nodes().data())};
    } else {
      return std::unexpected(InternalFailure("ordered source has no result producer"));
    }
  }
  read_plan_kind_ = native_compound_root_.has_value() ? ReadPlanKind::NativeCompound
                    : grouped_aggregate_query_        ? ReadPlanKind::GroupedAggregate
                    : global_aggregate_query_         ? ReadPlanKind::GlobalAggregate
                    : streaming_query_                ? ReadPlanKind::Streaming
                    : distinct_ != nullptr            ? ReadPlanKind::Distinct
                                                      : ReadPlanKind::Ordinary;
  LoweringResult<void> layout = native_compound_root_.has_value() ? BuildNativeRegisterLayout()
                                : streaming_aggregate_query_
                                    ? BuildStreamingAggregateRegisterLayout()
                                : grouped_aggregate_query_ ? BuildGroupedAggregateRegisterLayout()
                                : global_aggregate_query_  ? BuildGlobalAggregateRegisterLayout()
                                : streaming_query_         ? BuildStreamingRegisterLayout()
                                : distinct_ != nullptr     ? BuildDistinctRegisterLayout()
                                                           : BuildReadRegisterLayout();
  if (!layout.has_value()) {
    return std::unexpected(layout.error());
  }
  return {};
}

bool PlanLowerer::RequiresReadSnapshot() const noexcept {
  if (bound_select_->query().recursive != nullptr || bound_select_->query().window != nullptr) {
    return false;
  }
  const bool has_persistent_source =
      std::ranges::any_of(bound_select_->table_sources(), [](const BoundTableSource& source) {
        return source.kind != BoundSourceKind::Subquery &&
               source.kind != BoundSourceKind::RecursiveWorkingTable &&
               source.kind != BoundSourceKind::VirtualTable;
      });
  return streaming_requires_snapshot_ || (!streaming_query_ && has_persistent_source);
}

const BoundSelect* PlanLowerer::QueryOwner() const noexcept {
  return bound_select_ != nullptr ? &bound_select_->owner()
                                  : mutation_plan_->logical_plan().query_owner();
}

LoweringResult<bool> PlanLowerer::PrepareSubqueryFrames() {
  const BoundSelect* owner = QueryOwner();
  if (owner == nullptr || owner->query_count() <= 1U) {
    return false;
  }
  const std::size_t nested_count = owner->query_count() - 1U;
  bool any_active = false;
  for (std::size_t index = 0; index < nested_count; ++index) {
    const BoundQuery& q = owner->query(BoundQueryId{static_cast<std::uint32_t>(index + 1U)});
    if (!q.elided && !q.decorrelation_helper) {
      any_active = true;
      break;
    }
  }
  if (!any_active) {
    return false;
  }
  auto& children = statement_.query_frames;
  children.reserve(nested_count);
  statement_.subqueries.resize(nested_count);

  // Determine active nested queries: skip elided queries, skip correlated originals when
  // decorrelation is selected, and skip unused decorrelation helper queries.
  std::uint64_t inline_active = 0U;
  std::uint64_t inline_helper = 0U;
  std::vector<std::uint8_t> overflow_active;
  std::vector<std::uint8_t> overflow_helper;
  if (nested_count > 64U) {
    overflow_active.assign(nested_count, 0U);
    overflow_helper.assign(nested_count, 0U);
  }
  const auto set_flag = [](std::uint64_t& mask, std::vector<std::uint8_t>& overflow,
                           std::size_t idx, bool value) noexcept {
    if (idx < 64U) {
      if (value) {
        mask |= std::uint64_t{1U} << idx;
      } else {
        mask &= ~(std::uint64_t{1U} << idx);
      }
    } else {
      overflow[idx] = value ? std::uint8_t{1U} : std::uint8_t{0U};
    }
  };
  const auto get_flag = [](std::uint64_t mask, const std::vector<std::uint8_t>& overflow,
                           std::size_t idx) noexcept -> bool {
    return idx < 64U ? ((mask & (std::uint64_t{1U} << idx)) != 0U) : (overflow[idx] != 0U);
  };
  std::vector<BoundQueryId> decorrelated_queries;
  for (std::size_t index = 0; index < nested_count; ++index) {
    const BoundQueryId id{static_cast<std::uint32_t>(index + 1U)};
    const BoundQuery& q = owner->query(id);
    if (q.elided || q.decorrelation_helper) {
      continue;
    }
    if (q.decorrelated.has_value() && read_owner_ != nullptr &&
        read_owner_->query_plan(id).use_decorrelated) {
      const BoundQueryId bq_id = q.decorrelated->build_query;
      if (bq_id.value() == 0U || bq_id.value() > nested_count) {
        return std::unexpected(InternalFailure("decorrelated build query id is out of range"));
      }
      set_flag(inline_helper, overflow_helper, bq_id.value() - 1U, true);
      decorrelated_queries.push_back(id);
      continue;
    }
    set_flag(inline_active, overflow_active, index, true);
  }
  for (std::size_t index = 0; index < nested_count; ++index) {
    if (get_flag(inline_helper, overflow_helper, index)) {
      set_flag(inline_active, overflow_active, index, true);
    }
  }

  // Allocate probe & build registers for active decorrelated subqueries.
  for (const BoundQueryId id : decorrelated_queries) {
    const BoundDecorrelatedSubquery& plan = AssumeValue(owner->query(id).decorrelated);
    const std::size_t key_count = plan.keys.size();
    const std::size_t build_width =
        key_count + (plan.kind == BoundDecorrelationKind::Exists ? 0U : 1U);
    auto probe_keys = AllocateRegisters(key_count);
    if (!probe_keys.has_value()) {
      return std::unexpected(probe_keys.error());
    }
    auto build_rec = AllocateRegisters(build_width);
    if (!build_rec.has_value()) {
      return std::unexpected(build_rec.error());
    }
    statement_.subqueries[id.value() - 1U].decorrelated = DecorrelatedSubqueryBinding{
        .build_query = plan.build_query,
        .hash_join = HashJoinId{0},
        .probe_key_first = *probe_keys,
        .build_record_first = *build_rec,
        .hash_join_added = false,
    };
  }

  bool snapshot = false;
  for (std::size_t index = 0; index < nested_count; ++index) {
    const BoundQueryId id{static_cast<std::uint32_t>(index + 1U)};
    if (!get_flag(inline_active, overflow_active, index)) {
      children.push_back(nullptr);
      continue;
    }
    if (!owner->query(id).decorrelation_helper) {
      auto registers = AllocateRegisters(1);
      if (!registers.has_value()) {
        return std::unexpected(registers.error());
      }
      statement_.subqueries[index].result = *registers;
    }
    const PhysicalQueryView query =
        read_owner_ != nullptr
            ? PhysicalQueryView{*read_owner_, id}
            : PhysicalQueryView{
                  LogicalQueryView{*owner, mutation_plan_->logical_plan().query_plan(id)},
                  mutation_plan_->query_plan(id), mutation_plan_->options()};
    auto child = std::make_unique<PlanLowerer>(query, limits_, statement_);
    if (auto prepared = child->PrepareReadLayout(); !prepared.has_value()) {
      return std::unexpected(prepared.error());
    }
    snapshot = snapshot || child->RequiresReadSnapshot();
    children.push_back(std::move(child));
  }

  // Register each active decorrelated subquery on its lexical parent's PlanLowerer frame and
  // decide eager vs lazy build (eager once at open prevents duplicate build bytecode when a
  // subquery is referenced multiple times or inside dual-branch output lowering).
  const auto count_subquery_refs = [&](const BoundQuery& parent_q,
                                       BoundQueryId target_dq) -> std::size_t {
    if (parent_q.core_begin >= owner->query_cores().size()) {
      return 2U;
    }
    const auto* core = std::get_if<BoundSelectCore>(&owner->query_cores()[parent_q.core_begin]);
    if (core == nullptr) {
      return 2U;
    }
    if (core->aggregate.has_value() || (!parent_q.order_by.empty() && parent_q.limit.has_value())) {
      return 2U;
    }
    std::size_t refs = 0U;
    const auto scan_expr = [&](BoundExpressionId root) {
      struct Frame {
        BoundExpressionId id;
        std::size_t next_child = 0U;
      };
      compiler_detail::ContinuationStack<Frame, 8U> pending;
      Frame current{.id = root};
      while (refs < 2U) {
        if (current.id.value() >= owner->expressions().size()) {
          return;
        }
        const BoundExpression& expr = owner->expressions()[current.id.value()];
        if (current.next_child == 0U) {
          if (const auto* sub = std::get_if<BoundSubqueryExpression>(&expr.payload);
              sub != nullptr && sub->query == target_dq) {
            ++refs;
            if (refs >= 2U) {
              return;
            }
          }
        }
        const auto child = binder_detail::OrdinaryExpressionChild(expr, current.next_child);
        if (child.has_value()) {
          ++current.next_child;
          if (binder_detail::OrdinaryExpressionChild(expr, current.next_child).has_value()) {
            pending.Push(Frame{current});
          }
          current = Frame{.id = *child};
        } else if (pending.empty()) {
          return;
        } else {
          current = pending.Pop();
        }
      }
    };
    if (core->where.has_value()) {
      scan_expr(*core->where);
    }
    for (const BoundTableSource& ts : core->table_sources) {
      if (ts.on.has_value()) {
        scan_expr(*ts.on);
      }
    }
    for (const BoundResultColumn& col : core->result_columns) {
      scan_expr(col.expression);
    }
    for (const BoundOrderingTerm& ot : parent_q.order_by) {
      scan_expr(ot.expression);
    }
    return refs;
  };
  for (const BoundQueryId id : decorrelated_queries) {
    const std::optional<BoundQueryId> parent = owner->query(id).parent;
    if (!parent.has_value()) {
      return std::unexpected(InternalFailure("decorrelated subquery has no parent"));
    }
    const BoundQuery& parent_q = owner->query(*parent);
    if (count_subquery_refs(parent_q, id) > 1U) {
      if (auto& dec = statement_.subqueries[id.value() - 1U].decorrelated; dec.has_value()) {
        dec->eager_build = true;
      }
    }
    if (parent->value() == 0U) {
      owned_decorrelated_queries_.push_back(id);
    } else if (parent->value() <= children.size() && children[parent->value() - 1U] != nullptr) {
      children[parent->value() - 1U]->owned_decorrelated_queries_.push_back(id);
    }
  }
  return snapshot;
}

LoweringResult<void> PlanLowerer::PrepareMutationQueries() {
  auto prepared = PrepareSubqueryFrames();
  if (!prepared.has_value()) {
    return std::unexpected(prepared.error());
  }
  return FinishRegisterLayout();
}

LoweringResult<void> PlanLowerer::CreateStatementBuilder(CatalogVersion version) {
  const SchemaVersionRequirement schema_req{
      .schema_cookie = version.schema_cookie,
      .generation = version.generation,
  };
  const ProgramResourceCounts resource_counts{
      .registers = 0,
      .parameters = parameter_count_,
  };
  auto created =
      statement_.program_pool != nullptr
          ? statement_.program_pool->EmplaceBuilder(builder_, schema_req, resource_counts, limits_)
          : ProgramBuilder::EmplaceInto(builder_, schema_req, resource_counts, limits_);
  if (!created.has_value()) {
    return std::unexpected(ProgramFailure(created.error(), "unable to create bytecode builder"));
  }
  ProgramBuilder& builder = AssumeValue(builder_);
  if (auto registers = builder.AllocateRegisters(register_count_); !registers.has_value()) {
    return std::unexpected(
        ProgramFailure(registers.error(), "unable to allocate initial bytecode registers"));
  }
  const std::size_t est_insns = std::clamp<std::size_t>(
      8U + (expressions_.size() * 2U) + static_cast<std::size_t>(register_count_) +
          (aggregate_invocations_.size() * 16U) +
          (bound_select_ != nullptr ? bound_select_->owner().query_count() * 8U : 0U),
      12U, 512U);
  const std::size_t est_labels = std::clamp<std::size_t>(est_insns / 5U, 4U, 48U);
  std::size_t est_constants = 0U;
  for (const BoundExpression& expression : expressions_) {
    if (std::holds_alternative<BoundLiteralExpression>(expression.payload) ||
        std::holds_alternative<BoundLiteralTokenExpression>(expression.payload)) {
      ++est_constants;
    }
  }
  if (limit_ != nullptr || aggregate_program_ != nullptr || !streaming_cores_.empty()) {
    est_constants += 4U;
  }
  const std::size_t est_symbols =
      collations_.size() + functions_.size() + aggregate_functions_.size();
  std::size_t est_cursors = 0U;
  std::size_t est_write_cursors = 0U;
  if (bound_select_ != nullptr) {
    est_cursors = bound_select_->table_sources().size();
    if (index_scan_ != nullptr && !index_scan_->covering) {
      ++est_cursors;
    }
    for (const StreamingCorePlan& core : streaming_cores_) {
      for (const JoinedSourcePlan& joined : core.joined_sources) {
        if (joined.access != nullptr) {
          if (const auto* idx = std::get_if<PhysicalIndexScanNode>(&joined.access->payload);
              idx != nullptr && !idx->covering) {
            ++est_cursors;
          }
        }
      }
    }
  } else if (bound_insert_ != nullptr) {
    est_write_cursors = 1U + bound_insert_->target().indexes.size();
  } else if (bound_update_ != nullptr) {
    est_cursors = 1U;
    est_write_cursors = 1U + bound_update_->target().indexes.size();
  } else if (bound_delete_ != nullptr) {
    est_cursors = 1U;
    est_write_cursors = 1U + bound_delete_->target().indexes.size();
  }
  builder.HintEmissionCapacity(EmissionCapacityHint{
      .instructions = est_insns,
      .labels = est_labels,
      .constants = est_constants,
      .symbols = est_symbols,
      .cursors = est_cursors,
      .write_cursors = est_write_cursors,
      .aggregates = aggregate_invocations_.size(),
  });
  return {};
}

LoweringResult<std::vector<ResultColumnMetadata>> PlanLowerer::EmitReadToBuilder() {
  if (auto prepared = PrepareReadLayout(); !prepared.has_value()) {
    return std::unexpected(prepared.error());
  }
  auto nested_snapshot = PrepareSubqueryFrames();
  if (!nested_snapshot.has_value()) {
    return std::unexpected(nested_snapshot.error());
  }
  const bool snapshot = RequiresReadSnapshot() || *nested_snapshot;
  if (auto layout = FinishRegisterLayout(); !layout.has_value()) {
    return std::unexpected(layout.error());
  }

  const CatalogVersion version = bound_select_->catalog()->version();
  if (auto created = CreateStatementBuilder(version); !created.has_value()) {
    return std::unexpected(created.error());
  }

  if (snapshot) {
    auto required = ConvertProgramResult(AssumeValue(builder_).RequireDatabaseSnapshot(),
                                         "unable to require a database snapshot");
    if (!required.has_value()) {
      return std::unexpected(required.error());
    }
  }
  if (auto constants = AddBoundConstants(); !constants.has_value()) {
    return std::unexpected(constants.error());
  }
  if (auto symbols = AddBoundSymbols(); !symbols.has_value()) {
    return std::unexpected(symbols.error());
  }
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return std::unexpected(descriptors.error());
  }
  auto initialization = BeginInvocationValueInitialization();
  if (!initialization.has_value()) {
    return std::unexpected(initialization.error());
  }
  if (auto opened = EmitOpenDecorrelatedHashJoins(); !opened.has_value()) {
    return std::unexpected(opened.error());
  }
  if (auto emitted = EmitReadPlan(); !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  if (auto producers = EmitNativeCoroutineBodies(); !producers.has_value()) {
    return std::unexpected(producers.error());
  }
  if (auto bodies = EmitSubqueryBodies(); !bodies.has_value()) {
    return std::unexpected(bodies.error());
  }
  if (auto caches = EmitInvocationValueInitialization(*initialization); !caches.has_value()) {
    return std::unexpected(caches.error());
  }

  std::vector<ResultColumnMetadata> result_columns =
      statement_.program_pool != nullptr ? statement_.program_pool->TakeResultColumnsBuffer()
                                         : std::vector<ResultColumnMetadata>{};
  result_columns.reserve(bound_select_->result_columns().size());
  for (const BoundResultColumn& column : bound_select_->result_columns()) {
    ResultColumnMetadata& dst = result_columns.emplace_back();
    dst.name.assign(column.name);
    if (column.declared_type.has_value()) {
      dst.declared_type.emplace(*column.declared_type);
    }
    dst.affinity = column.affinity;
    if (column.database_name.has_value()) {
      dst.database_name.emplace(*column.database_name);
    }
    if (column.table_name.has_value()) {
      dst.table_name.emplace(*column.table_name);
    }
    if (column.origin_name.has_value()) {
      dst.origin_name.emplace(*column.origin_name);
    }
  }
  return result_columns;
}

LoweringResult<BytecodeProgram> PlanLowerer::RunRead() {
  auto cols = EmitReadToBuilder();
  if (!cols.has_value()) {
    return std::unexpected(cols.error());
  }
  auto built = ConvertProgramResult(std::move(AssumeValue(builder_)).Build(std::move(*cols)),
                                    "lowered bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return std::move(*built);
}

LowerPlanSharedResult PlanLowerer::RunReadShared() {
  auto cols = EmitReadToBuilder();
  if (!cols.has_value()) {
    return std::unexpected(TakeFailure());
  }
  auto built = ConvertProgramResult(
      statement_.program_pool != nullptr
          ? statement_.program_pool->BuildShared(std::move(AssumeValue(builder_)), std::move(*cols))
          : std::move(AssumeValue(builder_)).BuildShared(std::move(*cols)),
      "lowered bytecode failed verification");
  if (!built.has_value()) {
    return std::unexpected(TakeFailure());
  }
  return std::move(*built);
}

LoweringResult<void> PlanLowerer::AddReadDescriptors() {
  if (read_descriptors_added_) {
    return {};
  }
  auto added = BuildReadDescriptors();
  if (added.has_value()) {
    added = AddDecorrelatedHashJoinDescriptors();
  }
  if (added.has_value()) {
    read_descriptors_added_ = true;
  }
  return added;
}

LoweringResult<void> PlanLowerer::AddDecorrelatedHashJoinDescriptors() {
  if (owned_decorrelated_queries_.empty()) {
    return {};
  }
  const BoundSelect* owner = QueryOwner();
  if (owner == nullptr) {
    return std::unexpected(InternalFailure("decorrelated hash-join has no query owner"));
  }
  for (const BoundQueryId dq : owned_decorrelated_queries_) {
    const BoundQuery& q = owner->query(dq);
    if (!q.decorrelated.has_value()) {
      return std::unexpected(InternalFailure("owned decorrelated query lacks descriptor"));
    }
    const BoundDecorrelatedSubquery& plan = *q.decorrelated;
    auto& binding = statement_.subqueries[dq.value() - 1U].decorrelated;
    if (!binding.has_value()) {
      return std::unexpected(InternalFailure("owned decorrelated query lacks binding"));
    }
    if (binding->hash_join_added) {
      continue;
    }
    HashJoinDescriptor hj{
        .key_columns = {},
        .key_reject_null = {},
        .payload_field_count = plan.kind == BoundDecorrelationKind::Exists ? 0U : 1U,
        .check_deferred_overflow = plan.check_deferred_overflow,
    };
    hj.key_columns.reserve(plan.keys.size());
    hj.key_reject_null.reserve(plan.keys.size());
    for (const BoundDecorrelatedKey& key : plan.keys) {
      auto collation = CollationSymbol(key.collation);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      hj.key_columns.push_back(OrderingColumnMetadata{
          .collation = *collation,
          .order = BytecodeSortOrder::Ascending,
          .null_placement = BytecodeNullPlacement::First,
      });
      hj.key_reject_null.push_back(key.reject_null ? std::uint8_t{1U} : std::uint8_t{0U});
    }
    auto added_hj = ConvertProgramResult(AssumeValue(builder_).AddHashJoin(std::move(hj)),
                                         "unable to add decorrelated subquery hash-join");
    if (!added_hj.has_value()) {
      return std::unexpected(added_hj.error());
    }
    binding->hash_join = *added_hj;
    binding->hash_join_added = true;
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitOpenDecorrelatedHashJoins() {
  const BoundSelect* owner = QueryOwner();
  for (const BoundQueryId dq : owned_decorrelated_queries_) {
    const auto& binding = statement_.subqueries[dq.value() - 1U].decorrelated;
    if (!binding.has_value() || !binding->hash_join_added) {
      return std::unexpected(InternalFailure("decorrelated hash-join was not registered"));
    }
    auto opened = ConvertProgramResult(
        AssumeValue(builder_).Append(OpenHashJoinInstruction{.hash_join = binding->hash_join}),
        "unable to open decorrelated subquery hash-join");
    if (!opened.has_value()) {
      return std::unexpected(opened.error());
    }
    if (binding->eager_build) {
      if (owner == nullptr || dq.value() >= owner->query_count() ||
          binding->build_query.value() == 0U ||
          binding->build_query.value() > statement_.query_frames.size() ||
          statement_.query_frames[binding->build_query.value() - 1U] == nullptr) {
        return std::unexpected(InternalFailure("eager decorrelated hash-join resources invalid"));
      }
      const std::optional<BoundDecorrelatedSubquery>& dec_plan = owner->query(dq).decorrelated;
      if (!dec_plan.has_value()) {
        return std::unexpected(InternalFailure("eager decorrelated hash-join lacks plan"));
      }
      const BoundDecorrelatedSubquery& plan = *dec_plan;
      const DecorrelatedBuildTarget build_target{
          .hash_join = binding->hash_join,
          .record_first = binding->build_record_first,
          .plan = &plan,
      };
      if (auto built = statement_.query_frames[binding->build_query.value() - 1U]
                           ->EmitDecorrelatedHashJoinBuild(build_target);
          !built.has_value()) {
        return built;
      }
      if (auto sealed =
              ConvertProgramResult(AssumeValue(builder_).Append(
                                       SealHashJoinInstruction{.hash_join = binding->hash_join}),
                                   "unable to seal eager decorrelated subquery hash-join");
          !sealed.has_value()) {
        return std::unexpected(sealed.error());
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitCloseDecorrelatedHashJoins() {
  for (const BoundQueryId dq : std::views::reverse(owned_decorrelated_queries_)) {
    const auto& binding = statement_.subqueries[dq.value() - 1U].decorrelated;
    if (!binding.has_value() || !binding->hash_join_added) {
      return std::unexpected(InternalFailure("decorrelated hash-join was not registered"));
    }
    auto closed = ConvertProgramResult(
        AssumeValue(builder_).Append(CloseHashJoinInstruction{.hash_join = binding->hash_join}),
        "unable to close decorrelated subquery hash-join");
    if (!closed.has_value()) {
      return std::unexpected(closed.error());
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::BuildReadDescriptors() {
  if (native_compound_root_.has_value()) {
    return AddNativeReadDescriptors();
  }
  if (global_aggregate_query_ || grouped_aggregate_query_) {
    if (auto descriptors = AddGlobalAggregateDescriptors(); !descriptors.has_value()) {
      return std::unexpected(descriptors.error());
    }
    if (auto modifiers = AddAggregateModifierDescriptors(); !modifiers.has_value()) {
      return std::unexpected(modifiers.error());
    }
    if (grouped_aggregate_query_) {
      if (auto grouped = AddGroupedAggregateDescriptors(); !grouped.has_value()) {
        return std::unexpected(grouped.error());
      }
    }
  } else {
    if (streaming_aggregate_query_) {
      if (auto descriptors = AddStreamingAggregateDescriptors(); !descriptors.has_value()) {
        return std::unexpected(descriptors.error());
      }
    }
    if (streaming_query_) {
      if (auto descriptors = AddStreamingDescriptors(); !descriptors.has_value()) {
        return std::unexpected(descriptors.error());
      }
    } else if (distinct_ != nullptr) {
      if (auto descriptors = AddDistinctDescriptors(); !descriptors.has_value()) {
        return std::unexpected(descriptors.error());
      }
    } else if (auto ordering = AddOrderingDescriptors(); !ordering.has_value()) {
      return std::unexpected(ordering.error());
    }
  }
  if (!streaming_query_) {
    if (auto cursor = AddCursorDescriptor(); !cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::EmitReadPlan() {
  switch (read_plan_kind_) {
    case ReadPlanKind::Ordinary:
      return EmitPlan();
    case ReadPlanKind::Distinct:
      return EmitDistinctPlan();
    case ReadPlanKind::Streaming:
      return EmitStreamingPlan();
    case ReadPlanKind::GlobalAggregate:
      return EmitGlobalAggregatePlan();
    case ReadPlanKind::GroupedAggregate:
      return EmitGroupedAggregatePlan();
    case ReadPlanKind::NativeCompound:
      return EmitNativeCompoundPlan();
  }
  return std::unexpected(InternalFailure("query emission strategy is invalid"));
}

bool PlanLowerer::IsReachedFunctionRoot(const BoundExpression& expression) noexcept {
  return expression.properties.has_function_flag &&
         (std::holds_alternative<BoundScalarCallExpression>(expression.payload) ||
          std::holds_alternative<BoundCoalesceExpression>(expression.payload) ||
          std::holds_alternative<BoundConditionalExpression>(expression.payload) ||
          std::holds_alternative<BoundLikelihoodExpression>(expression.payload));
}

LoweringResult<std::optional<PlanLowerer::EntryConstantLabels>>
PlanLowerer::BeginInvocationValueInitialization() {
  statement_.has_function_once_candidates =
      std::ranges::any_of(expressions_, IsReachedFunctionRoot);
  const BoundSelect* owner = QueryOwner();
  bool has_active_subqueries = false;
  for (std::size_t idx = 0U; idx < statement_.query_frames.size(); ++idx) {
    if (statement_.query_frames[idx] == nullptr) {
      continue;
    }
    if (owner != nullptr &&
        owner->query(BoundQueryId{static_cast<std::uint32_t>(idx + 1U)}).decorrelation_helper) {
      continue;
    }
    has_active_subqueries = true;
    break;
  }
  if (!has_active_subqueries && !statement_.has_function_once_candidates) {
    return std::optional<EntryConstantLabels>{};
  }
  auto null = EnsureNullConstant();
  if (!null.has_value()) {
    return std::unexpected(null.error());
  }
  auto construction = CreateLabel();
  if (!construction.has_value()) {
    return std::unexpected(construction.error());
  }
  auto body = CreateLabel();
  if (!body.has_value()) {
    return std::unexpected(body.error());
  }
  if (auto jumped = EmitJump(*construction); !jumped.has_value()) {
    return std::unexpected(jumped.error());
  }
  if (auto bound = BindLabel(*body); !bound.has_value()) {
    return std::unexpected(bound.error());
  }
  return std::optional{EntryConstantLabels{.construction = *construction, .body = *body}};
}

LoweringResult<void> PlanLowerer::EmitInvocationValueInitialization(
    const std::optional<EntryConstantLabels>& labels) {
  if (!labels.has_value()) {
    return {};
  }
  if (auto bound = BindLabel(labels->construction); !bound.has_value()) {
    return bound;
  }
  auto null = EnsureNullConstant();
  if (!null.has_value()) {
    return std::unexpected(null.error());
  }
  const BoundSelect* owner = QueryOwner();
  for (std::size_t idx = 0U; idx < statement_.subqueries.size(); ++idx) {
    if (idx < statement_.query_frames.size() && statement_.query_frames[idx] == nullptr) {
      continue;
    }
    if (owner != nullptr &&
        owner->query(BoundQueryId{static_cast<std::uint32_t>(idx + 1U)}).decorrelation_helper) {
      continue;
    }
    const SubqueryCallBinding& call = statement_.subqueries[idx];
    if (auto initialized =
            Append(LoadConstantInstruction{.constant = *null, .output = call.result});
        !initialized.has_value()) {
      return initialized;
    }
  }
  for (const RegisterId result : statement_.once_expression_results) {
    if (auto initialized = Append(LoadConstantInstruction{.constant = *null, .output = result});
        !initialized.has_value()) {
      return initialized;
    }
  }
  return EmitJump(labels->body);
}

LoweringResult<void> PlanLowerer::EmitReadSubroutine() {
  const BoundQueryId query = bound_select_->query().id;
  SubqueryCallBinding& call = statement_.subqueries[query.value() - 1U];
  if (!call.subroutine.has_value()) {
    return {};
  }
  const RestoreConstantFactoring restore_factoring{
      .mode = statement_.constant_factoring,
      .previous = std::exchange(statement_.constant_factoring, call.factoring),
  };
  if (auto descriptors = AddReadDescriptors(); !descriptors.has_value()) {
    return descriptors;
  }
  if (auto entered = BeginPrivateExpressionScope(AssumeValue(call.subroutine));
      !entered.has_value()) {
    return entered;
  }
  const RestoreExpressionRegisterOwner restore{statement_};
  if (auto bound = BindLabel(AssumeValue(call.entry)); !bound.has_value()) {
    return bound;
  }
  auto ready = ConvertProgramResult(
      AssumeValue(builder_).EmitOnce(AssumeValue(call.once_site), AssumeValue(call.last)),
      "unable to emit a private query once gate");
  if (!ready.has_value()) {
    return std::unexpected(ready.error());
  }
  if (auto emitted = EmitNestedQueryBody(); !emitted.has_value()) {
    return emitted;
  }
  if (auto bound = BindLabel(AssumeValue(call.last)); !bound.has_value()) {
    return bound;
  }
  return Append(ReturnSubroutineInstruction{.subroutine = *call.subroutine});
}

LoweringResult<void> PlanLowerer::EmitSubqueryBodies() {
  for (const auto& child : statement_.query_frames) {
    if (child == nullptr) {
      continue;
    }
    if (auto emitted = child->EmitReadSubroutine(); !emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    if (auto producers = child->EmitNativeCoroutineBodies(); !producers.has_value()) {
      return producers;
    }
  }
  return EmitOriginalValuesOnceBodies();
}

LoweringResult<void> PlanLowerer::EmitOriginalValuesOnceBody(const OnceExpressionSite& site) {
  if (!site.callable.has_value() || statement_.once_generation != nullptr) {
    return std::unexpected(InternalFailure("original VALUES once definition is incomplete"));
  }
  const OnceCallable& callable = *site.callable;
  const RestoreConstantFactoring restore_factoring{
      .mode = statement_.constant_factoring,
      .previous = std::exchange(statement_.constant_factoring, ConstantFactoring::Disabled),
  };
  if (auto entered = BeginPrivateExpressionScope(callable.subroutine); !entered.has_value()) {
    return entered;
  }
  const RestoreExpressionRegisterOwner restore{statement_};
  if (auto bound = BindLabel(callable.entry); !bound.has_value()) {
    return bound;
  }
  auto ready = ConvertProgramResult(AssumeValue(builder_).EmitOnce(site.site, callable.last),
                                    "unable to emit an original VALUES once gate");
  if (!ready.has_value()) {
    return std::unexpected(ready.error());
  }
  if (auto emitted = EmitExpression(site.expression, site.result); !emitted.has_value()) {
    return emitted;
  }
  if (auto bound = BindLabel(callable.last); !bound.has_value()) {
    return bound;
  }
  return Append(ReturnSubroutineInstruction{.subroutine = callable.subroutine});
}

LoweringResult<void> PlanLowerer::EmitOriginalValuesOnceBodies() {
  if (!statement_.original_values_once.has_value()) {
    return {};
  }
  const BoundSelect* owner = QueryOwner();
  if (owner == nullptr) {
    return std::unexpected(InternalFailure("original VALUES definitions have no bound owner"));
  }
  const std::size_t result_count = statement_.once_expression_results.size();
  for (const auto& root : owner->native_values_generation_roots()) {
    const auto found = statement_.original_values_once->find(root.expression);
    if (found == statement_.original_values_once->end() || found->second.root != &root) {
      return std::unexpected(InternalFailure("original VALUES definition identity differs"));
    }
    const auto& sites = found->second.sites;
    const std::size_t site_count = sites.size();
    for (std::size_t index = 0; index < site_count; ++index) {
      const OnceExpressionSite site = sites[index];
      if (!site.callable.has_value() || site.callable->frame == nullptr) {
        return std::unexpected(InternalFailure("original VALUES callable has no emitter"));
      }
      if (auto emitted = site.callable->frame->EmitOriginalValuesOnceBody(site);
          !emitted.has_value()) {
        return emitted;
      }
      if (sites.size() != site_count || statement_.once_expression_results.size() != result_count) {
        return std::unexpected(
            InternalFailure("original VALUES definition generated another once site"));
      }
    }
  }
  return {};
}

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
  const std::size_t order_count = rec.order_by.size();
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
  if (!recursive_relations_.has_value()) {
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
        .collation = *binary,
        .order = BytecodeSortOrder::Ascending,
        .null_placement = BytecodeNullPlacement::First,
    });
    auto added_queue =
        ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(queue_desc)),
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
          .key_columns = {OrderingColumnMetadata{.collation = *binary}},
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
    recursive_relations_.emplace(RecursiveRelations{
        .queue_relation = *added_queue,
        .cur_relations = std::move(added_curs),
        .seen_relation = added_seen,
    });
  }
  const RecursiveRelations& relations = *recursive_relations_;
  const RelationId queue_relation = relations.queue_relation;
  const std::optional<RelationId> seen_relation = relations.seen_relation;

  auto done = CreateLabel();
  if (!done.has_value()) {
    return std::unexpected(done.error());
  }

  // Evaluate LIMIT / OFFSET before opening local relations so LIMIT 0 exits cleanly.
  const bool has_limit = limit.has_value();
  const std::optional<BoundExpressionId> offset_expr =
      limit.has_value() ? limit->offset : std::nullopt;
  const bool has_offset = offset_expr.has_value();
  if (limit.has_value()) {
    const RegisterId limit_reg = AssumeValue(regs.limit_reg);
    const RegisterId zero_reg = AssumeValue(regs.zero_reg);
    const RegisterId one_reg = AssumeValue(regs.one_reg);
    const RegisterId cmp_reg = AssumeValue(regs.cmp_reg);
    const RegisterId neg_limit_reg = AssumeValue(regs.neg_limit_reg);
    if (auto emitted = EmitExpression(limit->limit, limit_reg); !emitted.has_value()) {
      return emitted;
    }
    if (auto converted = Append(MustBeIntegerInstruction{.input = limit_reg, .output = limit_reg});
        !converted.has_value()) {
      return converted;
    }
    if (auto zero_jump = EmitJumpIf(limit_reg, JumpCondition::IfFalse, *done);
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
              .collation = *binary,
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
            .collation = *binary,
            .left = limit_reg,
            .right = zero_reg,
            .output = neg_limit_reg,
        });
        !compared.has_value()) {
      return compared;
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
  std::vector<bool> direct_working_arms(rec.step_queries.size(), false);
  std::vector<std::vector<CursorId>> hoisted_arm_cursors(rec.step_queries.size());
  for (std::size_t k = 0U; k < rec.step_queries.size(); ++k) {
    PlanLowerer& step_frame = *statement_.query_frames[rec.step_queries[k].value() - 1U];
    if (auto prep = step_frame.PrepareRecursiveStepDescriptors(*this, relations.cur_relations[k]);
        !prep.has_value()) {
      return prep;
    }
    direct_working_arms[k] = step_frame.CanUseDirectRecursiveWorkingRow();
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
  for (std::size_t k = 0U; k < rec.step_queries.size(); ++k) {
    const RelationId cur_relation = relations.cur_relations[k];
    const BoundQueryId step_query = rec.step_queries[k];
    if (direct_working_arms[k]) {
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

LoweringResult<void> PlanLowerer::EmitEphemeralSetCompound() {
  if (ephemeral_set_compound_ == nullptr || streaming_cores_.size() != 2U) {
    return std::unexpected(InternalFailure("ephemeral set compound requires two streaming cores"));
  }
  const PhysicalCompoundNode& compound = *ephemeral_set_compound_;
  const std::size_t col_count = bound_select_->result_columns().size();
  if (col_count == 0U || compound.collations.size() != col_count) {
    return std::unexpected(InternalFailure("ephemeral set compound collation width mismatch"));
  }
  const bool may_stop_early = HasLimit();
  const bool skip_right_if_left_empty = compound.operation != CompoundOperator::Union;
  const bool left_statically_empty =
      streaming_cores_[0].empty != nullptr && streaming_cores_[0].aggregate == nullptr;
  auto done = CreateLabel();
  auto left_done = CreateLabel();
  if (!done.has_value() || !left_done.has_value()) {
    return std::unexpected(InternalFailure("unable to allocate ephemeral set compound labels"));
  }

  OrderingRecordDescriptor rel_desc{
      .field_count = static_cast<std::uint32_t>(col_count),
      .key_field_count = static_cast<std::uint32_t>(col_count),
      .key_columns = {},
      .relation_purpose = RelationPurpose::Membership,
  };
  rel_desc.key_columns.reserve(col_count);
  for (const BoundCollationId cid : compound.collations) {
    auto sym = CollationSymbol(cid);
    if (!sym.has_value()) {
      return std::unexpected(sym.error());
    }
    rel_desc.key_columns.push_back(OrderingColumnMetadata{.collation = *sym});
  }
  auto set_rel = ConvertProgramResult(AssumeValue(builder_).AddRelation(rel_desc),
                                      "unable to declare compound set relation");
  if (!set_rel.has_value()) {
    return std::unexpected(set_rel.error());
  }
  std::optional<RelationId> out_rel;
  if (compound.operation == CompoundOperator::Intersect) {
    auto added_out = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(rel_desc)),
                                          "unable to declare compound intersect output relation");
    if (!added_out.has_value()) {
      return std::unexpected(added_out.error());
    }
    out_rel = *added_out;
  }

  if (auto lim = EmitLimitInitialization(*done); !lim.has_value()) {
    return lim;
  }
  if (skip_right_if_left_empty && !left_statically_empty) {
    if (!read_registers_->ephemeral_set_has_left.has_value()) {
      return std::unexpected(InternalFailure("ephemeral set compound lost nonempty flag register"));
    }
    auto zero = EnsureZeroConstant();
    if (!zero.has_value()) {
      return std::unexpected(zero.error());
    }
    if (auto init = Append(LoadConstantInstruction{
            .constant = *zero, .output = *read_registers_->ephemeral_set_has_left});
        !init.has_value()) {
      return init;
    }
  }
  if (auto opened = Append(OpenRelationInstruction{.relation = *set_rel}); !opened.has_value()) {
    return opened;
  }
  if (out_rel.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *out_rel}); !opened.has_value()) {
      return opened;
    }
  }

  const PhysicalLimitNode* const saved_limit = std::exchange(limit_, nullptr);
  const auto saved_dest = read_registers_->row_destination;
  const auto restore_guard = [&]() noexcept {
    limit_ = saved_limit;
    read_registers_->row_destination = saved_dest;
  };

  read_registers_->row_destination = SelectOutputContext{
      .sink =
          SetRelationOutputSink{
              .target = *set_rel,
              .mark_nonempty = (skip_right_if_left_empty && !left_statically_empty)
                                   ? read_registers_->ephemeral_set_has_left
                                   : std::nullopt,
          },
      .final_completion = *left_done,
  };
  if (auto left_st = EmitStreamingCore(streaming_cores_[0], *left_done); !left_st.has_value()) {
    restore_guard();
    return left_st;
  }
  if (auto bound = BindLabel(*left_done); !bound.has_value()) {
    restore_guard();
    return bound;
  }

  if (skip_right_if_left_empty && left_statically_empty) {
    restore_guard();
    const auto close_relations = [&]() -> LoweringResult<void> {
      if (out_rel.has_value()) {
        if (auto cl = Append(CloseRelationInstruction{.relation = *out_rel}); !cl.has_value()) {
          return cl;
        }
      }
      return Append(CloseRelationInstruction{.relation = *set_rel});
    };
    if (auto cl = close_relations(); !cl.has_value()) {
      return cl;
    }
    if (auto bound = BindLabel(*done); !bound.has_value()) {
      return bound;
    }
    return Append(HaltInstruction{});
  }
  auto right_done = CreateLabel();
  auto loop = CreateLabel();
  auto advance = CreateLabel();
  auto exhausted_close = CreateLabel();
  if (!right_done.has_value() || !loop.has_value() || !advance.has_value() ||
      !exhausted_close.has_value()) {
    restore_guard();
    return std::unexpected(InternalFailure("unable to allocate ephemeral set compound labels"));
  }
  std::optional<Label> positioned_close;
  if (may_stop_early) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      restore_guard();
      return std::unexpected(label.error());
    }
    positioned_close = *label;
  }
  std::optional<Label> writing_close;
  if (skip_right_if_left_empty) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      restore_guard();
      return std::unexpected(label.error());
    }
    writing_close = *label;
  }
  if (skip_right_if_left_empty) {
    if (auto skip = EmitJumpIf(*read_registers_->ephemeral_set_has_left, JumpCondition::IfFalse,
                               *writing_close);
        !skip.has_value()) {
      restore_guard();
      return skip;
    }
  }
  SetRelationOutputSink right_sink{};
  if (compound.operation == CompoundOperator::Except) {
    right_sink = SetRelationOutputSink{.target = *set_rel, .delete_mode = true};
  } else if (out_rel.has_value()) {
    right_sink = SetRelationOutputSink{.target = *out_rel, .intersect_probe = *set_rel};
  } else {
    right_sink = SetRelationOutputSink{.target = *set_rel};
  }
  read_registers_->row_destination = SelectOutputContext{
      .sink = right_sink,
      .final_completion = *right_done,
  };
  if (auto right_st = EmitStreamingCore(streaming_cores_[1], *right_done); !right_st.has_value()) {
    restore_guard();
    return right_st;
  }
  if (auto bound = BindLabel(*right_done); !bound.has_value()) {
    restore_guard();
    return bound;
  }
  restore_guard();

  // Always scan *set_rel (populated by left arm) so INTERSECT preserves left-arm representatives
  // (e.g. exact casing under COLLATE NOCASE or 1 vs 1.0), filtering by membership in *out_rel.
  if (auto rewound =
          ConvertProgramResult(AssumeValue(builder_).EmitRewindRelation(*set_rel, *exhausted_close),
                               "unable to rewind compound set relation");
      !rewound.has_value()) {
    return std::unexpected(rewound.error());
  }
  if (auto bound = BindLabel(*loop); !bound.has_value()) {
    return bound;
  }
  for (std::size_t col = 0U; col < col_count; ++col) {
    if (auto rd = Append(ReadRelationFieldInstruction{
            .relation = *set_rel,
            .field = static_cast<std::uint32_t>(col),
            .output = RegisterId{read_registers_->result_block_first.value() +
                                 static_cast<std::uint32_t>(col)},
        });
        !rd.has_value()) {
      return rd;
    }
  }
  if (out_rel.has_value()) {
    auto emit_hit = CreateLabel();
    if (!emit_hit.has_value()) {
      return std::unexpected(emit_hit.error());
    }
    if (auto contains = ConvertProgramResult(AssumeValue(builder_).EmitContainsRelation(
                                                 *out_rel, read_registers_->result_block_first,
                                                 static_cast<std::uint32_t>(col_count), *emit_hit),
                                             "unable to filter compound intersect left row");
        !contains.has_value()) {
      return std::unexpected(contains.error());
    }
    if (auto skipped = EmitJump(*advance); !skipped.has_value()) {
      return skipped;
    }
    if (auto bound = BindLabel(*emit_hit); !bound.has_value()) {
      return bound;
    }
  }
  if (auto off = EmitOffset(*advance); !off.has_value()) {
    return off;
  }
  if (auto row = Append(ResultRowInstruction{
          .first = read_registers_->result_block_first,
          .count = static_cast<std::uint32_t>(col_count),
      });
      !row.has_value()) {
    return row;
  }
  if (positioned_close.has_value()) {
    if (auto lim = EmitDistinctLimitAfterRow(
            DistinctLimitTargets{.advance = *advance, .completion = *positioned_close});
        !lim.has_value()) {
      return lim;
    }
  }
  if (auto bound = BindLabel(*advance); !bound.has_value()) {
    return bound;
  }
  if (auto nxt = ConvertProgramResult(AssumeValue(builder_).EmitNextRelation(*set_rel, *loop),
                                      "unable to advance compound set relation");
      !nxt.has_value()) {
    return std::unexpected(nxt.error());
  }

  const auto close_relations = [&]() -> LoweringResult<void> {
    if (out_rel.has_value()) {
      if (auto cl = Append(CloseRelationInstruction{.relation = *out_rel}); !cl.has_value()) {
        return cl;
      }
    }
    return Append(CloseRelationInstruction{.relation = *set_rel});
  };
  if (auto bound = BindLabel(*exhausted_close); !bound.has_value()) {
    return bound;
  }
  if (auto cl = close_relations(); !cl.has_value()) {
    return cl;
  }
  if (positioned_close.has_value()) {
    if (auto jmp = EmitJump(*done); !jmp.has_value()) {
      return jmp;
    }
    if (auto bound = BindLabel(*positioned_close); !bound.has_value()) {
      return bound;
    }
    if (auto cl = close_relations(); !cl.has_value()) {
      return cl;
    }
  }
  if (writing_close.has_value()) {
    if (auto jmp = EmitJump(*done); !jmp.has_value()) {
      return jmp;
    }
    if (auto bound = BindLabel(*writing_close); !bound.has_value()) {
      return bound;
    }
    if (auto cl = close_relations(); !cl.has_value()) {
      return cl;
    }
  }
  if (auto bound = BindLabel(*done); !bound.has_value()) {
    return bound;
  }
  return Append(HaltInstruction{});
}

}  // namespace modern_sqlite::lowering_detail

namespace modern_sqlite {

ErrorCode PlanLoweringError::base_error_code() const noexcept {
  switch (code) {
    case PlanLoweringErrorCode::InvalidInput:
      return ErrorCode::Misuse;
    case PlanLoweringErrorCode::UnsupportedPlan:
      return ErrorCode::Generic;
    case PlanLoweringErrorCode::ResourceLimit:
      return ErrorCode::TooLarge;
    case PlanLoweringErrorCode::InternalInvariant:
      return ErrorCode::Internal;
    case PlanLoweringErrorCode::LiteralMaterialization:
    case PlanLoweringErrorCode::AggregateDistinctShape:
      return bind_error() != nullptr ? bind_error()->base_error_code() : ErrorCode::Internal;
  }
  return ErrorCode::Internal;
}

std::string_view PlanLoweringErrorCodeName(PlanLoweringErrorCode code) noexcept {
  switch (code) {
    case PlanLoweringErrorCode::InvalidInput:
      return "invalid_input";
    case PlanLoweringErrorCode::UnsupportedPlan:
      return "unsupported_plan";
    case PlanLoweringErrorCode::ResourceLimit:
      return "resource_limit";
    case PlanLoweringErrorCode::InternalInvariant:
      return "internal_invariant";
    case PlanLoweringErrorCode::LiteralMaterialization:
      return "literal_materialization";
    case PlanLoweringErrorCode::AggregateDistinctShape:
      return "aggregate_distinct_shape";
  }
  return "unknown";
}

LowerPlanResult LowerPlan(const PhysicalPlan& plan, ProgramLimits limits) {
  if (!plan.valid()) {
    return std::unexpected(PlanLoweringError{
        .code = PlanLoweringErrorCode::InvalidInput,
        .detail = "physical plan is invalid",
    });
  }
  lowering_detail::StatementLoweringState state;
  return lowering_detail::PlanLowerer(plan, limits, state).Run();
}

LowerPlanSharedResult LowerPlanShared(const PhysicalPlan& plan, ProgramLimits limits) {
  if (!plan.valid()) {
    return std::unexpected(PlanLoweringError{
        .code = PlanLoweringErrorCode::InvalidInput,
        .detail = "physical plan is invalid",
    });
  }
  lowering_detail::StatementLoweringState state;
  return lowering_detail::PlanLowerer(plan, limits, state).RunReadShared();
}

LowerPlanSharedResult LowerPlanSharedReusing(RecycledProgramStorage& pool, const PhysicalPlan& plan,
                                             ProgramLimits limits) {
  if (!plan.valid()) {
    return std::unexpected(PlanLoweringError{
        .code = PlanLoweringErrorCode::InvalidInput,
        .detail = "physical plan is invalid",
    });
  }
  lowering_detail::StatementLoweringState state;
  state.program_pool = &pool;
  return lowering_detail::PlanLowerer(plan, limits, state).RunReadShared();
}

LowerPlanResult LowerPlan(const PhysicalMutationPlan& plan, ProgramLimits limits) {
  if (!plan.valid()) {
    return std::unexpected(PlanLoweringError{
        .code = PlanLoweringErrorCode::InvalidInput,
        .detail = "physical mutation plan is invalid",
    });
  }
  lowering_detail::StatementLoweringState state;
  lowering_detail::MutationDdlState mut_state;
  return lowering_detail::PlanLowerer(plan, limits, state, mut_state).Run();
}

}  // namespace modern_sqlite
