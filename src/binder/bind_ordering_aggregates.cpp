#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<bool> StatementBinder::AggregateInvocationsEquivalent(
    const BoundAggregateInvocation& left, const BoundAggregateInvocation& right) const {
  return NativeComparison().AggregateInvocationsEquivalent(left, right);
}

const BoundAggregateInvocation* StatementBinder::AggregateInvocationForExpression(
    BoundExpressionId expression, const BoundAggregateCallExpression& call) const noexcept {
  return FindAggregateInvocation(pending_aggregates_, impl_->aggregate_invocations, expression,
                                 call);
}

BindExpected<bool> StatementBinder::MatchesBinaryGroupTerm(BoundExpressionId id) const {
  for (const BoundGroupingTerm& term : active_group_by_) {
    const std::string& collation = impl_->collations[term.collation.value()].name;
    if (!NamesEqual(collation, "BINARY")) {
      continue;
    }
    auto equivalent = NativeExpressionsEquivalent(id, term.expression, true);
    if (!equivalent.has_value()) {
      return std::unexpected(equivalent.error());
    }
    if (*equivalent) {
      return true;
    }
  }
  return false;
}

BindExpected<bool> StatementBinder::IsConstantOrBinaryGroupTerm(BoundExpressionId id) const {
  bool failed = false;
  const bool constant = binder_detail::InspectConstantExpression(
      impl_->expressions, impl_->functions, id, ConstantExpressionMode::BinaryGroup,
      [this, &failed](BoundExpressionId current) {
        using Control = binder_detail::ExpressionWalkControl;
        auto matched = MatchesBinaryGroupTerm(current);
        if (!matched.has_value()) {
          failed = true;
          return Control::Abort;
        }
        return *matched ? Control::Prune : Control::Continue;
      });
  if (failed) {
    return std::unexpected(BindFailure{});
  }
  return constant;
}

BindExpected<BoundExpressionId> StatementBinder::AppendLogicalAnd(BoundExpressionId left,
                                                                  BoundExpressionId right) {
  const BoundExpression& left_expression = impl_->expressions[left.value()];
  const BoundExpression& right_expression = impl_->expressions[right.value()];
  const auto span =
      SourceSpan::FromBounds(std::min(left_expression.span.begin(), right_expression.span.begin()),
                             std::max(left_expression.span.end(), right_expression.span.end()));
  if (!span.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, left_expression.span,
                                       "aggregate AND span is invalid"));
  }
  return AppendBoundBinary(BoundBinaryOperation::LogicalAnd, left, right, *span,
                           InputConstruction(left, right, std::nullopt));
}

BindExpected<StatementBinder::HavingTransfer> StatementBinder::TransferHavingLeaf(
    BoundExpressionId id) {
  const SourceSpan span = impl_->expressions[id.value()].span;
  const ExpressionProperties properties = Properties(id);
  if (properties.truth_hint == BoundTruthHint::AlwaysFalse || properties.contains_aggregate) {
    return HavingTransfer{.expression = id};
  }
  auto movable = IsConstantOrBinaryGroupTerm(id);
  if (!movable.has_value()) {
    return std::unexpected(movable.error());
  }
  if (!*movable) {
    return HavingTransfer{.expression = id};
  }
  if (impl_->where.has_value()) {
    auto combined = AppendLogicalAnd(*impl_->where, id);
    if (!combined.has_value()) {
      return std::unexpected(combined.error());
    }
    impl_->where = *combined;
  } else {
    impl_->where = id;
  }
  auto one = AppendParserConstant(ParserConstant::TrueInteger, span, std::nullopt);
  if (!one.has_value()) {
    return std::unexpected(one.error());
  }
  return HavingTransfer{.expression = *one, .replaced_with_one = true};
}

BindExpected<StatementBinder::HavingTransfer> StatementBinder::TransferHavingExpression(
    BoundExpressionId id) {
  struct Frame {
    BoundExpressionId expression{0};
    std::optional<HavingTransfer> left{};
  };
  std::vector<Frame> frames;
  std::optional<HavingTransfer> transferred;
  while (true) {
    if (!transferred.has_value()) {
      const auto& payload = impl_->expressions[id.value()].payload;
      if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
          alias != nullptr) {
        frames.push_back(Frame{.expression = id});
        id = alias->target;
        continue;
      }
      if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
          binary != nullptr && binary->operation == BoundBinaryOperation::LogicalAnd) {
        frames.push_back(Frame{.expression = id});
        id = binary->left;
        continue;
      }
      auto leaf = TransferHavingLeaf(id);
      if (!leaf.has_value()) {
        return std::unexpected(leaf.error());
      }
      transferred = *leaf;
    }
    if (frames.empty()) {
      return *transferred;
    }
    const BoundExpressionId original = frames.back().expression;
    const SourceSpan span = impl_->expressions[original.value()].span;
    const ExpressionProperties properties = Properties(original);
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
            &impl_->expressions[original.value()].payload);
        alias != nullptr) {
      BoundAliasReferenceExpression copied = *alias;
      if (transferred->expression == copied.target) {
        transferred = HavingTransfer{.expression = original};
      } else if (!transferred->replaced_with_one) {
        copied.target = transferred->expression;
        auto retained =
            AppendExpression(span, copied, properties, ExpressionFlagSource::ExplicitProperties);
        if (!retained.has_value()) {
          return std::unexpected(retained.error());
        }
        impl_->expression_origins[retained->value()] = impl_->expression_origins[original.value()];
        transferred = HavingTransfer{.expression = *retained};
      }
      frames.pop_back();
      continue;
    }
    BoundBinaryExpression copied =
        std::get<BoundBinaryExpression>(impl_->expressions[original.value()].payload);
    std::optional<HavingTransfer>& left_transfer = frames.back().left;
    if (!left_transfer.has_value()) {
      left_transfer = *transferred;
      id = copied.right;
      transferred.reset();
      continue;
    }
    const HavingTransfer left = *left_transfer;
    if (left.expression == copied.left && transferred->expression == copied.right) {
      transferred = HavingTransfer{.expression = original};
    } else {
      copied.left = left.expression;
      copied.right = transferred->expression;
      auto retained =
          AppendExpression(span, copied, properties, ExpressionFlagSource::ExplicitProperties);
      if (!retained.has_value()) {
        return std::unexpected(retained.error());
      }
      impl_->expression_origins[retained->value()] = impl_->expression_origins[original.value()];
      transferred = HavingTransfer{.expression = *retained};
    }
    frames.pop_back();
  }
}

BindExpected<void> StatementBinder::TransferHavingToWhere() {
  if (active_group_by_.empty() || !active_having_.has_value()) {
    return {};
  }
  auto transferred = TransferHavingExpression(*active_having_);
  if (!transferred.has_value()) {
    return std::unexpected(transferred.error());
  }
  active_having_ = transferred->expression;
  return {};
}

BindExpected<void> StatementBinder::PublishAggregateLeaves(
    std::span<const BoundSourceCapture> leaves, std::vector<BoundExpressionId>& output) {
  output.reserve(leaves.size());
  for (const BoundSourceCapture& leaf : leaves) {
    if (leaf.value.has_value()) {
      output.push_back(*leaf.value);
      continue;
    }
    auto value =
        leaf.identity.column.has_value()
            ? BindColumn(*leaf.identity.column, {}, ExpressionFlagSource::ExplicitProperties)
            : BindRowId(leaf.identity.source, {}, ExpressionFlagSource::ExplicitProperties);
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    output.push_back(*value);
  }
  return {};
}

bool StatementBinder::CanOmitCountOrderingRepresentatives(
    const BoundAggregateProgram& program, const AggregateLeafAnalysisView& view) const {
  if (!program.group_by.empty() || program.having.has_value() || view.where.has_value() ||
      view.table_sources.size() != 1U || view.result_columns.size() != 1U ||
      program.invocations.size() != 1U) {
    return false;
  }
  const BoundSourceKind kind = view.table_sources.front().kind;
  if (kind != BoundSourceKind::CatalogTable && kind != BoundSourceKind::SchemaTable) {
    return false;
  }
  const auto* call = std::get_if<BoundAggregateCallExpression>(
      &impl_->expressions[view.result_columns.front().expression.value()].payload);
  if (call == nullptr || call->invocation != program.invocations.front()) {
    return false;
  }
  const BoundAggregateInvocation& invocation =
      impl_->aggregate_invocations[call->invocation.value()];
  return NamesEqual(impl_->aggregate_functions[invocation.function.value()].name, "count") &&
         invocation.arguments.empty() && !invocation.distinct && !invocation.filter.has_value() &&
         invocation.order_by.empty();
}

BindExpected<void> StatementBinder::AnalyzeAggregateLeaves(BoundAggregateProgram& program,
                                                           const AggregateLeafAnalysisView& view) {
  constexpr std::size_t kInline = 8U;
  struct SmallLeafList final {
    std::array<BoundSourceCapture, kInline> inline_buf{};
    std::size_t inline_size = 0U;
    std::vector<BoundSourceCapture> overflow;

    [[nodiscard]] std::span<BoundSourceCapture> Span() noexcept {
      return overflow.empty() ? std::span<BoundSourceCapture>{inline_buf.data(), inline_size}
                              : std::span<BoundSourceCapture>{overflow};
    }
    [[nodiscard]] std::span<const BoundSourceCapture> ConstSpan() const noexcept {
      return overflow.empty() ? std::span<const BoundSourceCapture>{inline_buf.data(), inline_size}
                              : std::span<const BoundSourceCapture>{overflow};
    }
    void Clear() noexcept {
      inline_size = 0U;
      overflow.clear();
    }
    void PushBack(const BoundSourceCapture& item) {
      if (overflow.empty()) {
        if (inline_size < kInline) {
          inline_buf[inline_size++] = item;
          return;
        }
        overflow.reserve(kInline * 2U);
        overflow.insert(overflow.end(), inline_buf.begin(), inline_buf.end());
      }
      overflow.push_back(item);
    }
  };
  SmallLeafList source_leaves;
  SmallLeafList representative_leaves;
  bool valid = true;
  const auto record_leaf = [&](const BoundSourceLeafIdentity& identity,
                               std::optional<BoundExpressionId> value, SmallLeafList& leaves) {
    if (!OwnsActiveSource(identity.source)) {
      return;
    }
    const auto span = leaves.Span();
    const auto existing = std::ranges::find(span, identity, &BoundSourceCapture::identity);
    if (existing == span.end()) {
      leaves.PushBack(BoundSourceCapture{.identity = identity, .value = value});
    } else if (!existing->value.has_value()) {
      existing->value = value;
    }
  };
  const auto collect = [&](BoundExpressionId id, SmallLeafList& leaves) {
    if (id.value() < impl_->expressions.size()) {
      const BoundExpression& expr = impl_->expressions[id.value()];
      if (const auto identity = BoundSourceLeafIdentityOf(expr, impl_->source_columns);
          identity.has_value()) {
        record_leaf(*identity, id, leaves);
        return;
      }
      const auto& payload = expr.payload;
      if (std::holds_alternative<BoundAggregateCallExpression>(payload) ||
          std::holds_alternative<BoundLiteralExpression>(payload) ||
          std::holds_alternative<BoundLiteralTokenExpression>(payload) ||
          std::holds_alternative<BoundParameterExpression>(payload)) {
        return;
      }
    }
    auto visitor = [&](const BoundSourceLeafIdentity& identity,
                       std::optional<BoundExpressionId> value) {
      record_leaf(identity, value, leaves);
      return true;
    };
    valid = valid && VisitSourceLeaves(impl_->expressions, impl_->source_columns, id,
                                       CaptureLookup(), BoundSourceDependency::Binding, visitor);
  };
  for (const BoundGroupingTerm& term : program.group_by) {
    collect(term.expression, source_leaves);
  }
  for (const BoundAggregateInvocationId id : program.invocations) {
    const BoundAggregateInvocation& invocation = impl_->aggregate_invocations[id.value()];
    for (const BoundExpressionId argument : invocation.arguments) {
      collect(argument, source_leaves);
    }
    if (invocation.filter.has_value()) {
      collect(*invocation.filter, source_leaves);
    }
    const BoundAggregateFunction& function =
        impl_->aggregate_functions[invocation.function.value()];
    if (function.extremum == BoundAggregateExtremumKind::None) {
      for (const BoundOrderingTerm& term : invocation.order_by) {
        collect(term.expression, source_leaves);
      }
    }
  }
  for (const BoundResultColumn& result : view.result_columns) {
    collect(result.expression, representative_leaves);
  }
  for (const BoundOrderingTerm& term : view.order_by) {
    if (!view.order_by_uses_result_columns) {
      collect(term.expression, representative_leaves);
      continue;
    }
    if (!term.result_column.has_value() || *term.result_column >= view.result_columns.size()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                         "compound aggregate ordering result is invalid"));
    }
    collect(view.result_columns[*term.result_column].expression, representative_leaves);
  }
  if (program.having.has_value()) {
    collect(*program.having, representative_leaves);
  }

  if (!valid) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "aggregate has invalid retained source dependencies"));
  }
  const auto src_span = source_leaves.ConstSpan();
  const auto rep_span = representative_leaves.ConstSpan();
  std::size_t retained_count = src_span.size();
  for (const BoundSourceCapture& leaf : rep_span) {
    if (!std::ranges::contains(src_span, leaf.identity, &BoundSourceCapture::identity)) {
      ++retained_count;
    }
  }
  if (retained_count > options_.maximum_aggregate_terms) {
    const SourceSpan span =
        program.having.has_value() ? impl_->expressions[program.having->value()].span
        : !view.result_columns.empty() &&
                view.result_columns.front().expression.value() < impl_->expressions.size()
            ? impl_->expressions[view.result_columns.front().expression.value()].span
            : SourceSpan{};
    return std::unexpected(
        BinderError(BindErrorCode::AggregateTermLimitExceeded, span, "too many aggregate terms"));
  }
  if (CanOmitCountOrderingRepresentatives(program, view)) {
    representative_leaves.Clear();
  }
  std::vector<BoundExpressionId> published_source_leaves = impl_->TakeRecycledExprIds();
  std::vector<BoundExpressionId> published_representative_leaves = impl_->TakeRecycledExprIds();
  if (auto published = PublishAggregateLeaves(source_leaves.ConstSpan(), published_source_leaves);
      !published.has_value()) {
    return published;
  }
  if (auto published = PublishAggregateLeaves(representative_leaves.ConstSpan(),
                                              published_representative_leaves);
      !published.has_value()) {
    return published;
  }
  program.source_leaves = std::move(published_source_leaves);
  program.representative_leaves = std::move(published_representative_leaves);
  return {};
}

BindExpected<void> StatementBinder::FinalizeAggregatePhase(BoundAggregateProgram& program,
                                                           AggregateOccurrencePhase phase) {
  if (program.having_invocation_begin > program.invocations.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                       "aggregate invocation phase boundary is invalid"));
  }
  for (PendingAggregateInvocation& pending : pending_aggregates_) {
    if (pending.finalized || pending.owner_query != active_query_ ||
        pending.owner_core != active_core_ || pending.phase != phase) {
      continue;
    }
    if (auto prepared = PrepareOuterAggregateInvocation(pending); !prepared.has_value()) {
      return prepared;
    }
    std::optional<std::size_t> selected_index;
    for (std::size_t index = 0; index < program.invocations.size(); ++index) {
      const BoundAggregateInvocationId id = program.invocations[index];
      const BoundAggregateInvocation& existing = impl_->aggregate_invocations[id.value()];
      if (existing.function != pending.invocation.function ||
          existing.arguments.size() != pending.invocation.arguments.size() ||
          existing.distinct != pending.invocation.distinct ||
          existing.order_by.size() != pending.invocation.order_by.size() ||
          existing.filter.has_value() != pending.invocation.filter.has_value()) {
        continue;
      }
      if (existing.arguments.empty() && existing.order_by.empty() && !existing.filter.has_value() &&
          existing.collation == pending.invocation.collation) {
        selected_index = index;
        break;
      }
      auto equivalent = AggregateInvocationsEquivalent(existing, pending.invocation);
      if (!equivalent.has_value()) {
        return std::unexpected(equivalent.error());
      }
      if (*equivalent) {
        selected_index = index;
        break;
      }
    }

    BoundAggregateInvocationId selected{0};
    if (selected_index.has_value()) {
      selected = program.invocations[*selected_index];
      if (phase == AggregateOccurrencePhase::OrderBy &&
          *selected_index >= program.having_invocation_begin) {
        std::rotate(
            program.invocations.begin() +
                static_cast<std::ptrdiff_t>(program.having_invocation_begin),
            program.invocations.begin() + static_cast<std::ptrdiff_t>(*selected_index),
            program.invocations.begin() + static_cast<std::ptrdiff_t>(*selected_index + 1U));
        ++program.having_invocation_begin;
      }
    } else {
      if (program.invocations.size() >= options_.maximum_aggregate_terms) {
        return std::unexpected(BinderError(BindErrorCode::AggregateTermLimitExceeded,
                                           pending.invocation.span, "too many aggregate terms"));
      }
      if (impl_->aggregate_invocations.size() >= std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                           pending.invocation.span,
                                           "bound aggregate invocation ID overflow"));
      }
      selected = BoundAggregateInvocationId{
          static_cast<std::uint32_t>(impl_->aggregate_invocations.size())};
      impl_->max_aggregate_arg_count =
          std::max(impl_->max_aggregate_arg_count, pending.invocation.arguments.size());
      impl_->aggregate_invocations.push_back(std::move(pending.invocation));
      if (phase == AggregateOccurrencePhase::OrderBy) {
        program.invocations.insert(program.invocations.begin() +
                                       static_cast<std::ptrdiff_t>(program.having_invocation_begin),
                                   selected);
        ++program.having_invocation_begin;
      } else {
        program.invocations.push_back(selected);
      }
    }
    auto* call = std::get_if<BoundAggregateCallExpression>(
        &impl_->expressions[pending.expression.value()].payload);
    if (call == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant,
                                         impl_->expressions[pending.expression.value()].span,
                                         "pending aggregate expression is invalid"));
    }
    call->invocation = selected;
    pending.finalized = true;
  }
  return {};
}

BindExpected<std::optional<BoundAggregateProgram>> StatementBinder::FinalizeAggregateProgram() {
  std::optional<BoundAggregateProgram> aggregate;
  const auto pending_count = static_cast<std::size_t>(
      std::ranges::count_if(pending_aggregates_, [this](const PendingAggregateInvocation& pending) {
        return !pending.finalized && pending.owner_query == active_query_ &&
               pending.owner_core == active_core_;
      }));
  if (pending_count == 0U && active_group_by_.empty() && !active_having_.has_value()) {
    return aggregate;
  }
  BoundAggregateProgram program;
  program.invocations = impl_->TakeRecycledAggInvocations();
  program.invocations.reserve(pending_count);
  impl_->aggregate_invocations.reserve(impl_->aggregate_invocations.size() + pending_count);
  if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::Result);
      !finalized.has_value()) {
    return std::unexpected(finalized.error());
  }
  program.having_invocation_begin = program.invocations.size();
  if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::OrderBy);
      !finalized.has_value()) {
    return std::unexpected(finalized.error());
  }
  if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::Having);
      !finalized.has_value()) {
    return std::unexpected(finalized.error());
  }
  program.group_by = std::move(active_group_by_);
  program.having = active_having_;
  aggregate = std::move(program);
  return aggregate;
}

BindExpected<std::optional<std::string>> StatementBinder::OrderByName(ExpressionId id) {
  const Expression& expression = tree_.expression(OrderByCore(id));
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    if (identifier->name.parts.size() != 1U) {
      return std::optional<std::string>{};
    }
    const std::string_view raw = SpanText(identifier->name.parts.front());
    if (!IsQuotedToken(raw)) [[likely]] {
      return std::optional<std::string>{std::string{raw}};
    }
    BindExpected<DecodedNameParts> parts = NameParts(identifier->name);
    if (!parts.has_value()) {
      return std::unexpected(parts.error());
    }
    if (parts->size() == 1U) {
      return std::optional<std::string>{std::string{parts->front()}};
    }
  } else if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
             literal != nullptr && literal->kind == LiteralKind::String &&
             SpanText(literal->token).starts_with('"')) {
    BindExpected<std::string> name = Dequote(literal->token);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    return std::optional<std::string>{std::move(*name)};
  }
  return std::optional<std::string>{};
}

std::optional<std::size_t> StatementBinder::FindResultName(
    std::string_view name, std::span<const BoundResultColumn> results,
    std::span<const ResultDefinition> definitions, bool generated_names) noexcept {
  assert(results.size() == definitions.size());
  for (std::size_t column = 0; column < results.size(); ++column) {
    if ((generated_names || definitions[column].has_native_name) &&
        NamesEqual(results[column].name, name)) {
      return column;
    }
  }
  return std::nullopt;
}

void StatementBinder::ActivateQueryCore(std::size_t core_index) {
  const std::size_t global_index = ActiveQuery().core_begin + core_index;
  active_core_ = global_index;
  const CoreBindingMetadata& metadata = core_metadata_[global_index];
  source_scope_.states = metadata.source_states;
  source_scope_.column_begin = metadata.source_column_begin;
  source_scope_.column_count = metadata.source_column_count;
  source_scope_.ResetFlags();
  if (!metadata.simple_unique_qualifiers) {
    source_scope_.has_special_sources = true;
  }
  source_scope_.table_sources.clear();
  if (const auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
      select != nullptr) {
    source_scope_.table_sources = select->table_sources;
    active_core_is_aggregate_ = select->aggregate.has_value();
  } else {
    active_core_is_aggregate_ = false;
  }
}

bool StatementBinder::OrderByHasExplicitCollation(ExpressionId id) const noexcept {
  while (true) {
    const Expression& expression = tree_.expression(id);
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    return std::holds_alternative<CollateExpression>(expression.payload);
  }
}

bool StatementBinder::ResultDefinitionNeedsAggregateOrderingCopy(
    const ResultDefinition& definition, const BoundResultColumn& result) const noexcept {
  return definition.has_subqueries && Properties(result.expression).references_aggregate;
}

BindExpected<void> StatementBinder::BindDirectOrderingCopy(std::size_t result_column,
                                                           SourceSpan span) {
  if (result_column >= impl_->result_columns.size() ||
      result_column >= impl_->result_definitions.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "aggregate ordering result definition is invalid"));
  }
  const ResultDefinition& definition = impl_->result_definitions[result_column];
  if (!ResultDefinitionNeedsAggregateOrderingCopy(definition,
                                                  impl_->result_columns[result_column])) {
    return ReplayValuesTypeInfo(definition.values_type_info, span);
  }
  const BindScope copy_scope{
      .source_columns = true,
      .result_aliases = false,
      .aggregates = AggregatePermission::Allowed,
      .requires_value = ActiveQuery().destination != BoundQueryDestination::Exists,
  };
  const NameScopeView names = CurrentNameScope(copy_scope);
  auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
  if (!copied.has_value()) {
    return std::unexpected(copied.error());
  }
  return {};
}

BindExpected<void> StatementBinder::BindCompoundAggregateOrderingCopies() {
  const RestoreMode restore_type_info{
      .mode = record_values_type_info_,
      .previous = std::exchange(record_values_type_info_, false),
  };
  if (ActiveQuery().destination == BoundQueryDestination::Exists) {
    return {};
  }
  QueryBindingScope saved = SaveQueryScope(BindScope{
      .source_columns = true,
      .result_aliases = false,
      .aggregates = AggregatePermission::Allowed,
      .requires_value = true,
  });
  BindExpected<void> registered = [&]() -> BindExpected<void> {
    const std::size_t core_count = ActiveQuery().core_count;
    const std::size_t order_count = ActiveQuery().order_by.size();
    for (std::size_t core_index = 0; core_index < core_count; ++core_index) {
      ActivateQueryCore(core_index);
      active_aggregate_phase_ = AggregateOccurrencePhase::OrderBy;
      bool copied_definition = false;
      for (std::size_t order_index = 0; order_index < order_count; ++order_index) {
        const std::optional<std::size_t> result_column =
            ActiveQuery().order_by[order_index].result_column;
        if (!result_column.has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::InternalInvariant, {},
                          "compound aggregate ordering has no selected result column"));
        }

        const std::size_t global_index = ActiveQuery().core_begin + core_index;
        const auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
        if (select == nullptr || !select->aggregate.has_value()) {
          continue;
        }
        CoreBindingMetadata& metadata = core_metadata_[global_index];
        if (*result_column >= select->result_columns.size() ||
            *result_column >= metadata.result_definitions.size()) {
          return std::unexpected(
              BinderError(BindErrorCode::InternalInvariant, {},
                          "compound aggregate ordering result definition is invalid"));
        }
        ResultDefinition& definition = metadata.result_definitions[*result_column];
        if (!ResultDefinitionNeedsAggregateOrderingCopy(definition,
                                                        select->result_columns[*result_column])) {
          continue;
        }

        const BindScope copy_scope{
            .source_columns = true,
            .result_aliases = false,
            .aggregates = AggregatePermission::Allowed,
            .requires_value = true,
        };
        const NameScopeView names =
            QueryCoreNameScope(global_index, copy_scope, active_aggregate_phase_);
        const SourceSpan span = definition.syntax.has_value()
                                    ? tree_.expression(*definition.syntax).span
                                    : SourceSpan{};
        const BindingArenaCheckpoint checkpoint = SaveBindingArena();
        const std::size_t pending_begin = pending_aggregates_.size();
        auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
        if (!copied.has_value()) {
          RestoreBindingArena(checkpoint);
          return std::unexpected(copied.error());
        }
        std::vector<ExpressionId> local_calls;
        std::optional<SourceSpan> replay_error;
        for (const PendingAggregateInvocation& pending :
             std::span{pending_aggregates_}.subspan(pending_begin)) {
          if (pending.finalized || pending.owner_query != active_query_ ||
              pending.owner_core != global_index) {
            continue;
          }
          bool unsupported = false;
          auto dependency = [&](const BoundQueryCapture& capture) {
            if (const auto* context = std::get_if<BoundQueryContextCapture>(&capture);
                context != nullptr) {
              unsupported = unsupported || context->query.value() > checkpoint.queries;
            } else if (const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
                       aggregate != nullptr) {
              unsupported = unsupported || aggregate->query != active_query_;
            }
            return !unsupported;
          };
          const auto inspect = [&](BoundExpressionId id) {
            return VisitQueryDependencies(impl_->expressions, impl_->source_columns, id,
                                          CaptureLookup(), BoundSourceDependency::Binding,
                                          dependency);
          };
          bool valid = std::ranges::all_of(pending.invocation.arguments, inspect);
          for (const BoundOrderingTerm& ordering : pending.invocation.order_by) {
            valid = valid && inspect(ordering.expression);
          }
          if (pending.invocation.filter.has_value()) {
            valid = valid && inspect(*pending.invocation.filter);
          }
          if (!valid || unsupported) {
            replay_error = pending.invocation.span;
            break;
          }
          local_calls.push_back(pending.syntax);
        }
        RestoreBindingArena(checkpoint);
        if (replay_error.has_value()) {
          return std::unexpected(
              BinderError(BindErrorCode::UnsupportedFeature, *replay_error,
                          "compound aggregate ordering replay is not supported"));
        }
        for (const ExpressionId local_call : local_calls) {
          const SourceSpan call_span = tree_.expression(local_call).span;
          auto replayed =
              BindExpressionTemplateCopy(local_call, names, copy_scope, call_span, true);
          if (!replayed.has_value()) {
            return std::unexpected(replayed.error());
          }
          copied_definition = true;
        }
      }
      if (!copied_definition) {
        continue;
      }

      const std::size_t global_index = ActiveQuery().core_begin + core_index;
      auto* select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
      if (select == nullptr || !select->aggregate.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                           "compound aggregate program is unavailable"));
      }
      BoundAggregateProgram& program = *select->aggregate;
      program.invocations.reserve(program.invocations.size() + pending_aggregates_.size());
      if (auto finalized = FinalizeAggregatePhase(program, AggregateOccurrencePhase::OrderBy);
          !finalized.has_value()) {
        return finalized;
      }
      select = std::get_if<BoundSelectCore>(&impl_->query_cores[global_index]);
      if (select == nullptr || !select->aggregate.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, {},
                                           "compound aggregate program was invalidated"));
      }
      if (auto analyzed = AnalyzeAggregateLeaves(*select->aggregate,
                                                 AggregateLeafAnalysisView{
                                                     .table_sources = select->table_sources,
                                                     .result_columns = select->result_columns,
                                                     .where = select->where,
                                                     .order_by = ActiveQuery().order_by,
                                                     .order_by_uses_result_columns = true,
                                                 });
          !analyzed.has_value()) {
        return analyzed;
      }
    }
    return {};
  }();
  RestoreQueryScope(std::move(saved));
  return registered;
}

BindExpected<std::optional<std::size_t>> StatementBinder::MatchCompoundOrderByExpressions(
    ExpressionId comparable, const auto& results, const NameScopeView& names) {
  const BindingArenaCheckpoint checkpoint = SaveBindingArena();
  const RestoreOrdinaryNames restore_ordinary_names{
      .current = ordinary_names_,
      .previous = std::exchange(ordinary_names_, nullptr),
  };
  ComparisonNameState comparison;
  struct RestoreComparisonNames {
    ComparisonNameState*& current;
    ComparisonNameState* previous;
    ~RestoreComparisonNames() { current = previous; }
  };
  const RestoreComparisonNames restore_comparison{
      .current = comparison_names_,
      .previous = std::exchange(comparison_names_, &comparison),
  };
  const RestoreMode restore_type_info{
      .mode = record_values_type_info_,
      .previous = std::exchange(record_values_type_info_, false),
  };
  struct RestoreComparisonScope {
    const NameScopeView*& scope;
    const NameScopeView* previous;
    ~RestoreComparisonScope() { scope = previous; }
  };
  const RestoreComparisonScope restore_names{
      .scope = definition_name_scope_,
      .previous = std::exchange(definition_name_scope_, &names),
  };
  auto matched = [&]() -> BindExpected<std::optional<std::size_t>> {
    auto bound = BindExpression<BindingPurpose::ComparisonNames>(comparable, names.scope);
    if (!bound.has_value()) {
      if (CurrentErrorCode() == BindErrorCode::InternalInvariant) {
        return std::unexpected(bound.error());
      }
      static_cast<void>(TakeFailure());
      return std::optional<std::size_t>{};
    }
    const auto* expression = std::get_if<BoundExpressionId>(&*bound);
    if (comparison.failed || comparison.encountered_query || expression == nullptr) {
      return std::optional<std::size_t>{};
    }
    std::size_t column = 0;
    for (const BoundExpressionId result : results) {
      auto equivalent = NativeExpressionsEquivalent(*expression, result, true);
      if (!equivalent.has_value()) {
        return std::unexpected(equivalent.error());
      }
      if (*equivalent) {
        return std::optional<std::size_t>{column};
      }
      ++column;
    }
    return std::optional<std::size_t>{};
  }();
  RestoreBindingArena(checkpoint);
  return matched;
}

BindExpected<void> StatementBinder::MatchCompoundOrderByCore(const SelectStatement& select,
                                                             std::span<CompoundOrderMatch> matches,
                                                             std::size_t& remaining,
                                                             std::size_t core_index,
                                                             bool allow_generated_names) {
  ActivateQueryCore(core_index);
  const std::span<const BoundResultColumn> results =
      BoundCoreResultColumns(ActiveCores()[core_index]);
  const std::span<const ResultDefinition> definitions =
      core_metadata_[ActiveQuery().core_begin + core_index].result_definitions;
  assert(definitions.size() == results.size());
  const auto* values = std::get_if<BoundValuesCore>(&ActiveCores()[core_index]);
  const bool select_names = values == nullptr;
  const BindScope comparison_scope{
      .source_columns = true,
      .result_aliases = true,
      .outer_names = false,
      .aggregates = AggregatePermission::Allowed,
      .requires_value = false,
      .requires_scalar_width = false,
      .purpose = BindingPurpose::ComparisonNames,
  };
  const auto match_terms = [&](const auto& compare, bool generated_names) -> BindExpected<void> {
    for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
      CompoundOrderMatch& match = matches[term_index];
      if (match.result_column.has_value()) {
        continue;
      }
      const OrderingTerm& term = select.order_by[term_index];
      if (!match.classified) {
        auto ordinal = OrderByOrdinal(term.expression);
        if (!ordinal.has_value()) {
          return std::unexpected(ordinal.error());
        }
        if (ordinal->has_value()) {
          if (**ordinal < 1 || std::cmp_greater(**ordinal, results.size())) {
            return std::unexpected(
                BinderError(BindErrorCode::OrderByTermOutOfRange, term.span,
                            std::to_string(term_index + 1U) +
                                " ORDER BY term out of range - should be between 1 and " +
                                std::to_string(results.size())));
          }
          match.result_column = static_cast<std::size_t>(**ordinal - 1);
          --remaining;
          continue;
        }
        auto requested = OrderByName(term.expression);
        if (!requested.has_value()) {
          return std::unexpected(requested.error());
        }
        match.requested_name = std::move(*requested);
        match.classified = true;
      }
      if ((select_names || (generated_names && allow_generated_names)) &&
          match.requested_name.has_value()) {
        match.result_column = FindResultName(*match.requested_name, results, definitions,
                                             generated_names && allow_generated_names);
      }
      if (!match.result_column.has_value()) {
        auto matched = compare(OrderByCore(term.expression));
        if (!matched.has_value()) {
          return std::unexpected(std::move(matched.error()));
        }
        match.result_column = *matched;
      }
      if (match.result_column.has_value()) {
        --remaining;
      }
    }
    return {};
  };
  const auto match_expressions = [&](const auto& expressions) {
    return match_terms(
        [&](ExpressionId comparable) {
          const NameScopeView names =
              QueryCoreNameScope(active_core_, comparison_scope, active_aggregate_phase_);
          return MatchCompoundOrderByExpressions(comparable, expressions, names);
        },
        false);
  };
  if (values == nullptr) {
    return match_expressions(results | std::views::transform(&BoundResultColumn::expression));
  }

  // Nested trials may relocate cores, but their moved vector storage stays valid.
  const std::span<const std::vector<BoundExpressionId>> rows = values->rows;
  const std::span<const BoundValuesChunk> chunks = values->chunks;
  const auto match_rows = [&](std::span<const std::vector<BoundExpressionId>> candidates,
                              BoundValuesEvaluationSchedule schedule) -> BindExpected<void> {
    if (schedule == BoundValuesEvaluationSchedule::ProducerEager && allow_generated_names) {
      const BindingArenaCheckpoint checkpoint = SaveBindingArena();
      std::optional<QueryBindingScope> saved;
      struct RestoreEagerScope {
        StatementBinder& binder;
        std::optional<QueryBindingScope>& saved;
        ~RestoreEagerScope() {
          if (saved.has_value()) {
            binder.RestoreQueryScope(std::move(*saved));
          }
        }
      };
      const RestoreEagerScope restore{.binder = *this, .saved = saved};
      std::size_t expression_begin = 0;
      auto matched = match_terms(
          [&](ExpressionId comparable) -> BindExpected<std::optional<std::size_t>> {
            if (!saved.has_value()) {
              saved.emplace(SaveQueryScope(comparison_scope));
              const SourceSpan span = tree_.expression(comparable).span;
              auto source = AllocateSourceId(span);
              if (!source.has_value()) {
                return std::unexpected(source.error());
              }
              const std::size_t column_begin = impl_->source_columns.size();
              constexpr std::size_t maximum = std::numeric_limits<std::uint32_t>::max();
              if (column_begin > maximum || results.size() > maximum - column_begin) {
                return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                                   "eager comparison column ID overflow"));
              }
              source_scope_.states.clear();
              source_scope_.ResetFlags();
              const std::string_view values_name =
                  InternSourceString(std::to_string(candidates.size()) + "-ROW VALUES CLAUSE");
              source_scope_.states.push_back(SourceState{
                  .id = *source,
                  .name = values_name,
                  .alias = std::nullopt,
                  .effective_qualifier = values_name,
                  .table = std::nullopt,
                  .schema_table = false,
                  .source_column_begin = column_begin,
                  .source_column_count = results.size(),
              });
              NoteSourceStateAdded(source_scope_.states.back());
              source_scope_.column_begin = column_begin;
              source_scope_.column_count = results.size();
              impl_->source_columns.reserve(column_begin + results.size());
              for (const BoundResultColumn& result : results) {
                impl_->source_columns.push_back(BoundSourceColumn{
                    .name = result.name,
                    .source = *source,
                });
              }
              expression_begin = impl_->expressions.size();
              for (std::size_t column = 0; column < results.size(); ++column) {
                auto expression = BindColumn(
                    BoundSourceColumnId{static_cast<std::uint32_t>(column_begin + column)}, span,
                    ExpressionFlagSource::ExplicitProperties);
                if (!expression.has_value()) {
                  return std::unexpected(expression.error());
                }
                assert(expression->value() == expression_begin + column);
              }
            }
            NameScopeView names =
                QueryCoreNameScope(active_core_, comparison_scope, active_aggregate_phase_);
            names.sources = source_scope_.states;
            names.table_sources = {};
            // IDs survive nested arena relocation; producer expressions are not these outputs.
            const auto expressions =
                std::views::iota(expression_begin, expression_begin + results.size()) |
                std::views::transform([](std::size_t index) {
                  return BoundExpressionId{static_cast<std::uint32_t>(index)};
                });
            return MatchCompoundOrderByExpressions(comparable, expressions, names);
          },
          true);
      if (saved.has_value()) {
        RestoreBindingArena(checkpoint);
      }
      return matched;
    }
    for (const auto& row : candidates) {
      auto matched = match_expressions(row);
      if (!matched.has_value() || remaining == 0U) {
        return matched;
      }
    }
    return {};
  };
  if (chunks.empty()) {
    return match_rows(rows, values->schedule);
  }
  for (const BoundValuesChunk& chunk : chunks) {
    auto matched = match_rows(rows.subspan(chunk.row_begin, chunk.row_count), chunk.schedule);
    if (!matched.has_value() || remaining == 0U) {
      return matched;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::BindCompoundOrderBy(const SelectStatement& select) {
  const std::span<const BoundResultColumn> output = BoundCoreResultColumns(ActiveCores().front());
  std::vector<CompoundOrderMatch> matches(select.order_by.size());
  std::size_t remaining = matches.size();
  for (std::size_t core_index = 0; core_index < ActiveQuery().core_count && remaining != 0U;
       ++core_index) {
    if (auto matched = MatchCompoundOrderByCore(select, matches, remaining, core_index);
        !matched.has_value()) {
      return matched;
    }
  }
  for (std::size_t term_index = 0; term_index < matches.size(); ++term_index) {
    if (!matches[term_index].result_column.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::CompoundOrderByTerm, select.order_by[term_index].span,
                      std::to_string(term_index + 1U) +
                          " ORDER BY term does not match any column in the result set"));
    }
  }

  ActiveQuery().order_by.reserve(select.order_by.size());
  for (std::size_t term_index = 0; term_index < select.order_by.size(); ++term_index) {
    const OrderingTerm& term = select.order_by[term_index];
    const std::optional<std::size_t> result_column = matches[term_index].result_column;
    if (!result_column.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::CompoundOrderByTerm, term.span,
                      std::to_string(term_index + 1U) +
                          " ORDER BY term does not match any column in the result set"));
    }
    const BoundExpressionId target = output[*result_column].expression;
    BindExpected<BoundExpressionId> expression =
        BindOrderByResultReference(term.expression, target);
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    const ExpressionProperties properties = Properties(*expression);
    const BoundCollationId collation =
        OrderByHasExplicitCollation(term.expression) && properties.collation.has_value()
            ? *properties.collation
            : ActiveQuery().compound_collations[*result_column];
    if (ActiveQuery().destination != BoundQueryDestination::Exists) {
      BindExpected<void> required = RequireCollation(collation, term.span);
      if (!required.has_value()) {
        return required;
      }
    }
    const SortOrder order =
        term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::First  ? BoundNullPlacement::First
        : term.null_order == NullOrder::Last ? BoundNullPlacement::Last
        : order == SortOrder::Descending     ? BoundNullPlacement::Last
                                             : BoundNullPlacement::First;
    ActiveQuery().order_by.push_back(BoundOrderingTerm{
        .expression = *expression,
        .collation = collation,
        .order = order,
        .null_placement = null_placement,
        .result_column = result_column,
        .explicit_collation = OrderByHasExplicitCollation(term.expression),
    });
  }
  if (auto registered = BindCompoundAggregateOrderingCopies(); !registered.has_value()) {
    return registered;
  }
  active_aggregate_phase_ = AggregateOccurrencePhase::Result;
  return {};
}

BindExpected<void> StatementBinder::BindGroupBy(const SelectCore& core) {
  values_type_info_scope_.clause = ValuesTypeInfoClause::Group;
  if (active_group_by_.capacity() == 0U && !core.group_by.empty()) {
    active_group_by_ = impl_->TakeRecycledGroupBy();
  }
  active_group_by_.reserve(core.group_by.size());
  for (std::size_t term_index = 0; term_index < core.group_by.size(); ++term_index) {
    const ExpressionId syntax = core.group_by[term_index];
    const SourceSpan span = tree_.expression(syntax).span;
    std::optional<std::size_t> result_column;
    bool ordinal_aggregate_reference = false;
    bool ordinal_window_reference = false;
    BindExpected<std::optional<std::int64_t>> ordinal = ClassifyOrderByInteger(syntax, true);
    if (!ordinal.has_value()) {
      return std::unexpected(ordinal.error());
    }

    BindExpected<BoundExpressionId> expression = [&]() -> BindExpected<BoundExpressionId> {
      if (ordinal->has_value()) {
        if (**ordinal < 1 || std::cmp_greater(**ordinal, impl_->result_columns.size())) {
          return std::unexpected(
              BinderError(BindErrorCode::GroupByTermOutOfRange, span,
                          std::to_string(term_index + 1U) +
                              " GROUP BY term out of range - should be between 1 and " +
                              std::to_string(impl_->result_columns.size())));
        }
        result_column = static_cast<std::size_t>(**ordinal - 1);
        const ResultDefinition& definition = impl_->result_definitions[*result_column];
        ordinal_aggregate_reference =
            Properties(impl_->result_columns[*result_column].expression).references_aggregate;
        ordinal_window_reference =
            Properties(impl_->result_columns[*result_column].expression).contains_window;
        if (ordinal_window_reference) {
          return std::unexpected(
              BinderError(BindErrorCode::AggregateMisuse, span,
                          "window functions are not allowed in the GROUP BY clause"));
        }
        const BindScope copy_scope{
            .source_columns = true,
            .result_aliases = false,
            .aggregates = AggregatePermission::Grouping,
        };
        const NameScopeView names = CurrentNameScope(copy_scope);
        if (definition.has_subqueries) {
          auto copied = BindResultDefinitionCopy(definition, names, copy_scope, span);
          if (!copied.has_value()) {
            return std::unexpected(copied.error());
          }
          return BindOrderByResultReference(syntax, *copied);
        }
        if (auto validated = ValidateResultDefinition(*result_column, names, span);
            !validated.has_value()) {
          return std::unexpected(validated.error());
        }
        return BindOrderByResultReference(syntax, *result_column);
      }
      return BindExpression(syntax, BindScope{
                                        .source_columns = true,
                                        .result_aliases = true,
                                        .aggregates = AggregatePermission::Grouping,
                                    });
    }();
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    if (Properties(*expression).contains_window || ordinal_window_reference) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "window functions are not allowed in the GROUP BY clause"));
    }
    if (Properties(*expression).contains_aggregate || ordinal_aggregate_reference) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "aggregate functions are not allowed in the GROUP BY clause"));
    }

    if (!result_column.has_value()) {
      const auto* group_col =
          std::get_if<BoundColumnExpression>(&impl_->expressions[expression->value()].payload);
      const bool group_has_explicit_collation =
          impl_->expressions[expression->value()].properties.has_explicit_collation;
      for (std::size_t index = impl_->result_columns.size(); index > 0U; --index) {
        const BoundExpressionId res_expr_id = impl_->result_columns[index - 1U].expression;
        if (group_col != nullptr && !group_has_explicit_collation) {
          const BoundExpression& res_expr = impl_->expressions[res_expr_id.value()];
          if (const auto* res_col = std::get_if<BoundColumnExpression>(&res_expr.payload);
              res_col != nullptr && !res_expr.properties.has_explicit_collation) {
            if (res_col->column == group_col->column) {
              result_column = index - 1U;
              break;
            }
            continue;
          }
          if (std::holds_alternative<BoundAggregateCallExpression>(res_expr.payload) ||
              std::holds_alternative<BoundLiteralExpression>(res_expr.payload)) {
            continue;
          }
        }
        auto equivalent = NativeExpressionsEquivalent(*expression, res_expr_id);
        if (!equivalent.has_value()) {
          return std::unexpected(equivalent.error());
        }
        if (*equivalent) {
          result_column = index - 1U;
          break;
        }
      }
    }

    const ExpressionProperties properties = Properties(*expression);
    BindExpected<BoundCollationId> collation =
        properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                         : InternCollation("BINARY", span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    BindExpected<void> required = RequireCollation(*collation, span);
    if (!required.has_value()) {
      return required;
    }
    active_group_by_.push_back(BoundGroupingTerm{
        .expression = *expression,
        .collation = *collation,
        .result_column = result_column,
        .ordinal_reference = ordinal->has_value(),
    });
  }
  return {};
}

ExpressionId StatementBinder::OrderByCore(ExpressionId id) const noexcept {
  while (true) {
    const Expression& expression = tree_.expression(id);
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
        collate != nullptr) {
      id = collate->operand;
      continue;
    }
    return id;
  }
}

BindExpected<std::optional<std::size_t>> StatementBinder::OrderByAlias(ExpressionId id) {
  auto requested = OrderByName(id);
  if (!requested.has_value()) {
    return std::unexpected(requested.error());
  }
  if (!requested->has_value()) {
    return std::optional<std::size_t>{};
  }
  return FindResultName(**requested, impl_->result_columns, impl_->result_definitions);
}

BindExpected<std::optional<std::int64_t>> StatementBinder::OrderByOrdinal(ExpressionId id) {
  return ClassifyOrderByInteger(id, true);
}

BindExpected<std::optional<std::int64_t>> StatementBinder::ClassifyOrderByInteger(
    ExpressionId id, bool allow_collate) {
  bool negate = false;
  while (true) {
    if (!syntax_normalization_.empty()) {
      const ParserConstant constant = syntax_normalization_[id.value].constant;
      if (constant == ParserConstant::FalseInteger || constant == ParserConstant::TrueInteger) {
        const std::int64_t value = constant == ParserConstant::TrueInteger ? 1 : 0;
        return std::optional<std::int64_t>{negate ? -value : value};
      }
    }
    const Expression& expression = tree_.expression(id);
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    if (allow_collate) {
      if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
          collate != nullptr) {
        id = collate->operand;
        continue;
      }
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload);
        unary != nullptr &&
        (unary->op == UnaryOperator::Positive || unary->op == UnaryOperator::Negative)) {
      negate = negate != (unary->op == UnaryOperator::Negative);
      allow_collate = false;
      id = unary->operand;
      continue;
    }
    const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
    if (literal == nullptr || literal->kind != LiteralKind::Integer) {
      return std::optional<std::int64_t>{};
    }
    if (auto validated = ValidateLiteralToken(*literal); !validated.has_value()) {
      return std::unexpected(validated.error());
    }
    const auto value = NonnegativeIntegerLiteralValue(SpanText(literal->token));
    if (!value.has_value()) {
      return std::optional<std::int64_t>{};
    }
    return std::optional<std::int64_t>{negate ? -static_cast<std::int64_t>(*value)
                                              : static_cast<std::int64_t>(*value)};
  }
}

BindExpected<BoundExpressionId> StatementBinder::BindOrderByResultReference(
    ExpressionId id, std::size_t result_index) {
  return BindOrderByResultReference(id, impl_->result_columns[result_index].expression);
}

BindExpected<BoundExpressionId> StatementBinder::BindOrderByResultReference(
    ExpressionId id, BoundExpressionId target) {
  compiler_detail::ContinuationStack<ExpressionId, 8U> pending;
  while (true) {
    const auto& payload = tree_.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
    } else if (const auto* collate = std::get_if<CollateExpression>(&payload); collate != nullptr) {
      pending.Push(ExpressionId{id});
      id = collate->operand;
    } else {
      break;
    }
  }
  auto operand =
      AppendExpression(tree_.expression(id).span, BoundAliasReferenceExpression{.target = target},
                       Properties(target), ExpressionFlagSource::ExplicitProperties);
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  while (!pending.empty()) {
    const Expression& expression = tree_.expression(pending.Pop());
    const auto& collate = std::get<CollateExpression>(expression.payload);
    BindExpected<BoundCollationId> collation = InternSyntaxCollation(collate.collation);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    ExpressionProperties properties = Properties(*operand);
    properties.has_subquery_flag = false;
    properties.has_function_flag = false;
    properties.collation = *collation;
    properties.explicit_collation = true;
    operand = AppendExpression(expression.span,
                               BoundCollateExpression{.operand = *operand, .collation = *collation},
                               properties, ExpressionFlagSource::ExplicitProperties);
    if (!operand.has_value()) {
      return std::unexpected(operand.error());
    }
  }
  return operand;
}

NativeExpressionComparison StatementBinder::NativeComparison() const noexcept {
  return NativeExpressionComparison{error_slot(),
                                    NativeExpressionComparisonView{
                                        .syntax = tree_,
                                        .expressions = impl_->expressions,
                                        .origins = impl_->expression_origins,
                                        .source_columns = impl_->source_columns,
                                        .aggregate_invocations = impl_->aggregate_invocations,
                                        .pending_aggregates = pending_aggregates_,
                                    }};
}

BindExpected<bool> StatementBinder::NativeExpressionsEquivalent(BoundExpressionId left_id,
                                                                BoundExpressionId right_id,
                                                                bool allow_root_collation) const {
  return NativeComparison().NativeExpressionsEquivalent(left_id, right_id, allow_root_collation);
}

BindExpected<void> StatementBinder::BindOrderBy(const SelectStatement& select) {
  active_aggregate_phase_ = AggregateOccurrencePhase::OrderBy;
  ActiveQuery().order_by.reserve(select.order_by.size());
  for (std::size_t term_index = 0; term_index < select.order_by.size(); ++term_index) {
    const OrderingTerm& term = select.order_by[term_index];
    BindExpected<std::optional<std::size_t>> alias = OrderByAlias(term.expression);
    if (!alias.has_value()) {
      return std::unexpected(alias.error());
    }
    std::optional<std::size_t> result_column = *alias;
    if (!result_column.has_value()) {
      BindExpected<std::optional<std::int64_t>> ordinal = OrderByOrdinal(term.expression);
      if (!ordinal.has_value()) {
        return std::unexpected(ordinal.error());
      }
      if (ordinal->has_value()) {
        if (**ordinal < 1 || std::cmp_greater(**ordinal, impl_->result_columns.size())) {
          return std::unexpected(
              BinderError(BindErrorCode::OrderByTermOutOfRange, term.span,
                          std::to_string(term_index + 1U) +
                              " ORDER BY term out of range - should be between 1 and " +
                              std::to_string(impl_->result_columns.size())));
        }
        result_column = static_cast<std::size_t>(**ordinal - 1);
      }
    }

    if (result_column.has_value() &&
        !Properties(impl_->result_columns[*result_column].expression).contains_window) {
      if (auto copied = BindDirectOrderingCopy(*result_column, term.span); !copied.has_value()) {
        return copied;
      }
    }
    BindExpected<BoundExpressionId> expression =
        result_column.has_value()
            ? BindOrderByResultReference(term.expression, *result_column)
            : BindExpression(
                  term.expression,
                  BindScope{
                      .source_columns = true,
                      .result_aliases = true,
                      .aggregates =
                          active_core_is_aggregate_ ||
                                  ActiveQuery().destination == BoundQueryDestination::Exists ||
                                  HasDiscardedOrderBindings()
                              ? AggregatePermission::Allowed
                          : source_scope_.table_sources.empty()
                              ? AggregatePermission::DiscardedLocalOrder
                              : AggregatePermission::OuterOnly,
                      .windows = WindowPermission::Allowed,
                      .requires_value = ActiveQuery().destination != BoundQueryDestination::Exists,
                  });
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    if (!result_column.has_value()) {
      for (std::size_t index = impl_->result_columns.size(); index > 0U; --index) {
        const BoundExpressionId result_expression = impl_->result_columns[index - 1U].expression;
        auto equivalent = NativeExpressionsEquivalent(*expression, result_expression);
        if (!equivalent.has_value()) {
          return std::unexpected(equivalent.error());
        }
        if (*equivalent) {
          result_column = index - 1U;
          break;
        }
      }
    }

    const BoundExpressionProperties& properties =
        impl_->expressions[expression->value()].properties;
    BindExpected<BoundCollationId> collation =
        properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                         : InternCollation("BINARY", term.span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    if (ActiveQuery().destination != BoundQueryDestination::Exists) {
      BindExpected<void> required = RequireCollation(*collation, term.span);
      if (!required.has_value()) {
        return std::unexpected(required.error());
      }
    }
    const SortOrder order =
        term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
    const BoundNullPlacement null_placement =
        term.null_order == NullOrder::First  ? BoundNullPlacement::First
        : term.null_order == NullOrder::Last ? BoundNullPlacement::Last
        : order == SortOrder::Descending     ? BoundNullPlacement::Last
                                             : BoundNullPlacement::First;
    ActiveQuery().order_by.emplace_back(BoundOrderingTerm{
        .expression = *expression,
        .collation = *collation,
        .order = order,
        .null_placement = null_placement,
        .result_column = result_column,
        .explicit_collation = OrderByHasExplicitCollation(term.expression),
    });
  }
  return {};
}

StatementBinder::BindingStepResult StatementBinder::ResumeAggregateBinding(
    BindingFrame& frame, const BoundExpressionId* child) {
  const Expression& expression = tree_.expression(frame.syntax);
  AggregateBindingWork* const work_ptr = aggregate_work_.Lookup(frame.aggregate_work_index);
  if (work_ptr == nullptr) {
    return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, expression.span,
                                            "aggregate continuation has no work owner"));
  }
  auto& work = *work_ptr;
  const auto& call = std::get<FunctionCallExpression>(expression.payload);
  if (frame.phase == BindingPhase::AggregateArguments) {
    if (child != nullptr) {
      frame.arguments.push_back(*child);
    }
    ++frame.next_argument;
    if (frame.next_argument < call.arguments.size()) {
      return DescendBinding(call.arguments[frame.next_argument], work.argument_scope);
    }
    return BeginAggregateModifiers(frame, call, expression.span, work);
  }
  if (frame.phase == BindingPhase::AggregateOrdering) {
    if (CanProduceBindingValue(frame)) {
      assert(child != nullptr);
      auto term = FinishAggregateOrderingTerm(call.order_by[frame.next_argument],
                                              work.modifier_scope, *child);
      if (!term.has_value()) {
        return std::unexpected(term.error());
      }
      work.order_by.push_back(*term);
    }
    ++frame.next_argument;
    return NextAggregateModifier(frame, call, expression.span, work);
  }
  if (frame.phase == BindingPhase::AggregateFilter) {
    if (child != nullptr) {
      work.filter = *child;
    }
    return FinishAggregateBinding(frame, call, expression.span, work);
  }
  return CompleteBinding(RejectExpression(BindErrorCode::InternalInvariant, expression.span,
                                          "aggregate continuation phase is invalid"));
}

StatementBinder::BindingStepResult StatementBinder::BeginAggregateBinding(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span, bool has_wildcard) {
  if (frame.scope.purpose == BindingPurpose::OrdinaryNames &&
      frame.scope.aggregates == AggregatePermission::Prohibited) {
    if (auto recorded = RecordOrdinaryNameDiagnostic(RejectAggregateMisuse(*frame.aggregate, span));
        !recorded.has_value()) {
      return std::unexpected(recorded.error());
    }
  }
  const auto [work_index, work] = aggregate_work_.Push();
  frame.aggregate_work_index = work_index;
  if (frame.scope.purpose == BindingPurpose::ComparisonNames &&
      frame.scope.aggregates != AggregatePermission::Prohibited) {
    comparison_names_->encountered_aggregate = true;
  }
  work.checkpoint = SaveBindingArena();
  work.capture_prefix = ActiveQuery().captures.size();
  work.discarded_local_order =
      !replaying_discarded_aggregate_ && cold_.has_value() &&
      std::ranges::any_of(cold_->discarded_order_bindings,
                          [](const DiscardedOrderBinding& binding) { return !binding.rolls_back; });
  work.argument_scope = frame.scope;
  work.argument_scope.requires_value =
      frame.scope.purpose == BindingPurpose::Executable &&
      (frame.scope.requires_value || active_aggregate_phase_ != AggregateOccurrencePhase::OrderBy);
  work.argument_scope.requires_scalar_width =
      !work.discarded_local_order &&
      frame.scope.aggregates != AggregatePermission::DiscardedLocalOrder;
  work.argument_scope.aggregates = AggregatePermission::Prohibited;
  frame.phase = BindingPhase::AggregateArguments;
  if (!has_wildcard && !call.arguments.empty()) {
    frame.arguments = impl_->TakeRecycledExprIds();
    frame.arguments.reserve(call.arguments.size());
    return DescendBinding(call.arguments.front(), work.argument_scope);
  }
  return BeginAggregateModifiers(frame, call, span, work);
}

StatementBinder::BindingStepResult StatementBinder::BeginAggregateModifiers(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span,
    AggregateBindingWork& work) {
  if (frame.scope.aggregates == AggregatePermission::Prohibited) {
    if (frame.scope.purpose == BindingPurpose::OrdinaryNames) {
      return BindingStep{SuppressedNameFailure{}};
    }
    return CompleteBinding(RejectAggregateMisuse(*frame.aggregate, span));
  }
  work.modifier_scope = work.argument_scope;
  if (work.discarded_local_order ||
      frame.scope.aggregates == AggregatePermission::DiscardedLocalOrder) {
    work.modifier_scope.requires_value = false;
  }
  if (!call.order_by.empty() && (frame.scope.purpose != BindingPurpose::Executable
                                     ? (!call.arguments.empty() && !HasWildcardArgument(call))
                                     : !frame.arguments.empty())) {
    work.order_by.reserve(call.order_by.size());
  }
  frame.next_argument = 0;
  return NextAggregateModifier(frame, call, span, work);
}

StatementBinder::BindingStepResult StatementBinder::NextAggregateModifier(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span,
    AggregateBindingWork& work) {
  const bool has_arguments = frame.scope.purpose != BindingPurpose::Executable
                                 ? !call.arguments.empty() && !HasWildcardArgument(call)
                                 : !frame.arguments.empty();
  if (has_arguments && frame.next_argument < call.order_by.size()) {
    frame.phase = BindingPhase::AggregateOrdering;
    return DescendBinding(call.order_by[frame.next_argument].expression, work.modifier_scope);
  }
  if (call.filter.has_value()) {
    frame.phase = BindingPhase::AggregateFilter;
    BindScope filter_scope = frame.scope;
    filter_scope.aggregates = AggregatePermission::Prohibited;
    filter_scope.requires_value = work.modifier_scope.requires_value;
    filter_scope.requires_scalar_width = work.modifier_scope.requires_scalar_width;
    return DescendBinding(*call.filter, filter_scope);
  }
  return FinishAggregateBinding(frame, call, span, work);
}

StatementBinder::BindingStepResult StatementBinder::FinishAggregateBinding(
    BindingFrame& frame, const FunctionCallExpression& call, SourceSpan span,
    AggregateBindingWork& work) {
  if (!CanProduceBindingValue(frame)) {
    return CompleteNameBindingWithoutValue();
  }
  return CompleteBinding(FinishAggregateCall(
      frame.syntax, *frame.aggregate, call, span, frame.scope, work.checkpoint, work.capture_prefix,
      std::move(frame.arguments), std::move(work.order_by), work.filter));
}

BindExpected<BoundOrderingTerm> StatementBinder::FinishAggregateOrderingTerm(
    const OrderingTerm& term, const BindScope& scope, BoundExpressionId expression) {
  const ExpressionProperties properties = Properties(expression);
  BindExpected<BoundCollationId> collation =
      properties.collation.has_value() ? BindExpected<BoundCollationId>{*properties.collation}
                                       : InternCollation("BINARY", term.span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  if (scope.requires_value) {
    BindExpected<void> required = RequireCollation(*collation, term.span);
    if (!required.has_value()) {
      return std::unexpected(required.error());
    }
  }
  const SortOrder order =
      term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending;
  const BoundNullPlacement null_placement =
      term.null_order == NullOrder::First  ? BoundNullPlacement::First
      : term.null_order == NullOrder::Last ? BoundNullPlacement::Last
      : order == SortOrder::Descending     ? BoundNullPlacement::Last
                                           : BoundNullPlacement::First;
  return BoundOrderingTerm{
      .expression = expression,
      .collation = *collation,
      .order = order,
      .null_placement = null_placement,
      .result_column = std::nullopt,
      .explicit_collation = OrderByHasExplicitCollation(term.expression),
  };
}

BindExpected<BoundExpressionId> StatementBinder::FinishAggregateCall(
    ExpressionId syntax, const AggregateFunction& function, const FunctionCallExpression& call,
    SourceSpan span, BindScope scope, const BindingArenaCheckpoint& aggregate_checkpoint,
    std::size_t capture_prefix, std::vector<BoundExpressionId> arguments,
    std::vector<BoundOrderingTerm> order_by, std::optional<BoundExpressionId> filter) {
  if (call.distinct && scope.purpose == BindingPurpose::Executable && !binding_only_) {
    if (auto shape = ValidateDistinctAggregateArgumentCount(arguments.size(), span);
        !shape.has_value()) {
      return std::unexpected(RecordFailure(std::move(shape.error())));
    }
  }
  compiler_detail::SmallBuffer<BoundSourceId, 8U> source_dependencies;
  compiler_detail::SmallVector<BoundQueryContextCapture, 4U> alias_dependencies;
  compiler_detail::SmallVector<BoundAggregateContextCapture, 4U> aggregate_dependencies;
  bool references_outer_trigger_row = false;
  bool valid_ownership = true;
  if (order_by.empty() && !filter.has_value() && arguments.empty()) {
    // COUNT(*) and 0-arg aggregates have no source, alias, aggregate, or trigger-row dependencies.
  } else if (order_by.empty() && !filter.has_value() && arguments.size() == 1U &&
             arguments[0].value() < impl_->expressions.size() &&
             std::holds_alternative<BoundColumnExpression>(
                 impl_->expressions[arguments[0].value()].payload)) {
    const BoundExpression& arg_expr = impl_->expressions[arguments[0].value()];
    const auto& col = std::get<BoundColumnExpression>(arg_expr.payload);
    if (col.column.value() >= impl_->source_columns.size()) {
      valid_ownership = false;
    } else {
      source_dependencies.push_back(impl_->source_columns[col.column.value()].source);
      references_outer_trigger_row = arg_expr.properties.outer_trigger_row_ref;
    }
  } else {
    auto dependency = [&](const BoundQueryCapture& capture) {
      if (const auto* source = std::get_if<BoundSourceCapture>(&capture); source != nullptr) {
        if (!std::ranges::contains(source_dependencies.span(), source->identity.source)) {
          source_dependencies.push_back(source->identity.source);
        }
      } else if (const auto* context = std::get_if<BoundQueryContextCapture>(&capture);
                 context != nullptr) {
        if (!std::ranges::contains(alias_dependencies, context->query,
                                   &BoundQueryContextCapture::query)) {
          alias_dependencies.push_back(*context);
        }
      } else {
        const auto aggregate = std::get<BoundAggregateContextCapture>(capture);
        if (!std::ranges::contains(aggregate_dependencies, aggregate.expression,
                                   &BoundAggregateContextCapture::expression)) {
          aggregate_dependencies.push_back(aggregate);
        }
      }
      return true;
    };
    const auto check_outer_trigger = [&](BoundExpressionId, const BoundExpression& expr) {
      const auto* sub = std::get_if<BoundSubqueryExpression>(&expr.payload);
      const auto* in_expr = std::get_if<BoundInExpression>(&expr.payload);
      const bool sub_has_outer = sub != nullptr && Query(sub->query).references_outer_trigger_row;
      const bool in_has_outer = in_expr != nullptr && in_expr->query.has_value() &&
                                Query(*in_expr->query).references_outer_trigger_row;
      if (expr.properties.outer_trigger_row_ref || sub_has_outer || in_has_outer) {
        references_outer_trigger_row = true;
      }
      return ExpressionWalkControl::Continue;
    };
    const auto inspect = [&](BoundExpressionId id) {
      return VisitQueryDependencies(impl_->expressions, impl_->source_columns, id, CaptureLookup(),
                                    BoundSourceDependency::Binding, dependency,
                                    check_outer_trigger);
    };
    valid_ownership = std::ranges::all_of(arguments, inspect);
    for (const BoundOrderingTerm& term : order_by) {
      valid_ownership = valid_ownership && inspect(term.expression);
    }
    if (filter.has_value()) {
      valid_ownership = valid_ownership && inspect(*filter);
    }
  }
  if (!valid_ownership) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "aggregate has invalid source dependencies"));
  }

  const NameScopeView definition_scope = CurrentNameScope(scope);
  NameScopeView owner_scope = definition_scope;
  bool source_anchored = !source_dependencies.empty();
  for (const BoundAggregateContextCapture& aggregate : aggregate_dependencies) {
    const auto* call_expression = std::get_if<BoundAggregateCallExpression>(
        &impl_->expressions[aggregate.expression.value()].payload);
    const BoundAggregateInvocation* invocation =
        call_expression == nullptr
            ? nullptr
            : AggregateInvocationForExpression(aggregate.expression, *call_expression);
    if (invocation == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "aggregate context has no invocation"));
    }
    source_anchored = source_anchored || invocation->source_anchored;
  }
  if (!source_anchored && references_outer_trigger_row) {
    return RejectAggregateMisuse(function, span);
  }
  if (source_anchored) {
    if (definition_scope.outer == nullptr && aggregate_dependencies.empty() &&
        source_dependencies.size() == 1U &&
        std::ranges::contains(definition_scope.sources, source_dependencies[0], &SourceState::id))
        [[likely]] {
      // owner_scope is already definition_scope.
    } else {
      const NameScopeView* selected = nullptr;
      for (const NameScopeView* candidate = &definition_scope; candidate != nullptr;
           candidate = candidate->outer) {
        const bool owns_source =
            std::ranges::any_of(source_dependencies, [&](BoundSourceId source) {
              return std::ranges::contains(candidate->sources, source, &SourceState::id);
            });
        const bool owns_aggregate = std::ranges::any_of(
            aggregate_dependencies, [&](const BoundAggregateContextCapture& aggregate) {
              const auto* call_expression = std::get_if<BoundAggregateCallExpression>(
                  &impl_->expressions[aggregate.expression.value()].payload);
              const BoundAggregateInvocation* invocation =
                  call_expression == nullptr
                      ? nullptr
                      : AggregateInvocationForExpression(aggregate.expression, *call_expression);
              return aggregate.query == candidate->query && invocation != nullptr &&
                     invocation->source_anchored;
            });
        if (owns_source || owns_aggregate) {
          selected = candidate;
          break;
        }
      }
      if (selected == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                           "aggregate owner scope is unavailable"));
      }
      owner_scope = *selected;
    }
  }
  for (const BoundAggregateContextCapture& aggregate : aggregate_dependencies) {
    if (aggregate.query == owner_scope.query ||
        IsQueryAncestor(owner_scope.query, aggregate.query)) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "misuse of aggregate function " + std::string{function.name()} + "()"));
    }
    if (!IsQueryAncestor(aggregate.query, owner_scope.query)) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, span, "aggregate context is not lexical"));
    }
  }
  if (scope.aggregates == AggregatePermission::OuterOnly && owner_scope.query == active_query_) {
    return std::unexpected(
        BinderError(BindErrorCode::AggregateMisuse, span,
                    "misuse of aggregate function " + std::string{function.name()} + "()"));
  }
  const std::span<const DiscardedOrderBinding> discarded_bindings =
      cold_.has_value() ? std::span<const DiscardedOrderBinding>{cold_->discarded_order_bindings}
                        : std::span<const DiscardedOrderBinding>{};
  const auto rollback_binding =
      std::ranges::find(discarded_bindings, true, &DiscardedOrderBinding::rolls_back);
  if (!replaying_discarded_aggregate_ && !discarded_bindings.empty() &&
      rollback_binding == discarded_bindings.end() && !discarded_bindings.front().rolls_back) {
    const BoundQueryId discarded_query = discarded_bindings.front().query;
    bool retain = false;
    if (IsQueryAncestor(discarded_query, owner_scope.query)) {
      retain = false;
    } else if (IsQueryAncestor(owner_scope.query, discarded_query)) {
      if (owner_scope.aggregate_permission == AggregatePermission::Grouping) {
        return std::unexpected(
            BinderError(BindErrorCode::AggregateMisuse, span,
                        "aggregate functions are not allowed in the GROUP BY clause"));
      }
      retain = owner_scope.aggregate_permission == AggregatePermission::Allowed &&
               (owner_scope.aggregate_phase != AggregateOccurrencePhase::OrderBy ||
                owner_scope.aggregate_was_established);
    } else {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "discarded aggregate owner is not lexical"));
    }
    RestoreBindingArena(aggregate_checkpoint);
    if (!retain) {
      if (owner_scope.query == active_query_) {
        discarded_order_saw_aggregate_ = true;
      }
      return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                              ExpressionFlagSource::Syntax);
    }
    BindScope replay_scope = scope;
    replay_scope.aggregates = AggregatePermission::Allowed;
    replay_scope.requires_value = true;
    replay_scope.requires_scalar_width = true;
    const RestoreMode restore_replay{
        .mode = replaying_discarded_aggregate_,
        .previous = std::exchange(replaying_discarded_aggregate_, true),
    };
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    return BindExpressionTemplateCopy(syntax, definition_scope, replay_scope, span, false);
  }
  if (scope.aggregates == AggregatePermission::DiscardedLocalOrder &&
      owner_scope.query != active_query_) {
    if (owner_scope.aggregate_permission == AggregatePermission::Grouping) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "aggregate functions are not allowed in the GROUP BY clause"));
    }
    const bool retain = owner_scope.aggregate_permission == AggregatePermission::Allowed &&
                        (owner_scope.aggregate_phase != AggregateOccurrencePhase::OrderBy ||
                         owner_scope.aggregate_was_established);
    RestoreBindingArena(aggregate_checkpoint);
    if (!retain) {
      return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                              ExpressionFlagSource::Syntax);
    }
    BindScope replay_scope = scope;
    replay_scope.aggregates = AggregatePermission::Allowed;
    replay_scope.requires_value = true;
    replay_scope.requires_scalar_width = true;
    const RestoreMode restore_type_info{
        .mode = record_values_type_info_,
        .previous = std::exchange(record_values_type_info_, false),
    };
    return BindExpressionTemplateCopy(syntax, definition_scope, replay_scope, span, false);
  }
  const bool deferred_outer = rollback_binding != discarded_bindings.end() &&
                              owner_scope.query != rollback_binding->query &&
                              IsQueryAncestor(owner_scope.query, rollback_binding->query);
  bool retain_deferred = false;
  if (deferred_outer) {
    const bool vanished_alias =
        std::ranges::any_of(alias_dependencies, [&](const BoundQueryContextCapture& context) {
          return context.query != rollback_binding->query &&
                 IsQueryAncestor(rollback_binding->query, context.query);
        });
    if (vanished_alias) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                         "discarded outer aggregate aliases are not supported"));
    }
    if (!aggregate_dependencies.empty()) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                         "discarded nested outer aggregates are not supported"));
    }
    if (owner_scope.aggregate_permission == AggregatePermission::Grouping) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "aggregate functions are not allowed in the GROUP BY clause"));
    }
    retain_deferred = owner_scope.aggregate_permission == AggregatePermission::Allowed &&
                      (owner_scope.aggregate_phase != AggregateOccurrencePhase::OrderBy ||
                       owner_scope.aggregate_was_established);
  }
  bool argument_reuses_single_order_key = false;
  if (arguments.size() == 1U && order_by.size() == 1U) {
    auto equivalent = NativeExpressionsEquivalent(arguments.front(), order_by.front().expression);
    if (!equivalent.has_value()) {
      return std::unexpected(equivalent.error());
    }
    argument_reuses_single_order_key = *equivalent;
  }

  BindExpected<BoundAggregateFunctionId> bound_function = InternAggregateFunction(function, span);
  if (!bound_function.has_value()) {
    return std::unexpected(bound_function.error());
  }
  const bool requires_argument_collation =
      (function.uses_collation() || call.distinct) && !arguments.empty();
  BindExpected<BoundCollationId> collation = requires_argument_collation
                                                 ? SelectFunctionCollation(arguments, span)
                                                 : InternCollation("BINARY", span);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  if (requires_argument_collation) {
    BindExpected<void> required = RequireCollation(*collation, span);
    if (!required.has_value()) {
      return std::unexpected(required.error());
    }
  }
  if (scope.aggregates == AggregatePermission::DiscardedLocalOrder &&
      owner_scope.query == active_query_) {
    discarded_order_saw_aggregate_ = true;
    RestoreBindingArena(aggregate_checkpoint);
    return AppendExpression(span, BoundLiteralExpression{.value = SqlValue{}}, {},
                            ExpressionFlagSource::Syntax);
  }
  if (pending_aggregates_.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "pending aggregate invocation ID overflow"));
  }
  ExpressionProperties properties = PropagatedExplicitProperties(arguments);
  properties.affinity = TypeAffinity::None;
  properties.contains_aggregate = owner_scope.query == active_query_;
  properties.references_aggregate = true;
  const BoundAggregateInvocationId pending_id{
      static_cast<std::uint32_t>(pending_aggregates_.size())};
  BindExpected<BoundExpressionId> expression =
      AppendExpression(span,
                       BoundAggregateCallExpression{
                           .invocation = pending_id,
                           .owner = owner_scope.query,
                       },
                       properties, ExpressionFlagSource::Syntax);
  if (!expression.has_value()) {
    return std::unexpected(expression.error());
  }
  if (pending_aggregates_.capacity() == 0U) {
    if (impl_->recycled_pending_aggregates.capacity() != 0U) {
      pending_aggregates_ = std::move(impl_->recycled_pending_aggregates);
      pending_aggregates_.clear();
    } else {
      pending_aggregates_.reserve(4U);
    }
  }
  pending_aggregates_.push_back(PendingAggregateInvocation{
      .syntax = syntax,
      .expression = *expression,
      .invocation =
          BoundAggregateInvocation{
              .span = span,
              .function = *bound_function,
              .collation = *collation,
              .owner = owner_scope.query,
              .arguments = std::move(arguments),
              .distinct = call.distinct,
              .order_by = std::move(order_by),
              .filter = filter,
              .argument_reuses_single_order_key = argument_reuses_single_order_key,
              .source_anchored = source_anchored,
          },
      .owner_query = owner_scope.query,
      .owner_core = owner_scope.aggregate_core,
      .site_query = active_query_,
      .phase = owner_scope.aggregate_phase,
  });
  if (owner_scope.query != active_query_) {
    ActiveQuery().captures.resize(capture_prefix);
    if (!deferred_outer) {
      auto& captures = ActiveQuery().captures;
      if (auto merged = MergeAggregateContextCapture(captures,
                                                     BoundAggregateContextCapture{
                                                         .query = owner_scope.query,
                                                         .expression = *expression,
                                                     });
          !merged.has_value()) {
        return std::unexpected(merged.error());
      }
    }
  }
  if (retain_deferred) {
    // Template name chains can bypass the checkpoint's semantic consumer.
    const NameScopeView* replay_definition = &definition_scope;
    while (replay_definition->query.value() > rollback_binding->query_prefix) {
      replay_definition = VisibleOuterNames(*replay_definition);
      if (replay_definition == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                           "discarded aggregate has no surviving name scope"));
      }
    }
    BindScope replay_scope = scope;
    replay_scope.source_columns = replay_definition->scope.source_columns;
    replay_scope.result_aliases = replay_definition->scope.result_aliases;
    replay_scope.outer_names = replay_definition->scope.outer_names;
    replay_scope.aggregates = AggregatePermission::Allowed;
    replay_scope.requires_value = true;
    replay_scope.requires_scalar_width = true;
    EnsureCold().deferred_aggregate_replays.push_back(DeferredAggregateReplay{
        .syntax = syntax,
        .definition_scope = *replay_definition,
        .scope = replay_scope,
        .owner_query = owner_scope.query,
        .owner_core = owner_scope.aggregate_core,
        .owner_phase = owner_scope.aggregate_phase,
        .owner_permission = owner_scope.aggregate_permission,
        .owner_was_established = owner_scope.aggregate_was_established,
        .consumer_query = rollback_binding->query,
    });
  }
  return *expression;
}

}  // namespace modern_sqlite::binder_detail
