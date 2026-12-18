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
  constexpr std::uint32_t kNoCore = std::numeric_limits<std::uint32_t>::max();
  compiler_detail::SmallBuffer<std::uint32_t, 32U> node_cores;
  node_cores.assign(nodes.size(), kNoCore);
  std::size_t compound_count = 0;
  for (std::size_t index = 0; index < nodes.size(); ++index) {
    const PhysicalNode& physical = nodes[index];
    LoweringResult<void> step = std::visit(
        [&](const auto& node) -> LoweringResult<void> {
          using Node = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<Node, PhysicalEmptyNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                has_access(streaming_cores_[node.core_index])) {
              return std::unexpected(InternalFailure("streaming empty core is invalid"));
            }
            streaming_cores_[node.core_index].leaf = &physical;
            streaming_cores_[node.core_index].empty = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalSingleRowNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                has_access(streaming_cores_[node.core_index])) {
              return std::unexpected(InternalFailure("streaming single-row core is invalid"));
            }
            streaming_cores_[node.core_index].leaf = &physical;
            streaming_cores_[node.core_index].single_row = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalTableScanNode>) {
            auto joined = InspectJoinedAccess(physical, node.core_index, node.source);
            if (!joined.has_value()) {
              return std::unexpected(joined.error());
            }
            StreamingCorePlan& core = streaming_cores_[node.core_index];
            if (!*joined) {
              if (has_access(core)) {
                return std::unexpected(InternalFailure("streaming core has duplicate access"));
              }
              core.leaf = &physical;
              core.table_scan = &node;
            }
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            if (node.source_kind != BoundSourceKind::Subquery &&
                node.source_kind != BoundSourceKind::RecursiveWorkingTable &&
                node.source_kind != BoundSourceKind::VirtualTable) {
              streaming_requires_snapshot_ = true;
            }
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalNestedLoopJoinNode>) {
            if (node.core_index >= streaming_cores_.size() || node.left.value() >= index ||
                node.right.value() >= index || node_cores[node.left.value()] == kNoCore ||
                node_cores[node.right.value()] == kNoCore ||
                node_cores[node.left.value()] != node.core_index ||
                node_cores[node.right.value()] != node.core_index) {
              return std::unexpected(InternalFailure("join inputs do not share their core"));
            }
            StreamingCorePlan& core = streaming_cores_[node.core_index];
            if (core.joined_sources.size() < 2U) {
              return std::unexpected(InternalFailure("joined source has no preceding prefix"));
            }
            core.joined_sources.back().join = &node;
            core.join = &node;
            core.leaf = &physical;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalRowIdLookupNode>) {
            auto joined = InspectJoinedAccess(physical, node.core_index, node.source);
            if (!joined.has_value()) {
              return std::unexpected(joined.error());
            }
            StreamingCorePlan& core = streaming_cores_[node.core_index];
            if (!*joined) {
              if (has_access(core)) {
                return std::unexpected(InternalFailure("streaming rowid core is invalid"));
              }
              core.leaf = &physical;
              core.rowid_lookup = &node;
            }
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            streaming_requires_snapshot_ = true;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalRowIdRangeNode>) {
            auto joined = InspectJoinedAccess(physical, node.core_index, node.source);
            if (!joined.has_value()) {
              return std::unexpected(joined.error());
            }
            StreamingCorePlan& core = streaming_cores_[node.core_index];
            if (!*joined) {
              if (has_access(core)) {
                return std::unexpected(InternalFailure("streaming rowid-range core is invalid"));
              }
              core.leaf = &physical;
              core.rowid_range = &node;
            }
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            streaming_requires_snapshot_ = true;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalIndexScanNode>) {
            auto joined = InspectJoinedAccess(physical, node.core_index, node.source);
            if (!joined.has_value()) {
              return std::unexpected(joined.error());
            }
            StreamingCorePlan& core = streaming_cores_[node.core_index];
            if (!*joined) {
              if (has_access(core)) {
                return std::unexpected(InternalFailure("streaming index core is invalid"));
              }
              core.leaf = &physical;
              core.index_scan = &node;
            }
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            streaming_requires_snapshot_ = true;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalAutomaticIndexNode>) {
            auto joined = InspectJoinedAccess(physical, node.core_index, node.source);
            if (!joined.has_value()) {
              return std::unexpected(joined.error());
            }
            if (!*joined) {
              return std::unexpected(InternalFailure("automatic index is not a joined source"));
            }
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            streaming_requires_snapshot_ = true;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalValuesNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                has_access(streaming_cores_[node.core_index])) {
              return std::unexpected(InternalFailure("streaming VALUES core is invalid"));
            }
            streaming_cores_[node.core_index].leaf = &physical;
            streaming_cores_[node.core_index].values = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalFilterNode>) {
            if (node.input.value() >= node_cores.size() ||
                node_cores[node.input.value()] == kNoCore) {
              return std::unexpected(InternalFailure("streaming filter input is invalid"));
            }
            const std::size_t core_index = node_cores[node.input.value()];
            if (streaming_cores_[core_index].filter != nullptr) {
              return std::unexpected(InternalFailure("streaming core has duplicate filters"));
            }
            streaming_cores_[core_index].filter = &node;
            node_cores[index] = static_cast<std::uint32_t>(core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalAggregateNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                node.input.value() >= node_cores.size() ||
                node_cores[node.input.value()] == kNoCore ||
                node_cores[node.input.value()] != node.core_index ||
                streaming_cores_[node.core_index].aggregate != nullptr) {
              return std::unexpected(InternalFailure("streaming aggregate core is invalid"));
            }
            streaming_cores_[node.core_index].aggregate = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            streaming_aggregate_query_ = true;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalHavingNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                node.input.value() >= node_cores.size() ||
                node_cores[node.input.value()] == kNoCore ||
                node_cores[node.input.value()] != node.core_index ||
                streaming_cores_[node.core_index].having != nullptr) {
              return std::unexpected(InternalFailure("streaming HAVING core is invalid"));
            }
            streaming_cores_[node.core_index].having = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalProjectionNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                node.input.value() >= node_cores.size() ||
                node_cores[node.input.value()] == kNoCore ||
                node_cores[node.input.value()] != node.core_index ||
                streaming_cores_[node.core_index].projection != nullptr) {
              return std::unexpected(InternalFailure("streaming projection is invalid"));
            }
            streaming_cores_[node.core_index].projection = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalDistinctNode>) {
            if (node.core_index >= streaming_cores_.size() ||
                node.input.value() >= node_cores.size() ||
                node_cores[node.input.value()] == kNoCore ||
                node_cores[node.input.value()] != node.core_index ||
                streaming_cores_[node.core_index].distinct != nullptr ||
                node.strategy != PhysicalDistinctStrategy::EphemeralMembership) {
              return std::unexpected(InternalFailure("streaming DISTINCT core is invalid"));
            }
            streaming_cores_[node.core_index].distinct = &node;
            node_cores[index] = static_cast<std::uint32_t>(node.core_index);
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalCompoundNode>) {
            if (!native_compound_root_.has_value()) {
              const bool concatenate = node.operation == CompoundOperator::UnionAll &&
                                       node.strategy == PhysicalCompoundStrategy::Concatenate;
              const bool one = node.operation == CompoundOperator::Union &&
                               node.strategy == PhysicalCompoundStrategy::UnionLimitOne;
              const bool ephemeral_set = node.operation != CompoundOperator::UnionAll &&
                                         node.strategy == PhysicalCompoundStrategy::EphemeralSet;
              if (ordered || (!concatenate && !one && !ephemeral_set)) {
                return std::unexpected(
                    UnsupportedFailure("ordered compound SELECT lowering is not supported"));
              }
              if (ephemeral_set) {
                ephemeral_set_compound_ = &node;
              }
            }
            ++compound_count;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalAdvancedOrderNode>) {
            if (!ordered || advanced_order_ != nullptr) {
              return std::unexpected(InternalFailure("streaming advanced order is invalid"));
            }
            advanced_order_ = &node;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalLimitNode>) {
            if (limit_ != nullptr) {
              return std::unexpected(InternalFailure("streaming query has duplicate LIMIT nodes"));
            }
            limit_ = &node;
            return {};
          } else if constexpr (std::is_same_v<Node, PhysicalOutputNode>) {
            if (!ordered || output_ != nullptr || index + 1U != nodes.size()) {
              return std::unexpected(InternalFailure("streaming output metadata is invalid"));
            }
            output_ = &node;
            return {};
          } else {
            return std::unexpected(
                UnsupportedFailure("streaming query contains an unsupported physical node"));
          }
        },
        physical.payload);
    if (!step.has_value()) {
      return step;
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

LoweringResult<void> PlanLowerer::EmitJoinedLoopImpl(const StreamingCorePlan& core,
                                                     std::size_t depth, JoinedRowConsumer consume,
                                                     bool always_stops,
                                                     std::optional<Label> stopped,
                                                     std::span<const RightJoinContinuation> replays,
                                                     std::optional<TopNId> ordered_top_n) {
  std::optional<JoinedLoopFrame> opened;
  if (auto emitted = OpenJoinedLoop(core, depth, always_stops, replays, ordered_top_n, opened);
      !emitted.has_value()) {
    return emitted;
  }
  const auto& loop = AssumeValue(opened);
  if (loop.has_inner) {
    if (auto inner = EmitJoinedLoopImpl(core, depth + 1U, consume, always_stops, stopped, replays,
                                        ordered_top_n);
        !inner.has_value()) {
      return inner;
    }
  } else if (auto emitted = consume(JoinedRowTargets{
                 .rejected = loop.advance.value_or(loop.done),
                 .stopped = stopped,
                 .ordered_rejected = loop.ordered_rejected,
             });
             !emitted.has_value()) {
    return emitted;
  }
  return CloseJoinedLoop(core, depth, loop);
}

LoweringResult<void> PlanLowerer::EmitJoinedSourceRowsImpl(const StreamingCorePlan& core,
                                                           JoinedRowConsumer consume,
                                                           bool always_stops,
                                                           std::optional<Label> final_completion,
                                                           std::optional<RelationId> membership,
                                                           std::optional<TopNId> ordered_top_n) {
  if (core.join == nullptr || core.joined_sources.size() < 2U ||
      core.joined_sources.size() > kMaximumSelectSources) {
    return std::unexpected(InternalFailure("joined core has invalid source shape"));
  }
  std::vector<RightJoinContinuation> replays;
  for (std::size_t depth = 0; depth < core.joined_sources.size(); ++depth) {
    if (!core.joined_sources[depth].right_matches.has_value()) {
      continue;
    }
    auto published = CreateLabel();
    auto candidate = CreateLabel();
    auto done = CreateLabel();
    if (!published.has_value()) {
      return std::unexpected(published.error());
    }
    if (!candidate.has_value()) {
      return std::unexpected(candidate.error());
    }
    if (!done.has_value()) {
      return std::unexpected(done.error());
    }
    std::optional<Label> exhausted;
    if (core.joined_sources[depth].table_cursor.has_value()) {
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      exhausted = *label;
    }
    replays.push_back(RightJoinContinuation{
        .depth = depth,
        .published = *published,
        .replay_candidate = *candidate,
        .replay_done = *done,
        .replay_exhausted = exhausted,
    });
  }
  SetStreamingCoreContext(core);
  auto after = CreateLabel();
  if (!after.has_value()) {
    return std::unexpected(after.error());
  }
  if (auto guards = EmitStreamingGuards(core, *after); !guards.has_value()) {
    return guards;
  }
  for (const PhysicalNode& node : core.source_nodes) {
    const auto* join = std::get_if<PhysicalNestedLoopJoinNode>(&node.payload);
    if (join == nullptr) {
      continue;
    }
    for (const PhysicalJoinPredicatePlacement& predicate : join->predicates) {
      if (!predicate.source.has_value()) {
        if (predicate.outer_on) {
          return std::unexpected(InternalFailure("outer ON predicate has no source phase"));
        }
        if (auto emitted = EmitPredicate(predicate.predicate, *after); !emitted.has_value()) {
          return emitted;
        }
      }
    }
  }
  if (membership.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *membership});
        !opened.has_value()) {
      return opened;
    }
  }
  for (const JoinedSourcePlan& source : core.joined_sources) {
    if (!source.cursor.has_value() && !source.hash_join.has_value()) {
      return std::unexpected(InternalFailure("joined source has no cursor descriptor"));
    }
    if (source.index_null_pass.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      if (auto initialized =
              Append(LoadConstantInstruction{.constant = *zero, .output = *source.index_null_pass});
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (source.access_key_first.has_value() &&
        (source.automatic_relation.has_value() || source.hash_join.has_value() ||
         !replays.empty() ||
         (source.join != nullptr && SourceJoinPreservesLeft(source.join->join)))) {
      const RegisterId first = AssumeValue(source.access_key_first);
      auto null = EnsureNullConstant();
      if (!null.has_value()) {
        return std::unexpected(null.error());
      }
      for (std::uint32_t term = 0; term < source.access_key_capacity; ++term) {
        if (auto initialized = Append(LoadConstantInstruction{
                .constant = *null,
                .output = RegisterId{first.value() + term},
            });
            !initialized.has_value()) {
          return initialized;
        }
      }
    }
    if (!replays.empty() && source.matched.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *zero,
              .output = AssumeValue(source.matched),
          });
          !initialized.has_value()) {
        return initialized;
      }
    }
    if (source.automatic_relation.has_value()) {
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.automatic_relation)});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.hash_join.has_value()) {
      if (auto opened = Append(OpenHashJoinInstruction{.hash_join = *source.hash_join});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.in_relation.has_value()) {
      if (source.in_key_register.has_value()) {
        auto null = EnsureNullConstant();
        if (!null.has_value()) {
          return std::unexpected(null.error());
        }
        if (auto initialized = Append(
                LoadConstantInstruction{.constant = *null, .output = *source.in_key_register});
            !initialized.has_value()) {
          return initialized;
        }
      }
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.in_relation)});
          !opened.has_value()) {
        return opened;
      }
    }
    const bool skip_direct_working =
        recursive_working_row_base_.has_value() && source.declaration != nullptr &&
        source.declaration->kind == BoundSourceKind::RecursiveWorkingTable;
    if (source.cursor.has_value() && !skip_direct_working && !IsHoistedReadCursor(*source.cursor)) {
      if (auto opened = Append(OpenReadCursorInstruction{.cursor = *source.cursor});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.table_cursor.has_value() && !IsHoistedReadCursor(*source.table_cursor)) {
      if (auto opened =
              Append(OpenReadCursorInstruction{.cursor = AssumeValue(source.table_cursor)});
          !opened.has_value()) {
        return opened;
      }
    }
    if (source.right_matches.has_value()) {
      auto zero = EnsureZeroConstant();
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      if (auto initialized = Append(LoadConstantInstruction{
              .constant = *zero,
              .output = AssumeValue(source.replay_mode),
          });
          !initialized.has_value()) {
        return initialized;
      }
      if (auto opened =
              Append(OpenRelationInstruction{.relation = AssumeValue(source.right_matches)});
          !opened.has_value()) {
        return opened;
      }
    }
  }
  std::optional<Label> stopped;
  if (final_completion.has_value()) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    stopped = *label;
  }
  if (auto loop =
          EmitJoinedLoopImpl(core, 0U, consume, always_stops, stopped, replays, ordered_top_n);
      !loop.has_value()) {
    return loop;
  }
  for (const RightJoinContinuation& replay : replays) {
    if (auto emitted = EmitRightJoinReplay(core, replay); !emitted.has_value()) {
      return emitted;
    }
  }
  if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
    return closed;
  }
  if (stopped.has_value()) {
    if (auto jumped = EmitJump(*after); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = BindLabel(*stopped); !bound.has_value()) {
      return bound;
    }
    if (auto closed = EmitJoinedSourceClose(core, membership); !closed.has_value()) {
      return closed;
    }
    if (auto jumped = EmitJump(AssumeValue(final_completion)); !jumped.has_value()) {
      return jumped;
    }
  }
  return BindLabel(*after);
}

LoweringResult<void> PlanLowerer::EmitStreamingCursorRowsImpl(
    const StreamingCorePlan& core, Label unpositioned_completion,
    std::optional<Label> positioned_completion, std::optional<Label> consumed_completion,
    StreamingCursorConsumer consume) {
  if (!core.cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming cursor access has no cursor"));
  }
  const PhysicalIndexScanNode* index = core.index_scan;
  if (index != nullptr && !core.index_cursor.has_value()) {
    return std::unexpected(InternalFailure("streaming index access has no index cursor"));
  }
  const CursorId cursor = index != nullptr ? AssumeValue(core.index_cursor) : *core.cursor;
  const bool table_lookup = index != nullptr && !index->covering;
  if (core.in_relation.has_value()) {
    if (auto opened = Append(OpenRelationInstruction{.relation = *core.in_relation});
        !opened.has_value()) {
      return opened;
    }
  }
  if (auto opened = Append(OpenReadCursorInstruction{.cursor = cursor}); !opened.has_value()) {
    return opened;
  }
  if (table_lookup) {
    if (auto opened = Append(OpenReadCursorInstruction{.cursor = *core.cursor});
        !opened.has_value()) {
      return opened;
    }
  }
  if (core.rowid_lookup != nullptr) {
    if (core.rowid_lookup->in_source.has_value()) {
      if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
        return std::unexpected(
            InternalFailure("streaming rowid IN lookup resources are incomplete"));
      }
      const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
      const bool needs_adv_pos = !consumed_completion.has_value() || may_reject;
      auto in_loop = CreateLabel();
      std::optional<Label> in_adv_pos;
      if (needs_adv_pos) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(lbl.error());
        }
        in_adv_pos = *lbl;
      }
      auto in_adv_unpos = CreateLabel();
      if (!in_loop.has_value() || !in_adv_unpos.has_value()) {
        return std::unexpected(InternalFailure("unable to create streaming rowid IN labels"));
      }
      if (auto populated =
              EmitPopulateInKeyRelation(*core.in_relation, *read_registers_->in_key_register,
                                        *core.rowid_lookup->in_source, true, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(*core.in_relation, unpositioned_completion),
          "unable to rewind streaming rowid IN relation");
      if (!rewound.has_value()) {
        return std::unexpected(rewound.error());
      }
      if (auto bound = BindLabel(*in_loop); !bound.has_value()) {
        return bound;
      }
      if (auto read_key = Append(ReadRelationFieldInstruction{
              .relation = *core.in_relation,
              .field = 0,
              .output = *read_registers_->in_key_register,
          });
          !read_key.has_value()) {
        return read_key;
      }
      if (auto skipped =
              EmitJumpIf(*read_registers_->in_key_register, JumpCondition::IfNull, *in_adv_unpos);
          !skipped.has_value()) {
        return skipped;
      }
      auto sought =
          ConvertProgramResult(AssumeValue(builder_).EmitSeekRowId(
                                   cursor, *read_registers_->in_key_register, *in_adv_unpos),
                               "unable to emit streaming rowid IN seek");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
      const Label rejected =
          in_adv_pos.has_value() ? *in_adv_pos : AssumeValue(consumed_completion);
      if (auto consumed = consume(rejected); !consumed.has_value()) {
        return consumed;
      }
      if (consumed_completion.has_value()) {
        if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
          return jumped;
        }
      }
      if (in_adv_pos.has_value()) {
        if (auto bound = BindLabel(*in_adv_pos); !bound.has_value()) {
          return bound;
        }
        if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
            !cleared.has_value()) {
          return cleared;
        }
      }
      if (auto bound = BindLabel(*in_adv_unpos); !bound.has_value()) {
        return bound;
      }
      auto next_in =
          ConvertProgramResult(AssumeValue(builder_).EmitNextRelation(*core.in_relation, *in_loop),
                               "unable to advance streaming rowid IN relation");
      if (!next_in.has_value()) {
        return std::unexpected(next_in.error());
      }
      return EmitJump(unpositioned_completion);
    }
    auto key = EmitRowIdLookupKey(core.rowid_lookup->key);
    if (!key.has_value()) {
      return std::unexpected(key.error());
    }
    auto sought = ConvertProgramResult(
        AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion),
        "unable to emit streaming rowid seek");
    if (!sought.has_value()) {
      return std::unexpected(sought.error());
    }
    const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
    if (!positioned_completion.has_value() && (!consumed_completion.has_value() || may_reject)) {
      return std::unexpected(InternalFailure("streaming rowid seek has no positioned completion"));
    }
    const Label rejected = positioned_completion.has_value() ? *positioned_completion
                                                             : AssumeValue(consumed_completion);
    if (auto consumed = consume(rejected); !consumed.has_value()) {
      return consumed;
    }
    const Label completed =
        consumed_completion.has_value() ? *consumed_completion : AssumeValue(positioned_completion);
    return EmitJump(completed);
  }

  auto row = CreateLabel();
  if (!row.has_value()) {
    return std::unexpected(row.error());
  }
  const bool may_reject = core.filter != nullptr && !core.filter->predicates.empty();
  std::optional<Label> advance;
  if (!consumed_completion.has_value() || may_reject) {
    auto label = CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    advance = *label;
  }
  bool reverse = false;
  std::optional<lowering_internal::RowIdTraversal> range_traversal;
  std::optional<IndexTraversal> index_traversal;
  std::optional<IndexNullScan> null_scan;
  struct StreamingInScan {
    RelationId relation;
    RegisterId key_reg;
    Label loop;
    std::optional<Label> adv_pos{};
    Label adv_unpos;
    Label done_reset;
  };
  std::optional<StreamingInScan> in_scan;
  std::uint32_t index_end_key_count = 0;
  std::optional<Label> positioned_end;
  std::optional<RegisterId> end_key;
  if (index != nullptr) {
    auto resolved = ResolveIndexTraversal(*index, *bound_select_->catalog());
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    index_traversal = *resolved;
    reverse = index->direction == PhysicalScanDirection::Reverse;
    const PhysicalInKeySource* in_source = nullptr;
    for (const PhysicalIndexEquality& equality : index->equalities) {
      if (equality.in_source.has_value()) {
        in_source = &*equality.in_source;
        break;
      }
    }
    if (index->two_pass_null_order || index->like_blob_fallback) {
      auto created = CreateIndexNullScan(*index_traversal, read_registers_->index_null_pass,
                                         index->like_blob_fallback);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      null_scan = *created;
    }
    if (!index->equalities.empty() || index->range.has_value()) {
      if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::start,
                                              unpositioned_completion);
          !keys.has_value()) {
        return keys;
      }
    }
    if (in_source != nullptr) {
      if (null_scan.has_value()) {
        return std::unexpected(InternalFailure(
            "streaming index IN scan cannot combine with two-pass NULL or LIKE fallback scan"));
      }
      if (!core.in_relation.has_value() || !read_registers_->in_key_register.has_value()) {
        return std::unexpected(InternalFailure("streaming index IN scan resources are incomplete"));
      }
      auto loop_lbl = CreateLabel();
      std::optional<Label> adv_pos;
      if (!null_scan.has_value() && index_traversal->has_end_key) {
        auto lbl = CreateLabel();
        if (!lbl.has_value()) {
          return std::unexpected(lbl.error());
        }
        adv_pos = *lbl;
      }
      auto adv_unpos = CreateLabel();
      auto done_reset = CreateLabel();
      if (!loop_lbl.has_value() || !adv_unpos.has_value() || !done_reset.has_value()) {
        return std::unexpected(InternalFailure("unable to create streaming index IN labels"));
      }
      in_scan = StreamingInScan{
          .relation = *core.in_relation,
          .key_reg = *read_registers_->in_key_register,
          .loop = *loop_lbl,
          .adv_pos = adv_pos,
          .adv_unpos = *adv_unpos,
          .done_reset = *done_reset,
      };
      if (auto populated = EmitPopulateInKeyRelation(in_scan->relation, in_scan->key_reg,
                                                     *in_source, false, true);
          !populated.has_value()) {
        return populated;
      }
      auto rewound_in = ConvertProgramResult(
          AssumeValue(builder_).EmitRewindRelation(in_scan->relation, in_scan->done_reset),
          "unable to rewind streaming index IN relation");
      if (!rewound_in.has_value()) {
        return std::unexpected(rewound_in.error());
      }
      if (auto bound = BindLabel(in_scan->loop); !bound.has_value()) {
        return bound;
      }
      if (auto read_key = Append(ReadRelationFieldInstruction{
              .relation = in_scan->relation,
              .field = 0,
              .output = in_scan->key_reg,
          });
          !read_key.has_value()) {
        return read_key;
      }
      if (auto skipped = EmitJumpIf(in_scan->key_reg, JumpCondition::IfNull, in_scan->adv_unpos);
          !skipped.has_value()) {
        return skipped;
      }
    }
    const Label seek_miss_target =
        in_scan.has_value() ? in_scan->adv_unpos : unpositioned_completion;
    std::uint32_t start_key_count = 0;
    if (index_traversal->has_start_key) {
      auto key = EmitIndexKeyBlock(*index, index_traversal->start);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      start_key_count = *key;
      if (null_scan.has_value()) {
        if (auto started = EmitIndexNullScanStart(
                *index, *null_scan, cursor, AssumeValue(read_registers_->index_key_first), *key);
            !started.has_value()) {
          return started;
        }
      } else {
        auto sought = ConvertProgramResult(
            EmitIndexTraversalSeek(AssumeValue(builder_), *index, *index_traversal, cursor,
                                   AssumeValue(read_registers_->index_key_first), *key,
                                   seek_miss_target),
            "unable to emit streaming index seek");
        if (!sought.has_value()) {
          return std::unexpected(sought.error());
        }
      }
    } else {
      auto positioned =
          ConvertProgramResult(reverse ? AssumeValue(builder_).EmitLast(cursor, seek_miss_target)
                                       : AssumeValue(builder_).EmitRewind(cursor, seek_miss_target),
                               "unable to emit streaming index positioning");
      if (!positioned.has_value()) {
        return std::unexpected(positioned.error());
      }
    }
    if (index->like_blob_fallback) {
      index_end_key_count = start_key_count;
    } else if (index_traversal->has_end_key) {
      if (auto keys = EmitIndexKeyExpressions(*index, *index_traversal, IndexKeyPhase::end,
                                              seek_miss_target, cursor);
          !keys.has_value()) {
        return keys;
      }
      auto key = EmitIndexKeyBlock(*index, index_traversal->end, IndexKeyPhase::end);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      index_end_key_count = *key;
    }
  } else if (core.rowid_range != nullptr) {
    auto resolved = ResolveRowIdTraversal(*core.rowid_range);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    range_traversal = *resolved;
    if (range_traversal->end != nullptr && !read_registers_->rowid_range_end.has_value()) {
      return std::unexpected(InternalFailure("streaming rowid range end registers are incomplete"));
    }
    reverse = range_traversal->reverse;
    if (range_traversal->start != nullptr) {
      auto key = EmitExpressionAtHome(range_traversal->start->key);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      auto sought = ConvertProgramResult(
          AssumeValue(builder_).EmitSeekRowId(cursor, *key, unpositioned_completion,
                                              range_traversal->start_mode),
          "unable to emit streaming rowid range seek");
      if (!sought.has_value()) {
        return std::unexpected(sought.error());
      }
    } else {
      const ProgramResult<InstructionAddress> positioned =
          reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                  : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
      auto rewound =
          ConvertProgramResult(positioned, "unable to emit streaming rowid range positioning");
      if (!rewound.has_value()) {
        return std::unexpected(rewound.error());
      }
    }
    if (range_traversal->end != nullptr) {
      auto key = EmitExpressionAtHome(range_traversal->end->key);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      end_key = *key;
      auto label = CreateLabel();
      if (!label.has_value()) {
        return std::unexpected(label.error());
      }
      positioned_end = *label;
    }
  } else {
    if (core.table_scan == nullptr) {
      return std::unexpected(InternalFailure("streaming cursor access kind is unsupported"));
    }
    if (core.table_scan->source_kind == BoundSourceKind::VirtualTable) {
      if (!core.table_scan->virtual_table.has_value()) {
        return std::unexpected(InternalFailure("virtual table scan missing BestIndex plan"));
      }
      reverse = false;
      if (auto filtered = EmitVirtualTableFilter(cursor, *core.table_scan->virtual_table,
                                                 unpositioned_completion);
          !filtered.has_value()) {
        return filtered;
      }
    } else {
      reverse = core.table_scan->direction == PhysicalScanDirection::Reverse;
      const ProgramResult<InstructionAddress> positioned =
          reverse ? AssumeValue(builder_).EmitLast(cursor, unpositioned_completion)
                  : AssumeValue(builder_).EmitRewind(cursor, unpositioned_completion);
      auto rewound = ConvertProgramResult(positioned, "unable to emit streaming table positioning");
      if (!rewound.has_value()) {
        return std::unexpected(rewound.error());
      }
    }
  }

  if (auto bound = BindLabel(*row); !bound.has_value()) {
    return bound;
  }
  if (null_scan.has_value()) {
    if (auto checked = EmitIndexNullScanEndCheck(*index, *null_scan, cursor,
                                                 AssumeValue(read_registers_->index_key_first),
                                                 index_end_key_count);
        !checked.has_value()) {
      return checked;
    }
  } else if (index_traversal.has_value() && index_traversal->has_end_key) {
    const Label end_target =
        in_scan.has_value() ? AssumeValue(in_scan->adv_pos) : unpositioned_completion;
    auto checked = ConvertProgramResult(
        EmitIndexTraversalEndCheck(AssumeValue(builder_), *index, *index_traversal, cursor,
                                   AssumeValue(read_registers_->index_key_first),
                                   index_end_key_count, end_target),
        "unable to check streaming index boundary");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
  }
  if (table_lookup) {
    if (!read_registers_->index_rowid_register.has_value()) {
      return std::unexpected(InternalFailure("streaming index lookup has no rowid register"));
    }
    if (auto sought = EmitIndexTableLookup(AssumeValue(builder_), cursor, *core.cursor,
                                           *read_registers_->index_rowid_register, false,
                                           core.index_lookup_pk_count);
        !sought.has_value()) {
      return sought;
    }
  }
  if (positioned_end.has_value()) {
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(binary.error());
    }
    const lowering_internal::RowIdRangeEndRegisters& range_end =
        AssumeValue(read_registers_->rowid_range_end);
    if (auto checked = EmitRowIdTraversalEndCheck(
            AssumeValue(builder_), AssumeValue(range_traversal), cursor, AssumeValue(end_key),
            range_end.rowid, range_end.comparison, *binary, *positioned_end);
        !checked.has_value()) {
      return checked;
    }
  }
  const Label rejected = advance.has_value() ? *advance : AssumeValue(consumed_completion);
  if (auto consumed = consume(rejected); !consumed.has_value()) {
    return consumed;
  }
  if (consumed_completion.has_value()) {
    if (auto jumped = EmitJump(*consumed_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  if (advance.has_value()) {
    if (auto bound = BindLabel(*advance); !bound.has_value()) {
      return bound;
    }
    if (table_lookup) {
      // Match the unpositioned table state on seek-miss and index-end edges.
      if (auto cleared = Append(NullRowInstruction{.cursor = *core.cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
    }
    const ProgramResult<InstructionAddress> advanced =
        reverse ? AssumeValue(builder_).EmitPrevious(cursor, *row)
                : AssumeValue(builder_).EmitNext(cursor, *row);
    auto next = ConvertProgramResult(advanced, "unable to emit streaming cursor advance");
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    if (in_scan.has_value()) {
      if (auto jumped = EmitJump(in_scan->adv_unpos); !jumped.has_value()) {
        return jumped;
      }
    } else if (!null_scan.has_value()) {
      if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
        return jumped;
      }
    }
  }
  if (in_scan.has_value()) {
    if (in_scan->adv_pos.has_value()) {
      if (auto bound = BindLabel(*in_scan->adv_pos); !bound.has_value()) {
        return bound;
      }
      if (auto cleared = Append(NullRowInstruction{.cursor = cursor, .enabled = false});
          !cleared.has_value()) {
        return cleared;
      }
    }
    if (auto bound = BindLabel(in_scan->adv_unpos); !bound.has_value()) {
      return bound;
    }
    auto next_in = ConvertProgramResult(
        AssumeValue(builder_).EmitNextRelation(in_scan->relation, in_scan->loop),
        "unable to advance streaming index IN relation");
    if (!next_in.has_value()) {
      return std::unexpected(next_in.error());
    }
    if (auto bound = BindLabel(in_scan->done_reset); !bound.has_value()) {
      return bound;
    }
    // Reset in_relation back to Writing state so Exhausted edges from RewindRelation/NextRelation
    // match the Writing edge from NULL-rejecting start key expressions at unpositioned_completion.
    if (auto reset = Append(ResetRelationInstruction{.relation = in_scan->relation});
        !reset.has_value()) {
      return reset;
    }
    if (auto jumped = EmitJump(unpositioned_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  if (null_scan.has_value()) {
    if (auto completed = EmitIndexNullScanCompletion(
            *null_scan, cursor, table_lookup ? core.cursor : std::nullopt, unpositioned_completion);
        !completed.has_value()) {
      return completed;
    }
  }
  if (positioned_end.has_value()) {
    if (!positioned_completion.has_value()) {
      return std::unexpected(InternalFailure("streaming rowid range has no positioned completion"));
    }
    if (auto bound = BindLabel(*positioned_end); !bound.has_value()) {
      return bound;
    }
    if (auto jumped = EmitJump(*positioned_completion); !jumped.has_value()) {
      return jumped;
    }
  }
  return {};
}

}  // namespace modern_sqlite::lowering_detail
