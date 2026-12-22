#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<BoundExpressionId> StatementBinder::BindIdentifier(
    const IdentifierExpression& identifier, BindScope scope) {
  const std::size_t part_count = identifier.name.parts.size();
  if (part_count == 1U) {
    const std::string_view raw_token = SpanText(identifier.name.parts.front());
    if (!IsQuotedToken(raw_token)) [[likely]] {
      if (definition_name_scope_ == nullptr && scope.source_columns &&
          source_scope_.states.size() == 1U && source_scope_.IsSimpleUniqueQualifiers())
          [[likely]] {
        const SourceState& src = source_scope_.states[0];
        if (const auto col = FindSourceColumn(src, raw_token, impl_->source_columns);
            col.has_value()) [[likely]] {
          return BindColumn(*col, identifier.name.span, ExpressionFlagSource::Syntax);
        }
      }
      BindExpected<std::optional<BoundExpressionId>> resolved =
          ResolveSingleName(raw_token, identifier.name.span, scope);
      if (!resolved.has_value()) {
        return std::unexpected(resolved.error());
      }
      if (resolved->has_value()) {
        return **resolved;
      }
      const bool is_true = NamesEqual(raw_token, "true");
      if (is_true || NamesEqual(raw_token, "false")) {
        return AppendExpression(
            identifier.name.span,
            BoundLiteralExpression{
                .value = SqlValue::Integer(is_true ? 1 : 0),
                .boolean_keyword = true,
            },
            ExpressionProperties{
                .affinity = TypeAffinity::None,
                .collation = std::nullopt,
                .explicit_collation = false,
                .truth_hint = is_true ? BoundTruthHint::AlwaysTrue : BoundTruthHint::AlwaysFalse,
            },
            ExpressionFlagSource::Syntax);
      }
      return NoSuchColumn(identifier.name.span);
    }
  } else if (part_count == 2U && trigger_context_ == nullptr) {
    const std::string_view p0 = SpanText(identifier.name.parts[0]);
    const std::string_view p1 = SpanText(identifier.name.parts[1]);
    if (!IsQuotedToken(p0) && !IsQuotedToken(p1)) [[likely]] {
      if (scope.source_columns) {
        if (definition_name_scope_ == nullptr && source_scope_.IsSimpleUniqueQualifiers())
            [[likely]] {
          const std::size_t qlen = p0.size();
          for (const SourceState& src : source_scope_.states) {
            if (src.effective_qualifier.size() == qlen && NamesEqual(src.effective_qualifier, p0)) {
              if (const auto col = FindSourceColumn(src, p1, impl_->source_columns);
                  col.has_value()) [[likely]] {
                return BindColumn(*col, identifier.name.span, ExpressionFlagSource::Syntax);
              }
              break;
            }
          }
        }
        const SourceQualification qualification{.schema = std::nullopt, .name = p0};
        const NameScopeView current = CurrentNameScope(scope);
        auto resolved =
            ResolveNameInScope(p1, identifier.name.span, qualification, current, scope.aggregates);
        if (!resolved.has_value()) {
          return std::unexpected(resolved.error());
        }
        if (resolved->has_value()) {
          return **resolved;
        }
        auto outer = ResolveOuterSourceName(p1, identifier.name.span, qualification,
                                            VisibleOuterNames(current), scope.aggregates);
        if (!outer.has_value()) {
          return std::unexpected(outer.error());
        }
        if (outer->has_value()) {
          return **outer;
        }
      }
      return NoSuchColumn(identifier.name.span);
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(identifier.name);
  if (!parts.has_value()) {
    return std::unexpected(parts.error());
  }
  if (parts->size() == 1U) {
    BindExpected<std::optional<BoundExpressionId>> resolved =
        ResolveSingleName(parts->front(), identifier.name.span, scope);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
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
              .affinity = TypeAffinity::None,
              .collation = std::nullopt,
              .explicit_collation = false,
              .truth_hint = NamesEqual(parts->front(), "true") ? BoundTruthHint::AlwaysTrue
                                                               : BoundTruthHint::AlwaysFalse,
          },
          ExpressionFlagSource::Syntax);
    }
    if (!token.empty() && token.front() == '"') {
      if (!options_.enable_double_quoted_strings) {
        return NoSuchColumn(identifier.name.span);
      }
      if (!active_value_required_) {
        return AppendLiteralToken(
            LiteralExpression{.kind = LiteralKind::String, .token = identifier.name.parts.front()},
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
      return std::unexpected(resolved.error());
    }
    if (resolved->has_value()) {
      return **resolved;
    }
    auto outer = ResolveOuterSourceName(parts->back(), identifier.name.span, qualification,
                                        VisibleOuterNames(current), scope.aggregates);
    if (!outer.has_value()) {
      return std::unexpected(outer.error());
    }
    if (outer->has_value()) {
      return **outer;
    }
  }
  if ((parts->size() == 2U || parts->size() == 3U) && trigger_context_ != nullptr) {
    auto trigger_col = ResolveTriggerColumn(*parts, identifier.name.span);
    if (!trigger_col.has_value()) {
      return std::unexpected(trigger_col.error());
    }
    if (trigger_col->has_value()) {
      return **trigger_col;
    }
  }
  return NoSuchColumn(identifier.name.span);
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveTriggerColumn(
    const DecodedNameParts& qualified_parts, SourceSpan span) {
  if (trigger_context_ == nullptr || qualified_parts.empty() || qualified_parts.size() > 3U) {
    return std::optional<BoundExpressionId>{};
  }
  const auto try_allocate_trigger_param =
      [&](TriggerRowSource source, std::uint32_t extra_index, std::uint32_t column_index,
          bool is_rowid, bool prefer_unqualified) -> std::optional<BoundParameterId> {
    if (trigger_context_->parameter_slots == nullptr) {
      return std::nullopt;
    }
    auto& collector = *trigger_context_->parameter_slots;
    for (const TriggerBoundValueSlot& existing : collector.slots) {
      if (existing.source == source && existing.extra_index == extra_index &&
          existing.column_index == column_index && existing.is_rowid == is_rowid &&
          existing.prefer_unqualified == prefer_unqualified) {
        return existing.parameter;
      }
    }
    if (impl_->parameters.size() >= options_.maximum_parameters ||
        impl_->parameters.size() >= std::numeric_limits<std::uint32_t>::max()) {
      collector.literal_fallback = true;
      return std::nullopt;
    }
    const BoundParameterId param_id{static_cast<std::uint32_t>(impl_->parameters.size())};
    impl_->parameters.emplace_back();
    collector.slots.push_back(TriggerBoundValueSlot{
        .source = source,
        .extra_index = extra_index,
        .column_index = column_index,
        .is_rowid = is_rowid,
        .prefer_unqualified = prefer_unqualified,
        .parameter = param_id,
    });
    return param_id;
  };
  const auto bind_from_row = [&](TriggerRowSource source, std::uint32_t extra_index,
                                 const TriggerRowValues& row, std::size_t index,
                                 bool is_outer_query_row,
                                 bool prefer_unqualified) -> BindExpected<BoundExpressionId> {
    const bool is_rowid_alias = row.rowid_alias.has_value() && *row.rowid_alias == index;
    const std::string_view collation_name =
        is_rowid_alias
            ? std::string_view{"BINARY"}
            : (index < row.column_collations.size() ? std::string_view{row.column_collations[index]}
                                                    : std::string_view{"BINARY"});
    auto collation = InternOptionalCollation(collation_name, span);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    const TypeAffinity affinity =
        index < row.column_affinities.size() ? row.column_affinities[index] : TypeAffinity::None;
    const ExpressionProperties props{
        .affinity = affinity,
        .collation = *collation,
        .explicit_collation = false,
    };
    BindExpected<BoundExpressionId> expr = std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "uninitialized trigger column"));
    if (index <= std::numeric_limits<std::uint32_t>::max()) {
      if (const auto param_id = try_allocate_trigger_param(
              source, extra_index, static_cast<std::uint32_t>(index), false, prefer_unqualified);
          param_id.has_value()) {
        expr = AppendExpression(span, BoundParameterExpression{.parameter = *param_id}, props,
                                ExpressionFlagSource::Syntax);
      } else {
        SqlValue value;
        if (prefer_unqualified && index < row.unqualified_values.size() &&
            row.unqualified_values[index].has_value()) {
          value = row.unqualified_values[index]->Clone();
        } else if (index < row.values.size()) {
          value = row.values[index].Clone();
        }
        expr = AppendExpression(span, BoundLiteralExpression{.value = std::move(value)}, props,
                                ExpressionFlagSource::Syntax);
      }
    } else {
      if (trigger_context_->parameter_slots != nullptr) {
        trigger_context_->parameter_slots->literal_fallback = true;
      }
      SqlValue value;
      if (prefer_unqualified && index < row.unqualified_values.size() &&
          row.unqualified_values[index].has_value()) {
        value = row.unqualified_values[index]->Clone();
      } else if (index < row.values.size()) {
        value = row.values[index].Clone();
      }
      expr = AppendExpression(span, BoundLiteralExpression{.value = std::move(value)}, props,
                              ExpressionFlagSource::Syntax);
    }
    if (expr.has_value() && is_outer_query_row) {
      impl_->expressions[expr->value()].properties.outer_trigger_row_ref = true;
      for (std::optional<BoundQueryId> q = active_query_; q.has_value(); q = Query(*q).parent) {
        Query(*q).references_outer_trigger_row = true;
      }
    }
    return expr;
  };
  const auto bind_rowid = [&](TriggerRowSource source, std::uint32_t extra_index,
                              const TriggerRowValues& row,
                              bool is_outer_query_row) -> BindExpected<BoundExpressionId> {
    const ExpressionProperties props{
        .affinity = TypeAffinity::Integer,
        .collation = std::nullopt,
        .explicit_collation = false,
    };
    BindExpected<BoundExpressionId> expr = std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "uninitialized trigger rowid"));
    if (const auto param_id = try_allocate_trigger_param(source, extra_index, 0U, true, false);
        param_id.has_value()) {
      expr = AppendExpression(span, BoundParameterExpression{.parameter = *param_id}, props,
                              ExpressionFlagSource::Syntax);
    } else {
      expr = AppendExpression(span, BoundLiteralExpression{.value = SqlValue::Integer(row.rowid)},
                              props, ExpressionFlagSource::Syntax);
    }
    if (expr.has_value() && is_outer_query_row) {
      impl_->expressions[expr->value()].properties.outer_trigger_row_ref = true;
      for (std::optional<BoundQueryId> q = active_query_; q.has_value(); q = Query(*q).parent) {
        Query(*q).references_outer_trigger_row = true;
      }
    }
    return expr;
  };
  const auto find_col_in_row = [&](const TriggerRowValues& row,
                                   std::string_view col) -> std::optional<std::size_t> {
    for (std::size_t index = 0U; index < row.column_names.size(); ++index) {
      if (NamesEqual(row.column_names[index], col)) {
        return index;
      }
    }
    return std::nullopt;
  };

  if (qualified_parts.size() == 1U) {
    const std::string_view column = qualified_parts[0];
    const TriggerRowValues* matched_row = nullptr;
    TriggerRowSource matched_source = TriggerRowSource::Returning;
    std::uint32_t matched_extra_index = 0U;
    std::size_t matched_index = 0U;
    std::size_t match_count = 0U;
    const auto check_row = [&](TriggerRowSource src, std::uint32_t extra_idx,
                               const TriggerRowValues* candidate) {
      if (candidate == nullptr) {
        return;
      }
      for (std::size_t index = 0U; index < candidate->column_names.size(); ++index) {
        if (index < candidate->merged_using_hidden.size() &&
            candidate->merged_using_hidden[index]) {
          continue;
        }
        if (NamesEqual(candidate->column_names[index], column)) {
          matched_row = candidate;
          matched_source = src;
          matched_extra_index = extra_idx;
          matched_index = index;
          ++match_count;
          if (!candidate->duplicate_columns_ambiguous) {
            break;
          }
        }
      }
    };
    check_row(TriggerRowSource::Returning, 0U, trigger_context_->returning_row);
    for (std::size_t ei = 0U; ei < trigger_context_->extra_outer_rows.size(); ++ei) {
      check_row(TriggerRowSource::ExtraOuter, static_cast<std::uint32_t>(ei),
                trigger_context_->extra_outer_rows[ei].row);
    }
    if (match_count > 1U) {
      return std::unexpected(BinderError(BindErrorCode::AmbiguousColumn, span,
                                         "ambiguous column name: " + std::string{column}));
    }
    if (match_count == 1U) {
      auto expr = bind_from_row(matched_source, matched_extra_index, *matched_row, matched_index,
                                true, true);
      if (!expr.has_value()) {
        return std::unexpected(expr.error());
      }
      return std::optional{*expr};
    }
    if (IsRowIdName(column)) {
      const TriggerRowValues* rowid_row = nullptr;
      TriggerRowSource rowid_source = TriggerRowSource::Returning;
      std::uint32_t rowid_extra_index = 0U;
      std::size_t rowid_hits = 0U;
      const auto check_rowid = [&](TriggerRowSource src, std::uint32_t extra_idx,
                                   const TriggerRowValues* candidate) {
        if (candidate != nullptr && candidate->has_rowid) {
          rowid_row = candidate;
          rowid_source = src;
          rowid_extra_index = extra_idx;
          ++rowid_hits;
        }
      };
      check_rowid(TriggerRowSource::Returning, 0U, trigger_context_->returning_row);
      for (std::size_t ei = 0U; ei < trigger_context_->extra_outer_rows.size(); ++ei) {
        check_rowid(TriggerRowSource::ExtraOuter, static_cast<std::uint32_t>(ei),
                    trigger_context_->extra_outer_rows[ei].row);
      }
      if (rowid_hits > 1U) {
        return std::unexpected(BinderError(BindErrorCode::AmbiguousColumn, span,
                                           "ambiguous column name: " + std::string{column}));
      }
      if (rowid_hits == 1U) {
        auto expr = bind_rowid(rowid_source, rowid_extra_index, *rowid_row, true);
        if (!expr.has_value()) {
          return std::unexpected(expr.error());
        }
        return std::optional{*expr};
      }
    }
    return std::optional<BoundExpressionId>{};
  }

  const bool has_schema = qualified_parts.size() == 3U;
  const std::string_view schema_part = has_schema ? qualified_parts[0] : std::string_view{};
  const std::string_view qualifier = has_schema ? qualified_parts[1] : qualified_parts[0];
  const std::string_view column = has_schema ? qualified_parts[2] : qualified_parts[1];

  if (!has_schema) {
    const TriggerRowValues* special_row = nullptr;
    TriggerRowSource special_source = TriggerRowSource::New;
    if (NamesEqual(qualifier, "NEW") && trigger_context_->new_row != nullptr) {
      special_row = trigger_context_->new_row;
      special_source = TriggerRowSource::New;
    } else if (NamesEqual(qualifier, "OLD") && trigger_context_->old_row != nullptr) {
      special_row = trigger_context_->old_row;
      special_source = TriggerRowSource::Old;
    } else if (NamesEqual(qualifier, "EXCLUDED") && trigger_context_->excluded_row != nullptr) {
      special_row = trigger_context_->excluded_row;
      special_source = TriggerRowSource::Excluded;
    }
    if (special_row != nullptr) {
      if (const auto idx = find_col_in_row(*special_row, column); idx.has_value()) {
        auto expr = bind_from_row(special_source, 0U, *special_row, *idx, false, false);
        if (!expr.has_value()) {
          return std::unexpected(expr.error());
        }
        return std::optional{*expr};
      }
      if (special_row->has_rowid && IsRowIdName(column)) {
        auto expr = bind_rowid(special_source, 0U, *special_row, false);
        if (!expr.has_value()) {
          return std::unexpected(expr.error());
        }
        return std::optional{*expr};
      }
    }
  }

  const TriggerRowValues* matched_row = nullptr;
  TriggerRowSource matched_source = TriggerRowSource::Returning;
  std::uint32_t matched_extra_index = 0U;
  std::size_t matched_idx = 0U;
  bool matched_is_rowid = false;
  std::size_t hits = 0U;
  const auto check_qualified = [&](TriggerRowSource src, std::uint32_t extra_idx,
                                   std::string_view cand_schema, std::string_view cand_qual,
                                   const TriggerRowValues* cand_row) {
    if (cand_row == nullptr || cand_qual.empty() || !NamesEqual(qualifier, cand_qual)) {
      return;
    }
    if (has_schema && (cand_schema.empty() || !NamesEqual(schema_part, cand_schema))) {
      return;
    }
    if (const auto col_idx = find_col_in_row(*cand_row, column); col_idx.has_value()) {
      matched_row = cand_row;
      matched_source = src;
      matched_extra_index = extra_idx;
      matched_idx = *col_idx;
      matched_is_rowid = false;
      ++hits;
    } else if (cand_row->has_rowid && IsRowIdName(column)) {
      matched_row = cand_row;
      matched_source = src;
      matched_extra_index = extra_idx;
      matched_is_rowid = true;
      ++hits;
    }
  };
  check_qualified(TriggerRowSource::Returning, 0U, trigger_context_->returning_schema_name,
                  trigger_context_->returning_table_name, trigger_context_->returning_row);
  for (std::size_t ei = 0U; ei < trigger_context_->extra_outer_rows.size(); ++ei) {
    const TriggerNamedRow& extra = trigger_context_->extra_outer_rows[ei];
    check_qualified(TriggerRowSource::ExtraOuter, static_cast<std::uint32_t>(ei), extra.schema_name,
                    extra.qualifier, extra.row);
  }
  if (hits > 1U) {
    std::string full_name;
    if (has_schema) {
      full_name.append(schema_part).push_back('.');
    }
    full_name.append(qualifier).push_back('.');
    full_name.append(column);
    return std::unexpected(
        BinderError(BindErrorCode::AmbiguousColumn, span, "ambiguous column name: " + full_name));
  }
  if (hits == 1U) {
    auto expr = matched_is_rowid
                    ? bind_rowid(matched_source, matched_extra_index, *matched_row, true)
                    : bind_from_row(matched_source, matched_extra_index, *matched_row, matched_idx,
                                    true, false);
    if (!expr.has_value()) {
      return std::unexpected(expr.error());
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
        BinderError(BindErrorCode::InternalInvariant, span, "query binding cache size overflow"));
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
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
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
    return std::unexpected(bound.error());
  }
  return {};
}

BindScope StatementBinder::ResultValueScope(const NameScopeView& definition_scope) noexcept {
  return BindScope{
      .source_columns = definition_scope.scope.source_columns,
      .result_aliases = false,
      .aggregates = AggregatePermission::Allowed,
      .windows = WindowPermission::Allowed,
      .requires_value = true,
  };
}

BindExpected<void> StatementBinder::ValidateResultDefinition(std::size_t definition_index,
                                                             const NameScopeView& definition_scope,
                                                             SourceSpan span) {
  if (definition_index >= definition_scope.result_definitions.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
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
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "result alias definition is unavailable"));
  }
  const BoundExpressionId target = definition_scope.result_columns[result_index].expression;
  const ResultDefinition& definition = definition_scope.result_definitions[result_index];
  const ExpressionProperties properties = Properties(target);
  if (properties.contains_window &&
      (context.has_value() || definition_scope.scope.windows != WindowPermission::Allowed)) {
    return std::unexpected(
        BinderError(BindErrorCode::AggregateMisuse, span,
                    "misuse of aliased window function " +
                        std::string{definition_scope.result_columns[result_index].name}));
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
                                BoundSourceDependency::Binding, dependency)) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "aggregate alias has invalid dependencies"));
    }
    if (definition_owns_aggregate &&
        (permissions.definition == AggregatePermission::Prohibited ||
         (context.has_value() && permissions.definition == AggregatePermission::Grouping))) {
      return std::unexpected(BinderError(BindErrorCode::AggregateMisuse, span,
                                         "misuse of aggregate function through result alias"));
    }
    if (context.has_value() && permissions.consumer == AggregatePermission::Grouping) {
      return std::unexpected(
          BinderError(BindErrorCode::AggregateMisuse, span,
                      "aggregate functions are not allowed in the GROUP BY clause"));
    }
  }
  if (context.has_value()) {
    const auto* subquery =
        std::get_if<BoundSubqueryExpression>(&impl_->expressions[target.value()].payload);
    if (subquery != nullptr) {
      const BoundQuery& query = Query(subquery->query);
      if (query.destination == BoundQueryDestination::Scalar && query.output_columns.size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::ColumnCountMismatch, span, "row value misused"));
      }
    }
  }
  if (definition.has_subqueries &&
      definition_scope.scope.purpose == BindingPurpose::ComparisonNames) {
    assert(comparison_names_ != nullptr);
    comparison_names_->encountered_query = true;
  } else if (definition.has_subqueries) {
    if (!definition.syntax.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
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
      return std::unexpected(copied.error());
    }
    auto expression =
        AppendExpression(span,
                         BoundAliasReferenceExpression{
                             .target = *copied,
                             .context = definition_scope.query,
                         },
                         Properties(*copied), ExpressionFlagSource::ExplicitProperties);
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
      return std::unexpected(captured.error());
    }
    return *expression;
  }
  if (active_value_required_ && !definition.value_checked) {
    if (auto validated = ValidateResultDefinition(result_index, definition_scope, span);
        !validated.has_value()) {
      return std::unexpected(validated.error());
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
    return std::unexpected(expression.error());
  }
  if (auto captured = RecordQueryCaptures(*expression); !captured.has_value()) {
    return std::unexpected(captured.error());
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
    if (trigger_context_ != nullptr && (trigger_context_->returning_row != nullptr ||
                                        !trigger_context_->extra_outer_rows.empty())) {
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
    auto resolved = ResolveSourceName(name, span, qualification, scope.sources, scope.table_sources,
                                      scope.simple_unique_qualifiers);
    if (!resolved.has_value()) {
      return std::unexpected(resolved.error());
    }
    if (resolved->has_value()) {
      if (context.has_value()) {
        if (auto captured = RecordQueryCaptures(**resolved); !captured.has_value()) {
          return std::unexpected(captured.error());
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
        return std::unexpected(expression.error());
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
  if (binding_only_) {
    return {};
  }
  if (ActiveQuery().destination != BoundQueryDestination::Exists) [[likely]] {
#ifndef NDEBUG
    const std::size_t dbg_begin = ActiveQuery().core_begin;
    const std::size_t dbg_count = ActiveQuery().core_count;
    for (std::size_t index = 0; index < dbg_count; ++index) {
      for (const ResultDefinition& def : core_metadata_[dbg_begin + index].result_definitions) {
        assert(def.value_checked || !def.syntax.has_value());
      }
    }
#endif
    return {};
  }
  if (!BoundQueryRequiresResultValues(ActiveQuery(), impl_->expressions)) {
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
                                                       .aggregates = AggregatePermission::Allowed,
                                                       .windows = WindowPermission::Allowed,
                                                       .requires_value = true,
                                                   },
                                                   AggregateOccurrencePhase::Result);
    if (auto validated = ValidateResultDefinitionsInSyntaxOrder(names); !validated.has_value()) {
      return validated;
    }
  }
  return {};
}

bool StatementBinder::QualifiedSourceMatches(
    const SourceState& source, const SourceQualification& qualification) const noexcept {
  if (source.upsert_excluded) {
    return !qualification.schema.has_value() && NamesEqual(qualification.name, "excluded");
  }
  if (qualification.subquery_only && !source.subquery) {
    return false;
  }
  if (source.subquery) {
    const std::string_view effective =
        source.alias.has_value() ? std::string_view{*source.alias} : std::string_view{source.name};
    if (effective.empty() || !NamesEqual(qualification.name, effective)) {
      return false;
    }
    if (!qualification.schema.has_value()) {
      return true;
    }
    if (!source.view.has_value()) {
      return qualification.subquery_only && *qualification.schema == "*";
    }
    const CatalogView& v = catalog_->view(*source.view);
    const std::string_view vschema =
        v.scope == SchemaScope::Temp ? std::string_view{"temp"} : catalog_->schema_name();
    return NamesEqual(*qualification.schema, vschema);
  }
  if (qualification.schema.has_value()) {
    const std::string_view schema =
        source.table.has_value()
            ? std::string_view{catalog_->table(*source.table).schema_name}
            : (source.schema_table || source.virtual_table ? catalog_->schema_name()
                                                           : std::string_view{"*"});
    if (!NamesEqual(*qualification.schema, schema)) {
      return false;
    }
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
  const auto vis_span = source.column_visibility();
  if (!vis_span.empty()) {
    for (std::size_t col_idx = 0; col_idx < source.source_column_count; ++col_idx) {
      if (col_idx < vis_span.size() &&
          vis_span[col_idx] == ParenthesizedColumnVisibility::QualifiedOnly) {
        continue;
      }
      if (NamesEqual(columns[source.source_column_begin + col_idx].name, name)) {
        return BoundSourceColumnId{
            static_cast<std::uint32_t>(source.source_column_begin + col_idx)};
      }
    }
    return std::nullopt;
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

BindExpected<void> StatementBinder::RecordSourceNameMatch(
    const SourceState& source, BoundSourceColumnId column, std::string_view name, SourceSpan span,
    const std::optional<SourceQualification>& qualification,
    std::span<const BoundTableSource> table_sources,
    std::optional<BoundSourceColumnId>& matched_column,
    std::optional<BoundExpressionId>& matched_value) {
  if (!qualification.has_value() && impl_->source_columns[column.value()].merged_into.has_value()) {
    return {};
  }
  if (matched_column.has_value()) {
    if (impl_->source_columns[matched_column->value()].source == source.id ||
        JoinedColumnRepresentative(*matched_column) != JoinedColumnRepresentative(column)) {
      std::string resolved_name;
      if (qualification.has_value()) {
        if (qualification->schema.has_value()) {
          resolved_name.append(*qualification->schema).push_back('.');
        }
        resolved_name.append(qualification->name).push_back('.');
      }
      resolved_name.append(name);
      return std::unexpected(SchemaLookupError(BindErrorCode::AmbiguousColumn, span,
                                               "ambiguous column name: " + resolved_name));
    }
    const auto owner = std::ranges::find(table_sources, source.id, &BoundTableSource::id);
    if (owner != table_sources.end()) {
      if (owner->join == SourceJoinKind::Right) {
        matched_column = column;
        matched_value.reset();
      } else if (owner->join == SourceJoinKind::Full) {
        auto left =
            matched_value.has_value()
                ? BindExpected<BoundExpressionId>{*matched_value}
                : BindColumn(*matched_column, span, ExpressionFlagSource::ExplicitProperties);
        if (!left.has_value()) {
          return std::unexpected(left.error());
        }
        auto right = BindColumn(column, span, ExpressionFlagSource::ExplicitProperties);
        if (!right.has_value()) {
          return std::unexpected(right.error());
        }
        auto merged = AppendJoinedCoalesce(*left, *right, span, ExpressionFlagSource::Syntax);
        if (!merged.has_value()) {
          return std::unexpected(merged.error());
        }
        matched_value = *merged;
        matched_column = column;
      }
    }
    return {};
  }
  matched_column = column;
  return {};
}

BindExpected<void> StatementBinder::ResolveParenthesizedSourceName(
    const SourceState& source, std::string_view name, SourceSpan span,
    const std::optional<SourceQualification>& qualification,
    std::span<const BoundTableSource> table_sources,
    std::optional<BoundSourceColumnId>& matched_column,
    std::optional<BoundExpressionId>& matched_value) {
  if (qualification.has_value() && qualification->schema.has_value() &&
      !(qualification->subquery_only && *qualification->schema == "*") &&
      !catalog_->FindSchemaDatabaseIndex(*qualification->schema).has_value()) {
    return {};
  }
  const auto qualifiers_span = source.column_qualifiers();
  const auto schemas_span = source.column_schemas();
  const auto visibility_span = source.column_visibility();
  if (qualification.has_value()) {
    const std::string_view qual_name = qualification->name;
    const bool wildcard_subquery_alias = qualification->subquery_only &&
                                         qualification->schema.has_value() &&
                                         *qualification->schema == "*";
    bool any_inner_match = false;
    if (!qualification->subquery_only) {
      for (std::size_t col_idx = 0; col_idx < source.source_column_count; ++col_idx) {
        const std::size_t abs_idx = source.source_column_begin + col_idx;
        if (!NamesEqual(impl_->source_columns[abs_idx].name, name)) {
          continue;
        }
        const ParenthesizedColumnVisibility vis = col_idx < visibility_span.size()
                                                      ? visibility_span[col_idx]
                                                      : ParenthesizedColumnVisibility::Both;
        if (vis == ParenthesizedColumnVisibility::UnqualifiedOnly ||
            col_idx >= qualifiers_span.size() || qualifiers_span[col_idx].empty() ||
            !NamesEqual(qualifiers_span[col_idx], qual_name)) {
          continue;
        }
        if (qualification->schema.has_value()) {
          const std::string_view col_schema = col_idx < schemas_span.size()
                                                  ? std::string_view{schemas_span[col_idx]}
                                                  : std::string_view{};
          if (col_schema.empty() || !NamesEqual(col_schema, *qualification->schema)) {
            continue;
          }
        }
        any_inner_match = true;
        const BoundSourceColumnId col_id{static_cast<std::uint32_t>(abs_idx)};
        if (auto ok = RecordSourceNameMatch(source, col_id, name, span, qualification,
                                            table_sources, matched_column, matched_value);
            !ok.has_value()) {
          return ok;
        }
      }
    }
    if (const std::optional<std::string_view>& alias = source.alias;
        !any_inner_match && (!qualification->schema.has_value() || wildcard_subquery_alias) &&
        alias.has_value() && NamesEqual(*alias, qual_name)) {
      for (std::size_t col_idx = 0; col_idx < source.source_column_count; ++col_idx) {
        const std::size_t abs_idx = source.source_column_begin + col_idx;
        if (!NamesEqual(impl_->source_columns[abs_idx].name, name)) {
          continue;
        }
        const ParenthesizedColumnVisibility vis = col_idx < visibility_span.size()
                                                      ? visibility_span[col_idx]
                                                      : ParenthesizedColumnVisibility::Both;
        if (vis == ParenthesizedColumnVisibility::QualifiedOnly) {
          continue;
        }
        const BoundSourceColumnId col_id{static_cast<std::uint32_t>(abs_idx)};
        if (auto ok = RecordSourceNameMatch(source, col_id, name, span, qualification,
                                            table_sources, matched_column, matched_value);
            !ok.has_value()) {
          return ok;
        }
        break;
      }
    }
    return {};
  }
  for (std::size_t col_idx = 0; col_idx < source.source_column_count; ++col_idx) {
    const std::size_t abs_idx = source.source_column_begin + col_idx;
    if (!NamesEqual(impl_->source_columns[abs_idx].name, name)) {
      continue;
    }
    const ParenthesizedColumnVisibility vis = col_idx < visibility_span.size()
                                                  ? visibility_span[col_idx]
                                                  : ParenthesizedColumnVisibility::Both;
    if (vis == ParenthesizedColumnVisibility::QualifiedOnly) {
      continue;
    }
    const BoundSourceColumnId col_id{static_cast<std::uint32_t>(abs_idx)};
    if (auto ok = RecordSourceNameMatch(source, col_id, name, span, qualification, table_sources,
                                        matched_column, matched_value);
        !ok.has_value()) {
      return ok;
    }
  }
  return {};
}

BindExpected<std::optional<BoundExpressionId>> StatementBinder::ResolveSourceName(
    std::string_view name, SourceSpan span, std::optional<SourceQualification> qualification,
    std::span<const SourceState> sources, std::span<const BoundTableSource> table_sources,
    bool simple_unique_qualifiers) {
  if (simple_unique_qualifiers) [[likely]] {
    if (!qualification.has_value()) {
      if (sources.size() == 1U) {
        const SourceState& src = sources[0];
        if (const auto column = FindSourceColumn(src, name, impl_->source_columns);
            column.has_value()) {
          auto bound = BindColumn(*column, span, ExpressionFlagSource::Syntax);
          if (!bound.has_value()) {
            return std::unexpected(bound.error());
          }
          return std::optional{*bound};
        }
        if (IsRowIdName(name) && RowIdAvailable(src)) {
          auto bound = BindRowId(src.id, span, ExpressionFlagSource::Syntax);
          if (!bound.has_value()) {
            return std::unexpected(bound.error());
          }
          return std::optional{*bound};
        }
        return std::optional<BoundExpressionId>{};
      }
    } else if (!qualification->schema.has_value() && !qualification->subquery_only) {
      const std::string_view qname = qualification->name;
      const std::size_t qlen = qname.size();
      for (const SourceState& src : sources) {
        if (src.effective_qualifier.size() == qlen && NamesEqual(src.effective_qualifier, qname)) {
          if (const auto column = FindSourceColumn(src, name, impl_->source_columns);
              column.has_value()) {
            auto bound = BindColumn(*column, span, ExpressionFlagSource::Syntax);
            if (!bound.has_value()) {
              return std::unexpected(bound.error());
            }
            return std::optional{*bound};
          }
          if (IsRowIdName(name) && RowIdAvailable(src)) {
            auto bound = BindRowId(src.id, span, ExpressionFlagSource::Syntax);
            if (!bound.has_value()) {
              return std::unexpected(bound.error());
            }
            return std::optional{*bound};
          }
          return std::optional<BoundExpressionId>{};
        }
      }
      return std::optional<BoundExpressionId>{};
    }
  }
  std::optional<BoundSourceColumnId> matched_column;
  std::optional<BoundExpressionId> matched_value;
  const auto matches = [&](const SourceState& source) {
    if (!qualification.has_value()) {
      return !source.upsert_excluded;
    }
    return QualifiedSourceMatches(source, *qualification);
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
    return SchemaLookupError(BindErrorCode::AmbiguousColumn, span,
                             "ambiguous column name: " + resolved_name);
  };
  for (const SourceState& source : sources) {
    if (!source.column_qualifiers().empty()) {
      if (auto ok = ResolveParenthesizedSourceName(source, name, span, qualification, table_sources,
                                                   matched_column, matched_value);
          !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      continue;
    }
    if (!matches(source)) {
      continue;
    }
    if (const auto column = FindSourceColumn(source, name, impl_->source_columns);
        column.has_value()) {
      if (auto ok = RecordSourceNameMatch(source, *column, name, span, qualification, table_sources,
                                          matched_column, matched_value);
          !ok.has_value()) {
        return std::unexpected(ok.error());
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
      return std::unexpected(bound.error());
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
        return std::unexpected(bound.error());
      }
      return std::optional{*bound};
    }
  }
  return std::optional<BoundExpressionId>{};
}

BindExpected<BoundExpressionId> StatementBinder::BindColumn(BoundSourceColumnId id, SourceSpan span,
                                                            ExpressionFlagSource flag_source) {
  const BoundSourceColumn& column = impl_->source_columns[id.value()];
  if (column.is_virtual_column && column.catalog_table.has_value() &&
      column.catalog_column.has_value() && catalog_ != nullptr) [[unlikely]] {
    const CatalogTable& cat_table = catalog_->table(*column.catalog_table);
    if ((*column.catalog_column).value < cat_table.columns.size() &&
        cat_table.columns[(*column.catalog_column).value].is_virtual()) {
      const TableId tid = *column.catalog_table;
      const ColumnId cid = *column.catalog_column;
      const BoundSourceId sid = column.source;
      const std::size_t col_begin = column.source_column_begin;
      const bool is_top_level_dml = active_query_ == BoundQueryId{0} &&
                                    (std::holds_alternative<InsertStatement>(tree_.statement()) ||
                                     std::holds_alternative<UpdateStatement>(tree_.statement()) ||
                                     std::holds_alternative<DeleteStatement>(tree_.statement()));
      return BindVirtualColumn(id, tid, cid, sid, col_begin, !is_top_level_dml, span, flag_source);
    }
  }
  std::optional<BoundCollationId> collation;
  if ((column.rowid_alias || column.is_binary_collation) && binary_collation_id_.has_value())
      [[likely]] {
    collation = *binary_collation_id_;
  } else {
    const std::string_view collation_name =
        column.rowid_alias ? std::string_view{"BINARY"} : column.collation_name;
    BindExpected<std::optional<BoundCollationId>> interned =
        InternOptionalCollation(collation_name, span);
    if (!interned.has_value()) {
      return std::unexpected(interned.error());
    }
    collation = *interned;
  }
  const std::size_t cur_size = impl_->expressions.size();
  if (flag_source == ExpressionFlagSource::Syntax && cur_size < impl_->expressions.capacity() &&
      cur_size < std::numeric_limits<std::uint32_t>::max() &&
      impl_->expression_origins.size() < impl_->expression_origins.capacity()) [[likely]] {
    const BoundExpressionProperties props{
        .affinity = column.affinity,
        .has_subquery_flag = active_syntax_query_flag_,
        .has_function_flag = active_syntax_function_flag_,
        .on_origin = active_on_origin_,
        .collation = collation,
    };
    impl_->expressions.emplace_back_unchecked(BoundExpression{
        .span = span,
        .properties = props,
        .payload = BoundColumnExpression{.column = id},
    });
    impl_->expression_origins.emplace_back_unchecked();
    return BoundExpressionId{static_cast<std::uint32_t>(cur_size)};
  }
  return AppendExpression(span, BoundColumnExpression{.column = id},
                          ExpressionProperties{
                              .affinity = column.affinity,
                              .collation = collation,
                              .explicit_collation = false,
                          },
                          flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::BindRowId(BoundSourceId source, SourceSpan span,
                                                           ExpressionFlagSource flag_source) {
  return AppendExpression(span, BoundRowIdExpression{.source = source},
                          ExpressionProperties{
                              .affinity = TypeAffinity::Integer,
                              .collation = std::nullopt,
                              .explicit_collation = false,
                          },
                          flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::NoSuchColumn(SourceSpan span) const {
  return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, span,
                                           "no such column: " + std::string{SpanText(span)}));
}

}  // namespace modern_sqlite::binder_detail
