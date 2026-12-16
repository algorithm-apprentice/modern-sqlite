#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

LoweringResult<void> PlanLowerer::AddBoundConstants() {
  for (std::size_t index = 0; index < expressions_.size(); ++index) {
    const auto* literal = std::get_if<BoundLiteralExpression>(&expressions_[index].payload);
    if (literal == nullptr) {
      continue;
    }
    auto constant = AddConstant(literal->value.Clone());
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    literal_constants_[index] = *constant;
  }
  return {};
}

LoweringResult<SymbolId> PlanLowerer::AddNamedSymbol(std::string_view name) {
  return ConvertProgramResult(AssumeValue(builder_).AddSymbol(std::string{name}),
                              "unable to add a bytecode symbol");
}

LoweringResult<void> PlanLowerer::AddBoundSymbols() {
  collation_symbols_.reserve(collations_.size());
  for (const BoundCollation& collation : collations_) {
    auto symbol = AddNamedSymbol(collation.name);
    if (!symbol.has_value()) {
      return std::unexpected(std::move(symbol.error()));
    }
    collation_symbols_.push_back(*symbol);
  }

  function_symbols_.reserve(functions_.size());
  for (const BoundScalarFunction& function : functions_) {
    auto symbol = AddNamedSymbol(function.name);
    if (!symbol.has_value()) {
      return std::unexpected(std::move(symbol.error()));
    }
    function_symbols_.push_back(*symbol);
  }
  aggregate_function_symbols_.reserve(aggregate_functions_.size());
  for (const BoundAggregateFunction& function : aggregate_functions_) {
    auto symbol = AddNamedSymbol(function.name);
    if (!symbol.has_value()) {
      return std::unexpected(std::move(symbol.error()));
    }
    aggregate_function_symbols_.push_back(*symbol);
  }
  return {};
}

LoweringResult<void> PlanLowerer::AddGlobalAggregateDescriptors() {
  if (aggregate_program_ == nullptr || !agg_state_.has_value() ||
      agg_state_->descriptors.size() != aggregate_invocations_.size()) {
    return std::unexpected(InternalFailure("global aggregate descriptors are unavailable"));
  }
  if (CanUseHashGroupMode()) {
    return {};
  }
  if (aggregate_ != nullptr && aggregate_->strategy == PhysicalAggregateStrategy::IndexedMinMax &&
      aggregate_->min_max.has_value() &&
      aggregate_->min_max->null_strategy ==
          PhysicalMinMaxNullStrategy::NonNullFirstWithSingleNullFallback &&
      index_scan_ != nullptr) {
    auto constant = AddConstant(SqlValue{});
    if (!constant.has_value()) {
      return std::unexpected(std::move(constant.error()));
    }
    indexed_min_max_null_constant_ = *constant;
  }
  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
    if (invocation.function.value() >= aggregate_function_symbols_.size() ||
        invocation.collation.value() >= collation_symbols_.size() ||
        invocation.arguments.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(InternalFailure("bound aggregate descriptor is invalid"));
    }
    auto descriptor = ConvertProgramResult(
        AssumeValue(builder_).AddAggregate(AggregateDescriptor{
            .function = aggregate_function_symbols_[invocation.function.value()],
            .collation = collation_symbols_[invocation.collation.value()],
            .argument_count = static_cast<std::uint32_t>(invocation.arguments.size()),
            .defer_integer_overflow = invocation.defer_integer_overflow,
        }),
        "unable to add aggregate descriptor");
    if (!descriptor.has_value()) {
      return std::unexpected(std::move(descriptor.error()));
    }
    AssumeValue(agg_state_).descriptors[invocation_id.value()] = *descriptor;
  }
  return {};
}

LoweringResult<OrderingRecordDescriptor> PlanLowerer::BuildAggregateDistinctDescriptor(
    const BoundAggregateInvocation& invocation) {
  if (invocation.collation.value() >= collation_symbols_.size()) {
    return std::unexpected(InternalFailure("aggregate DISTINCT descriptor is invalid"));
  }
  if (auto shape =
          ValidateDistinctAggregateArgumentCount(invocation.arguments.size(), invocation.span);
      !shape.has_value()) {
    return std::unexpected(lowering_internal::BoundValueFailure(
        PlanLoweringErrorCode::AggregateDistinctShape, std::move(shape.error())));
  }
  OrderingRecordDescriptor descriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {},
  };
  descriptor.key_columns.push_back(OrderingColumnMetadata{
      .collation = collation_symbols_[invocation.collation.value()],
      .order = BytecodeSortOrder::Ascending,
      .null_placement = BytecodeNullPlacement::First,
  });
  return descriptor;
}

LoweringResult<OrderingRecordDescriptor> PlanLowerer::BuildAggregateOrderDescriptor(
    const BoundAggregateInvocation& invocation, std::uint32_t order_key_count,
    std::uint32_t record_field_count) {
  if (record_field_count == 0U || order_key_count != invocation.order_by.size()) {
    return std::unexpected(InternalFailure("aggregate ordering descriptor is invalid"));
  }
  OrderingRecordDescriptor descriptor{
      .field_count = record_field_count,
      .key_field_count = order_key_count,
      .key_columns = {},
  };
  descriptor.key_columns.reserve(invocation.order_by.size());
  for (const BoundOrderingTerm& term : invocation.order_by) {
    if (term.collation.value() >= collation_symbols_.size()) {
      return std::unexpected(InternalFailure("aggregate order collation is unavailable"));
    }
    descriptor.key_columns.push_back(OrderingColumnMetadata{
        .collation = collation_symbols_[term.collation.value()],
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
        .null_placement = term.null_placement,
    });
  }
  return descriptor;
}

LoweringResult<void> PlanLowerer::AddAggregateModifierDescriptors() {
  if (aggregate_program_ == nullptr || !agg_state_.has_value() ||
      agg_state_->modifier_runtimes.size() != aggregate_invocations_.size()) {
    return std::unexpected(InternalFailure("aggregate modifier descriptors are unavailable"));
  }
  for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
    const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
    lowering_internal::AggregateModifierRuntime& runtime =
        AssumeValue(agg_state_->modifier_runtimes[invocation_id.value()]);
    auto added = std::visit(
        [&](auto& state) -> LoweringResult<void> {
          using T = std::remove_cvref_t<decltype(state)>;
          if constexpr (std::is_same_v<T, lowering_internal::DirectAggregateModifier>) {
            return {};
          } else if constexpr (std::is_same_v<T, lowering_internal::DistinctAggregateModifier>) {
            auto descriptor = BuildAggregateDistinctDescriptor(invocation);
            if (!descriptor.has_value()) {
              return std::unexpected(std::move(descriptor.error()));
            }
            auto relation =
                ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(*descriptor)),
                                     "unable to add aggregate DISTINCT relation descriptor");
            if (!relation.has_value()) {
              return std::unexpected(std::move(relation.error()));
            }
            state.relation = *relation;
            return {};
          } else if constexpr (std::is_same_v<T, lowering_internal::OrderedAggregateModifier>) {
            auto descriptor = BuildAggregateOrderDescriptor(invocation, state.order_key_count,
                                                            state.record_field_count);
            if (!descriptor.has_value()) {
              return std::unexpected(std::move(descriptor.error()));
            }
            auto sorter =
                ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(*descriptor)),
                                     "unable to add aggregate ordering sorter descriptor");
            if (!sorter.has_value()) {
              return std::unexpected(std::move(sorter.error()));
            }
            state.sorter = *sorter;
            return {};
          } else if constexpr (std::is_same_v<
                                   T, lowering_internal::DistinctOrderedAggregateModifier>) {
            auto distinct_descriptor = BuildAggregateDistinctDescriptor(invocation);
            if (!distinct_descriptor.has_value()) {
              return std::unexpected(std::move(distinct_descriptor.error()));
            }
            auto relation = ConvertProgramResult(
                AssumeValue(builder_).AddRelation(std::move(*distinct_descriptor)),
                "unable to add aggregate DISTINCT relation descriptor");
            if (!relation.has_value()) {
              return std::unexpected(std::move(relation.error()));
            }
            state.relation = *relation;
            auto order_descriptor = BuildAggregateOrderDescriptor(invocation, state.order_key_count,
                                                                  state.record_field_count);
            if (!order_descriptor.has_value()) {
              return std::unexpected(std::move(order_descriptor.error()));
            }
            auto sorter =
                ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(*order_descriptor)),
                                     "unable to add aggregate ordering sorter descriptor");
            if (!sorter.has_value()) {
              return std::unexpected(std::move(sorter.error()));
            }
            state.sorter = *sorter;
            return {};
          } else {
            static_assert(std::is_same_v<T, lowering_internal::UniqueOrderedAggregateModifier>);
            if (invocation.order_by.size() != 1U ||
                invocation.order_by.front().collation != invocation.collation) {
              return std::unexpected(
                  InternalFailure("unique ordered aggregate collation is inconsistent"));
            }
            auto descriptor = BuildAggregateOrderDescriptor(invocation, state.order_key_count,
                                                            state.record_field_count);
            if (!descriptor.has_value()) {
              return std::unexpected(std::move(descriptor.error()));
            }
            auto relation =
                ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(*descriptor)),
                                     "unable to add unique ordered aggregate relation descriptor");
            if (!relation.has_value()) {
              return std::unexpected(std::move(relation.error()));
            }
            state.relation = *relation;
            return {};
          }
        },
        runtime.storage);
    if (!added.has_value()) {
      return added;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AddGroupedAggregateDescriptors() {
  if (aggregate_program_ == nullptr || aggregate_ == nullptr) {
    return std::unexpected(InternalFailure("grouped aggregate descriptors are unavailable"));
  }
  if (aggregate_->strategy == PhysicalAggregateStrategy::SortedGroup) {
    if (CanUseHashGroupMode()) {
      const std::size_t step_count = HashGroupStepValueCount();
      if (step_count > std::numeric_limits<std::uint32_t>::max() ||
          aggregate_program_->group_by.size() > std::numeric_limits<std::uint32_t>::max() ||
          aggregate_program_->representative_leaves.size() >
              std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                           "hash-group descriptor exceeds bytecode field identities"));
      }
      HashGroupDescriptor descriptor{
          .key_columns = {},
          .representative_count =
              static_cast<std::uint32_t>(aggregate_program_->representative_leaves.size()),
          .aggregates = {},
          .aggregate_has_filter = {},
          .step_value_count = static_cast<std::uint32_t>(step_count),
      };
      descriptor.key_columns.reserve(aggregate_program_->group_by.size());
      for (std::size_t index = 0; index < aggregate_program_->group_by.size(); ++index) {
        const BoundGroupingTerm& term = aggregate_program_->group_by[index];
        if (term.collation.value() >= collation_symbols_.size()) {
          return std::unexpected(InternalFailure("hash-group key collation is unavailable"));
        }
        const auto delivered = std::ranges::find_if(
            aggregate_->grouping_order, [index](const PhysicalGroupingOrderTerm& candidate) {
              return candidate.group_term_index == index;
            });
        if (delivered == aggregate_->grouping_order.end()) {
          return std::unexpected(InternalFailure("hash-group delivery metadata is incomplete"));
        }
        descriptor.key_columns.push_back(OrderingColumnMetadata{
            .collation = collation_symbols_[term.collation.value()],
            .order = delivered->order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                               : BytecodeSortOrder::Ascending,
            .null_placement = delivered->null_placement,
        });
      }
      descriptor.aggregates.reserve(aggregate_program_->invocations.size());
      descriptor.aggregate_has_filter.reserve(aggregate_program_->invocations.size());
      for (const BoundAggregateInvocationId invocation_id : aggregate_program_->invocations) {
        const BoundAggregateInvocation& invocation = aggregate_invocations_[invocation_id.value()];
        if (invocation.function.value() >= aggregate_function_symbols_.size() ||
            invocation.collation.value() >= collation_symbols_.size() ||
            invocation.arguments.size() > std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(InternalFailure("hash-group aggregate descriptor is invalid"));
        }
        descriptor.aggregates.push_back(AggregateDescriptor{
            .function = aggregate_function_symbols_[invocation.function.value()],
            .collation = collation_symbols_[invocation.collation.value()],
            .argument_count = static_cast<std::uint32_t>(invocation.arguments.size()),
            .defer_integer_overflow = invocation.defer_integer_overflow,
        });
        descriptor.aggregate_has_filter.push_back(invocation.filter.has_value() ? std::uint8_t{1U}
                                                                                : std::uint8_t{0U});
      }
      auto added = ConvertProgramResult(AssumeValue(builder_).AddHashGroup(std::move(descriptor)),
                                        "unable to add grouped hash-group descriptor");
      if (!added.has_value()) {
        return std::unexpected(std::move(added.error()));
      }
      read_registers_->grouped_hash_group = *added;
      if (HasOrdering()) {
        return AddOrderingDescriptors();
      }
      return {};
    }
    const std::size_t retained_count =
        agg_state_.has_value() ? agg_state_->grouped_retained_leaves.size() : 0U;
    const std::size_t field_count = aggregate_program_->group_by.size() + retained_count;
    if (field_count > std::numeric_limits<std::uint32_t>::max() ||
        aggregate_program_->group_by.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(
          ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                         "group sorter descriptor exceeds bytecode field identities"));
    }
    OrderingRecordDescriptor descriptor{
        .field_count = static_cast<std::uint32_t>(field_count),
        .key_field_count = static_cast<std::uint32_t>(aggregate_program_->group_by.size()),
        .key_columns = {},
    };
    descriptor.key_columns.reserve(aggregate_program_->group_by.size());
    for (std::size_t index = 0; index < aggregate_program_->group_by.size(); ++index) {
      const BoundGroupingTerm& term = aggregate_program_->group_by[index];
      if (term.collation.value() >= collation_symbols_.size()) {
        return std::unexpected(InternalFailure("group sorter collation is unavailable"));
      }
      const auto delivered = std::ranges::find_if(
          aggregate_->grouping_order, [index](const PhysicalGroupingOrderTerm& candidate) {
            return candidate.group_term_index == index;
          });
      if (delivered == aggregate_->grouping_order.end()) {
        return std::unexpected(InternalFailure("group sorter delivery metadata is incomplete"));
      }
      descriptor.key_columns.push_back(OrderingColumnMetadata{
          .collation = collation_symbols_[term.collation.value()],
          .order = delivered->order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                             : BytecodeSortOrder::Ascending,
          .null_placement = delivered->null_placement,
      });
    }
    auto sorter = ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(descriptor)),
                                       "unable to add grouped aggregate sorter descriptor");
    if (!sorter.has_value()) {
      return std::unexpected(std::move(sorter.error()));
    }
    read_registers_->grouped_sorter = *sorter;
  }
  if (HasOrdering()) {
    return AddOrderingDescriptors();
  }
  return {};
}

void PlanLowerer::AppendOrderingColumn(std::vector<OrderingColumnMetadata>& columns,
                                       OrderingColumnMetadata column) {
  columns.push_back(column);
}

void PlanLowerer::AppendOrderingColumn(std::vector<RecordComparisonColumnMetadata>& columns,
                                       OrderingColumnMetadata column) {
  columns.push_back(RecordComparisonColumnMetadata{
      .field_index = static_cast<std::uint32_t>(columns.size()), .ordering = column});
}

LoweringResult<OrderingColumnMetadata> PlanLowerer::OrderingColumnFor(
    BoundCollationId collation, SortOrder order, BoundNullPlacement nulls) const {
  if (collation.value() >= collation_symbols_.size()) {
    return std::unexpected(InternalFailure("ordering collation is not published"));
  }
  return OrderingColumnMetadata{
      .collation = collation_symbols_[collation.value()],
      .order = order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                              : BytecodeSortOrder::Ascending,
      .null_placement = nulls,
  };
}

LoweringResult<OrderingRecordDescriptor> PlanLowerer::BuildOrderKeyDescriptor(
    std::span<const BoundOrderingTerm> terms, std::size_t payload_count) {
  const std::size_t field_count = terms.size() + payload_count;
  if (field_count > std::numeric_limits<std::uint32_t>::max() ||
      terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                       "sorter descriptor exceeds bytecode field identities"));
  }
  OrderingRecordDescriptor descriptor{
      .field_count = static_cast<std::uint32_t>(field_count),
      .key_field_count = static_cast<std::uint32_t>(terms.size()),
      .key_columns = {},
  };
  descriptor.key_columns.reserve(terms.size());
  if (auto appended = AppendOrderKeyColumns(terms, descriptor.key_columns); !appended.has_value()) {
    return std::unexpected(std::move(appended.error()));
  }
  return descriptor;
}

LoweringResult<OrderingRecordDescriptor> PlanLowerer::BuildOrderingDescriptor() {
  if (active_core_order_ != nullptr) {
    return BuildOrderKeyDescriptor(
        std::span<const BoundOrderingTerm>{active_core_order_->terms}.subspan(
            active_core_order_->ordered_prefix),
        active_core_order_->layout.payload_values.size());
  }
  if (wrapper_order_layout_ != nullptr && read_registers_ == &pooled_read_registers_) {
    return BuildOrderKeyDescriptor(advanced_order_->terms,
                                   wrapper_order_layout_->payload_values.size());
  }
  if (sort_ == nullptr) {
    return std::unexpected(InternalFailure("ordering descriptor has no physical sort"));
  }
  return BuildOrderKeyDescriptor(
      std::span<const BoundOrderingTerm>{sort_->terms}.subspan(sort_->ordered_prefix),
      sort_->payload_expressions.size());
}

LoweringResult<void> PlanLowerer::AddOrderBlockComparison() {
  if (!HasBlockOrdering()) {
    return {};
  }
  const auto terms = RequestedOrderTerms().first(OrderedPrefix());
  if (terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                       "ordered-prefix comparison exceeds bytecode field identities"));
  }
  RecordComparisonDescriptor descriptor{
      .field_count = static_cast<std::uint32_t>(terms.size()),
      .key_columns = {},
  };
  descriptor.key_columns.reserve(terms.size());
  if (auto appended = AppendOrderKeyColumns(terms, descriptor.key_columns); !appended.has_value()) {
    return appended;
  }
  auto added =
      ConvertProgramResult(AssumeValue(builder_).AddRecordComparison(std::move(descriptor)),
                           "unable to add ordered-prefix comparison");
  if (!added.has_value()) {
    return std::unexpected(std::move(added.error()));
  }
  read_registers_->order_prefix_comparison = *added;
  return {};
}

LoweringResult<void> PlanLowerer::AddOrderingDescriptors() {
  if (!HasOrdering()) {
    return {};
  }
  const auto strategy = active_core_order_ != nullptr ? active_core_order_->strategy
                        : sort_ != nullptr            ? sort_->strategy
                                                      : advanced_order_->final_strategy;
  if (strategy == PhysicalSortStrategy::RuntimeLimit && KnownFiniteOrderingBound().has_value()) {
    auto top_n_descriptor = BuildOrderingDescriptor();
    if (!top_n_descriptor.has_value()) {
      return std::unexpected(std::move(top_n_descriptor.error()));
    }
    auto added_top_n =
        ConvertProgramResult(AssumeValue(builder_).AddTopN(std::move(*top_n_descriptor)),
                             "unable to add top-N descriptor");
    if (!added_top_n.has_value()) {
      return std::unexpected(std::move(added_top_n.error()));
    }
    read_registers_->top_n = *added_top_n;
    return AddOrderBlockComparison();
  }
  auto sorter_descriptor = BuildOrderingDescriptor();
  if (!sorter_descriptor.has_value()) {
    return std::unexpected(std::move(sorter_descriptor.error()));
  }
  auto added_sorter =
      ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(*sorter_descriptor)),
                           "unable to add sorter descriptor");
  if (!added_sorter.has_value()) {
    return std::unexpected(std::move(added_sorter.error()));
  }
  read_registers_->sorter = *added_sorter;
  if (strategy == PhysicalSortStrategy::RuntimeLimit) {
    auto top_n_descriptor = BuildOrderingDescriptor();
    if (!top_n_descriptor.has_value()) {
      return std::unexpected(std::move(top_n_descriptor.error()));
    }
    auto added_top_n =
        ConvertProgramResult(AssumeValue(builder_).AddTopN(std::move(*top_n_descriptor)),
                             "unable to add top-N descriptor");
    if (!added_top_n.has_value()) {
      return std::unexpected(std::move(added_top_n.error()));
    }
    read_registers_->top_n = *added_top_n;
  }
  return AddOrderBlockComparison();
}

LoweringResult<void> PlanLowerer::AddNativeReadDescriptors() {
  if (streaming_aggregate_query_) {
    if (auto aggregates = AddStreamingAggregateDescriptors(); !aggregates.has_value()) {
      return std::unexpected(std::move(aggregates.error()));
    }
  }
  if (auto sources = AddStreamingDescriptors(); !sources.has_value()) {
    return std::unexpected(std::move(sources.error()));
  }
  ReadRegisterLayout* previous = read_registers_;
  const PhysicalCoreOrderPlan* previous_order = active_core_order_;
  for (std::size_t index = 0; index < native_producers_.size(); ++index) {
    if (!native_producers_[index].required) {
      continue;
    }
    read_registers_ = &NativeRegisters(index);
    active_core_order_ = nullptr;
    const auto add = [&]() -> LoweringResult<void> {
      NativeProducer& producer = native_producers_[index];
      if (!producer.merge.has_value() && producer.source_count == 1U) {
        active_core_order_ = &read_plan_->core_order_plan(producer.source_begin);
      }
      if (active_core_order_ != nullptr || (index == 0U && wrapper_order_layout_ != nullptr)) {
        if (auto ordering = AddOrderingDescriptors(); !ordering.has_value()) {
          return ordering;
        }
      }
      if (producer.merge.has_value()) {
        const auto& merge =
            std::get<PhysicalCompoundNode>(read_plan_->node(*producer.merge).payload);
        const auto comparison = [&](bool duplicate) -> LoweringResult<RecordComparisonId> {
          RecordComparisonDescriptor descriptor{
              .field_count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
              .key_columns = {},
          };
          const std::size_t count =
              duplicate ? bound_select_->result_columns().size() : merge.order_by.size();
          if (count == 0U || (duplicate && merge.collations.size() != count)) {
            return std::unexpected(InternalFailure("native merge comparison has no keys"));
          }
          descriptor.key_columns.reserve(count);
          for (std::size_t key = 0; key < count; ++key) {
            std::size_t field = key;
            BoundCollationId collation{0};
            SortOrder order = SortOrder::Ascending;
            BoundNullPlacement nulls = BoundNullPlacement::First;
            if (duplicate) {
              collation = merge.collations[key];
            } else {
              const BoundOrderingTerm& term = merge.order_by[key];
              if (!term.result_column.has_value()) {
                return std::unexpected(InternalFailure("native merge key has no result field"));
              }
              field = *term.result_column;
              collation = term.collation;
              order = term.order;
              nulls = term.null_placement;
            }
            if (field >= bound_select_->result_columns().size()) {
              return std::unexpected(InternalFailure("native merge result field is invalid"));
            }
            auto metadata = OrderingColumnFor(collation, order, nulls);
            if (!metadata.has_value()) {
              return std::unexpected(std::move(metadata.error()));
            }
            descriptor.key_columns.push_back(RecordComparisonColumnMetadata{
                .field_index = static_cast<std::uint32_t>(field), .ordering = *metadata});
          }
          return ConvertProgramResult(
              AssumeValue(builder_).AddRecordComparison(std::move(descriptor)),
              "unable to add native merge comparison");
        };
        auto merge_comparison = comparison(false);
        if (!merge_comparison.has_value()) {
          return std::unexpected(std::move(merge_comparison.error()));
        }
        read_registers_->ordered_comparison = *merge_comparison;
        if (merge.operation != CompoundOperator::UnionAll) {
          auto duplicate = comparison(true);
          if (!duplicate.has_value()) {
            return std::unexpected(std::move(duplicate.error()));
          }
          read_registers_->ordered_full_comparison = *duplicate;
        }
      }
      if (index != 0U) {
        auto entry = CreateLabel();
        auto last = CreateLabel();
        if (!entry.has_value()) {
          return std::unexpected(std::move(entry.error()));
        }
        if (!last.has_value()) {
          return std::unexpected(std::move(last.error()));
        }
        auto coroutine = ConvertProgramResult(
            AssumeValue(builder_).AddCoroutine(
                *entry, *last, read_registers_->result_block_first,
                static_cast<std::uint32_t>(bound_select_->result_columns().size()),
                CoroutineKind::Read),
            "unable to add native producer coroutine");
        if (!coroutine.has_value()) {
          return std::unexpected(std::move(coroutine.error()));
        }
        producer.entry = *entry;
        producer.factoring = statement_.constant_factoring;
        read_registers_->row_destination =
            SelectOutputContext{.final_completion = *last, .coroutine = *coroutine};
      }
      return {};
    }();
    read_registers_ = previous;
    active_core_order_ = previous_order;
    if (!add.has_value()) {
      return add;
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AddDistinctDescriptors() {
  if (distinct_ == nullptr ||
      distinct_->collations.size() != bound_select_->result_columns().size()) {
    return std::unexpected(InternalFailure("DISTINCT descriptor metadata is invalid"));
  }
  if (bound_select_->result_columns().size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                       "DISTINCT descriptor exceeds bytecode field identities"));
  }

  if (distinct_->strategy == PhysicalDistinctStrategy::OrderedStream) {
    RecordComparisonDescriptor comparison_descriptor{
        .field_count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
        .key_columns = {},
    };
    comparison_descriptor.key_columns.reserve(distinct_->collations.size());
    for (std::size_t index = 0; index < distinct_->collations.size(); ++index) {
      const BoundCollationId collation = distinct_->collations[index];
      if (collation.value() >= collation_symbols_.size()) {
        return std::unexpected(InternalFailure("DISTINCT collation is not published"));
      }
      comparison_descriptor.key_columns.push_back(RecordComparisonColumnMetadata{
          .field_index = static_cast<std::uint32_t>(index),
          .ordering =
              OrderingColumnMetadata{
                  .collation = collation_symbols_[collation.value()],
                  .order = BytecodeSortOrder::Ascending,
                  .null_placement = BytecodeNullPlacement::First,
              },
      });
    }
    auto comparison = ConvertProgramResult(
        AssumeValue(builder_).AddRecordComparison(std::move(comparison_descriptor)),
        "unable to add DISTINCT comparison descriptor");
    if (!comparison.has_value()) {
      return std::unexpected(std::move(comparison.error()));
    }
    read_registers_->distinct_comparison = *comparison;
  } else {
    OrderingRecordDescriptor relation_descriptor{
        .field_count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
        .key_field_count = static_cast<std::uint32_t>(bound_select_->result_columns().size()),
        .key_columns = {},
    };
    relation_descriptor.key_columns.reserve(distinct_->collations.size());
    for (const BoundCollationId collation : distinct_->collations) {
      if (collation.value() >= collation_symbols_.size()) {
        return std::unexpected(InternalFailure("DISTINCT collation is not published"));
      }
      relation_descriptor.key_columns.push_back(OrderingColumnMetadata{
          .collation = collation_symbols_[collation.value()],
          .order = BytecodeSortOrder::Ascending,
          .null_placement = BytecodeNullPlacement::First,
      });
    }
    auto relation =
        ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(relation_descriptor)),
                             "unable to add DISTINCT relation descriptor");
    if (!relation.has_value()) {
      return std::unexpected(std::move(relation.error()));
    }
    read_registers_->distinct_relation = *relation;
  }

  if (advanced_order_ == nullptr) {
    return {};
  }
  const LogicalCoreOrderLayout& layout = read_plan_->core_order_plans()[0].layout;
  const std::size_t field_count = layout.key_values.size() + layout.payload_values.size();
  if (field_count > std::numeric_limits<std::uint32_t>::max() ||
      advanced_order_->terms.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        ProgramFailure(ProgramError{.code = ProgramErrorCode::OwnedBytesLimitExceeded},
                       "DISTINCT ordering descriptor exceeds bytecode field identities"));
  }
  OrderingRecordDescriptor sorter_descriptor{
      .field_count = static_cast<std::uint32_t>(field_count),
      .key_field_count = static_cast<std::uint32_t>(advanced_order_->terms.size()),
      .key_columns = {},
  };
  sorter_descriptor.key_columns.reserve(advanced_order_->terms.size());
  for (const BoundOrderingTerm& term : advanced_order_->terms) {
    if (term.collation.value() >= collation_symbols_.size()) {
      return std::unexpected(InternalFailure("DISTINCT order collation is not published"));
    }
    sorter_descriptor.key_columns.push_back(OrderingColumnMetadata{
        .collation = collation_symbols_[term.collation.value()],
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
        .null_placement = term.null_placement,
    });
  }
  auto sorter = ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(sorter_descriptor)),
                                     "unable to add DISTINCT ordering descriptor");
  if (!sorter.has_value()) {
    return std::unexpected(std::move(sorter.error()));
  }
  read_registers_->sorter = *sorter;
  return {};
}

LoweringResult<void> PlanLowerer::AddStreamingCursorDescriptor(StreamingCorePlan& core,
                                                               const BoundSelectCore& select) {
  const std::optional<BoundSourceId> source =
      core.table_scan != nullptr     ? std::optional{core.table_scan->source}
      : core.rowid_lookup != nullptr ? std::optional{core.rowid_lookup->source}
      : core.rowid_range != nullptr  ? std::optional{core.rowid_range->source}
      : core.index_scan != nullptr   ? std::optional{core.index_scan->source}
                                     : std::nullopt;
  if (!source.has_value() || select.table_sources.size() != 1U ||
      *source != select.table_sources.front().id) {
    return std::unexpected(InternalFailure("streaming cursor metadata is invalid"));
  }
  SetStreamingCoreContext(core);
  if (auto added = AddCursorDescriptor(); !added.has_value()) {
    return added;
  }
  core.cursor = read_registers_->cursor;
  core.index_cursor = read_registers_->index_cursor;
  core.index_lookup_pk_count = read_registers_->index_lookup_pk_count;
  core.in_relation = read_registers_->in_relation;
  return {};
}

LoweringResult<void> PlanLowerer::AddRightJoinDescriptor(JoinedSourcePlan& source,
                                                         const BoundTableSource& bound_source) {
  if (!source.replay_mode.has_value()) {
    return {};
  }
  OrderingRecordDescriptor descriptor{
      .field_count = source.right_key_count,
      .key_field_count = source.right_key_count,
      .key_columns = {},
  };
  descriptor.key_columns.reserve(source.right_key_count);
  const CatalogSnapshot& catalog = *bound_select_->catalog();
  const CatalogIndex* primary = nullptr;
  if (bound_source.table.has_value() && catalog.table(*bound_source.table).without_rowid) {
    const auto id = catalog.primary_key_index(*bound_source.table);
    if (!id.has_value()) {
      return std::unexpected(InternalFailure("RIGHT source has no primary key descriptor"));
    }
    primary = &catalog.index(*id);
  }
  for (std::uint32_t index = 0; index < source.right_key_count; ++index) {
    const std::string_view name =
        primary == nullptr ? std::string_view{"BINARY"} : primary->terms[index].collation_name;
    auto collation = SymbolForName(name);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    descriptor.key_columns.push_back(OrderingColumnMetadata{
        .collation = *collation,
        .order = primary != nullptr && primary->terms[index].order == SortOrder::Descending
                     ? BytecodeSortOrder::Descending
                     : BytecodeSortOrder::Ascending,
        .null_placement = BytecodeNullPlacement::First,
    });
  }
  auto relation = ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(descriptor)),
                                       "unable to add RIGHT matched-key relation");
  if (!relation.has_value()) {
    return std::unexpected(std::move(relation.error()));
  }
  source.right_matches = *relation;
  return {};
}

LoweringResult<void> PlanLowerer::AddStreamingDescriptors() {
  if (source_cursor_fields_.size() != bound_select_->source_columns().size()) {
    source_cursor_fields_.assign(bound_select_->source_columns().size(), std::nullopt);
  }
  if (source_field_real_affinity_.size() != bound_select_->source_columns().size()) {
    source_field_real_affinity_.assign(bound_select_->source_columns().size(), 0U);
  }
  for (StreamingCorePlan& core : streaming_cores_) {
    if (const auto* select = std::get_if<BoundSelectCore>(core.bound); select != nullptr) {
      if (core.join != nullptr) {
        for (JoinedSourcePlan& joined : core.joined_sources) {
          if (joined.access == nullptr || joined.declaration == nullptr) {
            return std::unexpected(InternalFailure("joined source has no access leaf"));
          }
          const BoundTableSource& source = *joined.declaration;
          table_scan_ = std::get_if<PhysicalTableScanNode>(&joined.access->payload);
          rowid_lookup_ = std::get_if<PhysicalRowIdLookupNode>(&joined.access->payload);
          rowid_range_ = std::get_if<PhysicalRowIdRangeNode>(&joined.access->payload);
          index_scan_ = std::get_if<PhysicalIndexScanNode>(&joined.access->payload);
          leaf_ = joined.access;
          active_source_column_begin_ = source.source_column_begin;
          active_source_column_count_ = source.source_column_count;
          if (const auto* automatic =
                  std::get_if<PhysicalAutomaticIndexNode>(&joined.access->payload);
              automatic != nullptr) {
            if (auto added = AddAutomaticIndexDescriptors(joined, *automatic); !added.has_value()) {
              return added;
            }
          } else {
            if (auto added = AddCursorDescriptor(); !added.has_value()) {
              return added;
            }
            joined.cursor =
                index_scan_ != nullptr ? read_registers_->index_cursor : read_registers_->cursor;
            if (index_scan_ != nullptr && !index_scan_->covering) {
              joined.table_cursor = read_registers_->cursor;
              joined.table_lookup_pk_count = read_registers_->index_lookup_pk_count;
            }
            joined.in_relation = read_registers_->in_relation;
          }
          if (auto added = AddRightJoinDescriptor(joined, source); !added.has_value()) {
            return added;
          }
        }
      }
      if ((core.table_scan != nullptr || core.rowid_lookup != nullptr ||
           core.rowid_range != nullptr || core.index_scan != nullptr) &&
          core.aggregate == nullptr) {
        if (auto cursor = AddStreamingCursorDescriptor(core, *select); !cursor.has_value()) {
          return cursor;
        }
      }
      if (core.distinct != nullptr) {
        if (core.distinct->collations.size() != select->result_columns.size() ||
            select->result_columns.size() > std::numeric_limits<std::uint32_t>::max()) {
          return std::unexpected(InternalFailure("streaming DISTINCT descriptor shape is invalid"));
        }
        OrderingRecordDescriptor descriptor{
            .field_count = static_cast<std::uint32_t>(select->result_columns.size()),
            .key_field_count = static_cast<std::uint32_t>(select->result_columns.size()),
            .key_columns = {},
        };
        descriptor.key_columns.reserve(core.distinct->collations.size());
        for (const BoundCollationId collation : core.distinct->collations) {
          if (collation.value() >= collation_symbols_.size()) {
            return std::unexpected(
                InternalFailure("streaming DISTINCT collation is not published"));
          }
          descriptor.key_columns.push_back(OrderingColumnMetadata{
              .collation = collation_symbols_[collation.value()],
              .order = BytecodeSortOrder::Ascending,
              .null_placement = BytecodeNullPlacement::First,
          });
        }
        auto relation =
            ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(descriptor)),
                                 "unable to add streaming DISTINCT relation");
        if (!relation.has_value()) {
          return std::unexpected(std::move(relation.error()));
        }
        core.relation = *relation;
      }
    }
  }
  return {};
}

LoweringResult<void> PlanLowerer::AddStreamingAggregateDescriptors() {
  if (!streaming_aggregate_query_) {
    return {};
  }
  source_cursor_fields_.assign(bound_select_->source_columns().size(), std::nullopt);
  source_field_real_affinity_.assign(bound_select_->source_columns().size(), 0U);
  ReadRegisterLayout* previous = read_registers_;
  for (StreamingCorePlan& core : streaming_cores_) {
    const auto* select = std::get_if<BoundSelectCore>(core.bound);
    if (select == nullptr || !select->aggregate.has_value()) {
      continue;
    }
    if (native_compound_root_.has_value() && !core.native_scope.has_value()) {
      continue;
    }
    auto described = [&]() -> LoweringResult<void> {
      if (native_compound_root_.has_value()) {
        if (!core.native_scope.has_value()) {
          return std::unexpected(InternalFailure("native aggregate has no lexical workspace"));
        }
        read_registers_ = &NativeRegisters(*core.native_scope);
      }
      if (auto context = SetStreamingAggregateCoreContext(core); !context.has_value()) {
        return std::unexpected(std::move(context.error()));
      }
      if (IsCursorAccess()) {
        if (auto cursor = AddCursorDescriptor(); !cursor.has_value()) {
          return std::unexpected(std::move(cursor.error()));
        }
        core.cursor = read_registers_->cursor;
        core.index_cursor = read_registers_->index_cursor;
        core.index_lookup_pk_count = read_registers_->index_lookup_pk_count;
        core.in_relation = read_registers_->in_relation;
      }
      if (auto aggregates = AddGlobalAggregateDescriptors(); !aggregates.has_value()) {
        return std::unexpected(std::move(aggregates.error()));
      }
      if (auto modifiers = AddAggregateModifierDescriptors(); !modifiers.has_value()) {
        return std::unexpected(std::move(modifiers.error()));
      }
      if (!select->aggregate->group_by.empty()) {
        if (auto grouped = AddGroupedAggregateDescriptors(); !grouped.has_value()) {
          return std::unexpected(std::move(grouped.error()));
        }
        core.group_sorter = read_registers_->grouped_sorter;
        core.group_hash_group = read_registers_->grouped_hash_group;
      }
      return {};
    }();
    read_registers_ = previous;
    if (!described.has_value()) {
      return std::unexpected(std::move(described.error()));
    }
  }
  ClearStreamingAggregateContext();
  return {};
}

LoweringResult<SymbolId> PlanLowerer::SymbolForName(std::string_view name) {
  if (binary_symbol_.has_value() && name == "BINARY") [[likely]] {
    return *binary_symbol_;
  }
  const std::span<const std::string> existing = AssumeValue(builder_).symbols();
  for (std::size_t index = 0; index < existing.size(); ++index) {
    if (NamesEqual(existing[index], name)) {
      if (!binary_symbol_.has_value() && name == "BINARY") {
        binary_symbol_ = SymbolId{static_cast<std::uint32_t>(index)};
      }
      return SymbolId{static_cast<std::uint32_t>(index)};
    }
  }
  auto added = AddNamedSymbol(name);
  if (added.has_value() && !binary_symbol_.has_value() && name == "BINARY") {
    binary_symbol_ = *added;
  }
  return added;
}

LoweringResult<CursorFieldSource> PlanLowerer::CatalogFieldSource(const CatalogColumn& column,
                                                                  std::uint32_t record_field) {
  CursorFieldSource source{
      .kind = CursorFieldSourceKind::RecordField,
      .record_field = record_field,
  };
  if (!column.default_expression.has_value()) {
    return source;
  }
  if (column.missing_record_value == nullptr) {
    source.missing_value_kind = MissingFieldValueKind::Unsupported;
    return source;
  }
  auto constant = AddConstant(column.missing_record_value->Clone());
  if (!constant.has_value()) {
    return std::unexpected(std::move(constant.error()));
  }
  source.missing_value_kind = MissingFieldValueKind::Constant;
  source.missing_value = *constant;
  return source;
}

LoweringResult<CursorFieldSource> PlanLowerer::CatalogFieldSource(const CatalogTable& table,
                                                                  ColumnId column) {
  if (column.value >= table.columns.size() ||
      column.value > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("table cursor column is invalid"));
  }
  if (table.rowid_alias.has_value() && *table.rowid_alias == column) {
    return CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0};
  }
  const CatalogColumn& col = table.columns[column.value];
  if (col.is_virtual() || !col.storage_index.has_value()) {
    return CursorFieldSource{.kind = CursorFieldSourceKind::Null, .record_field = 0};
  }
  return CatalogFieldSource(col, *col.storage_index);
}

LoweringResult<void> PlanLowerer::MapCoveringSourceFields(
    BoundSourceId owner, const CatalogTable& table,
    std::span<std::optional<std::uint32_t>> field_by_column,
    std::optional<CursorFieldId> rowid_field) {
  if (field_by_column.size() != table.columns.size() ||
      active_source_column_begin_ > bound_select_->source_columns().size() ||
      active_source_column_count_ >
          bound_select_->source_columns().size() - active_source_column_begin_) {
    return std::unexpected(InternalFailure("covering source field shape is invalid"));
  }
  if (table.rowid_alias.has_value() && rowid_field.has_value() &&
      !field_by_column[table.rowid_alias->value].has_value()) {
    field_by_column[table.rowid_alias->value] = rowid_field->value();
  }
  const auto columns = bound_select_->source_columns().subspan(active_source_column_begin_,
                                                               active_source_column_count_);
  for (std::size_t local_index = 0; local_index < columns.size(); ++local_index) {
    const std::size_t source_index = active_source_column_begin_ + local_index;
    const BoundSourceColumn& column = columns[local_index];
    if (column.source != owner || !column.catalog_column.has_value() ||
        column.catalog_column->value >= field_by_column.size()) {
      return std::unexpected(InternalFailure("covering source column is invalid"));
    }
    const auto field = field_by_column[column.catalog_column->value];
    source_cursor_fields_[source_index] =
        field.has_value() ? std::optional{CursorFieldId{*field}} : std::nullopt;
    source_field_real_affinity_[source_index] =
        (field.has_value() && column.affinity == TypeAffinity::Real) ? std::uint8_t{1U}
                                                                     : std::uint8_t{0U};
  }
  return {};
}

LoweringResult<RelationId> PlanLowerer::AddInKeyRelationDescriptor(
    const PhysicalInKeySource& in_source, bool descending) {
  auto collation = SymbolForName(in_source.collation_name);
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  OrderingRecordDescriptor descriptor{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns =
          {
              OrderingColumnMetadata{
                  .collation = *collation,
                  .order =
                      descending ? BytecodeSortOrder::Descending : BytecodeSortOrder::Ascending,
                  .null_placement = BytecodeNullPlacement::First,
              },
          },
      .relation_purpose = RelationPurpose::Membership,
  };
  return ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(descriptor)),
                              "unable to add IN-list key relation descriptor");
}

LoweringResult<void> PlanLowerer::AddCursorDescriptor() {
  if (!IsCursorAccess()) {
    return {};
  }
  read_registers_->in_relation.reset();
  if (index_scan_ != nullptr ||
      (rowid_lookup_ != nullptr && rowid_lookup_->in_source.has_value())) {
    return AddCursorDescriptorSlow();
  }
  BoundSourceId owner{0};
  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> access_table;
  std::uint32_t root_page = 0;
  if (rowid_lookup_ != nullptr) {
    owner = rowid_lookup_->source;
    source_kind = rowid_lookup_->source_kind;
    access_table = rowid_lookup_->table;
    root_page = rowid_lookup_->root_page.value;
  } else if (table_scan_ != nullptr) {
    owner = table_scan_->source;
    source_kind = table_scan_->source_kind;
    access_table = table_scan_->table;
    root_page = table_scan_->root_page.value;
  } else if (rowid_range_ != nullptr) {
    owner = rowid_range_->source;
    source_kind = rowid_range_->source_kind;
    access_table = rowid_range_->table;
    root_page = rowid_range_->root_page.value;
  } else {
    return AddCursorDescriptorSlow();
  }
  if (source_kind != BoundSourceKind::CatalogTable || !access_table.has_value()) {
    return AddCursorDescriptorSlow();
  }
  const CatalogTable& table = bound_select_->catalog()->table(*access_table);
  if (table.without_rowid) [[unlikely]] {
    return AddCursorDescriptorSlow();
  }
  const std::span<const BoundSourceColumn> all_columns = bound_select_->source_columns();
  if (active_source_column_begin_ > all_columns.size() ||
      active_source_column_count_ > all_columns.size() - active_source_column_begin_) [[unlikely]] {
    return std::unexpected(InternalFailure("active source column range is invalid"));
  }
  if (table.columns.size() > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(InternalFailure("table record field count is too large"));
  }
  const std::span<const BoundSourceColumn> active_columns =
      all_columns.subspan(active_source_column_begin_, active_source_column_count_);
  const std::size_t col_count = active_columns.size();
  const bool direct_append = source_cursor_fields_.empty() && source_field_real_affinity_.empty() &&
                             active_source_column_begin_ == 0U && col_count == all_columns.size();
  if (direct_append) [[likely]] {
    source_cursor_fields_.reserve(col_count);
    source_field_real_affinity_.reserve(col_count);
  } else {
    if (source_cursor_fields_.size() != all_columns.size()) {
      source_cursor_fields_.assign(all_columns.size(), std::nullopt);
    }
    if (source_field_real_affinity_.size() != all_columns.size()) {
      source_field_real_affinity_.assign(all_columns.size(), 0U);
    }
  }
  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(root_page),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = statement_.program_pool != nullptr
                    ? statement_.program_pool->TakeCursorFieldsBuffer(col_count)
                    : std::vector<CursorFieldSource>{},
      .index_columns = {},
      .database_index = table.database_index,
  };
  descriptor.fields.reserve(col_count);
  const std::optional<ColumnId> rowid_col = table.rowid_alias;
  const std::size_t table_col_count = table.columns.size();
  const CatalogColumn* const table_cols = table.columns.data();
  for (std::size_t index = 0; index < col_count; ++index) {
    const BoundSourceColumn& source_column = active_columns[index];
    if (source_column.source != owner) [[unlikely]] {
      return std::unexpected(
          InternalFailure("cursor source ownership does not match bound columns"));
    }
    if (!source_column.catalog_column.has_value() ||
        source_column.catalog_column->value >= table_col_count) [[unlikely]] {
      return std::unexpected(InternalFailure("bound source column is not a table column"));
    }
    const ColumnId column_id = *source_column.catalog_column;
    if (rowid_col.has_value() && *rowid_col == column_id) {
      descriptor.fields.push_back(
          CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0});
    } else {
      const CatalogColumn& col = table_cols[column_id.value];
      if (!col.default_expression.has_value() && !col.is_virtual() && col.storage_index.has_value())
          [[likely]] {
        descriptor.fields.push_back(CursorFieldSource{
            .kind = CursorFieldSourceKind::RecordField,
            .record_field = *col.storage_index,
        });
      } else {
        auto field = CatalogFieldSource(table, column_id);
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        descriptor.fields.push_back(*field);
      }
    }
    const auto real_flag =
        source_column.affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
    const CursorFieldId fid{static_cast<std::uint32_t>(index)};
    if (direct_append) [[likely]] {
      source_field_real_affinity_.push_back(real_flag);
      source_cursor_fields_.push_back(fid);
    } else {
      const std::size_t source_index = active_source_column_begin_ + index;
      source_field_real_affinity_[source_index] = real_flag;
      source_cursor_fields_[source_index] = fid;
    }
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add the read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  read_registers_->cursor = *cursor;
  return PublishSourceCursor(owner, *cursor, std::nullopt, false);
}

LoweringResult<void> PlanLowerer::AddCursorDescriptorSlow() {
  if (rowid_lookup_ != nullptr && rowid_lookup_->in_source.has_value()) {
    auto rel = AddInKeyRelationDescriptor(
        *rowid_lookup_->in_source, rowid_lookup_->direction == PhysicalScanDirection::Reverse);
    if (!rel.has_value()) {
      return std::unexpected(std::move(rel.error()));
    }
    read_registers_->in_relation = *rel;
  } else if (index_scan_ != nullptr) {
    for (const PhysicalIndexEquality& equality : index_scan_->equalities) {
      if (equality.in_source.has_value()) {
        const bool descending = (index_scan_->direction == PhysicalScanDirection::Reverse) !=
                                (equality.order == SortOrder::Descending);
        auto rel = AddInKeyRelationDescriptor(*equality.in_source, descending);
        if (!rel.has_value()) {
          return std::unexpected(std::move(rel.error()));
        }
        read_registers_->in_relation = *rel;
        break;
      }
    }
  }
  if (active_source_column_begin_ > bound_select_->source_columns().size() ||
      active_source_column_count_ >
          bound_select_->source_columns().size() - active_source_column_begin_) {
    return std::unexpected(InternalFailure("active source column range is invalid"));
  }
  if (source_cursor_fields_.size() != bound_select_->source_columns().size()) {
    source_cursor_fields_.assign(bound_select_->source_columns().size(), std::nullopt);
  }
  if (source_field_real_affinity_.size() != bound_select_->source_columns().size()) {
    source_field_real_affinity_.assign(bound_select_->source_columns().size(), 0U);
  }
  std::optional<CursorFieldId> rowid_field;
  const std::span<const BoundSourceColumn> active_columns = bound_select_->source_columns().subspan(
      active_source_column_begin_, active_source_column_count_);
  const std::optional<BoundSourceId> source_id =
      table_scan_ != nullptr     ? std::optional{table_scan_->source}
      : rowid_lookup_ != nullptr ? std::optional{rowid_lookup_->source}
      : rowid_range_ != nullptr  ? std::optional{rowid_range_->source}
      : index_scan_ != nullptr   ? std::optional{index_scan_->source}
                                 : std::nullopt;
  if (!source_id.has_value()) {
    return std::unexpected(InternalFailure("cursor access has no source identity"));
  }
  const BoundSourceId owner = *source_id;
  if (index_scan_ != nullptr ||
      (table_scan_ != nullptr && table_scan_->source_kind != BoundSourceKind::CatalogTable) ||
      (rowid_lookup_ != nullptr && rowid_lookup_->source_kind != BoundSourceKind::CatalogTable) ||
      (rowid_range_ != nullptr && rowid_range_->source_kind != BoundSourceKind::CatalogTable)) {
    if (std::ranges::any_of(active_columns, [owner](const BoundSourceColumn& column) {
          return column.source != owner;
        })) {
      return std::unexpected(
          InternalFailure("cursor source ownership does not match bound columns"));
    }
  }

  if (index_scan_ != nullptr) {
    const CatalogSnapshot& catalog = *bound_select_->catalog();
    if (index_scan_->table.value >= catalog.tables().size() ||
        index_scan_->index.value >= catalog.indexes().size()) {
      return std::unexpected(InternalFailure("covering index access ID is out of range"));
    }
    const CatalogTable& table = catalog.table(index_scan_->table);
    const CatalogIndex& index = catalog.index(index_scan_->index);
    const bool invalid_wr = table.without_rowid && (index.key_term_count == 0U ||
                                                    index.key_term_count > index.terms.size());
    const bool invalid_rowid =
        !table.without_rowid && !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target);
    if (invalid_wr || invalid_rowid || index.table != index_scan_->table ||
        table.root_page != index_scan_->table_root_page ||
        index.root_page != index_scan_->index_root_page || index.terms.empty() ||
        index.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(InternalFailure("covering index access metadata is invalid"));
    }

    read_registers_->index_lookup_pk_count = 0U;
    const bool is_wr_pk = table.without_rowid && index.origin == IndexOrigin::PrimaryKey;
    ReadCursorDescriptor descriptor{
        .root_page = RootPageNumber(index.root_page.value),
        .storage = CursorStorageKind::Index,
        .record_field_count = static_cast<std::uint32_t>(index.terms.size()),
        .fields = statement_.program_pool != nullptr
                      ? statement_.program_pool->TakeCursorFieldsBuffer(
                            index_scan_->covering ? index.terms.size() : 1U)
                      : std::vector<CursorFieldSource>{},
        .index_columns = statement_.program_pool != nullptr
                             ? statement_.program_pool->TakeIndexColumnsBuffer(index.terms.size())
                             : std::vector<IndexColumnMetadata>{},
        .index_key_field_count = static_cast<std::uint32_t>(
            (is_wr_pk || index.unique_not_null) ? index.key_term_count : index.terms.size()),
        .database_index = index.database_index,
    };
    if (index_scan_->covering) {
      descriptor.fields.reserve(index.terms.size());
    }
    descriptor.index_columns.reserve(index.terms.size());
    compiler_detail::SmallBuffer<std::optional<std::uint32_t>, 32U> field_by_column;
    if (index_scan_->covering) {
      field_by_column.resize(table.columns.size());
    }
    for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
      const CatalogIndexTerm& term = index.terms[term_index];
      const auto field = static_cast<std::uint32_t>(term_index);
      if (index_scan_->covering) {
        if (is_wr_pk) {
          if (const auto* col = std::get_if<ColumnId>(&term.target);
              col != nullptr && col->value < table.columns.size()) {
            auto src = CatalogFieldSource(table.columns[col->value], field);
            if (!src.has_value()) {
              return std::unexpected(std::move(src.error()));
            }
            descriptor.fields.push_back(*src);
          } else {
            descriptor.fields.push_back(CursorFieldSource{
                .kind = CursorFieldSourceKind::RecordField,
                .record_field = field,
            });
          }
        } else {
          descriptor.fields.push_back(CursorFieldSource{
              .kind = CursorFieldSourceKind::RecordField,
              .record_field = field,
          });
        }
      }
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
      if (index_scan_->covering) {
        if (const auto* column = std::get_if<ColumnId>(&term.target);
            column != nullptr && column->value < field_by_column.size() &&
            !field_by_column[column->value].has_value()) {
          field_by_column[column->value] = field;
        } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
          rowid_field = CursorFieldId{field};
        }
      }
    }
    if (!index_scan_->covering) {
      if (table.without_rowid) {
        const auto primary_id = catalog.primary_key_index(index_scan_->table);
        if (!primary_id.has_value()) {
          return std::unexpected(InternalFailure("WITHOUT ROWID table has no primary index"));
        }
        const CatalogIndex& primary = catalog.index(*primary_id);
        descriptor.fields.reserve(primary.key_term_count);
        for (std::size_t pk_pos = 0U; pk_pos < primary.key_term_count; ++pk_pos) {
          const auto* pk_col = std::get_if<ColumnId>(&primary.terms[pk_pos].target);
          if (pk_col == nullptr || pk_col->value >= table.columns.size()) {
            return std::unexpected(
                InternalFailure("WITHOUT ROWID primary key term is invalid for index lookup"));
          }
          std::optional<std::uint32_t> matched_slot;
          for (std::size_t t = 0U; t < index.terms.size(); ++t) {
            if (const auto* col = std::get_if<ColumnId>(&index.terms[t].target);
                col != nullptr && *col == *pk_col) {
              matched_slot = static_cast<std::uint32_t>(t);
              if (CatalogNamesEqual(index.terms[t].collation_name,
                                    primary.terms[pk_pos].collation_name)) {
                break;
              }
            }
          }
          if (!matched_slot.has_value()) {
            return std::unexpected(
                InternalFailure("WITHOUT ROWID secondary index is missing primary key column"));
          }
          descriptor.fields.push_back(CursorFieldSource{
              .kind = CursorFieldSourceKind::RecordField,
              .record_field = *matched_slot,
          });
        }
        read_registers_->index_lookup_pk_count = static_cast<std::uint32_t>(primary.key_term_count);
      } else {
        descriptor.fields.push_back(CursorFieldSource{
            .kind = CursorFieldSourceKind::RecordField,
            .record_field = static_cast<std::uint32_t>(index.terms.size() - 1U),
        });
      }
    }
    if (index_scan_->covering) {
      if (auto mapped = MapCoveringSourceFields(owner, table, field_by_column, rowid_field);
          !mapped.has_value()) {
        return mapped;
      }
    }

    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                       "unable to add the index cursor descriptor");
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    read_registers_->index_cursor = *cursor;
    if (index_scan_->covering) {
      if (!index_scan_->covering_expressions.empty()) {
        if (covering_index_expressions_.size() < expressions_.size()) {
          covering_index_expressions_.resize(expressions_.size());
        }
        for (const PhysicalCoveringIndexExpression& entry : index_scan_->covering_expressions) {
          if (entry.expression.value() >= expressions_.size() ||
              entry.field_index >= index.terms.size()) {
            return std::unexpected(
                InternalFailure("covering index expression binding is out of range"));
          }
          covering_index_expressions_[entry.expression.value()] = CoveringIndexExpressionBinding{
              .cursor = *cursor,
              .field = CursorFieldId{entry.field_index},
          };
        }
      }
      read_registers_->cursor = *cursor;
      return PublishSourceCursor(owner, *cursor, rowid_field);
    }
  }

  BoundSourceKind source_kind = BoundSourceKind::CatalogTable;
  std::optional<TableId> access_table;
  std::optional<BoundQueryId> access_subquery;
  std::uint32_t root_page = 0;
  if (table_scan_ != nullptr) {
    source_kind = table_scan_->source_kind;
    access_table = table_scan_->table;
    access_subquery = table_scan_->subquery;
    root_page = table_scan_->root_page.value;
  } else if (rowid_lookup_ != nullptr) {
    source_kind = rowid_lookup_->source_kind;
    access_table = rowid_lookup_->table;
    root_page = rowid_lookup_->root_page.value;
  } else if (rowid_range_ != nullptr) {
    source_kind = rowid_range_->source_kind;
    access_table = rowid_range_->table;
    root_page = rowid_range_->root_page.value;
  } else if (index_scan_ != nullptr && !index_scan_->covering) {
    source_kind = BoundSourceKind::CatalogTable;
    access_table = index_scan_->table;
    root_page = index_scan_->table_root_page.value;
  } else {
    return std::unexpected(InternalFailure("cursor access metadata is unavailable"));
  }

  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(root_page),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = 0,
      .fields = statement_.program_pool != nullptr
                    ? statement_.program_pool->TakeCursorFieldsBuffer(active_columns.size())
                    : std::vector<CursorFieldSource>{},
      .index_columns = {},
      .database_index = (source_kind == BoundSourceKind::CatalogTable && access_table.has_value())
                            ? bound_select_->catalog()->table(*access_table).database_index
                            : kMainDatabaseIndex,
  };
  std::optional<RelationId> materialized_relation;
  if (source_kind == BoundSourceKind::Subquery) {
    if (!access_subquery.has_value() || active_columns.empty() ||
        active_columns.size() >= kMaximumRecordFieldCount) {
      return std::unexpected(InternalFailure("derived table cursor shape is invalid"));
    }
    auto binary = EnsureBinarySymbol();
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    OrderingRecordDescriptor relation_desc{
        .field_count = static_cast<std::uint32_t>(active_columns.size()),
        .key_field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = *binary}},
        .relation_purpose = RelationPurpose::Materialized,
    };
    auto relation =
        ConvertProgramResult(AssumeValue(builder_).AddRelation(std::move(relation_desc)),
                             "unable to add derived table relation descriptor");
    if (!relation.has_value()) {
      return std::unexpected(std::move(relation.error()));
    }
    materialized_relation = *relation;
    descriptor.root_page = RootPageNumber(0);
    descriptor.storage = CursorStorageKind::EphemeralTable;
    descriptor.relation = *relation;
    descriptor.record_field_count = static_cast<std::uint32_t>(active_columns.size() + 1U);
    descriptor.fields.reserve(active_columns.size());
    for (std::size_t index = 0; index < active_columns.size(); ++index) {
      descriptor.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = static_cast<std::uint32_t>(index + 1U),
      });
      source_field_real_affinity_[active_source_column_begin_ + index] =
          active_columns[index].affinity == TypeAffinity::Real ? std::uint8_t{1U}
                                                               : std::uint8_t{0U};
      source_cursor_fields_[active_source_column_begin_ + index] =
          CursorFieldId{static_cast<std::uint32_t>(index)};
    }
  } else if (source_kind == BoundSourceKind::RecursiveWorkingTable) {
    if (!recursive_working_relation_.has_value() || active_columns.empty() ||
        active_columns.size() >= kMaximumRecordFieldCount) {
      return std::unexpected(InternalFailure("recursive working table cursor shape is invalid"));
    }
    descriptor.root_page = RootPageNumber(0);
    descriptor.storage = CursorStorageKind::EphemeralTable;
    descriptor.relation = *recursive_working_relation_;
    descriptor.record_field_count = static_cast<std::uint32_t>(active_columns.size() + 1U);
    descriptor.fields.reserve(active_columns.size());
    for (std::size_t index = 0; index < active_columns.size(); ++index) {
      descriptor.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = static_cast<std::uint32_t>(index + 1U),
      });
      source_field_real_affinity_[active_source_column_begin_ + index] =
          active_columns[index].affinity == TypeAffinity::Real ? std::uint8_t{1U}
                                                               : std::uint8_t{0U};
      source_cursor_fields_[active_source_column_begin_ + index] =
          CursorFieldId{static_cast<std::uint32_t>(index)};
    }
  } else if (source_kind == BoundSourceKind::VirtualTable) {
    if (table_scan_ == nullptr || !table_scan_->virtual_table.has_value() ||
        active_columns.empty() || active_columns.size() > kMaximumRecordFieldCount) {
      return std::unexpected(InternalFailure("virtual table cursor shape is invalid"));
    }
    const PhysicalVirtualTablePlan& vplan = *table_scan_->virtual_table;
    auto table_sym = SymbolForName(vplan.table_name);
    if (!table_sym.has_value()) {
      return std::unexpected(std::move(table_sym.error()));
    }
    auto mod_sym = SymbolForName(vplan.module_name);
    if (!mod_sym.has_value()) {
      return std::unexpected(std::move(mod_sym.error()));
    }
    descriptor.root_page = RootPageNumber(0);
    descriptor.storage = CursorStorageKind::VirtualTable;
    descriptor.virtual_table = VirtualTableCursorInfo{
        .table_name = *table_sym,
        .module_name = *mod_sym,
        .eponymous = vplan.eponymous,
    };
    descriptor.record_field_count = static_cast<std::uint32_t>(active_columns.size());
    descriptor.fields.reserve(active_columns.size());
    for (std::size_t index = 0; index < active_columns.size(); ++index) {
      descriptor.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = static_cast<std::uint32_t>(index),
      });
      source_field_real_affinity_[active_source_column_begin_ + index] =
          active_columns[index].affinity == TypeAffinity::Real ? std::uint8_t{1U}
                                                               : std::uint8_t{0U};
      source_cursor_fields_[active_source_column_begin_ + index] =
          CursorFieldId{static_cast<std::uint32_t>(index)};
    }
  } else if (source_kind == BoundSourceKind::SchemaTable) {
    constexpr std::uint32_t kSchemaFieldCount = 5;
    if (active_columns.size() != kSchemaFieldCount) {
      return std::unexpected(InternalFailure("sqlite_schema source column count is invalid"));
    }
    descriptor.record_field_count = kSchemaFieldCount;
    descriptor.fields.reserve(kSchemaFieldCount);
    for (std::uint32_t index = 0; index < kSchemaFieldCount; ++index) {
      descriptor.fields.push_back(CursorFieldSource{
          .kind = CursorFieldSourceKind::RecordField,
          .record_field = index,
      });
      source_cursor_fields_[active_source_column_begin_ + index] = CursorFieldId{index};
    }
  } else {
    if (!access_table.has_value()) {
      return std::unexpected(InternalFailure("catalog-table access has no table ID"));
    }
    const CatalogSnapshot& catalog = *bound_select_->catalog();
    const TableId table_id = AssumeValue(access_table);
    const CatalogTable& table = catalog.table(table_id);
    if (!table.without_rowid) {
      if (table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(InternalFailure("table record field count is too large"));
      }
      descriptor.record_field_count = table.stored_column_count;
      const std::size_t col_count = active_columns.size();
      descriptor.fields.reserve(col_count);
      const std::optional<ColumnId> rowid_col = table.rowid_alias;
      const std::size_t table_col_count = table.columns.size();
      const CatalogColumn* const table_cols = table.columns.data();
      for (std::size_t index = 0; index < col_count; ++index) {
        const std::size_t source_index = active_source_column_begin_ + index;
        const BoundSourceColumn& source_column = active_columns[index];
        if (source_column.source != owner) [[unlikely]] {
          return std::unexpected(
              InternalFailure("cursor source ownership does not match bound columns"));
        }
        if (!source_column.catalog_column.has_value() ||
            source_column.catalog_column->value >= table_col_count) [[unlikely]] {
          return std::unexpected(InternalFailure("bound source column is not a table column"));
        }
        const ColumnId column_id = *source_column.catalog_column;
        if (rowid_col.has_value() && *rowid_col == column_id) {
          descriptor.fields.push_back(
              CursorFieldSource{.kind = CursorFieldSourceKind::RowId, .record_field = 0});
        } else {
          const CatalogColumn& col = table_cols[column_id.value];
          if (!col.default_expression.has_value() && !col.is_virtual() &&
              col.storage_index.has_value()) [[likely]] {
            descriptor.fields.push_back(CursorFieldSource{
                .kind = CursorFieldSourceKind::RecordField,
                .record_field = *col.storage_index,
            });
          } else {
            auto field = CatalogFieldSource(table, column_id);
            if (!field.has_value()) {
              return std::unexpected(std::move(field.error()));
            }
            descriptor.fields.push_back(*field);
          }
        }
        source_field_real_affinity_[source_index] =
            source_column.affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
        source_cursor_fields_[source_index] = CursorFieldId{static_cast<std::uint32_t>(index)};
      }
    } else {
      descriptor.storage = CursorStorageKind::Index;
      const std::optional<IndexId> primary_id = catalog.primary_key_index(table_id);
      if (!primary_id.has_value()) {
        return std::unexpected(InternalFailure("WITHOUT ROWID table has no primary index"));
      }
      const CatalogIndex& primary = catalog.index(*primary_id);
      if (primary.terms.empty() ||
          primary.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(InternalFailure("WITHOUT ROWID primary index shape is invalid"));
      }
      descriptor.record_field_count = static_cast<std::uint32_t>(primary.terms.size());
      descriptor.index_key_field_count = static_cast<std::uint32_t>(primary.key_term_count);
      descriptor.index_columns.reserve(primary.terms.size());
      compiler_detail::SmallBuffer<std::optional<std::uint32_t>, 32U> field_by_column;
      field_by_column.resize(table.columns.size());
      for (std::size_t term_index = 0; term_index < primary.terms.size(); ++term_index) {
        const CatalogIndexTerm& term = primary.terms[term_index];
        const auto* column = std::get_if<ColumnId>(&term.target);
        if (column == nullptr || column->value >= table.columns.size()) {
          return std::unexpected(
              InternalFailure("WITHOUT ROWID primary record contains a non-column term"));
        }
        if (!field_by_column[column->value].has_value()) {
          field_by_column[column->value] = static_cast<std::uint32_t>(term_index);
        }
        auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                         : SymbolForName(term.collation_name);
        if (!collation.has_value()) {
          return std::unexpected(std::move(collation.error()));
        }
        descriptor.index_columns.push_back(IndexColumnMetadata{
            .collation = *collation,
            .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                         : BytecodeSortOrder::Ascending,
        });
      }
      descriptor.fields.reserve(active_columns.size());
      for (std::size_t index = 0; index < active_columns.size(); ++index) {
        const std::size_t source_index = active_source_column_begin_ + index;
        const BoundSourceColumn& source_column = active_columns[index];
        if (source_column.source != owner) [[unlikely]] {
          return std::unexpected(
              InternalFailure("cursor source ownership does not match bound columns"));
        }
        if (!source_column.catalog_column.has_value() ||
            source_column.catalog_column->value >= table.columns.size()) {
          return std::unexpected(
              InternalFailure("bound source column is not a WITHOUT ROWID column"));
        }
        const ColumnId column_id = *source_column.catalog_column;
        if (table.columns[column_id.value].is_virtual()) {
          descriptor.fields.push_back(
              CursorFieldSource{.kind = CursorFieldSourceKind::Null, .record_field = 0});
          source_cursor_fields_[source_index] =
              CursorFieldId{static_cast<std::uint32_t>(descriptor.fields.size() - 1U)};
          source_field_real_affinity_[source_index] = 0U;
          continue;
        }
        if (!field_by_column[column_id.value].has_value()) {
          return std::unexpected(
              InternalFailure("WITHOUT ROWID primary record omits a table column"));
        }
        const std::optional<std::uint32_t>& record_field = field_by_column[column_id.value];
        auto field = CatalogFieldSource(table.columns[column_id.value], AssumeValue(record_field));
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        descriptor.fields.push_back(*field);
        source_cursor_fields_[source_index] =
            CursorFieldId{static_cast<std::uint32_t>(descriptor.fields.size() - 1U)};
        source_field_real_affinity_[source_index] =
            source_column.affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
      }
    }
  }

  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add the read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  if (materialized_relation.has_value()) {
    materialized_cursors_.push_back(MaterializedCursorBinding{
        .cursor = *cursor,
        .relation = *materialized_relation,
        .query = AssumeValue(access_subquery),
    });
  }
  read_registers_->cursor = *cursor;
  return PublishSourceCursor(owner, *cursor, std::nullopt,
                             source_kind == BoundSourceKind::RecursiveWorkingTable);
}

LoweringResult<void> PlanLowerer::PublishSourceCursor(BoundSourceId source, CursorId cursor,
                                                      std::optional<CursorFieldId> rowid_field,
                                                      bool is_recursive_working) {
  if (source_cursor_bindings_.empty()) {
    std::size_t source_count = 0;
    for (const BoundQueryCore& core : bound_select_->owner().query_cores()) {
      if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
        for (const auto& declaration : select->table_sources) {
          source_count =
              std::max(source_count, static_cast<std::size_t>(declaration.id.value()) + 1U);
        }
      }
    }
    source_cursor_bindings_.resize(source_count);
  }
  if (source.value() >= source_cursor_bindings_.size() ||
      source_cursor_bindings_[source.value()].has_value()) {
    return std::unexpected(InternalFailure("source cursor ownership is duplicated or invalid"));
  }
  source_cursor_bindings_[source.value()] = SourceCursorBinding{
      .cursor = cursor,
      .rowid_field = rowid_field,
      .is_recursive_working = is_recursive_working,
  };
  return {};
}

LoweringResult<void> PlanLowerer::PublishSourceHashJoin(BoundSourceId source, HashJoinId hash_join,
                                                        std::optional<CursorFieldId> rowid_field) {
  if (source_cursor_bindings_.empty()) {
    std::size_t source_count = 0;
    for (const BoundQueryCore& core : bound_select_->owner().query_cores()) {
      if (const auto* select = std::get_if<BoundSelectCore>(&core); select != nullptr) {
        for (const auto& declaration : select->table_sources) {
          source_count =
              std::max(source_count, static_cast<std::size_t>(declaration.id.value()) + 1U);
        }
      }
    }
    source_cursor_bindings_.resize(source_count);
  }
  if (source.value() >= source_cursor_bindings_.size() ||
      source_cursor_bindings_[source.value()].has_value()) {
    return std::unexpected(InternalFailure("source hash-join ownership is duplicated or invalid"));
  }
  source_cursor_bindings_[source.value()] = SourceCursorBinding{
      .cursor = CursorId{0}, .rowid_field = rowid_field, .hash_join = hash_join};
  return {};
}

LoweringResult<PlanLowerer::SourceCursorBinding> PlanLowerer::SourceCursor(
    BoundSourceId source) const {
  if (source.value() >= source_cursor_bindings_.size()) {
    return std::unexpected(InternalFailure("source expression has invalid ownership"));
  }
  const std::optional<SourceCursorBinding>& binding = source_cursor_bindings_[source.value()];
  if (!binding.has_value()) {
    return std::unexpected(InternalFailure("source expression has no owned cursor"));
  }
  return *binding;
}

MutationResultMetadata PlanLowerer::BuildMutationResultMetadata(const BoundMutationTarget& target,
                                                                const CatalogSnapshot* catalog,
                                                                bool publishes_last_insert_rowid) {
  MutationResultMetadata result{
      .publishes_changes = true,
      .publishes_last_insert_rowid = publishes_last_insert_rowid,
  };
  if (!(target.table_name.size() >= 7U &&
        CatalogNamesEqual(target.table_name.substr(0U, 7U), "sqlite_"))) {
    result.target_table_name = std::string{target.table_name};
    result.target_schema_name = target.database_index == kTempDatabaseIndex ? "temp" : "main";
    if (catalog != nullptr) {
      if (const auto s = catalog->SchemaNameForDatabase(target.database_index); s.has_value()) {
        result.target_schema_name = std::string{*s};
      }
    }
  }
  return result;
}

LoweringResult<void> PlanLowerer::AddMutationReadCursorDescriptor(const BoundMutationTarget& target,
                                                                  const CatalogSnapshot& catalog) {
  const CatalogTable& table = catalog.table(target.table);
  if (table.without_rowid || table.root_page != target.root_page ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound mutation target table shape is invalid"));
  }

  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  descriptor.fields.reserve(source_columns_.size());
  source_field_real_affinity_.assign(source_columns_.size(), 0U);
  for (std::size_t index = 0; index < source_columns_.size(); ++index) {
    const BoundSourceColumn& source_column = source_columns_[index];
    if (!source_column.catalog_column.has_value() ||
        source_column.catalog_column->value >= table.columns.size()) {
      return std::unexpected(InternalFailure("bound mutation source column is invalid"));
    }
    const ColumnId column_id = *source_column.catalog_column;
    auto field = CatalogFieldSource(table, column_id);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
    }
    descriptor.fields.push_back(*field);
    source_field_real_affinity_[index] =
        source_column.affinity == TypeAffinity::Real ? std::uint8_t{1U} : std::uint8_t{0U};
  }

  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add the mutation read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  read_registers_->cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddUpsertReadCursorDescriptor(const BoundMutationTarget& target,
                                                                const CatalogSnapshot& catalog) {
  const CatalogTable& table = catalog.table(target.table);
  if (table.without_rowid || table.root_page != target.root_page ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound UPSERT target table shape is invalid"));
  }
  ReadCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .storage = CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  descriptor.fields.reserve(target.columns.size());
  for (const BoundMutationColumn& col : target.columns) {
    auto field = CatalogFieldSource(table, col.column);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
    }
    descriptor.fields.push_back(*field);
  }
  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                     "unable to add UPSERT read cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  mut_->upsert_read_cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddMutationWriteCursorDescriptor(
    const BoundMutationTarget& target, std::vector<std::optional<ConstantId>>* default_constants) {
  if (target.columns.empty() || target.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound mutation target column count is invalid"));
  }

  WriteCursorDescriptor descriptor{
      .root_page = RootPageNumber(target.root_page.value),
      .columns = {},
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .emits_update_hook = true,
      .storage = WriteCursorStorageKind::RowIdTable,
      .database_index = target.database_index,
  };
  descriptor.columns.reserve(target.columns.size());
  if (default_constants != nullptr) {
    default_constants->assign(target.columns.size(), std::nullopt);
  }

  for (std::size_t index = 0; index < target.columns.size(); ++index) {
    const BoundMutationColumn& column = target.columns[index];
    const bool check_not_null =
        column.not_null && (bound_update_ == nullptr || column.rowid_alias ||
                            column.generated_kind != GeneratedColumnKind::None ||
                            std::ranges::any_of(bound_update_->assignments(),
                                                [&](const BoundUpdateAssignment& assignment) {
                                                  return assignment.effective &&
                                                         assignment.target.column == column.column;
                                                }));
    if (check_not_null && !column.rowid_alias &&
        (bound_insert_ != nullptr || bound_update_ != nullptr)) {
      const ConflictAction stmt_conflict = bound_insert_ != nullptr
                                               ? bound_insert_->conflict_action()
                                               : bound_update_->conflict_action();
      const ConflictAction effective_nn =
          EffectiveConflictAction(stmt_conflict, column.not_null_conflict);
      if (effective_nn == ConflictAction::Abort ||
          (effective_nn == ConflictAction::Replace && !column.has_default)) {
        auto marked = ConvertProgramResult(AssumeValue(builder_).MarkMayAbort(),
                                           "unable to mark NOT NULL failure");
        if (!marked.has_value()) {
          return std::unexpected(std::move(marked.error()));
        }
      }
    }
    std::optional<ConstantId> default_value;
    if (default_constants != nullptr && !column.rowid_alias && column.default_value != nullptr) {
      auto constant = AddConstant(column.default_value->Clone());
      if (!constant.has_value()) {
        return std::unexpected(std::move(constant.error()));
      }
      default_value = *constant;
      (*default_constants)[index] = *constant;
    }
    if (column.rowid_alias) {
      if (descriptor.rowid_alias.has_value()) {
        return std::unexpected(
            InternalFailure("bound mutation target has duplicate rowid aliases"));
      }
      descriptor.rowid_alias = static_cast<std::uint32_t>(index);
    }
    descriptor.columns.push_back(WriteColumnDescriptor{
        .affinity = column.affinity,
        .not_null = check_not_null,
        .rowid_alias = column.rowid_alias,
        .is_virtual = column.generated_kind == GeneratedColumnKind::Virtual,
        .storage_index = column.storage_index,
        .default_value = default_value,
    });
  }

  if (target.rowid_alias.has_value()) {
    const std::optional<std::uint32_t> alias = TargetColumnIndex(target, *target.rowid_alias);
    if (!alias.has_value() || descriptor.rowid_alias != alias) {
      return std::unexpected(
          InternalFailure("bound mutation rowid alias metadata is inconsistent"));
    }
  } else if (descriptor.rowid_alias.has_value()) {
    return std::unexpected(InternalFailure("bound mutation target has an unexpected rowid alias"));
  }

  auto cursor = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                                     "unable to add the mutation write cursor descriptor");
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  mut_->write_cursor = *cursor;
  return {};
}

LoweringResult<void> PlanLowerer::AddMutationIndexWriteCursorDescriptors(
    const BoundMutationTarget& target, const BoundUpdate* update, bool include_all_for_replace) {
  mut_->index_write_cursors.clear();
  mut_->index_write_cursors.reserve(target.indexes.size());
  const auto add_index = [&](std::size_t index_position) -> LoweringResult<void> {
    if (index_position >= target.indexes.size()) {
      return std::unexpected(InternalFailure("selected mutation index is invalid"));
    }
    const BoundIndexMaintenance& index = target.indexes[index_position];
    bool updated_by_statement = true;
    if (update != nullptr) {
      auto affected = UpdateAffectsIndex(*update, index);
      if (!affected.has_value()) {
        return std::unexpected(std::move(affected.error()));
      }
      updated_by_statement = *affected;
      if (!updated_by_statement && !include_all_for_replace) {
        return {};
      }
    }
    if (index.terms.empty() || index.terms.size() > std::numeric_limits<std::uint32_t>::max() ||
        index.key_term_count == 0U || index.key_term_count >= index.terms.size()) {
      return std::unexpected(InternalFailure("bound index maintenance shape is invalid"));
    }
    WriteCursorDescriptor descriptor{
        .root_page = RootPageNumber(index.root_page.value),
        .columns = {},
        .rowid_alias = std::nullopt,
        .index_columns = {},
        .key_term_count = index.key_term_count,
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .storage = WriteCursorStorageKind::Index,
        .database_index = target.database_index,
    };
    descriptor.index_columns.reserve(index.terms.size());
    for (const BoundIndexTerm& term : index.terms) {
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                                       "unable to add an index write cursor descriptor");
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    mut_->index_write_cursors.push_back(MutationIndexCursor{
        .target_index = index_position,
        .cursor = *cursor,
        .updated_by_statement = updated_by_statement,
    });
    return {};
  };
  for (std::size_t index_position = 0; index_position < target.indexes.size(); ++index_position) {
    if (auto added = add_index(index_position); !added.has_value()) {
      return added;
    }
  }
  return {};
}

LoweringResult<WriteCursorId> PlanLowerer::AddSchemaWriteCursorDescriptor(
    std::uint16_t database_index) {
  WriteCursorDescriptor descriptor{
      .root_page = RootPageNumber(1),
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Integer,
                  .not_null = true,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Text,
                  .not_null = false,
              },
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = false,
      .storage = WriteCursorStorageKind::RowIdTable,
      .database_index = database_index,
  };
  return ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(descriptor)),
                              "unable to add the schema write cursor");
}

LoweringResult<void> PlanLowerer::AddCreateIndexDescriptors() {
  const CatalogSnapshot* catalog = bound_create_index_->catalog();
  const std::span<const BoundCreateIndexTerm> terms = bound_create_index_->terms();
  if (catalog == nullptr || bound_create_index_->table().value >= catalog->tables().size() ||
      terms.empty() || terms.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound CREATE INDEX metadata is invalid"));
  }
  const CatalogTable& table = catalog->table(bound_create_index_->table());
  const std::span<const BoundCreateIndexTerm> suffix_terms = bound_create_index_->suffix_terms();
  if (table.without_rowid != bound_create_index_->without_rowid() ||
      table.root_page != bound_create_index_->table_root_page() ||
      table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("bound CREATE INDEX table metadata is invalid"));
  }
  const std::size_t total_fields = terms.size() + (table.without_rowid ? suffix_terms.size() : 1U);
  if (total_fields > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(InternalFailure("CREATE INDEX physical field count is too large"));
  }

  ReadCursorDescriptor read_descriptor{
      .root_page = RootPageNumber(table.root_page.value),
      .storage = table.without_rowid ? CursorStorageKind::Index : CursorStorageKind::RowIdTable,
      .record_field_count = table.stored_column_count,
      .fields = {},
      .index_columns = {},
      .database_index = table.database_index,
  };
  if (table.without_rowid) {
    const std::optional<IndexId> primary_id =
        catalog->primary_key_index(bound_create_index_->table());
    if (!primary_id.has_value()) {
      return std::unexpected(InternalFailure("WITHOUT ROWID table has no primary index"));
    }
    const CatalogIndex& primary = catalog->index(*primary_id);
    if (primary.terms.empty() || primary.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(InternalFailure("WITHOUT ROWID primary index shape is invalid"));
    }
    read_descriptor.record_field_count = static_cast<std::uint32_t>(primary.terms.size());
    read_descriptor.index_key_field_count = static_cast<std::uint32_t>(primary.key_term_count);
    read_descriptor.index_columns.reserve(primary.terms.size());
    std::vector<std::optional<std::uint32_t>> field_by_column(table.columns.size());
    for (std::size_t term_index = 0U; term_index < primary.terms.size(); ++term_index) {
      const CatalogIndexTerm& term = primary.terms[term_index];
      const auto* column = std::get_if<ColumnId>(&term.target);
      if (column == nullptr || column->value >= table.columns.size()) {
        return std::unexpected(
            InternalFailure("WITHOUT ROWID primary record contains a non-column term"));
      }
      if (!field_by_column[column->value].has_value()) {
        field_by_column[column->value] = static_cast<std::uint32_t>(term_index);
      }
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      read_descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
    }
    const auto field_for_wr_column = [&](ColumnId col_id) -> LoweringResult<CursorFieldSource> {
      if (col_id.value >= table.columns.size()) {
        return std::unexpected(InternalFailure("CREATE INDEX column is out of range"));
      }
      if (table.columns[col_id.value].is_virtual()) {
        return CursorFieldSource{.kind = CursorFieldSourceKind::Null, .record_field = 0};
      }
      if (!field_by_column[col_id.value].has_value()) {
        return std::unexpected(
            InternalFailure("WITHOUT ROWID primary record omits a table column"));
      }
      return CatalogFieldSource(table.columns[col_id.value],
                                AssumeValue(field_by_column[col_id.value]));
    };
    if (bound_create_index_->virtual_target() != nullptr) {
      read_descriptor.fields.reserve(table.columns.size());
      for (std::size_t col_idx = 0U; col_idx < table.columns.size(); ++col_idx) {
        auto field = field_for_wr_column(ColumnId{col_idx});
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        read_descriptor.fields.push_back(*field);
      }
    } else {
      read_descriptor.fields.reserve(total_fields);
      for (const BoundCreateIndexTerm& term : terms) {
        auto field = field_for_wr_column(term.column);
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        read_descriptor.fields.push_back(*field);
      }
      for (const BoundCreateIndexTerm& term : suffix_terms) {
        auto field = field_for_wr_column(term.column);
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        read_descriptor.fields.push_back(*field);
      }
    }
  } else if (bound_create_index_->virtual_target() != nullptr) {
    read_descriptor.fields.reserve(table.columns.size());
    for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
      auto field = CatalogFieldSource(table, ColumnId{col_idx});
      if (!field.has_value()) {
        return std::unexpected(std::move(field.error()));
      }
      read_descriptor.fields.push_back(*field);
    }
  } else {
    read_descriptor.fields.reserve(terms.size());
    for (const BoundCreateIndexTerm& term : terms) {
      if (term.column.value >= table.columns.size()) {
        return std::unexpected(InternalFailure("CREATE INDEX term column is out of range"));
      }
      if (term.rowid) {
        if (table.rowid_alias != term.column) {
          return std::unexpected(InternalFailure("CREATE INDEX rowid term metadata is invalid"));
        }
        read_descriptor.fields.push_back(CursorFieldSource{
            .kind = CursorFieldSourceKind::RowId,
            .record_field = 0,
        });
      } else {
        auto field = CatalogFieldSource(table, term.column);
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        read_descriptor.fields.push_back(*field);
      }
    }
  }
  auto read_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(read_descriptor)),
                           "unable to add the CREATE INDEX table cursor");
  if (!read_cursor.has_value()) {
    return std::unexpected(std::move(read_cursor.error()));
  }
  mut_->create_index_table_cursor = *read_cursor;

  auto schema_cursor = AddSchemaWriteCursorDescriptor(bound_create_index_->database_index());
  if (!schema_cursor.has_value()) {
    return std::unexpected(std::move(schema_cursor.error()));
  }
  mut_->schema_write_cursor = *schema_cursor;

  WriteCursorDescriptor index_descriptor{
      .root_page = RootPageNumber(0),
      .columns = {},
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = static_cast<std::uint32_t>(terms.size()),
      .unique = bound_create_index_->unique(),
      .unique_not_null = bound_create_index_->unique_not_null(),
      .pending_root = true,
      .without_rowid_index = table.without_rowid,
      .storage = WriteCursorStorageKind::Index,
      .database_index = bound_create_index_->database_index(),
  };
  OrderingRecordDescriptor sorter_descriptor{
      .field_count = static_cast<std::uint32_t>(total_fields),
      .key_field_count =
          static_cast<std::uint32_t>(table.without_rowid ? total_fields : terms.size()),
      .key_columns = {},
  };
  index_descriptor.index_columns.reserve(total_fields);
  sorter_descriptor.key_columns.reserve(table.without_rowid ? total_fields : terms.size());
  for (const BoundCreateIndexTerm& term : terms) {
    auto collation = SymbolForName(term.collation_name);
    if (!collation.has_value()) {
      return std::unexpected(std::move(collation.error()));
    }
    index_descriptor.index_columns.push_back(IndexColumnMetadata{
        .collation = *collation,
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
    });
    sorter_descriptor.key_columns.push_back(OrderingColumnMetadata{
        .collation = *collation,
        .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                     : BytecodeSortOrder::Ascending,
        .null_placement = term.order == SortOrder::Descending ? BytecodeNullPlacement::Last
                                                              : BytecodeNullPlacement::First,
    });
  }
  if (table.without_rowid) {
    for (const BoundCreateIndexTerm& term : suffix_terms) {
      auto collation = term.collation_name == "BINARY" ? EnsureBinarySymbol()
                                                       : SymbolForName(term.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      index_descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
      });
      sorter_descriptor.key_columns.push_back(OrderingColumnMetadata{
          .collation = *collation,
          .order = term.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                       : BytecodeSortOrder::Ascending,
          .null_placement = term.order == SortOrder::Descending ? BytecodeNullPlacement::Last
                                                                : BytecodeNullPlacement::First,
      });
    }
  } else {
    auto binary = SymbolForName("BINARY");
    if (!binary.has_value()) {
      return std::unexpected(std::move(binary.error()));
    }
    index_descriptor.index_columns.push_back(IndexColumnMetadata{
        .collation = *binary,
        .order = BytecodeSortOrder::Ascending,
    });
  }
  auto index_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(index_descriptor)),
                           "unable to add the created index cursor");
  if (!index_cursor.has_value()) {
    return std::unexpected(std::move(index_cursor.error()));
  }
  mut_->create_index_write_cursor = *index_cursor;
  sorter_descriptor.index_refill_cursor = *index_cursor;
  auto sorter = ConvertProgramResult(AssumeValue(builder_).AddSorter(std::move(sorter_descriptor)),
                                     "unable to add the CREATE INDEX sorter");
  if (!sorter.has_value()) {
    return std::unexpected(std::move(sorter.error()));
  }
  mut_->create_index_sorter = *sorter;
  return {};
}

LoweringResult<void> PlanLowerer::AddAnalyzeDescriptors(const PhysicalAnalyzeMutation& analyze) {
  RootPageNumber stat1_root{0};
  if (!analyze.creates_stat1) {
    const std::optional<RootPageId> bound_root = bound_analyze_->stat1_root_page();
    if (!bound_root.has_value()) {
      return std::unexpected(InternalFailure("ANALYZE sqlite_stat1 root is missing"));
    }
    stat1_root = RootPageNumber(AssumeValue(bound_root).value);
  }
  WriteCursorDescriptor stat1_descriptor{
      .root_page = stat1_root,
      .columns =
          {
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
              WriteColumnDescriptor{
                  .affinity = TypeAffinity::Blob,
              },
          },
      .rowid_alias = std::nullopt,
      .index_columns = {},
      .key_term_count = 0,
      .unique = false,
      .unique_not_null = false,
      .pending_root = analyze.creates_stat1,
      .storage = WriteCursorStorageKind::RowIdTable,
  };
  auto stat1_cursor =
      ConvertProgramResult(AssumeValue(builder_).AddWriteCursor(std::move(stat1_descriptor)),
                           "unable to add the sqlite_stat1 write cursor");
  if (!stat1_cursor.has_value()) {
    return std::unexpected(std::move(stat1_cursor.error()));
  }
  mut_->stat1_write_cursor = *stat1_cursor;

  if (analyze.creates_stat1) {
    auto schema_cursor = AddSchemaWriteCursorDescriptor();
    if (!schema_cursor.has_value()) {
      return std::unexpected(std::move(schema_cursor.error()));
    }
    mut_->schema_write_cursor = *schema_cursor;
  }

  mut_->analyze_index_cursors.reserve(bound_analyze_->indexes().size());
  for (const BoundAnalyzeIndex& index : bound_analyze_->indexes()) {
    if (index.columns.size() > std::numeric_limits<std::uint32_t>::max() ||
        index.key_term_count == 0U || index.key_term_count > index.columns.size()) {
      return std::unexpected(InternalFailure("bound ANALYZE index metadata is invalid"));
    }
    ReadCursorDescriptor descriptor{
        .root_page = RootPageNumber(index.root_page.value),
        .storage = CursorStorageKind::Index,
        .record_field_count = static_cast<std::uint32_t>(index.columns.size()),
        .fields = {},
        .index_columns = {},
        .index_key_field_count = index.unique_not_null || index.primary_without_rowid
                                     ? index.key_term_count
                                     : static_cast<std::uint32_t>(index.columns.size()),
    };
    descriptor.index_columns.reserve(index.columns.size());
    for (const BoundAnalyzeIndexColumn& column : index.columns) {
      auto collation = SymbolForName(column.collation_name);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      descriptor.index_columns.push_back(IndexColumnMetadata{
          .collation = *collation,
          .order = column.order == SortOrder::Descending ? BytecodeSortOrder::Descending
                                                         : BytecodeSortOrder::Ascending,
      });
    }
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                       "unable to add an ANALYZE index cursor");
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    mut_->analyze_index_cursors.push_back(*cursor);
  }

  mut_->analyze_table_cursors.reserve(bound_analyze_->tables().size());
  for (const BoundAnalyzeTable& table : bound_analyze_->tables()) {
    if (table.record_field_count == 0U) {
      return std::unexpected(InternalFailure("bound ANALYZE table metadata is invalid"));
    }
    ReadCursorDescriptor descriptor{
        .root_page = RootPageNumber(table.root_page.value),
        .storage = CursorStorageKind::RowIdTable,
        .record_field_count = table.record_field_count,
        .fields = {},
        .index_columns = {},
    };
    auto cursor = ConvertProgramResult(AssumeValue(builder_).AddCursor(std::move(descriptor)),
                                       "unable to add an ANALYZE table cursor");
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    mut_->analyze_table_cursors.push_back(*cursor);
  }
  return {};
}

std::optional<std::uint32_t> PlanLowerer::TargetColumnIndex(const BoundMutationTarget& target,
                                                            ColumnId column) noexcept {
  const std::span<const BoundMutationColumn> columns = target.columns;
  const auto found = std::ranges::find_if(columns, [column](const BoundMutationColumn& candidate) {
    return candidate.column == column;
  });
  if (found == columns.end()) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(std::distance(columns.begin(), found));
}

LoweringResult<bool> PlanLowerer::UpdateAssignmentsAffectIndex(
    const BoundMutationTarget& target, std::span<const BoundUpdateAssignment> assignments,
    const BoundIndexMaintenance& index) {
  const bool rowid_assigned =
      std::ranges::any_of(assignments, [](const BoundUpdateAssignment& assignment) {
        return assignment.effective && assignment.target.rowid;
      });
  for (const BoundIndexTerm& term : index.terms) {
    if (term.rowid) {
      if (rowid_assigned) {
        return true;
      }
      continue;
    }
    if (term.expression.has_value()) {
      if (term.references_rowid && rowid_assigned) {
        return true;
      }
      for (std::size_t col_idx = 0U;
           col_idx < term.references_column.size() && col_idx < target.columns.size(); ++col_idx) {
        if (!term.references_column[col_idx]) {
          continue;
        }
        if (target.columns[col_idx].generated_kind != GeneratedColumnKind::None) {
          return true;
        }
        if (target.columns[col_idx].rowid_alias && rowid_assigned) {
          return true;
        }
        const ColumnId ref_col = target.columns[col_idx].column;
        for (const BoundUpdateAssignment& assignment : assignments) {
          if (assignment.effective && assignment.target.column == ref_col) {
            return true;
          }
        }
      }
      continue;
    }
    if (!term.column.has_value()) {
      return std::unexpected(
          InternalFailure("bound index maintenance term has no physical source"));
    }
    const ColumnId indexed_column = term.column.value();
    const std::optional<std::uint32_t> target_col_idx = TargetColumnIndex(target, indexed_column);
    if (!target_col_idx.has_value()) {
      return std::unexpected(
          InternalFailure("bound index maintenance term targets an unknown column"));
    }
    if (target.columns[*target_col_idx].generated_kind != GeneratedColumnKind::None) {
      return true;
    }
    for (const BoundUpdateAssignment& assignment : assignments) {
      if (!assignment.effective || !assignment.target.column.has_value()) {
        continue;
      }
      const ColumnId assigned_column = assignment.target.column.value();
      if (!TargetColumnIndex(target, assigned_column).has_value()) {
        return std::unexpected(
            InternalFailure("effective UPDATE assignment targets an unknown column"));
      }
      if (assigned_column == indexed_column) {
        return true;
      }
    }
  }
  if (index.partial_predicate.has_value()) {
    if (index.partial_references_rowid && rowid_assigned) {
      return true;
    }
    for (std::size_t col_idx = 0U;
         col_idx < index.partial_references_column.size() && col_idx < target.columns.size();
         ++col_idx) {
      if (!index.partial_references_column[col_idx]) {
        continue;
      }
      if (target.columns[col_idx].generated_kind != GeneratedColumnKind::None) {
        return true;
      }
      if (target.columns[col_idx].rowid_alias && rowid_assigned) {
        return true;
      }
      const ColumnId ref_col = target.columns[col_idx].column;
      for (const BoundUpdateAssignment& assignment : assignments) {
        if (assignment.effective && assignment.target.column == ref_col) {
          return true;
        }
      }
    }
  }
  return false;
}

LoweringResult<bool> PlanLowerer::UpdateAffectsIndex(const BoundUpdate& update,
                                                     const BoundIndexMaintenance& index) {
  return UpdateAssignmentsAffectIndex(update.target(), update.assignments(), index);
}

}  // namespace modern_sqlite::lowering_detail
