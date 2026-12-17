#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<bool> PlanLowerer::InspectJoinedAccess(const PhysicalNode& access,
                                                      std::size_t core_index,
                                                      BoundSourceId source) {
  if (core_index >= streaming_cores_.size()) {
    return std::unexpected(InternalFailure("streaming source core is invalid"));
  }
  StreamingCorePlan& core = streaming_cores_[core_index];
  const auto* select = std::get_if<BoundSelectCore>(core.bound);
  if (select == nullptr || select->table_sources.size() < 2U) {
    return false;
  }
  const std::size_t source_index = core.joined_sources.size();
  if (source_index >= select->table_sources.size() ||
      source != select->table_sources[source_index].id) {
    return std::unexpected(InternalFailure("join access does not match declared sources"));
  }
  core.joined_sources.push_back(JoinedSourcePlan{
      .access = &access,
      .source = source,
      .declaration = &select->table_sources[source_index],
  });
  return true;
}

LoweringResult<void> PlanLowerer::EmitProjectionValue(BoundExpressionId expression,
                                                      RegisterId destination,
                                                      SelectOutputMode mode) {
  if (bound_select_->query().destination == BoundQueryDestination::Exists &&
      !read_registers_->row_destination.has_value() && mode == SelectOutputMode::Streaming) {
    return {};
  }
  return EmitExpression(expression, destination);
}

PlanLowerer::ReadEmissionBinding PlanLowerer::CurrentReadEmissionBinding() noexcept {
  return ReadEmissionBinding{
      .frame = this,
      .registers = read_registers_,
      .core = active_streaming_core_,
      .order = active_core_order_,
      .source = read_registers_->aggregate_expression_source,
      .grouped_output = read_registers_->grouped_output_phase,
  };
}

LoweringResult<void> PlanLowerer::ApplyReadEmissionBinding(const ReadEmissionBinding& binding) {
  if (binding.frame != this) {
    return std::unexpected(InternalFailure("read emission binding has a different query owner"));
  }
  read_registers_ = binding.registers;
  active_core_order_ = binding.order;
  if (binding.core != nullptr) {
    if (binding.core->aggregate != nullptr) {
      if (auto context = SetStreamingAggregateCoreContext(*binding.core); !context.has_value()) {
        return context;
      }
    } else {
      ClearStreamingAggregateContext();
      SetStreamingCoreContext(*binding.core);
    }
  } else if (native_compound_root_.has_value()) {
    ClearStreamingAggregateContext();
  }
  read_registers_->aggregate_expression_source = binding.source;
  read_registers_->grouped_output_phase = binding.grouped_output;
  return {};
}

LoweringResult<void> PlanLowerer::InspectStreamingPlan() {
  const std::span<const PhysicalNode> nodes = read_plan_->nodes();
  const std::span<const BoundQueryCore> cores = bound_select_->query_cores();
  if (nodes.empty() || cores.empty()) {
    return std::unexpected(InternalFailure("streaming query plan is empty"));
  }
  const bool ordered = !bound_select_->order_by().empty();
  streaming_query_ = true;
  streaming_cores_.resize(cores.size());
  for (std::size_t index = 0; index < cores.size(); ++index) {
    streaming_cores_[index].core_index = index;
    streaming_cores_[index].bound = &cores[index];
    if (const auto* select = std::get_if<BoundSelectCore>(&cores[index]);
        select != nullptr && select->table_sources.size() > 1U) {
      streaming_cores_[index].joined_sources.reserve(select->table_sources.size());
    }
  }
  const auto has_access = [](const StreamingCorePlan& core) {
    return core.empty != nullptr || core.single_row != nullptr || core.table_scan != nullptr ||
           core.rowid_lookup != nullptr || core.rowid_range != nullptr ||
           core.index_scan != nullptr || core.values != nullptr || core.join != nullptr ||
           !core.joined_sources.empty();
  };
  compiler_detail::SmallBuffer<std::optional<std::size_t>, 32U> node_cores;
  node_cores.resize(nodes.size());
  std::size_t compound_count = 0;
  for (std::size_t index = 0; index < nodes.size(); ++index) {
    const PhysicalNode& physical = nodes[index];
    if (const auto* empty = std::get_if<PhysicalEmptyNode>(&physical.payload); empty != nullptr) {
      if (empty->core_index >= streaming_cores_.size() ||
          has_access(streaming_cores_[empty->core_index])) {
        return std::unexpected(InternalFailure("streaming empty core is invalid"));
      }
      streaming_cores_[empty->core_index].leaf = &physical;
      streaming_cores_[empty->core_index].empty = empty;
      node_cores[index] = empty->core_index;
    } else if (const auto* single = std::get_if<PhysicalSingleRowNode>(&physical.payload);
               single != nullptr) {
      if (single->core_index >= streaming_cores_.size() ||
          has_access(streaming_cores_[single->core_index])) {
        return std::unexpected(InternalFailure("streaming single-row core is invalid"));
      }
      streaming_cores_[single->core_index].leaf = &physical;
      streaming_cores_[single->core_index].single_row = single;
      node_cores[index] = single->core_index;
    } else if (const auto* scan = std::get_if<PhysicalTableScanNode>(&physical.payload);
               scan != nullptr) {
      auto joined = InspectJoinedAccess(physical, scan->core_index, scan->source);
      if (!joined.has_value()) {
        return std::unexpected(std::move(joined.error()));
      }
      StreamingCorePlan& core = streaming_cores_[scan->core_index];
      if (!*joined) {
        if (has_access(core)) {
          return std::unexpected(InternalFailure("streaming core has duplicate access"));
        }
        core.leaf = &physical;
        core.table_scan = scan;
      }
      node_cores[index] = scan->core_index;
      if (scan->source_kind != BoundSourceKind::Subquery &&
          scan->source_kind != BoundSourceKind::RecursiveWorkingTable &&
          scan->source_kind != BoundSourceKind::VirtualTable) {
        streaming_requires_snapshot_ = true;
      }
    } else if (const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&physical.payload);
               join != nullptr) {
      if (join->core_index >= streaming_cores_.size() || join->left.value() >= index ||
          join->right.value() >= index || !node_cores[join->left.value()].has_value() ||
          !node_cores[join->right.value()].has_value() ||
          *node_cores[join->left.value()] != join->core_index ||
          *node_cores[join->right.value()] != join->core_index) {
        return std::unexpected(InternalFailure("join inputs do not share their core"));
      }
      StreamingCorePlan& core = streaming_cores_[join->core_index];
      if (core.joined_sources.size() < 2U) {
        return std::unexpected(InternalFailure("joined source has no preceding prefix"));
      }
      core.joined_sources.back().join = join;
      core.join = join;
      core.leaf = &physical;
      node_cores[index] = join->core_index;
    } else if (const auto* lookup = std::get_if<PhysicalRowIdLookupNode>(&physical.payload);
               lookup != nullptr) {
      auto joined = InspectJoinedAccess(physical, lookup->core_index, lookup->source);
      if (!joined.has_value()) {
        return std::unexpected(std::move(joined.error()));
      }
      StreamingCorePlan& core = streaming_cores_[lookup->core_index];
      if (!*joined) {
        if (has_access(core)) {
          return std::unexpected(InternalFailure("streaming rowid core is invalid"));
        }
        core.leaf = &physical;
        core.rowid_lookup = lookup;
      }
      node_cores[index] = lookup->core_index;
      streaming_requires_snapshot_ = true;
    } else if (const auto* range = std::get_if<PhysicalRowIdRangeNode>(&physical.payload);
               range != nullptr) {
      auto joined = InspectJoinedAccess(physical, range->core_index, range->source);
      if (!joined.has_value()) {
        return std::unexpected(std::move(joined.error()));
      }
      StreamingCorePlan& core = streaming_cores_[range->core_index];
      if (!*joined) {
        if (has_access(core)) {
          return std::unexpected(InternalFailure("streaming rowid-range core is invalid"));
        }
        core.leaf = &physical;
        core.rowid_range = range;
      }
      node_cores[index] = range->core_index;
      streaming_requires_snapshot_ = true;
    } else if (const auto* index_scan = std::get_if<PhysicalIndexScanNode>(&physical.payload);
               index_scan != nullptr) {
      auto joined = InspectJoinedAccess(physical, index_scan->core_index, index_scan->source);
      if (!joined.has_value()) {
        return std::unexpected(std::move(joined.error()));
      }
      StreamingCorePlan& core = streaming_cores_[index_scan->core_index];
      if (!*joined) {
        if (has_access(core)) {
          return std::unexpected(InternalFailure("streaming index core is invalid"));
        }
        core.leaf = &physical;
        core.index_scan = index_scan;
      }
      node_cores[index] = index_scan->core_index;
      streaming_requires_snapshot_ = true;
    } else if (const auto* automatic = std::get_if<PhysicalAutomaticIndexNode>(&physical.payload);
               automatic != nullptr) {
      auto joined = InspectJoinedAccess(physical, automatic->core_index, automatic->source);
      if (!joined.has_value()) {
        return std::unexpected(std::move(joined.error()));
      }
      if (!*joined) {
        return std::unexpected(InternalFailure("automatic index is not a joined source"));
      }
      node_cores[index] = automatic->core_index;
      streaming_requires_snapshot_ = true;
    } else if (const auto* values = std::get_if<PhysicalValuesNode>(&physical.payload);
               values != nullptr) {
      if (values->core_index >= streaming_cores_.size() ||
          has_access(streaming_cores_[values->core_index])) {
        return std::unexpected(InternalFailure("streaming VALUES core is invalid"));
      }
      streaming_cores_[values->core_index].leaf = &physical;
      streaming_cores_[values->core_index].values = values;
      node_cores[index] = values->core_index;
    } else if (const auto* filter = std::get_if<PhysicalFilterNode>(&physical.payload);
               filter != nullptr) {
      if (filter->input.value() >= node_cores.size() ||
          !node_cores[filter->input.value()].has_value()) {
        return std::unexpected(InternalFailure("streaming filter input is invalid"));
      }
      const std::size_t core_index = AssumeValue(node_cores[filter->input.value()]);
      if (streaming_cores_[core_index].filter != nullptr) {
        return std::unexpected(InternalFailure("streaming core has duplicate filters"));
      }
      streaming_cores_[core_index].filter = filter;
      node_cores[index] = core_index;
    } else if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&physical.payload);
               aggregate != nullptr) {
      if (aggregate->core_index >= streaming_cores_.size() ||
          aggregate->input.value() >= node_cores.size() ||
          !node_cores[aggregate->input.value()].has_value() ||
          AssumeValue(node_cores[aggregate->input.value()]) != aggregate->core_index ||
          streaming_cores_[aggregate->core_index].aggregate != nullptr) {
        return std::unexpected(InternalFailure("streaming aggregate core is invalid"));
      }
      streaming_cores_[aggregate->core_index].aggregate = aggregate;
      node_cores[index] = aggregate->core_index;
      streaming_aggregate_query_ = true;
    } else if (const auto* having = std::get_if<PhysicalHavingNode>(&physical.payload);
               having != nullptr) {
      if (having->core_index >= streaming_cores_.size() ||
          having->input.value() >= node_cores.size() ||
          !node_cores[having->input.value()].has_value() ||
          AssumeValue(node_cores[having->input.value()]) != having->core_index ||
          streaming_cores_[having->core_index].having != nullptr) {
        return std::unexpected(InternalFailure("streaming HAVING core is invalid"));
      }
      streaming_cores_[having->core_index].having = having;
      node_cores[index] = having->core_index;
    } else if (const auto* projection = std::get_if<PhysicalProjectionNode>(&physical.payload);
               projection != nullptr) {
      if (projection->core_index >= streaming_cores_.size() ||
          projection->input.value() >= node_cores.size() ||
          !node_cores[projection->input.value()].has_value() ||
          AssumeValue(node_cores[projection->input.value()]) != projection->core_index ||
          streaming_cores_[projection->core_index].projection != nullptr) {
        return std::unexpected(InternalFailure("streaming projection is invalid"));
      }
      streaming_cores_[projection->core_index].projection = projection;
      node_cores[index] = projection->core_index;
    } else if (const auto* distinct = std::get_if<PhysicalDistinctNode>(&physical.payload);
               distinct != nullptr) {
      if (distinct->core_index >= streaming_cores_.size() ||
          distinct->input.value() >= node_cores.size() ||
          !node_cores[distinct->input.value()].has_value() ||
          AssumeValue(node_cores[distinct->input.value()]) != distinct->core_index ||
          streaming_cores_[distinct->core_index].distinct != nullptr ||
          distinct->strategy != PhysicalDistinctStrategy::EphemeralMembership) {
        return std::unexpected(InternalFailure("streaming DISTINCT core is invalid"));
      }
      streaming_cores_[distinct->core_index].distinct = distinct;
      node_cores[index] = distinct->core_index;
    } else if (const auto* compound = std::get_if<PhysicalCompoundNode>(&physical.payload);
               compound != nullptr) {
      if (!native_compound_root_.has_value()) {
        const bool concatenate = compound->operation == CompoundOperator::UnionAll &&
                                 compound->strategy == PhysicalCompoundStrategy::Concatenate;
        const bool one = compound->operation == CompoundOperator::Union &&
                         compound->strategy == PhysicalCompoundStrategy::UnionLimitOne;
        const bool ephemeral_set = compound->operation != CompoundOperator::UnionAll &&
                                   compound->strategy == PhysicalCompoundStrategy::EphemeralSet;
        if (ordered || (!concatenate && !one && !ephemeral_set)) {
          return std::unexpected(
              UnsupportedFailure("ordered compound SELECT lowering is not supported"));
        }
        if (ephemeral_set) {
          ephemeral_set_compound_ = compound;
        }
      }
      ++compound_count;
    } else if (const auto* order = std::get_if<PhysicalAdvancedOrderNode>(&physical.payload);
               order != nullptr) {
      if (!ordered || advanced_order_ != nullptr) {
        return std::unexpected(InternalFailure("streaming advanced order is invalid"));
      }
      advanced_order_ = order;
    } else if (const auto* limit = std::get_if<PhysicalLimitNode>(&physical.payload);
               limit != nullptr) {
      if (limit_ != nullptr) {
        return std::unexpected(InternalFailure("streaming query has duplicate LIMIT nodes"));
      }
      limit_ = limit;
    } else if (const auto* output = std::get_if<PhysicalOutputNode>(&physical.payload);
               output != nullptr) {
      if (!ordered || output_ != nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("streaming output metadata is invalid"));
      }
      output_ = output;
    } else {
      return std::unexpected(
          UnsupportedFailure("streaming query contains an unsupported physical node"));
    }
  }

  for (StreamingCorePlan& core : streaming_cores_) {
    if (core.join == nullptr) {
      continue;
    }
    if (core.joined_sources.empty() || core.leaf == nullptr ||
        core.joined_sources.front().access == nullptr) {
      return std::unexpected(InternalFailure("joined source arena is incomplete"));
    }
    const PhysicalNode* first = core.joined_sources.front().access;
    core.source_nodes = std::span{first, static_cast<std::size_t>(core.leaf - first) + 1U};
    const auto access = std::ranges::find(read_plan_->core_access_plans(), core.core_index,
                                          &PhysicalCoreAccessPlan::core_index);
    if (access == read_plan_->core_access_plans().end() ||
        access->source_order.size() != core.joined_sources.size()) {
      return std::unexpected(InternalFailure("joined source order is not published"));
    }
    core.access_plan = std::addressof(*access);
    for (std::size_t level = 0; level < access->source_order.size(); ++level) {
      const auto suffix = std::span{core.joined_sources}.subspan(level);
      const auto selected =
          std::ranges::find(suffix, access->source_order[level], &JoinedSourcePlan::source);
      if (selected == suffix.end()) {
        return std::unexpected(InternalFailure("joined source order is not an exact permutation"));
      }
      std::ranges::iter_swap(core.joined_sources.begin() + static_cast<std::ptrdiff_t>(level),
                             selected);
    }
    for (const PhysicalNode& node : core.source_nodes) {
      const auto* join_node = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
      if (join_node == nullptr) {
        continue;
      }
      for (const PhysicalJoinPredicatePlacement& pred : join_node->predicates) {
        if (pred.consumed_by_access) {
          continue;
        }
        for (JoinedSourcePlan& js : core.joined_sources) {
          if (js.source == pred.source) {
            js.has_unconsumed_on = true;
            if (!pred.outer_on) {
              js.has_unconsumed_inner_on = true;
            }
            break;
          }
        }
      }
    }
    if (core.filter != nullptr) {
      for (const BoundSourceId pred_src : core.filter->predicate_sources) {
        for (JoinedSourcePlan& js : core.joined_sources) {
          if (js.source == pred_src) {
            js.has_filter_predicate = true;
            break;
          }
        }
      }
    }
  }

  if (compound_count != bound_select_->compound_operators().size()) {
    return std::unexpected(InternalFailure("streaming compound count is invalid"));
  }
  if (ordered) {
    if (advanced_order_ == nullptr || output_ == nullptr ||
        read_plan_->core_order_plans().size() != cores.size() ||
        advanced_order_->terms.size() != bound_select_->order_by().size()) {
      return std::unexpected(InternalFailure("ordered compound metadata is incomplete"));
    }
    if (advanced_order_->input_order_satisfied()) {
      if (cores.size() != 1U || !bound_select_->compound_operators().empty() ||
          (!streaming_aggregate_query_ && streaming_cores_.front().join == nullptr) ||
          advanced_order_->set_then_order) {
        return std::unexpected(InternalFailure("satisfied advanced input order is invalid"));
      }
    }
  } else if (advanced_order_ != nullptr || output_ != nullptr) {
    return std::unexpected(InternalFailure("unordered compound has ordering metadata"));
  }
  if (native_compound_root_.has_value() && read_plan_->core_order_plans().size() != cores.size()) {
    return std::unexpected(InternalFailure("native compound core orders are incomplete"));
  }
  for (const StreamingCorePlan& core : streaming_cores_) {
    if (core.bound == nullptr) {
      return std::unexpected(InternalFailure("streaming core has no bound metadata"));
    }
    if (std::holds_alternative<BoundValuesCore>(*core.bound)) {
      if (core.values == nullptr || core.empty != nullptr || core.single_row != nullptr ||
          core.table_scan != nullptr || core.rowid_lookup != nullptr ||
          core.rowid_range != nullptr || core.index_scan != nullptr || core.filter != nullptr ||
          core.aggregate != nullptr || core.having != nullptr || core.projection != nullptr ||
          core.distinct != nullptr) {
        return std::unexpected(InternalFailure("streaming VALUES core shape is invalid"));
      }
      continue;
    }
    const auto& select = std::get<BoundSelectCore>(*core.bound);
    const bool distinct_matches =
        (select.quantifier == SelectQuantifier::Distinct) == (core.distinct != nullptr);
    if (core.values != nullptr || core.projection == nullptr || !distinct_matches) {
      return std::unexpected(InternalFailure("streaming SELECT core shape is invalid"));
    }
    const bool has_cursor_access = core.table_scan != nullptr || core.rowid_lookup != nullptr ||
                                   core.rowid_range != nullptr || core.index_scan != nullptr ||
                                   core.join != nullptr;
    const bool source_matches = !select.table_sources.empty()
                                    ? has_cursor_access || core.empty != nullptr
                                    : core.single_row != nullptr || core.empty != nullptr;
    if (!source_matches) {
      return std::unexpected(InternalFailure("streaming SELECT access shape is invalid"));
    }
    if (select.table_sources.size() > 1U) {
      if (core.join == nullptr || core.joined_sources.size() != select.table_sources.size() ||
          (core.filter != nullptr &&
           core.filter->predicate_sources.size() != core.filter->predicates.size())) {
        return std::unexpected(
            InternalFailure("joined core shape or predicate schedule is invalid"));
      }
    }
    if (!select.aggregate.has_value()) {
      if (core.aggregate != nullptr || core.having != nullptr) {
        return std::unexpected(
            InternalFailure("ordinary streaming SELECT retained aggregate access metadata"));
      }
      continue;
    }
    if (core.aggregate == nullptr ||
        (select.aggregate->having.has_value() != (core.having != nullptr)) ||
        (core.having != nullptr && core.having->predicate != *select.aggregate->having)) {
      return std::unexpected(InternalFailure("streaming aggregate shape is incomplete"));
    }
    const bool grouped = !select.aggregate->group_by.empty();
    if (grouped != (core.aggregate->strategy == PhysicalAggregateStrategy::OrderedGroup ||
                    core.aggregate->strategy == PhysicalAggregateStrategy::SortedGroup) ||
        (!grouped && core.aggregate->strategy != PhysicalAggregateStrategy::Global &&
         core.aggregate->strategy != PhysicalAggregateStrategy::IndexedMinMax) ||
        (!grouped && !core.aggregate->at_most_one_row)) {
      return std::unexpected(InternalFailure("streaming aggregate strategy is invalid"));
    }
    for (const BoundAggregateInvocationId invocation_id : select.aggregate->invocations) {
      if (invocation_id.value() >= aggregate_invocations_.size()) {
        return std::unexpected(InternalFailure("streaming aggregate invocation ID is invalid"));
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::InspectDistinctPlan() {
  const std::span<const PhysicalNode> nodes = read_plan_->nodes();
  if (nodes.size() < 3U || bound_select_->query_cores().size() != 1U ||
      !bound_select_->compound_operators().empty()) {
    return std::unexpected(InternalFailure("simple DISTINCT plan shape is invalid"));
  }
  const auto* core = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
  if (core == nullptr || core->quantifier != SelectQuantifier::Distinct) {
    return std::unexpected(InternalFailure("simple DISTINCT bound core is invalid"));
  }

  leaf_ = &nodes.front();
  table_scan_ = std::get_if<PhysicalTableScanNode>(&leaf_->payload);
  rowid_lookup_ = std::get_if<PhysicalRowIdLookupNode>(&leaf_->payload);
  rowid_range_ = std::get_if<PhysicalRowIdRangeNode>(&leaf_->payload);
  index_scan_ = std::get_if<PhysicalIndexScanNode>(&leaf_->payload);
  if (!std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalEmptyNode>(leaf_->payload) && table_scan_ == nullptr &&
      rowid_lookup_ == nullptr && rowid_range_ == nullptr && index_scan_ == nullptr) {
    return std::unexpected(UnsupportedFailure("simple DISTINCT access kind is not implemented"));
  }

  for (std::size_t index = 1; index < nodes.size(); ++index) {
    const PhysicalNode& node = nodes[index];
    if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload); filter != nullptr) {
      if (filter_ != nullptr) {
        return std::unexpected(InternalFailure("DISTINCT plan has duplicate filters"));
      }
      filter_ = filter;
    } else if (const auto* projection = std::get_if<PhysicalProjectionNode>(&node.payload);
               projection != nullptr) {
      if (projection_ != nullptr || projection->core_index != 0U) {
        return std::unexpected(InternalFailure("DISTINCT projection metadata is invalid"));
      }
      projection_ = projection;
    } else if (const auto* distinct = std::get_if<PhysicalDistinctNode>(&node.payload);
               distinct != nullptr) {
      if (distinct_ != nullptr || projection_ == nullptr || distinct->core_index != 0U ||
          distinct->input.value() != projection_->logical_projection.value()) {
        return std::unexpected(InternalFailure("DISTINCT membership metadata is invalid"));
      }
      distinct_ = distinct;
    } else if (const auto* order = std::get_if<PhysicalAdvancedOrderNode>(&node.payload);
               order != nullptr) {
      if (advanced_order_ != nullptr || distinct_ == nullptr || order->set_then_order ||
          read_plan_->core_order_plans().size() != 1U ||
          read_plan_->core_order_plans()[0].layout.core_index != 0U ||
          read_plan_->core_order_plans()[0].strategy != PhysicalSortStrategy::External ||
          order->final_strategy != PhysicalSortStrategy::External) {
        return std::unexpected(InternalFailure("DISTINCT ordering metadata is invalid"));
      }
      advanced_order_ = order;
    } else if (const auto* limit = std::get_if<PhysicalLimitNode>(&node.payload);
               limit != nullptr) {
      if (limit_ != nullptr || distinct_ == nullptr) {
        return std::unexpected(InternalFailure("DISTINCT LIMIT metadata is invalid"));
      }
      limit_ = limit;
    } else if (const auto* output = std::get_if<PhysicalOutputNode>(&node.payload);
               output != nullptr) {
      if (output_ != nullptr || advanced_order_ == nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("DISTINCT output metadata is invalid"));
      }
      output_ = output;
    } else {
      return std::unexpected(InternalFailure("DISTINCT plan contains an unexpected node"));
    }
  }
  if (projection_ == nullptr || distinct_ == nullptr ||
      distinct_->collations.size() != bound_select_->result_columns().size() ||
      (advanced_order_ == nullptr) != (output_ == nullptr)) {
    return std::unexpected(InternalFailure("DISTINCT plan is incomplete"));
  }
  return {};
}

bool PlanLowerer::ExpressionIsDirectGroupedRepresentative(BoundExpressionId id) const {
  while (true) {
    const BoundExpression& expression = expressions_[id.value()];
    if (std::holds_alternative<BoundColumnExpression>(expression.payload) ||
        std::holds_alternative<BoundRowIdExpression>(expression.payload)) {
      return true;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&expression.payload);
        alias != nullptr) {
      id = alias->target;
    } else if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&expression.payload);
               likelihood != nullptr && likelihood->probability.has_value()) {
      id = likelihood->operand;
    } else if (const auto* collate = std::get_if<BoundCollateExpression>(&expression.payload);
               collate != nullptr) {
      id = collate->operand;
    } else {
      return false;
    }
  }
}

LoweringResult<void> PlanLowerer::InspectGlobalAggregatePlan() {
  const std::span<const PhysicalNode> nodes = read_plan_->nodes();
  if (bound_select_->query_cores().size() != 1U || !bound_select_->compound_operators().empty() ||
      nodes.size() < 3U) {
    return std::unexpected(
        UnsupportedFailure("global aggregate statement shape is not implemented"));
  }
  aggregate_core_ = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
  if (aggregate_core_ == nullptr || aggregate_core_->quantifier == SelectQuantifier::Distinct ||
      !aggregate_core_->aggregate.has_value() || !aggregate_core_->aggregate->group_by.empty()) {
    return std::unexpected(
        UnsupportedFailure("grouped or DISTINCT aggregate lowering is not implemented"));
  }
  aggregate_program_ = &*aggregate_core_->aggregate;
  global_representative_leaves_ = aggregate_program_->representative_leaves;
  global_representative_query_ = !global_representative_leaves_.empty();
  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    if (invocation_id.value() >= aggregate_invocations_.size()) {
      return std::unexpected(InternalFailure("aggregate invocation ID is out of range"));
    }
  }

  leaf_ = &nodes.front();
  table_scan_ = std::get_if<PhysicalTableScanNode>(&leaf_->payload);
  rowid_lookup_ = std::get_if<PhysicalRowIdLookupNode>(&leaf_->payload);
  rowid_range_ = std::get_if<PhysicalRowIdRangeNode>(&leaf_->payload);
  index_scan_ = std::get_if<PhysicalIndexScanNode>(&leaf_->payload);
  for (std::size_t index = 1; index < nodes.size(); ++index) {
    const PhysicalNode& node = nodes[index];
    if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload); filter != nullptr) {
      if (filter_ != nullptr) {
        return std::unexpected(InternalFailure("global aggregate has duplicate filters"));
      }
      filter_ = filter;
    } else if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
               aggregate != nullptr) {
      if (aggregate_ != nullptr || aggregate->core_index != 0U || !aggregate->at_most_one_row) {
        return std::unexpected(InternalFailure("global aggregate node is invalid"));
      }
      aggregate_ = aggregate;
    } else if (const auto* having = std::get_if<PhysicalHavingNode>(&node.payload);
               having != nullptr) {
      if (having_ != nullptr || aggregate_ == nullptr || having->core_index != 0U) {
        return std::unexpected(InternalFailure("global HAVING node is invalid"));
      }
      having_ = having;
    } else if (const auto* sort = std::get_if<PhysicalSortNode>(&node.payload); sort != nullptr) {
      if (sort_ != nullptr || aggregate_ == nullptr || !sort->input_order_satisfied()) {
        return std::unexpected(InternalFailure("global aggregate order is invalid"));
      }
      sort_ = sort;
    } else if (const auto* limit = std::get_if<PhysicalLimitNode>(&node.payload);
               limit != nullptr) {
      if (limit_ != nullptr || aggregate_ == nullptr) {
        return std::unexpected(InternalFailure("global aggregate LIMIT is invalid"));
      }
      limit_ = limit;
    } else if (const auto* projection = std::get_if<PhysicalProjectionNode>(&node.payload);
               projection != nullptr) {
      if (projection_ != nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("global aggregate projection is invalid"));
      }
      projection_ = projection;
    } else if (const auto* output = std::get_if<PhysicalOutputNode>(&node.payload);
               output != nullptr) {
      if (output_ != nullptr || sort_ == nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("global aggregate output is invalid"));
      }
      output_ = output;
    } else {
      return std::unexpected(InternalFailure("global aggregate plan contains an unexpected node"));
    }
  }
  if (aggregate_ == nullptr || (sort_ == nullptr) != (output_ == nullptr) ||
      (sort_ == nullptr) != (projection_ != nullptr) ||
      (aggregate_->strategy != PhysicalAggregateStrategy::Global &&
       aggregate_->strategy != PhysicalAggregateStrategy::IndexedMinMax)) {
    return std::unexpected(
        UnsupportedFailure("grouped or malformed aggregate lowering is not implemented"));
  }
  if (aggregate_->strategy == PhysicalAggregateStrategy::IndexedMinMax) {
    if (!aggregate_->min_max.has_value() || having_ != nullptr ||
        aggregate_program_->invocations.size() != 1U ||
        aggregate_->min_max->invocation != aggregate_program_->invocations.front()) {
      return std::unexpected(InternalFailure("indexed MIN/MAX metadata is invalid"));
    }
    const BoundAggregateInvocation& invocation =
        aggregate_invocations_[aggregate_->min_max->invocation.value()];
    if (invocation.arguments.size() != 1U || invocation.distinct || invocation.filter.has_value() ||
        !invocation.order_by.empty()) {
      return std::unexpected(InternalFailure("indexed MIN/MAX invocation is invalid"));
    }
    const BoundAggregateFunction& function = aggregate_functions_[invocation.function.value()];
    if (function.extremum == BoundAggregateExtremumKind::None) {
      return std::unexpected(InternalFailure("indexed MIN/MAX function is invalid"));
    }
  }
  if (!std::holds_alternative<PhysicalEmptyNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload) && table_scan_ == nullptr &&
      rowid_lookup_ == nullptr && rowid_range_ == nullptr && index_scan_ == nullptr) {
    return std::unexpected(InternalFailure("global aggregate access node is invalid"));
  }
  global_aggregate_query_ = true;
  return {};
}

LoweringResult<void> PlanLowerer::InspectGroupedAggregatePlan() {
  const std::span<const PhysicalNode> nodes = read_plan_->nodes();
  if (bound_select_->query_cores().size() != 1U || !bound_select_->compound_operators().empty() ||
      nodes.size() < 3U) {
    return std::unexpected(
        UnsupportedFailure("grouped aggregate statement shape is not implemented"));
  }
  aggregate_core_ = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
  if (aggregate_core_ == nullptr || aggregate_core_->quantifier == SelectQuantifier::Distinct ||
      !aggregate_core_->aggregate.has_value() || aggregate_core_->aggregate->group_by.empty()) {
    return std::unexpected(
        UnsupportedFailure("grouped or DISTINCT aggregate lowering is not implemented"));
  }
  aggregate_program_ = &*aggregate_core_->aggregate;
  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    if (invocation_id.value() >= aggregate_invocations_.size()) {
      return std::unexpected(InternalFailure("aggregate invocation ID is out of range"));
    }
  }

  leaf_ = &nodes.front();
  table_scan_ = std::get_if<PhysicalTableScanNode>(&leaf_->payload);
  rowid_lookup_ = std::get_if<PhysicalRowIdLookupNode>(&leaf_->payload);
  rowid_range_ = std::get_if<PhysicalRowIdRangeNode>(&leaf_->payload);
  index_scan_ = std::get_if<PhysicalIndexScanNode>(&leaf_->payload);
  for (std::size_t index = 1; index < nodes.size(); ++index) {
    const PhysicalNode& node = nodes[index];
    if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload); filter != nullptr) {
      if (filter_ != nullptr) {
        return std::unexpected(InternalFailure("grouped aggregate has duplicate filters"));
      }
      filter_ = filter;
    } else if (const auto* aggregate = std::get_if<PhysicalAggregateNode>(&node.payload);
               aggregate != nullptr) {
      if (aggregate_ != nullptr || aggregate->core_index != 0U ||
          (aggregate->strategy != PhysicalAggregateStrategy::OrderedGroup &&
           aggregate->strategy != PhysicalAggregateStrategy::SortedGroup) ||
          aggregate->min_max.has_value()) {
        return std::unexpected(InternalFailure("grouped aggregate node is invalid"));
      }
      aggregate_ = aggregate;
    } else if (const auto* having = std::get_if<PhysicalHavingNode>(&node.payload);
               having != nullptr) {
      if (having_ != nullptr || aggregate_ == nullptr || having->core_index != 0U) {
        return std::unexpected(InternalFailure("grouped HAVING node is invalid"));
      }
      having_ = having;
    } else if (const auto* sort = std::get_if<PhysicalSortNode>(&node.payload); sort != nullptr) {
      if (sort_ != nullptr || aggregate_ == nullptr) {
        return std::unexpected(InternalFailure("grouped aggregate order is invalid"));
      }
      sort_ = sort;
    } else if (const auto* limit = std::get_if<PhysicalLimitNode>(&node.payload);
               limit != nullptr) {
      if (limit_ != nullptr || aggregate_ == nullptr) {
        return std::unexpected(InternalFailure("grouped aggregate LIMIT is invalid"));
      }
      limit_ = limit;
    } else if (const auto* projection = std::get_if<PhysicalProjectionNode>(&node.payload);
               projection != nullptr) {
      if (projection_ != nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("grouped aggregate projection is invalid"));
      }
      projection_ = projection;
    } else if (const auto* output = std::get_if<PhysicalOutputNode>(&node.payload);
               output != nullptr) {
      if (output_ != nullptr || sort_ == nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("grouped aggregate output is invalid"));
      }
      output_ = output;
    } else {
      return std::unexpected(InternalFailure("grouped aggregate plan contains an unexpected node"));
    }
  }

  if (aggregate_ == nullptr || (sort_ == nullptr) != (output_ == nullptr) ||
      (sort_ == nullptr) != (projection_ != nullptr)) {
    return std::unexpected(InternalFailure("grouped aggregate plan is incomplete"));
  }
  if (sort_ != nullptr && !sort_->input_order_satisfied() &&
      sort_->strategy == PhysicalSortStrategy::External &&
      (sort_->schedule != OrderEvaluationSchedule::PayloadThenKeys || limit_ != nullptr)) {
    return std::unexpected(InternalFailure("grouped external ORDER BY plan shape is invalid"));
  }
  if (sort_ != nullptr && !sort_->input_order_satisfied() &&
      sort_->strategy == PhysicalSortStrategy::RuntimeLimit &&
      (sort_->schedule != OrderEvaluationSchedule::KeysThenAdmissionThenPayload ||
       limit_ == nullptr)) {
    return std::unexpected(InternalFailure("grouped runtime LIMIT ORDER BY plan shape is invalid"));
  }
  if (!std::holds_alternative<PhysicalEmptyNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload) && table_scan_ == nullptr &&
      rowid_lookup_ == nullptr && rowid_range_ == nullptr && index_scan_ == nullptr) {
    return std::unexpected(InternalFailure("grouped aggregate access node is invalid"));
  }
  grouped_aggregate_query_ = true;
  return {};
}

LoweringResult<void> PlanLowerer::InspectAggregatePlan() {
  if (bound_select_->query_cores().size() == 1U) {
    const auto* core = std::get_if<BoundSelectCore>(&bound_select_->query_cores().front());
    if (core != nullptr && core->aggregate.has_value() && !core->aggregate->group_by.empty()) {
      return InspectGroupedAggregatePlan();
    }
  }
  return InspectGlobalAggregatePlan();
}

LoweringResult<void> PlanLowerer::InspectPlan() {
  if (std::ranges::any_of(read_plan_->nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalValuesNode>(node.payload) ||
               std::holds_alternative<PhysicalCompoundNode>(node.payload) ||
               std::holds_alternative<PhysicalAggregateNode>(node.payload) ||
               std::holds_alternative<PhysicalNestedLoopJoinNode>(node.payload);
      })) {
    return InspectStreamingPlan();
  }
  if (std::ranges::any_of(read_plan_->nodes(), [](const PhysicalNode& node) {
        return std::holds_alternative<PhysicalDistinctNode>(node.payload);
      })) {
    return InspectDistinctPlan();
  }
  const std::span<const PhysicalNode> nodes = read_plan_->nodes();
  if (nodes.size() < 2U) {
    return std::unexpected(InternalFailure("physical plan has no lowering chain"));
  }
  leaf_ = &nodes.front();
  table_scan_ = std::get_if<PhysicalTableScanNode>(&leaf_->payload);
  rowid_lookup_ = std::get_if<PhysicalRowIdLookupNode>(&leaf_->payload);
  rowid_range_ = std::get_if<PhysicalRowIdRangeNode>(&leaf_->payload);
  index_scan_ = std::get_if<PhysicalIndexScanNode>(&leaf_->payload);
  for (std::size_t index = 1; index < nodes.size(); ++index) {
    const PhysicalNode& node = nodes[index];
    if (const auto* guard = std::get_if<PhysicalGuardNode>(&node.payload); guard != nullptr) {
      if (guard_ != nullptr) {
        return std::unexpected(InternalFailure("physical plan has duplicate guards"));
      }
      guard_ = guard;
    } else if (const auto* filter = std::get_if<PhysicalFilterNode>(&node.payload);
               filter != nullptr) {
      if (filter_ != nullptr) {
        return std::unexpected(InternalFailure("physical plan has duplicate filters"));
      }
      filter_ = filter;
    } else if (const auto* limit = std::get_if<PhysicalLimitNode>(&node.payload);
               limit != nullptr) {
      if (limit_ != nullptr) {
        return std::unexpected(InternalFailure("physical plan has duplicate limits"));
      }
      limit_ = limit;
    } else if (const auto* projection = std::get_if<PhysicalProjectionNode>(&node.payload);
               projection != nullptr) {
      if (projection_ != nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("physical projection is not the final node"));
      }
      projection_ = projection;
    } else if (const auto* sort = std::get_if<PhysicalSortNode>(&node.payload); sort != nullptr) {
      if (sort_ != nullptr) {
        return std::unexpected(InternalFailure("physical plan has duplicate sort nodes"));
      }
      sort_ = sort;
    } else if (const auto* output = std::get_if<PhysicalOutputNode>(&node.payload);
               output != nullptr) {
      if (output_ != nullptr || index + 1U != nodes.size()) {
        return std::unexpected(InternalFailure("physical output is not the final node"));
      }
      output_ = output;
    } else {
      return std::unexpected(InternalFailure("physical plan contains an unexpected node"));
    }
  }
  if ((sort_ == nullptr) != (output_ == nullptr) ||
      (sort_ == nullptr) != (projection_ != nullptr)) {
    return std::unexpected(InternalFailure("physical output shape is inconsistent"));
  }
  if (sort_ != nullptr && sort_->strategy == PhysicalSortStrategy::External &&
      (sort_->schedule != OrderEvaluationSchedule::PayloadThenKeys || limit_ != nullptr)) {
    return std::unexpected(InternalFailure("external ORDER BY plan shape is invalid"));
  }
  if (sort_ != nullptr && sort_->strategy == PhysicalSortStrategy::RuntimeLimit &&
      (sort_->schedule != OrderEvaluationSchedule::KeysThenAdmissionThenPayload ||
       limit_ == nullptr)) {
    return std::unexpected(InternalFailure("runtime LIMIT ORDER BY plan shape is invalid"));
  }
  if (!std::holds_alternative<PhysicalSingleRowNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalEmptyNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalTableScanNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalRowIdLookupNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalRowIdRangeNode>(leaf_->payload) &&
      !std::holds_alternative<PhysicalIndexScanNode>(leaf_->payload)) {
    return std::unexpected(InternalFailure("physical plan has an invalid access node"));
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail
