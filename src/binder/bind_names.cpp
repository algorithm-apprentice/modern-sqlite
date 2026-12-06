#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<BoundExpressionId> StatementBinder::BindIdentifier(
    const IdentifierExpression& identifier, BindScope scope) {
  BindExpected<DecodedNameParts> parts = NameParts(identifier.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->size() == 1U) {
    BindExpected<std::optional<BoundExpressionId>> resolved =
        ResolveSingleName(parts->front(), identifier.name.span, scope);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    const std::string_view token = SpanText(identifier.name.parts.front());
    if (!IsQuotedToken(token) &&
        (NamesEqual(parts->front(), "true") || NamesEqual(parts->front(), "false"))) {
      return AppendExpression(
          identifier.name.span,
          BoundLiteralExpression{
              .value = SqlValue::Integer(NamesEqual(parts->front(), "true") ? 1 : 0),
              .boolean_keyword = true,
          },
          ExpressionProperties{
              .affinity = TypeAffinity::kNone,
              .collation = std::nullopt,
              .explicit_collation = false,
              .truth_hint = NamesEqual(parts->front(), "true") ? BoundTruthHint::kAlwaysTrue
                                                               : BoundTruthHint::kAlwaysFalse,
          },
          ExpressionFlagSource::Syntax);
    }
    if (!token.empty() && token.front() == '"') {
      if (!options_.enable_double_quoted_strings) {
        return NoSuchColumn(identifier.name.span);
      }
      if (!active_value_required_) {
        return AppendLiteralToken(
            LiteralExpression{.kind = LiteralKind::kString, .token = identifier.name.parts.front()},
            identifier.name.span, {});
      }
      return AppendExpression(
          identifier.name.span,
          BoundLiteralExpression{.value = SqlValue::Text(std::string{parts->front()})}, {},
          ExpressionFlagSource::Syntax);
    }
    return NoSuchColumn(identifier.name.span);
  }
  if (parts->size() < 2U || parts->size() > 3U) {
    return NoSuchColumn(identifier.name.span);
  }
  if (scope.source_columns) {
    const SourceQualification qualification{
        .schema =
            parts->size() == 3U ? std::optional<std::string_view>{parts->front()} : std::nullopt,
        .name = (*parts)[parts->size() - 2U],
    };
    const NameScopeView current = CurrentNameScope(scope);
    auto resolved = ResolveNameInScope(parts->back(), identifier.name.span, qualification, current,
                                       scope.aggregates);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    auto outer = ResolveOuterSourceName(parts->back(), identifier.name.span, qualification,
                                        VisibleOuterNames(current), scope.aggregates);
    if (!outer.has_value()) {
      return std::unexpected(std::move(outer.error()));
    }
    if (outer->has_value()) {
      return **outer;
    }
  }
  if (parts->size() == 2U && trigger_context_ != nullptr) {
    auto trigger_col = ResolveTriggerColumn(*parts, identifier.name.span);
    if (!trigger_col.has_value()) {
      return std::unexpected(std::move(trigger_col.error()));
    }
    if (trigger_col->has_value()) {
      return **trigger_col;
    }
  }
  return NoSuchColumn(identifier.name.span);
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveTriggerColumn(
    const DecodedNameParts& qualified_parts, SourceSpan span) {
  if (trigger_context_ == nullptr ||
      (qualified_parts.size() != 1U && qualified_parts.size() != 2U)) {
    return std::optional<BoundExpressionId>{};
  }
  const TriggerRowValues* row = nullptr;
  std::string_view column;
  if (qualified_parts.size() == 1U) {
    if (trigger_context_->returning_row == nullptr) {
      return std::optional<BoundExpressionId>{};
    }
    row = trigger_context_->returning_row;
    column = qualified_parts[0];
  } else {
    const std::string_view qualifier = qualified_parts[0];
    column = qualified_parts[1];
    if (NamesEqual(qualifier, "NEW")) {
      row = trigger_context_->new_row;
    } else if (NamesEqual(qualifier, "OLD")) {
      row = trigger_context_->old_row;
    } else if (NamesEqual(qualifier, "EXCLUDED")) {
      row = trigger_context_->excluded_row;
    }
    if (row == nullptr && trigger_context_->returning_row != nullptr &&
        !trigger_context_->returning_table_name.empty() &&
        NamesEqual(qualifier, trigger_context_->returning_table_name)) {
      row = trigger_context_->returning_row;
    }
    if (row == nullptr) {
      return std::optional<BoundExpressionId>{};
    }
  }
  for (std::size_t index = 0; index < row->column_names.size(); ++index) {
    if (NamesEqual(row->column_names[index], column)) {
      const bool is_rowid_alias = row->rowid_alias.has_value() && *row->rowid_alias == index;
      const std::string_view collation_name =
          is_rowid_alias ? std::string_view{"BINARY"}
                         : (index < row->column_collations.size()
                                ? std::string_view{row->column_collations[index]}
                                : std::string_view{"BINARY"});
      auto collation = InternOptionalCollation(collation_name, span);
      if (!collation.has_value()) {
        return std::unexpected(std::move(collation.error()));
      }
      const TypeAffinity affinity = index < row->column_affinities.size()
                                        ? row->column_affinities[index]
                                        : TypeAffinity::kNone;
      const SqlValue value = index < row->values.size() ? row->values[index].Clone() : SqlValue{};
      auto expr = AppendExpression(span, BoundLiteralExpression{.value = value.Clone()},
                                   ExpressionProperties{
                                       .affinity = affinity,
                                       .collation = *collation,
                                       .explicit_collation = false,
                                   },
                                   ExpressionFlagSource::Syntax);
      if (!expr.has_value()) {
        return std::unexpected(std::move(expr.error()));
      }
      return std::optional{*expr};
    }
  }
  if (row->has_rowid && IsRowIdName(column)) {
    auto expr =
        AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(row->rowid)},
                         ExpressionProperties{
                             .affinity = TypeAffinity::kInteger,
                             .collation = std::nullopt,
                             .explicit_collation = false,
                         },
                         ExpressionFlagSource::Syntax);
    if (!expr.has_value()) {
      return std::unexpected(std::move(expr.error()));
    }
    return std::optional{*expr};
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<BoundExpressionId> StatementBinder::BindExpressionTemplateCopy(
    ExpressionId syntax, const NameScopeView& definition_scope, BindScope copy_scope,
    SourceSpan span, bool hide_result_aliases) {
  if (copy_scope.purpose == BindingPurpose::OrdinaryNames) {
    copy_scope.purpose = BindingPurpose::Executable;
  }
  const std::size_t binding_width = tree_.select_queries().size();
  const std::size_t previous_size = query_bindings_.size();
  if (binding_width > query_bindings_.max_size() - previous_size) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "query binding cache size overflow"));
  }
  const std::size_t previous_base = query_binding_base_;
  query_bindings_.resize(previous_size + binding_width);
  query_binding_base_ = previous_size;

  NameScopeView names = definition_scope;
  names.scope = copy_scope;
  names.scope.result_aliases = copy_scope.result_aliases && !hide_result_aliases;
  struct RestoreTemplateScope {
    StatementBinder& binder;
    const NameScopeView* previous_names;
    bool previous_template;
    std::optional<BoundQueryId> previous_owner;
    std::size_t previous_base;
    std::size_t previous_size;
    ~RestoreTemplateScope() {
      binder.expression_owner_ = previous_owner;
      binder.binding_validated_template_ = previous_template;
      binder.definition_name_scope_ = previous_names;
      binder.query_binding_base_ = previous_base;
      assert(binder.query_bindings_.size() >= previous_size);
      while (binder.query_bindings_.size() > previous_size) {
        binder.query_bindings_.pop_back();
      }
    }
  };
  const RestoreTemplateScope restore{
      .binder = *this,
      .previous_names = std::exchange(definition_name_scope_, &names),
      .previous_template = std::exchange(binding_validated_template_, true),
      .previous_owner = std::exchange(expression_owner_, active_query_),
      .previous_base = previous_base,
      .previous_size = previous_size,
  };
  if (copy_scope.purpose == BindingPurpose::ComparisonNames) {
    return RequireBindingValue(BindExpression<BindingPurpose::ComparisonNames>(syntax, copy_scope),
                               span);
  }
  return BindExpression(syntax, copy_scope);
}

BindExpected<BoundExpressionId> StatementBinder::BindResultDefinitionCopy(
    const ResultDefinition& definition, const NameScopeView& definition_scope, BindScope copy_scope,
    SourceSpan span) {
  if (!definition.syntax.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "result definition copy has no syntax"));
  }
  return BindExpressionTemplateCopy(*definition.syntax, definition_scope, copy_scope, span, true);
}

BindExpected<void> StatementBinder::ValidateExpressionSyntax(ExpressionId syntax,
                                                             const NameScopeView& definition_scope,
                                                             BindScope validation_scope,
                                                             SourceSpan span) {
  const RestoreOrdinaryNames restore_ordinary_names{
      .current = ordinary_names_,
      .previous = std::exchange(ordinary_names_, nullptr),
  };
  const RestoreMode restore_validation{
      .mode = validating_expression_values_,
      .previous = std::exchange(validating_expression_values_, true),
  };
  const RestoreMode restore_type_info{
      .mode = record_values_type_info_,
      .previous = std::exchange(record_values_type_info_, false),
  };
  const BindingArenaCheckpoint checkpoint = SaveBindingArena();
  auto bound = BindExpressionTemplateCopy(syntax, definition_scope, validation_scope, span, true);
  RestoreBindingArena(checkpoint);
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  return {};
}

BindScope StatementBinder::ResultValueScope(const NameScopeView& definition_scope) noexcept {
  return BindScope{
      .source_columns = definition_scope.scope.source_columns,
      .result_aliases = false,
      .aggregates = AggregatePermission::kAllowed,
      .windows = WindowPermission::kAllowed,
      .requires_value = true,
  };
}

BindExpected<void> StatementBinder::ValidateResultDefinition(std::size_t definition_index,
                                                             const NameScopeView& definition_scope,
                                                             SourceSpan span) {
  if (definition_index >= definition_scope.result_definitions.size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "result definition validation index is invalid"));
  }
  const ResultDefinition& definition = definition_scope.result_definitions[definition_index];
  if (definition.value_checked || !definition.syntax.has_value()) {
    return {};
  }
  const ExpressionId primary_syntax = definition.syntax.value();
  const std::size_t additional_count = definition.additional_syntax.size();
  if (auto validated = ValidateExpressionSyntax(primary_syntax, definition_scope,
                                                ResultValueScope(definition_scope), span);
      !validated.has_value()) {
    return validated;
  }
  for (std::size_t index = 0; index < additional_count; ++index) {
    const ExpressionId syntax =
        definition_scope.result_definitions[definition_index].additional_syntax[index];
    if (auto validated = ValidateExpressionSyntax(syntax, definition_scope,
                                                  ResultValueScope(definition_scope), span);
        !validated.has_value()) {
      return validated;
    }
  }
  definition_scope.result_definitions[definition_index].value_checked = true;
  return {};
}

BindExpected<void> StatementBinder::ValidateResultDefinitionsInSyntaxOrder(
    const NameScopeView& definition_scope) {
  std::size_t additional_count = 0;
  for (const ResultDefinition& definition : definition_scope.result_definitions) {
    additional_count = std::max(additional_count, definition.additional_syntax.size());
    if (definition.value_checked || !definition.syntax.has_value()) {
      continue;
    }
    const ExpressionId syntax = *definition.syntax;
    if (auto validated =
            ValidateExpressionSyntax(syntax, definition_scope, ResultValueScope(definition_scope),
                                     tree_.expression(syntax).span);
        !validated.has_value()) {
      return validated;
    }
  }
  for (std::size_t row = 0; row < additional_count; ++row) {
    for (const ResultDefinition& definition : definition_scope.result_definitions) {
      if (definition.value_checked || row >= definition.additional_syntax.size()) {
        continue;
      }
      const ExpressionId syntax = definition.additional_syntax[row];
      if (auto validated =
              ValidateExpressionSyntax(syntax, definition_scope, ResultValueScope(definition_scope),
                                       tree_.expression(syntax).span);
          !validated.has_value()) {
        return validated;
      }
    }
  }
  for (ResultDefinition& definition : definition_scope.result_definitions) {
    if (definition.syntax.has_value()) {
      definition.value_checked = true;
    }
  }
  return {};
}

BindExpected<BoundExpressionId> StatementBinder::BindAliasReference(
    std::size_t result_index, const NameScopeView& definition_scope, SourceSpan span,
    AliasAggregatePermissions permissions, std::optional<BoundQueryId> context) {
  if (result_index >= definition_scope.result_columns.size() ||
      result_index >= definition_scope.result_definitions.size()) {
    return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                       "result alias definition is unavailable"));
  }
  const BoundExpressionId target = definition_scope.result_columns[result_index].expression;
  const ResultDefinition& definition = definition_scope.result_definitions[result_index];
  const ExpressionProperties properties = Properties(target);
  if (properties.contains_window &&
      (context.has_value() || definition_scope.scope.windows != WindowPermission::kAllowed)) {
    return std::unexpected(BinderError(
        BindErrorCode::kAggregateMisuse, span,
        "misuse of aliased window function " + definition_scope.result_columns[result_index].name));
  }
  if (properties.references_aggregate) {
    bool definition_owns_aggregate = false;
    auto dependency = [&](const BoundQueryCapture& capture) {
      const auto* aggregate = std::get_if<BoundAggregateContextCapture>(&capture);
      definition_owns_aggregate =
          definition_owns_aggregate ||
          (aggregate != nullptr && aggregate->query == definition_scope.query);
      return true;
    };
    if (!VisitQueryDependencies(impl_->expressions, impl_->source_columns, target, CaptureLookup(),
                                BoundSourceDependency::kBinding, dependency)) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "aggregate alias has invalid dependencies"));
    }
    if (definition_owns_aggregate &&
        (permissions.definition == AggregatePermission::kProhibited ||
         (context.has_value() && permissions.definition == AggregatePermission::kGrouping))) {
      return std::unexpected(BinderError(BindErrorCode::kAggregateMisuse, span,
                                         "misuse of aggregate function through result alias"));
    }
    if (context.has_value() && permissions.consumer == AggregatePermission::kGrouping) {
      return std::unexpected(
          BinderError(BindErrorCode::kAggregateMisuse, span,
                      "aggregate functions are not allowed in the GROUP BY clause"));
    }
  }
  if (context.has_value()) {
    const auto* subquery =
        std::get_if<BoundSubqueryExpression>(&impl_->expressions[target.value()].payload);
    if (subquery != nullptr) {
      const BoundQuery& query = Query(subquery->query);
      if (query.destination == BoundQueryDestination::kScalar &&
          query.output_columns.size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::kColumnCountMismatch, span, "row value misused"));
      }
    }
  }
  if (definition.has_subqueries &&
      definition_scope.scope.purpose == BindingPurpose::ComparisonNames) {
    assert(comparison_names_ != nullptr);
    comparison_names_->encountered_query = true;
  } else if (definition.has_subqueries) {
    if (!definition.syntax.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, span,
                                         "query-containing result definition has no syntax"));
    }
    const BindScope copy_scope{
        .source_columns = definition_scope.scope.source_columns,
        .result_aliases = false,
        .aggregates = permissions.definition,
        .windows = definition_scope.scope.windows,
        .requires_value = active_value_required_,
    };
    auto copied = BindResultDefinitionCopy(definition, definition_scope, copy_scope, span);
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    auto expression =
        AppendExpression(span,
                         BoundAliasReferenceExpression{
                             .target = *copied,
                             .context = definition_scope.query,
                         },
                         Properties(*copied), ExpressionFlagSource::ExplicitProperties);
    if (!expression.has_value()) {
      return std::unexpected(std::move(expression.error()));
    }
    if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
      return std::unexpected(std::move(captured.error()));
    }
    return *expression;
  }
  if (active_value_required_ && !definition.value_checked) {
    if (auto validated = ValidateResultDefinition(result_index, definition_scope, span);
        !validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
  }
  ExpressionProperties alias_properties = properties;
  if (context.has_value() && alias_properties.references_aggregate) {
    alias_properties.contains_aggregate = false;
  }
  auto expression = AppendExpression(span,
                                     BoundAliasReferenceExpression{
                                         .target = target,
                                         .context = definition_scope.query,
                                     },
                                     alias_properties, ExpressionFlagSource::ExplicitProperties);
  if (!expression.has_value()) {
    return std::unexpected(std::move(expression.error()));
  }
  if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
    return std::unexpected(std::move(captured.error()));
  }
  return *expression;
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveSingleName(
    std::string_view name, SourceSpan span, BindScope scope) {
  const NameScopeView current = CurrentNameScope(scope);
  auto resolved = ResolveNameInScope(name, span, std::nullopt, current, scope.aggregates);
  if (!resolved.has_value() || resolved->has_value()) {
    return resolved;
  }
  if (scope.source_columns) {
    auto outer = ResolveOuterSourceName(name, span, std::nullopt, VisibleOuterNames(current),
                                        scope.aggregates);
    if (!outer.has_value() || outer->has_value()) {
      return outer;
    }
    if (trigger_context_ != nullptr && trigger_context_->returning_row != nullptr) {
      DecodedNameParts single;
      single.parts[0].borrowed = name;
      single.count = 1U;
      return ResolveTriggerColumn(single, span);
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveNameInScope(
    std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
    const NameScopeView& scope, AggregatePermission consumer_aggregates) {
  const std::optional<BoundQueryId> context =
      scope.query == active_query_ ? std::nullopt : std::optional{scope.query};
  if (scope.scope.source_columns) {
    auto resolved =
        ResolveSourceName(name, span, qualification, scope.sources, scope.table_sources);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (resolved->has_value()) {
      if (context.has_value()) {
        if (auto captured = RecordQueryCaptures(**resolved); !captured.has_value()) {
          return std::unexpected(std::move(captured.error()));
        }
      }
      return resolved;
    }
  }
  if (!qualification.has_value() && scope.scope.result_aliases) {
    const auto column = FindResultName(name, scope.result_columns, scope.result_definitions);
    if (column.has_value()) {
      auto expression = BindAliasReference(*column, scope, span,
                                           AliasAggregatePermissions{
                                               .definition = scope.scope.aggregates,
                                               .consumer = consumer_aggregates,
                                           },
                                           context);
      if (!expression.has_value()) {
        return std::unexpected(std::move(expression.error()));
      }
      return std::optional<BoundExpressionId>{*expression};
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveOuterSourceName(
    std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
    const NameScopeView* outer, AggregatePermission consumer_aggregates) {
  for (const NameScopeView* scope = outer; scope != nullptr; scope = VisibleOuterNames(*scope)) {
    if (!scope->scope.source_columns) {
      break;
    }
    auto resolved = ResolveNameInScope(name, span, qualification, *scope, consumer_aggregates);
    if (!resolved.has_value() || resolved->has_value()) {
      return resolved;
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<void> StatementBinder::ValidateRequiredResultDefinitions() {
  if (binding_only_ || !BoundQueryRequiresResultValues(ActiveQuery(), impl_->expressions)) {
    return {};
  }
  const std::size_t core_begin = ActiveQuery().core_begin;
  const std::size_t core_count = ActiveQuery().core_count;
  for (std::size_t index = 0; index < core_count; ++index) {
    const std::size_t global_index = core_begin + index;
    const NameScopeView names = QueryCoreNameScope(global_index,
                                                   BindScope{
                                                       .source_columns = true,
                                                       .result_aliases = false,
                                                       .aggregates = AggregatePermission::kAllowed,
                                                       .windows = WindowPermission::kAllowed,
                                                       .requires_value = true,
                                                   },
                                                   AggregateOccurrencePhase::kResult);
    if (auto validated = ValidateResultDefinitionsInSyntaxOrder(names); !validated.has_value()) {
      return validated;
    }
  }
  return {};
}

bool StatementBinder::QualifiedSourceMatches(
    const SourceState& source, const SourceQualification& qualification) const noexcept {
  if (qualification.subquery_only) {
    const std::string_view effective =
        source.alias.has_value() ? std::string_view{*source.alias} : std::string_view{source.name};
    return source.subquery && !effective.empty() && NamesEqual(qualification.name, effective);
  }
  if (source.subquery) {
    const std::string_view effective =
        source.alias.has_value() ? std::string_view{*source.alias} : std::string_view{source.name};
    return !qualification.schema.has_value() && !effective.empty() &&
           NamesEqual(qualification.name, effective);
  }
  const std::string_view schema =
      source.table.has_value()
          ? std::string_view{catalog_->table(*source.table).schema_name}
          : (source.schema_table || source.virtual_table ? catalog_->schema_name()
                                                         : std::string_view{"*"});
  if (qualification.schema.has_value() && !NamesEqual(*qualification.schema, schema)) {
    return false;
  }
  const std::string_view qualifier = qualification.name;
  if (source.alias.has_value()) {
    return NamesEqual(qualifier, *source.alias);
  }
  if (source.schema_table) {
    return IsSchemaTableName(qualifier);
  }
  return NamesEqual(qualifier, source.name);
}

std::optional<BoundSourceColumnId> StatementBinder::FindSourceColumn(
    const SourceState& source, std::string_view name,
    std::span<const BoundSourceColumn> columns) const noexcept {
  if (source.table.has_value()) {
    const std::optional<ColumnId> column = catalog_->FindColumn(*source.table, name);
    if (!column.has_value() ||
        column->value > std::numeric_limits<std::size_t>::max() - source.source_column_begin) {
      return std::nullopt;
    }
    const std::size_t index = source.source_column_begin + column->value;
    if (index > std::numeric_limits<std::uint32_t>::max()) {
      return std::nullopt;
    }
    return BoundSourceColumnId{static_cast<std::uint32_t>(index)};
  }
  const auto column = FindNamedSourceColumn(
      name, columns.subspan(source.source_column_begin, source.source_column_count));
  return column.has_value() ? std::optional{BoundSourceColumnId{
                                  static_cast<std::uint32_t>(source.source_column_begin + *column)}}
                            : std::nullopt;
}

bool StatementBinder::RowIdAvailable(const SourceState& source) const noexcept {
  return source.schema_table || (source.virtual_table && !source.virtual_without_rowid) ||
         (source.table.has_value() && !catalog_->table(*source.table).without_rowid);
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveSourceName(
    std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
    std::span<const SourceState> sources, std::span<const BoundTableSource> table_sources) {
  std::optional<BoundSourceColumnId> matched_column;
  std::optional<BoundExpressionId> matched_value;
  const auto matches = [&](const SourceState& source) {
    return !qualification.has_value() || QualifiedSourceMatches(source, *qualification);
  };
  const auto ambiguous = [&]() {
    std::string resolved_name;
    if (qualification.has_value()) {
      if (qualification->schema.has_value()) {
        resolved_name.append(*qualification->schema).push_back('.');
      }
      resolved_name.append(qualification->name).push_back('.');
    }
    resolved_name.append(name);
    return SchemaLookupError(BindErrorCode::kAmbiguousColumn, span,
                             "ambiguous column name: " + resolved_name);
  };
  const auto record_matched = [&](const SourceState& source,
                                  BoundSourceColumnId column) -> BindExpected<void> {
    if (!qualification.has_value() &&
        impl_->source_columns[column.value()].merged_into.has_value()) {
      return {};
    }
    if (matched_column.has_value()) {
      if (JoinedColumnRepresentative(*matched_column) != JoinedColumnRepresentative(column)) {
        return std::unexpected(ambiguous());
      }
      const auto owner = std::ranges::find(table_sources, source.id, &BoundTableSource::id);
      if (owner != table_sources.end()) {
        if (owner->join == SourceJoinKind::kRight) {
          matched_column = column;
          matched_value.reset();
        } else if (owner->join == SourceJoinKind::kFull) {
          auto left =
              matched_value.has_value()
                  ? BindExpected<BoundExpressionId>{*matched_value}
                  : BindColumn(*matched_column, span, ExpressionFlagSource::ExplicitProperties);
          if (!left.has_value()) {
            return std::unexpected(std::move(left.error()));
          }
          auto right = BindColumn(column, span, ExpressionFlagSource::ExplicitProperties);
          if (!right.has_value()) {
            return std::unexpected(std::move(right.error()));
          }
          auto merged = AppendJoinedCoalesce(*left, *right, span, ExpressionFlagSource::Syntax);
          if (!merged.has_value()) {
            return std::unexpected(std::move(merged.error()));
          }
          matched_value = *merged;
          matched_column = column;
        }
      }
      return {};
    }
    matched_column = column;
    return {};
  };
  for (const SourceState& source : sources) {
    if (!source.column_qualifiers.empty()) {
      if (qualification.has_value() && qualification->schema.has_value() &&
          !catalog_->FindSchemaDatabaseIndex(*qualification->schema).has_value()) {
        continue;
      }
      for (std::size_t col_idx = 0; col_idx < source.source_column_count; ++col_idx) {
        const std::size_t abs_idx = source.source_column_begin + col_idx;
        if (!NamesEqual(impl_->source_columns[abs_idx].name, name)) {
          continue;
        }
        if (qualification.has_value()) {
          const std::string_view qual_name = qualification->name;
          const bool inner_match = col_idx < source.column_qualifiers.size() &&
                                   !source.column_qualifiers[col_idx].empty() &&
                                   NamesEqual(source.column_qualifiers[col_idx], qual_name);
          bool alias_match = false;
          if (const std::optional<std::string>& alias = source.alias; alias.has_value()) {
            alias_match = NamesEqual(*alias, qual_name);
          }
          if (!inner_match && !alias_match) {
            continue;
          }
        }
        const BoundSourceColumnId col_id{static_cast<std::uint32_t>(abs_idx)};
        if (auto ok = record_matched(source, col_id); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
      continue;
    }
    if (!matches(source)) {
      continue;
    }
    if (const auto column = FindSourceColumn(source, name, impl_->source_columns);
        column.has_value()) {
      if (auto ok = record_matched(source, *column); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
  }
  if (matched_column.has_value()) {
    if (matched_value.has_value()) {
      return matched_value;
    }
    auto bound = qualification.has_value()
                     ? BindColumn(*matched_column, span, ExpressionFlagSource::Syntax)
                     : BindJoinedValue(*matched_column, span, ExpressionFlagSource::Syntax);
    if (!bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
    return std::optional{*bound};
  }
  if (IsRowIdName(name)) {
    std::optional<BoundSourceId> matched_rowid;
    for (const SourceState& source : sources) {
      if (matches(source) && RowIdAvailable(source)) {
        if (matched_rowid.has_value()) {
          return std::unexpected(ambiguous());
        }
        matched_rowid = source.id;
      }
    }
    if (matched_rowid.has_value()) {
      auto bound = BindRowId(*matched_rowid, span, ExpressionFlagSource::Syntax);
      if (!bound.has_value()) {
        return std::unexpected(std::move(bound.error()));
      }
      return std::optional{*bound};
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<BoundExpressionId> StatementBinder::BindColumn(BoundSourceColumnId id, SourceSpan span,
                                                            ExpressionFlagSource flag_source) {
  const BoundSourceColumn& column = impl_->source_columns[id.value()];
  if (column.catalog_table.has_value() && column.catalog_column.has_value() &&
      catalog_ != nullptr) {
    const CatalogTable& cat_table = catalog_->table(*column.catalog_table);
    if (column.catalog_column->value < cat_table.columns.size() &&
        cat_table.columns[column.catalog_column->value].is_virtual()) {
      const TableId tid = *column.catalog_table;
      const ColumnId cid = *column.catalog_column;
      const BoundSourceId sid = column.source;
      const std::size_t col_begin = column.source_column_begin;
      return BindVirtualColumn(id, tid, cid, sid, col_begin, true, span, flag_source);
    }
  }
  const std::string_view collation_name =
      column.rowid_alias ? std::string_view{"BINARY"} : column.collation_name;
  BindExpected<std::optional<BoundCollationId>> collation =
      InternOptionalCollation(collation_name, span);
  if (!collation.has_value()) {
    return std::unexpected(std::move(collation.error()));
  }
  return AppendExpression(span, BoundColumnExpression{.column = id},
                          ExpressionProperties{
                              .affinity = column.affinity,
                              .collation = *collation,
                              .explicit_collation = false,
                          },
                          flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::BindRowId(BoundSourceId source, SourceSpan span,
                                                           ExpressionFlagSource flag_source) {
  return AppendExpression(span, BoundRowIdExpression{.source = source},
                          ExpressionProperties{
                              .affinity = TypeAffinity::kInteger,
                              .collation = std::nullopt,
                              .explicit_collation = false,
                          },
                          flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::NoSuchColumn(SourceSpan span) const {
  return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchColumn, span,
                                           "no such column: " + std::string{SpanText(span)}));
}

}  // namespace modern_sqlite::binder_detail
