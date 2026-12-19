#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {
namespace {

struct NormalizedUpsertToken {
  TokenKind kind = TokenKind::EndOfInput;
  std::string text{};

  [[nodiscard]] bool operator==(const NormalizedUpsertToken&) const noexcept = default;
};

[[nodiscard]] std::string LowerAsciiCopy(std::string_view input) {
  std::string out{input};
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return out;
}

struct UpsertQualifierStrip {
  std::string_view schema{};
  std::string_view qualifier{};
};

[[nodiscard]] std::vector<NormalizedUpsertToken> LexNormalizedUpsertSql(
    std::string_view sql, UpsertQualifierStrip strip = {}) {
  std::vector<NormalizedUpsertToken> raw;
  Lexer lexer{Utf8View{sql}};
  while (true) {
    const Token tok = lexer.Next();
    if (tok.kind == TokenKind::EndOfInput) {
      break;
    }
    if (tok.kind == TokenKind::Whitespace || tok.kind == TokenKind::Comment) {
      continue;
    }
    const std::size_t begin = tok.span.begin().value();
    const std::size_t len = tok.span.length().value();
    std::string text;
    if (begin <= sql.size() && begin + len <= sql.size()) {
      text.assign(sql.substr(begin, len));
    }
    TokenKind norm_kind = tok.kind;
    if (tok.kind == TokenKind::Identifier) {
      if (auto decoded = internal::DequoteSqlToken(text); decoded.has_value()) {
        text = std::move(*decoded);
      }
    }
    if (tok.kind != TokenKind::String && tok.kind != TokenKind::Blob) {
      for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
          ch = static_cast<char>(ch - 'A' + 'a');
        }
      }
      if (tok.kind != TokenKind::Identifier && tok.kind != TokenKind::Integer &&
          tok.kind != TokenKind::Float && tok.kind != TokenKind::Variable && !text.empty()) {
        const auto first = static_cast<unsigned char>(text.front());
        if ((first >= 'a' && first <= 'z') || first == '_' || first >= 0x80U) {
          norm_kind = TokenKind::Identifier;
        }
      }
    }
    raw.push_back(NormalizedUpsertToken{.kind = norm_kind, .text = std::move(text)});
  }

  std::vector<NormalizedUpsertToken> out;
  if (!strip.qualifier.empty()) {
    const std::string lower_schema = LowerAsciiCopy(strip.schema);
    const std::string lower_qual = LowerAsciiCopy(strip.qualifier);
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
      const bool prev_is_dot = i > 0U && raw[i - 1U].kind == TokenKind::Dot;
      if (!prev_is_dot && !lower_schema.empty() && i + 4U < raw.size() &&
          raw[i].text == lower_schema && raw[i + 1U].kind == TokenKind::Dot &&
          raw[i + 2U].text == lower_qual && raw[i + 3U].kind == TokenKind::Dot &&
          raw[i + 4U].kind == TokenKind::Identifier) {
        i += 3U;
        continue;
      }
      if (!prev_is_dot && i + 2U < raw.size() && raw[i].text == lower_qual &&
          raw[i + 1U].kind == TokenKind::Dot && raw[i + 2U].kind == TokenKind::Identifier) {
        i += 1U;
        continue;
      }
      out.push_back(std::move(raw[i]));
    }
  } else {
    out = std::move(raw);
  }

  while (out.size() >= 2U && out.front().kind == TokenKind::LeftParenthesis &&
         out.back().kind == TokenKind::RightParenthesis) {
    int depth = 0;
    bool wrapped = true;
    for (std::size_t i = 0; i + 1U < out.size(); ++i) {
      if (out[i].kind == TokenKind::LeftParenthesis) {
        ++depth;
      } else if (out[i].kind == TokenKind::RightParenthesis) {
        --depth;
      }
      if (depth == 0) {
        wrapped = false;
        break;
      }
    }
    if (!wrapped) {
      break;
    }
    out.erase(out.begin());
    out.pop_back();
  }
  return out;
}

[[nodiscard]] bool SyntaxExpressionHasSubquery(const SyntaxTree& tree, ExpressionId root) {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId current = pending.back();
    pending.pop_back();
    const Expression& expr = tree.expression(current);
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return true;
    }
    ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
  }
  return false;
}

}  // namespace

BindExpected<BoundInsert> StatementBinder::RunInsert() {
  const auto& insert = std::get<InsertStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (insert.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*insert.with_clause); !pushed.has_value()) {
      return std::unexpected(pushed.error());
    }
  }
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(insert.table);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  if (!insert.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, insert.span,
                                       "RETURNING requires session execution"));
  }
  if (insert.alias.has_value()) {
    auto decoded_alias = Dequote(*insert.alias);
    if (!decoded_alias.has_value()) {
      return std::unexpected(decoded_alias.error());
    }
  }

  auto output = std::make_unique<BoundInsert::Impl>();
  output->target = std::move(*target);
  output->conflict = (insert.conflict == ConflictAction::Default && trigger_context_ != nullptr)
                         ? trigger_context_->conflict_override
                         : insert.conflict;
  output->explicit_columns = !insert.columns.empty();
  if (std::holds_alternative<InsertDefaultValuesSource>(insert.source)) {
    if (!insert.upserts.empty()) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, insert.span,
                                         "ON CONFLICT is not allowed with DEFAULT VALUES"));
    }
    if (!insert.columns.empty()) {
      return std::unexpected(
          BinderError(BindErrorCode::ColumnCountMismatch, insert.span,
                      "0 values for " + std::to_string(insert.columns.size()) + " columns"));
    }
    output->default_values = true;
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(defaults.error());
    }
    if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
      return std::unexpected(gen.error());
    }
    if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
      return std::unexpected(checks.error());
    }
    if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
        !partials.has_value()) {
      return std::unexpected(partials.error());
    }
    MoveCommon(*output);
    return BoundInsert(std::move(output));
  }

  std::vector<ColumnId> implicit_columns;
  if (insert.columns.empty()) {
    implicit_columns.reserve(output->target.columns.size());
    for (const BoundMutationColumn& col : output->target.columns) {
      if (col.generated_kind == GeneratedColumnKind::None) {
        implicit_columns.push_back(col.column);
      }
    }
  }
  const auto check_not_generated_insert = [&](const BoundMutationField& field,
                                              SourceSpan span) -> BindExpected<void> {
    if (field.column.has_value() && field.column->value < output->target.columns.size() &&
        output->target.columns[field.column->value].generated_kind != GeneratedColumnKind::None) {
      return std::unexpected(
          BinderError(BindErrorCode::InvalidInput, span,
                      "cannot INSERT into generated column \"" +
                          std::string{output->target.columns[field.column->value].name} + "\""));
    }
    return {};
  };

  if (const auto* select_source = std::get_if<InsertSelectSource>(&insert.source);
      select_source != nullptr) {
    if (select_source->query.value >= tree_.select_queries().size()) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, select_source->span,
                                         "INSERT SELECT query reference is out of range"));
    }
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max() - 1U) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, select_source->span,
                                         "bound query identity overflow"));
    }
    const BoundQueryId source_id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
    impl_->nested_queries.push_back(BoundQuery{
        .id = source_id,
        .parent = active_query_,
        .destination = BoundQueryDestination::Materialized,
    });
    BindExpected<void> bound_select;
    {
      QueryBindingScope saved = SaveQueryScope(BindScope{});
      active_query_ = source_id;
      active_syntax_query_flag_ = false;
      active_syntax_function_flag_ = false;
      active_on_origin_.reset();
      bound_select = BindQueryWithSourceTypeInfo(tree_.select_query(select_source->query), false,
                                                 select_source->query);
      RestoreQueryScope(std::move(saved));
    }
    if (!bound_select.has_value()) {
      return std::unexpected(bound_select.error());
    }
    const std::size_t source_column_count = Query(source_id).output_columns.size();
    const std::size_t target_count =
        insert.columns.empty() ? implicit_columns.size() : insert.columns.size();
    if (source_column_count != target_count) {
      return std::unexpected(BinderError(BindErrorCode::ColumnCountMismatch, insert.span,
                                         std::to_string(source_column_count) + " values for " +
                                             std::to_string(target_count) + " columns"));
    }
    output->source_query = source_id;
    output->target_fields.reserve(target_count);
    for (std::size_t index = 0; index < target_count; ++index) {
      BindExpected<BoundMutationField> field =
          insert.columns.empty()
              ? BindExpected<BoundMutationField>{BoundMutationField{
                    .column = implicit_columns[index],
                    .rowid = output->target.rowid_alias == implicit_columns[index],
                }}
              : ResolveMutationField(output->target, insert.columns[index]);
      if (!field.has_value()) {
        return std::unexpected(field.error());
      }
      if (!insert.columns.empty()) {
        if (auto ok = check_not_generated_insert(*field, insert.columns[index]); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
      }
      output->target_fields.push_back(BoundInsertTargetField{.target = *field});
    }
    MarkInsertTargetEffectiveness(output->target_fields);
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(defaults.error());
    }
    if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
      return std::unexpected(gen.error());
    }
    if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
      return std::unexpected(checks.error());
    }
    if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
        !partials.has_value()) {
      return std::unexpected(partials.error());
    }
    if (!insert.upserts.empty()) {
      if (auto upserts = BindInsertUpserts(insert, *output); !upserts.has_value()) {
        return std::unexpected(upserts.error());
      }
    }
    MoveCommon(*output);
    return BoundInsert(std::move(output));
  }

  const auto& values = std::get<InsertValuesSource>(insert.source).values;
  const std::size_t target_count =
      insert.columns.empty() ? implicit_columns.size() : insert.columns.size();
  if (values.size() != target_count) {
    return std::unexpected(BinderError(BindErrorCode::ColumnCountMismatch, insert.span,
                                       std::to_string(values.size()) + " values for " +
                                           std::to_string(target_count) + " columns"));
  }

  output->values.reserve(values.size());
  for (std::size_t index = 0; index < values.size(); ++index) {
    BindExpected<BoundMutationField> field =
        insert.columns.empty() ? BindExpected<BoundMutationField>{BoundMutationField{
                                     .column = implicit_columns[index],
                                     .rowid = output->target.rowid_alias == implicit_columns[index],
                                 }}
                               : ResolveMutationField(output->target, insert.columns[index]);
    if (!field.has_value()) {
      return std::unexpected(field.error());
    }
    if (!insert.columns.empty()) {
      if (auto ok = check_not_generated_insert(*field, insert.columns[index]); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
    }
    output->values.push_back(BoundInsertValue{
        .target = *field,
        .expression = BoundExpressionId{0},
    });
  }
  MarkInsertEffectiveness(output->values);
  for (std::size_t index = 0; index < values.size(); ++index) {
    BoundInsertValue& bound = output->values[index];
    auto expression = BindMutationRhs(values[index], BindScope{.source_columns = false,
                                                               .result_aliases = false,
                                                               .requires_value = bound.effective});
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    bound.expression = *expression;
  }
  if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
    return std::unexpected(defaults.error());
  }
  if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
    return std::unexpected(gen.error());
  }
  if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
    return std::unexpected(checks.error());
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
      !partials.has_value()) {
    return std::unexpected(partials.error());
  }
  if (!insert.upserts.empty()) {
    if (auto upserts = BindInsertUpserts(insert, *output); !upserts.has_value()) {
      return std::unexpected(upserts.error());
    }
  }
  MoveCommon(*output);
  return BoundInsert(std::move(output));
}

BindExpected<BoundUpdate> StatementBinder::RunUpdate() {
  const auto& update = std::get<UpdateStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (update.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*update.with_clause); !pushed.has_value()) {
      return std::unexpected(pushed.error());
    }
  }
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(update.table, update.index_hint);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  if (!update.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, update.span,
                                       "RETURNING requires session execution"));
  }
  if (!update.from.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, update.span,
                                       "UPDATE FROM requires session execution"));
  }
  if (auto source = PublishMutationSource(*target, update.alias); !source.has_value()) {
    return std::unexpected(source.error());
  }

  struct FlatAssignment {
    SourceSpan column;
    ExpressionId expression;
  };
  std::vector<FlatAssignment> flat_assignments;
  flat_assignments.reserve(update.assignments.size());
  for (const UpdateAssignment& assignment : update.assignments) {
    if (!assignment.is_column_list()) {
      flat_assignments.push_back(FlatAssignment{
          .column = assignment.column,
          .expression = assignment.expression,
      });
      continue;
    }
    if (!assignment.tuple_expressions.empty()) {
      if (assignment.tuple_expressions.size() != assignment.columns.size()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, assignment.span,
                        std::to_string(assignment.columns.size()) + " columns assigned " +
                            std::to_string(assignment.tuple_expressions.size()) + " values"));
      }
      for (std::size_t ci = 0U; ci < assignment.columns.size(); ++ci) {
        flat_assignments.push_back(FlatAssignment{
            .column = assignment.columns[ci],
            .expression = assignment.tuple_expressions[ci],
        });
      }
      continue;
    }
    if (assignment.columns.size() == 1U) {
      flat_assignments.push_back(FlatAssignment{
          .column = assignment.columns.front(),
          .expression = assignment.expression,
      });
      continue;
    }
    const Expression& unwrapped = UnparenthesizedExpression(tree_, assignment.expression);
    if (std::holds_alternative<SubqueryExpression>(unwrapped.payload)) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, assignment.span,
                      "multi-column subquery assignment requires session execution"));
    }
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, assignment.span,
                    std::to_string(assignment.columns.size()) + " columns assigned 1 values"));
  }

  auto output = std::make_unique<BoundUpdate::Impl>();
  output->target = std::move(*target);
  output->conflict = (update.conflict == ConflictAction::Default && trigger_context_ != nullptr)
                         ? trigger_context_->conflict_override
                         : update.conflict;
  output->target.check_source_column_begin = 0U;
  output->target.check_source_id = source_scope_.table_sources.front().id;
  output->assignments.reserve(flat_assignments.size());
  std::optional<std::size_t> missing_target;
  for (const FlatAssignment& assignment : flat_assignments) {
    auto field = LookupMutationField(output->target, assignment.column);
    if (!field.has_value()) {
      return std::unexpected(field.error());
    }
    BoundMutationField resolved;
    if (field->has_value()) {
      resolved = field->value();
      if (resolved.column.has_value() && resolved.column->value < output->target.columns.size() &&
          output->target.columns[resolved.column->value].generated_kind !=
              GeneratedColumnKind::None) {
        return std::unexpected(BinderError(
            BindErrorCode::InvalidInput, assignment.column,
            "cannot UPDATE generated column \"" +
                std::string{output->target.columns[resolved.column->value].name} + "\""));
      }
    } else if (!missing_target.has_value()) {
      missing_target = output->assignments.size();
    }
    output->assignments.push_back(BoundUpdateAssignment{
        .target = resolved,
        .expression = BoundExpressionId{0},
    });
  }
  MarkUpdateEffectiveness(output->assignments);
  const auto priority = [](const BoundMutationField& field) -> std::size_t {
    if (field.rowid) {
      return 0U;
    }
    if (!field.column.has_value()) {
      std::terminate();
    }
    return field.column->value + 1U;
  };
  std::optional<std::pair<std::size_t, BindError>> value_error;
  for (std::size_t index = 0; index < flat_assignments.size(); ++index) {
    const FlatAssignment& assignment = flat_assignments[index];
    BoundUpdateAssignment& bound = output->assignments[index];
    BindScope scope{
        .source_columns = true,
        .result_aliases = false,
        .requires_value = bound.effective && !missing_target.has_value(),
    };
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    auto expression = BindMutationRhs(assignment.expression, scope);
    if (!expression.has_value() && CurrentErrorRequiresValue() && scope.requires_value) {
      BindError err = TakeFailure();
      const std::size_t position = priority(bound.target);
      if (!value_error.has_value() || position < value_error->first) {
        value_error.emplace(position, std::move(err));
      }
      RestoreBindingArena(checkpoint);
      scope.requires_value = false;
      expression = BindMutationRhs(assignment.expression, scope);
    }
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    bound.expression = *expression;
    if (missing_target == index) {
      auto rejected = ResolveMutationField(output->target, assignment.column);
      if (!rejected.has_value()) {
        return std::unexpected(rejected.error());
      }
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, assignment.column,
                                         "UPDATE target changed during binding"));
    }
  }
  output->changes_rowid =
      std::ranges::any_of(output->assignments, [](const BoundUpdateAssignment& assignment) {
        return assignment.effective && assignment.target.rowid;
      });
  if (update.where.has_value()) {
    BindExpected<BoundExpressionId> where =
        BindExpression(*update.where, BindScope{.source_columns = true, .result_aliases = false});
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    output->where = *where;
  }
  if (value_error.has_value()) {
    return std::unexpected(RecordFailure(std::move(value_error->second)));
  }
  if (auto defaults = BindUpdateNotNullDefaults(*output); !defaults.has_value()) {
    return std::unexpected(defaults.error());
  }
  if (auto gen = BindTargetGeneratedColumns(output->target, false); !gen.has_value()) {
    return std::unexpected(gen.error());
  }
  if (auto checks = BindTargetCheckConstraints(output->target, false); !checks.has_value()) {
    return std::unexpected(checks.error());
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, false);
      !partials.has_value()) {
    return std::unexpected(partials.error());
  }
  MoveCommon(*output);
  return BoundUpdate(std::move(output));
}

BindExpected<BoundDelete> StatementBinder::RunDelete() {
  const auto& delete_statement = std::get<DeleteStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (delete_statement.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*delete_statement.with_clause); !pushed.has_value()) {
      return std::unexpected(pushed.error());
    }
  }
  BindExpected<BoundMutationTarget> target =
      ResolveMutationTarget(delete_statement.table, delete_statement.index_hint);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  if (!delete_statement.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, delete_statement.span,
                                       "RETURNING requires session execution"));
  }
  if (auto source = PublishMutationSource(*target, delete_statement.alias); !source.has_value()) {
    return std::unexpected(source.error());
  }

  auto output = std::make_unique<BoundDelete::Impl>();
  output->target = std::move(*target);
  output->target.check_source_column_begin = 0U;
  output->target.check_source_id = source_scope_.table_sources.front().id;
  if (delete_statement.where.has_value()) {
    BindExpected<BoundExpressionId> where = BindExpression(
        *delete_statement.where, BindScope{.source_columns = true, .result_aliases = false});
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    output->where = *where;
  }
  if (output->target.has_virtual_columns && !output->target.indexes.empty()) {
    if (auto gen = BindTargetGeneratedColumns(output->target, false); !gen.has_value()) {
      return std::unexpected(gen.error());
    }
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, false);
      !partials.has_value()) {
    return std::unexpected(partials.error());
  }
  MoveCommon(*output);
  return BoundDelete(std::move(output));
}

BindExpected<BoundMutationTarget> StatementBinder::ResolveMutationTarget(
    const QualifiedName& name, const IndexHint& index_hint) {
  BindExpected<DecodedNameParts> parts = NameParts(name);
  if (!parts.has_value()) {
    return std::unexpected(parts.error());
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, name.span,
                                             "no such table: " + std::string{SpanText(name.span)}));
  }
  std::optional<std::uint16_t> explicit_db;
  if (parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!explicit_db.has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, name.span,
                            "no such table: " + std::string{SpanText(name.span)}));
    }
  }
  const bool explicit_temp = explicit_db == kTempDatabaseIndex;
  const bool explicit_main = explicit_db == kMainDatabaseIndex;
  const std::string_view requested_name = parts->back();
  if (IsSchemaTableName(requested_name) ||
      (!explicit_main && IsTempSchemaTableName(requested_name))) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, name.span,
                                       "sqlite_schema mutation is not supported"));
  }
  if (explicit_temp && catalog_->FindView(requested_name, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, name.span,
                    "cannot modify " + std::string{requested_name} + " because it is a view"));
  }
  if (!explicit_db.has_value() &&
      !catalog_->FindTable(requested_name, kTempDatabaseIndex).has_value() &&
      catalog_->FindView(requested_name, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, name.span,
                    "cannot modify " + std::string{requested_name} + " because it is a view"));
  }
  const std::optional<TableId> table_id = explicit_db.has_value()
                                              ? catalog_->FindTable(requested_name, *explicit_db)
                                              : catalog_->FindTable(requested_name);
  if (!table_id.has_value()) {
    if ((!explicit_db.has_value() || explicit_main) &&
        catalog_->FindView(requested_name, SchemaScope::Main).has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, name.span,
                      "cannot modify " + std::string{requested_name} + " because it is a view"));
    }
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, name.span,
                                             "no such table: " + std::string{SpanText(name.span)}));
  }
  const CatalogTable& table = catalog_->table(*table_id);

  std::optional<RootPageId> sequence_root_page;
  if (table.autoincrement) {
    const std::optional<TableId> seq_id =
        catalog_->FindTable("sqlite_sequence", table.database_index);
    if (!seq_id.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, name.span,
                                         "sqlite_sequence table is missing"));
    }
    const CatalogTable& seq_table = catalog_->table(*seq_id);
    if (seq_table.without_rowid || seq_table.columns.size() != 2U) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, name.span,
                                         "sqlite_sequence table has an invalid schema"));
    }
    sequence_root_page = seq_table.root_page;
  }

  bool not_indexed = false;
  std::optional<IndexId> indexed_by;
  if (index_hint.kind == IndexHintKind::NotIndexed) {
    not_indexed = true;
  } else if (index_hint.kind == IndexHintKind::IndexedBy && index_hint.index_name.has_value()) {
    BindExpected<std::string> requested_index = Dequote(*index_hint.index_name);
    if (!requested_index.has_value()) {
      return std::unexpected(requested_index.error());
    }
    for (const IndexId idx_id : catalog_->table_indexes(*table_id)) {
      if (NamesEqual(catalog_->index(idx_id).name, *requested_index)) {
        indexed_by = idx_id;
        break;
      }
    }
    if (!indexed_by.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchIndex, index_hint.span,
                                               "no such index: " + *requested_index));
    }
  }

  BoundMutationTarget target{
      .table = *table_id,
      .root_page = table.root_page,
      .database_index = table.database_index,
      .table_name = table.name,
      .span = name.span,
      .rowid_alias = table.rowid_alias,
      .rowid_primary_key_conflict = table.rowid_primary_key_conflict,
      .autoincrement = table.autoincrement,
      .without_rowid = table.without_rowid,
      .strict = table.strict,
      .has_virtual_columns = table.has_virtual_columns,
      .stored_column_count = table.stored_column_count,
      .sequence_root_page = sequence_root_page,
      .not_indexed = not_indexed,
      .indexed_by = indexed_by,
  };
  target.columns.reserve(table.columns.size());
  for (std::size_t index = 0; index < table.columns.size(); ++index) {
    const CatalogColumn& column = table.columns[index];
    target.columns.push_back(BoundMutationColumn{
        .column = ColumnId{index},
        .name = column.name,
        .declared_type = column.declared_type.has_value()
                             ? std::optional<std::string_view>{*column.declared_type}
                             : std::nullopt,
        .affinity = column.affinity,
        .not_null = column.effective_not_null_conflict.has_value(),
        .not_null_conflict = column.effective_not_null_conflict.value_or(ConflictAction::Default),
        .has_default = column.default_expression.has_value(),
        .missing_record_value = column.missing_record_value,
        .rowid_alias = table.rowid_alias == ColumnId{index},
        .generated_kind = column.generated_kind,
        .storage_index = column.storage_index,
    });
  }
  const std::span<const IndexId> table_indexes = catalog_->table_indexes(*table_id);
  target.indexes.reserve(table_indexes.size());
  for (const IndexId index_id : table_indexes) {
    const CatalogIndex& index = catalog_->index(index_id);
    if (!table.without_rowid) {
      if (index.key_term_count == 0U ||
          index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
          index.terms.size() != index.key_term_count + 1U ||
          !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
        return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                           "index shape is not supported for mutation"));
      }
    } else if (index.key_term_count == 0U ||
               index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
               index.terms.size() < index.key_term_count) {
      return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                         "index shape is not supported for mutation"));
    }
    BoundIndexMaintenance maintenance{
        .index = index_id,
        .root_page = index.root_page,
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .is_primary_key = index.origin == IndexOrigin::PrimaryKey,
        .conflict_action = index.conflict_action.value_or(ConflictAction::Default),
        .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
    };
    maintenance.terms.reserve(index.terms.size());
    for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
      const CatalogIndexTerm& term = index.terms[term_index];
      if (FindRegisteredCollation(term.collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, name.span,
                                           "no such collation sequence: " + term.collation_name));
      }
      BoundIndexTerm bound_term{
          .collation_name = term.collation_name,
          .order = term.order,
      };
      if (table.without_rowid) {
        if (const auto* column = std::get_if<ColumnId>(&term.target); column != nullptr) {
          if (column->value >= table.columns.size()) {
            return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                               "index column is out of range for mutation"));
          }
          bound_term.column = *column;
        }
      } else if (term_index < index.key_term_count) {
        if (const auto* column = std::get_if<ColumnId>(&term.target); column != nullptr) {
          if (column->value >= table.columns.size()) {
            return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                               "index column is out of range for mutation"));
          }
          if (target.rowid_alias == *column) {
            bound_term.rowid = true;
          } else {
            bound_term.column = *column;
          }
        } else if (!std::holds_alternative<SchemaExpression>(term.target)) {
          return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                             "index term shape is not supported for mutation"));
        }
      } else {
        bound_term.rowid = true;
      }
      maintenance.terms.push_back(bound_term);
    }
    target.indexes.push_back(std::move(maintenance));
  }
  return target;
}

BindExpected<void> StatementBinder::PublishMutationSource(const BoundMutationTarget& target,
                                                          std::optional<SourceSpan> alias) {
  auto id = AllocateSourceId(target.span);
  if (!id.has_value()) {
    return std::unexpected(id.error());
  }
  std::optional<std::string_view> decoded_alias;
  if (alias.has_value()) {
    const std::string_view raw = SpanText(*alias);
    if (!IsQuotedToken(raw)) [[likely]] {
      decoded_alias = InternSyntaxSlice(raw);
    } else {
      auto decoded = Dequote(*alias);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      decoded_alias = InternSourceString(*decoded);
    }
  }
  const CatalogTable& table = catalog_->table(target.table);
  const std::size_t col_begin = impl_->source_columns.size();
  const auto col_begin_u32 = static_cast<std::uint32_t>(col_begin);
  const auto col_count_u32 = static_cast<std::uint32_t>(target.columns.size());
  source_scope_.states.push_back(SourceState{
      .id = *id,
      .name = table.name,
      .alias = decoded_alias,
      .effective_qualifier =
          decoded_alias.has_value() ? *decoded_alias : std::string_view{table.name},
      .table = target.table,
      .schema_table = false,
      .source_column_begin = col_begin,
      .source_column_count = target.columns.size(),
  });
  NoteSourceStateAdded(source_scope_.states.back());
  source_scope_.table_sources.push_back(BoundTableSource{
      .span = target.span,
      .id = *id,
      .table = target.table,
      .source_column_count = col_count_u32,
      .kind = BoundSourceKind::CatalogTable,
  });
  impl_->source_columns.reserve(col_begin + target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    const CatalogColumn& cat_col = catalog_->column(target.table, column.column);
    impl_->source_columns.push_back(BoundSourceColumn{
        .name = column.name,
        .collation_name = cat_col.collation_name,
        .source = *id,
        .source_column_begin = col_begin_u32,
        .catalog_table = target.table,
        .catalog_column = column.column,
        .affinity = column.affinity,
        .rowid_alias = target.rowid_alias == column.column,
        .is_virtual_column = cat_col.is_virtual(),
        .is_binary_collation = cat_col.binary_collation,
        .has_catalog_origin = false,
    });
  }
  return {};
}

BindExpected<void> StatementBinder::PublishUpsertExcludedSource(const BoundMutationTarget& target) {
  auto id = AllocateSourceId(target.span);
  if (!id.has_value()) {
    return std::unexpected(id.error());
  }
  const std::size_t col_begin = impl_->source_columns.size();
  const auto col_begin_u32 = static_cast<std::uint32_t>(col_begin);
  const auto col_count_u32 = static_cast<std::uint32_t>(target.columns.size());
  source_scope_.states.push_back(SourceState{
      .id = *id,
      .name = "excluded",
      .alias = std::nullopt,
      .effective_qualifier = "excluded",
      .table = target.table,
      .schema_table = false,
      .upsert_excluded = true,
      .source_column_begin = col_begin,
      .source_column_count = target.columns.size(),
  });
  NoteSourceStateAdded(source_scope_.states.back());
  source_scope_.table_sources.push_back(BoundTableSource{
      .span = target.span,
      .id = *id,
      .table = target.table,
      .source_column_count = col_count_u32,
      .kind = BoundSourceKind::CatalogTable,
  });
  impl_->source_columns.reserve(col_begin + target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    const CatalogColumn& cat_col = catalog_->column(target.table, column.column);
    const BoundSourceColumnId col_id{static_cast<std::uint32_t>(impl_->source_columns.size())};
    impl_->source_columns.push_back(BoundSourceColumn{
        .name = column.name,
        .collation_name = cat_col.collation_name,
        .source = *id,
        .source_column_begin = col_begin_u32,
        .catalog_table = std::nullopt,
        .catalog_column = column.column,
        .affinity = column.affinity,
        .rowid_alias = target.rowid_alias == column.column,
        .is_binary_collation = cat_col.binary_collation,
    });
    if (column.declared_type.has_value()) {
      RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
          .column = col_id,
          .declared_type = column.declared_type,
      });
    }
  }
  return {};
}

BindExpected<void> StatementBinder::ResolveUpsertConflictTarget(const UpsertClause& clause,
                                                                const BoundMutationTarget& target,
                                                                const SourceState& target_state,
                                                                BoundUpsertClause& bound_clause) {
  const std::string_view effective_target_qual =
      target_state.alias.has_value() ? *target_state.alias : target_state.name;
  const CatalogTable& table = catalog_->table(target.table);
  const UpsertQualifierStrip target_strip{
      .schema = table.schema_name,
      .qualifier = effective_target_qual,
  };
  const UpsertQualifierStrip catalog_table_strip{
      .schema = table.schema_name,
      .qualifier = table.name,
  };
  if (const auto target_where = clause.target_where; target_where.has_value()) {
    if (SyntaxExpressionHasSubquery(tree_, *target_where)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput,
                                         tree_.expression(*target_where).span,
                                         "subqueries prohibited in ON CONFLICT target WHERE"));
    }
    auto validated =
        BindExpression(*target_where, BindScope{
                                          .source_columns = true,
                                          .result_aliases = false,
                                          .aggregates = AggregatePermission::Prohibited,
                                          .windows = WindowPermission::Prohibited,
                                          .requires_value = true,
                                      });
    if (!validated.has_value()) {
      return std::unexpected(validated.error());
    }
  }

  struct TargetTermInfo {
    std::optional<ColumnId> column{};
    bool is_rowid = false;
    bool has_explicit_collation = false;
    std::string_view expr_sql{};
    std::string collation{"BINARY"};
  };
  std::vector<TargetTermInfo> terms;
  terms.reserve(clause.conflict_target.size());
  for (const IndexedTerm& term : clause.conflict_target) {
    TargetTermInfo info;
    ExpressionId unwrapped = term.expression;
    std::optional<SourceSpan> explicit_coll = term.collation;
    while (true) {
      const Expression& expr = tree_.expression(unwrapped);
      if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload);
          paren != nullptr) {
        unwrapped = paren->inner;
      } else if (const auto* collate = std::get_if<CollateExpression>(&expr.payload);
                 collate != nullptr) {
        if (!explicit_coll.has_value()) {
          explicit_coll = collate->collation;
        }
        unwrapped = collate->operand;
      } else {
        break;
      }
    }
    const Expression& inner = tree_.expression(unwrapped);
    if (const auto* ident = std::get_if<IdentifierExpression>(&inner.payload);
        ident != nullptr && !ident->name.parts.empty() && ident->name.parts.size() <= 3U) {
      BindExpected<DecodedNameParts> parts = NameParts(ident->name);
      if (!parts.has_value()) {
        return std::unexpected(parts.error());
      }
      if (parts->size() >= 2U) {
        const SourceQualification qual{
            .schema =
                parts->size() == 3U ? std::optional<std::string_view>{(*parts)[0]} : std::nullopt,
            .name = (*parts)[parts->size() - 2U],
        };
        if (!QualifiedSourceMatches(target_state, qual)) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::NoSuchColumn, inner.span,
                                "no such column: " + std::string{SpanText(inner.span)}));
        }
      }
      const std::string_view col_name = parts->back();
      if (const auto col_id = catalog_->FindColumn(target.table, col_name); col_id.has_value()) {
        info.column = *col_id;
        info.is_rowid = target.rowid_alias.has_value() && *target.rowid_alias == *col_id;
        info.collation = table.columns[col_id->value].collation_name;
        bound_clause.conflict_target_fields.push_back(BoundMutationField{
            .column = col_id,
            .rowid = info.is_rowid,
        });
      } else if (!table.without_rowid && IsRowIdName(col_name)) {
        info.is_rowid = true;
        info.column = target.rowid_alias;
        info.collation = "BINARY";
        bound_clause.conflict_target_fields.push_back(BoundMutationField{
            .column = target.rowid_alias,
            .rowid = true,
        });
      } else {
        return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, inner.span,
                                                 "no such column: " + std::string{col_name}));
      }
    } else {
      info.expr_sql = SpanText(inner.span);
    }
    if (explicit_coll.has_value()) {
      auto decoded = Dequote(*explicit_coll);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      if (FindRegisteredCollation(*decoded) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, *explicit_coll,
                                           "no such collation sequence: " + *decoded));
      }
      info.collation = std::move(*decoded);
      info.has_explicit_collation = true;
    }
    terms.push_back(std::move(info));
  }

  bool matched_target = false;
  if (!table.without_rowid && terms.size() == 1U && terms[0].is_rowid &&
      !terms[0].has_explicit_collation) {
    bound_clause.target_kind = BoundUpsertTargetKind::RowId;
    matched_target = true;
  }

  if (!matched_target) {
    for (std::size_t idx_pos = 0U; idx_pos < target.indexes.size(); ++idx_pos) {
      const CatalogIndex& idx = catalog_->index(target.indexes[idx_pos].index);
      if (!idx.unique || idx.key_term_count != terms.size()) {
        continue;
      }
      if (idx.partial_predicate.has_value()) {
        if (!clause.target_where.has_value()) {
          continue;
        }
        const SyntaxTree& def_tree = catalog_->definition(idx.partial_predicate->definition);
        const std::string_view idx_pred =
            Slice(def_tree.source(), def_tree.expression(idx.partial_predicate->expression).span)
                .value_or(Utf8View{})
                .bytes();
        const std::string_view target_pred = SpanText(tree_.expression(*clause.target_where).span);
        if (LexNormalizedUpsertSql(idx_pred, catalog_table_strip) !=
            LexNormalizedUpsertSql(target_pred, target_strip)) {
          continue;
        }
      }
      std::vector<bool> used(terms.size(), false);
      bool all_matched = true;
      for (std::size_t ii = 0U; ii < idx.key_term_count; ++ii) {
        const CatalogIndexTerm& idx_term = idx.terms[ii];
        bool found = false;
        for (std::size_t jj = 0U; jj < terms.size(); ++jj) {
          if (used[jj]) {
            continue;
          }
          if (terms[jj].has_explicit_collation &&
              !NamesEqual(idx_term.collation_name, terms[jj].collation)) {
            continue;
          }
          if (const auto* col = std::get_if<ColumnId>(&idx_term.target); col != nullptr) {
            if (terms[jj].column.has_value() && *terms[jj].column == *col) {
              used[jj] = true;
              found = true;
              break;
            }
          } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&idx_term.target);
                     expr_ref != nullptr) {
            const SyntaxTree& def_tree = catalog_->definition(expr_ref->definition);
            ExpressionId idx_unwrapped = expr_ref->expression;
            while (true) {
              const Expression& e = def_tree.expression(idx_unwrapped);
              if (const auto* p = std::get_if<ParenthesizedExpression>(&e.payload); p != nullptr) {
                idx_unwrapped = p->inner;
              } else if (const auto* c = std::get_if<CollateExpression>(&e.payload); c != nullptr) {
                idx_unwrapped = c->operand;
              } else {
                break;
              }
            }
            const std::string_view idx_expr =
                Slice(def_tree.source(), def_tree.expression(idx_unwrapped).span)
                    .value_or(Utf8View{})
                    .bytes();
            if (!terms[jj].expr_sql.empty() &&
                LexNormalizedUpsertSql(idx_expr, catalog_table_strip) ==
                    LexNormalizedUpsertSql(terms[jj].expr_sql, target_strip)) {
              used[jj] = true;
              found = true;
              break;
            }
          }
        }
        if (!found) {
          all_matched = false;
          break;
        }
      }
      if (all_matched) {
        bound_clause.target_kind = BoundUpsertTargetKind::Index;
        bound_clause.target_index = idx_pos;
        matched_target = true;
        break;
      }
    }
  }

  if (!matched_target) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, clause.span,
                    "ON CONFLICT clause does not match any PRIMARY KEY or UNIQUE constraint"));
  }
  return {};
}

BindExpected<void> StatementBinder::BindUpsertDoUpdate(const UpsertClause& clause,
                                                       const BoundMutationTarget& target,
                                                       BoundUpsertClause& bound_clause) {
  struct FlatAssignment {
    SourceSpan column;
    ExpressionId expression;
  };
  std::vector<FlatAssignment> flat_assignments;
  flat_assignments.reserve(clause.update_assignments.size());
  for (const UpdateAssignment& assignment : clause.update_assignments) {
    if (!assignment.is_column_list()) {
      flat_assignments.push_back(FlatAssignment{
          .column = assignment.column,
          .expression = assignment.expression,
      });
      continue;
    }
    if (!assignment.tuple_expressions.empty()) {
      if (assignment.tuple_expressions.size() != assignment.columns.size()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, assignment.span,
                        std::to_string(assignment.columns.size()) + " columns assigned " +
                            std::to_string(assignment.tuple_expressions.size()) + " values"));
      }
      for (std::size_t ci = 0U; ci < assignment.columns.size(); ++ci) {
        flat_assignments.push_back(FlatAssignment{
            .column = assignment.columns[ci],
            .expression = assignment.tuple_expressions[ci],
        });
      }
      continue;
    }
    if (assignment.columns.size() == 1U) {
      flat_assignments.push_back(FlatAssignment{
          .column = assignment.columns.front(),
          .expression = assignment.expression,
      });
      continue;
    }
    const Expression& unwrapped = UnparenthesizedExpression(tree_, assignment.expression);
    if (std::holds_alternative<SubqueryExpression>(unwrapped.payload)) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, assignment.span,
                      "multi-column subquery assignment requires session execution"));
    }
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, assignment.span,
                    std::to_string(assignment.columns.size()) + " columns assigned 1 values"));
  }

  bound_clause.assignments.reserve(flat_assignments.size());
  std::optional<std::size_t> missing_target;
  for (const FlatAssignment& assignment : flat_assignments) {
    auto field = LookupMutationField(target, assignment.column);
    if (!field.has_value()) {
      return std::unexpected(field.error());
    }
    BoundMutationField resolved;
    if (field->has_value()) {
      resolved = field->value();
      if (resolved.column.has_value() && resolved.column->value < target.columns.size() &&
          target.columns[resolved.column->value].generated_kind != GeneratedColumnKind::None) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, assignment.column,
                        "cannot UPDATE generated column \"" +
                            std::string{target.columns[resolved.column->value].name} + "\""));
      }
    } else if (!missing_target.has_value()) {
      missing_target = bound_clause.assignments.size();
    }
    bound_clause.assignments.push_back(BoundUpdateAssignment{
        .target = resolved,
        .expression = BoundExpressionId{0},
    });
  }
  MarkUpdateEffectiveness(bound_clause.assignments);
  const auto priority = [](const BoundMutationField& field) -> std::size_t {
    if (field.rowid) {
      return 0U;
    }
    if (!field.column.has_value()) {
      std::terminate();
    }
    return field.column->value + 1U;
  };
  std::optional<std::pair<std::size_t, BindError>> value_error;
  for (std::size_t index = 0U; index < flat_assignments.size(); ++index) {
    const FlatAssignment& assignment = flat_assignments[index];
    BoundUpdateAssignment& bound = bound_clause.assignments[index];
    BindScope scope{
        .source_columns = true,
        .result_aliases = false,
        .aggregates = AggregatePermission::Prohibited,
        .windows = WindowPermission::Prohibited,
        .requires_value = bound.effective && !missing_target.has_value(),
    };
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    auto expression = BindMutationRhs(assignment.expression, scope);
    if (!expression.has_value() && CurrentErrorRequiresValue() && scope.requires_value) {
      BindError err = TakeFailure();
      const std::size_t position = priority(bound.target);
      if (!value_error.has_value() || position < value_error->first) {
        value_error.emplace(position, std::move(err));
      }
      RestoreBindingArena(checkpoint);
      scope.requires_value = false;
      expression = BindMutationRhs(assignment.expression, scope);
    }
    if (!expression.has_value()) {
      return std::unexpected(expression.error());
    }
    bound.expression = *expression;
    if (missing_target == index) {
      auto rejected = ResolveMutationField(target, assignment.column);
      if (!rejected.has_value()) {
        return std::unexpected(rejected.error());
      }
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, assignment.column,
                                         "UPSERT DO UPDATE target changed during binding"));
    }
  }
  bound_clause.changes_rowid = std::ranges::any_of(
      bound_clause.assignments, [](const BoundUpdateAssignment& assignment) noexcept {
        return assignment.effective && assignment.target.rowid;
      });
  if (clause.update_where.has_value()) {
    BindExpected<BoundExpressionId> where =
        BindExpression(*clause.update_where, BindScope{
                                                 .source_columns = true,
                                                 .result_aliases = false,
                                                 .aggregates = AggregatePermission::Prohibited,
                                                 .windows = WindowPermission::Prohibited,
                                             });
    if (!where.has_value()) {
      return std::unexpected(where.error());
    }
    bound_clause.where = *where;
  }
  if (value_error.has_value()) {
    return std::unexpected(RecordFailure(std::move(value_error->second)));
  }
  return {};
}

BindExpected<void> StatementBinder::BindInsertUpserts(const InsertStatement& insert,
                                                      BoundInsert::Impl& output) {
  if (auto source = PublishMutationSource(output.target, insert.alias); !source.has_value()) {
    return std::unexpected(source.error());
  }
  const SourceState target_state = source_scope_.states.back();
  output.target_source_id = target_state.id;
  output.target_source_column_begin = target_state.source_column_begin;
  const std::string_view effective_target_qual =
      target_state.alias.has_value() ? *target_state.alias : target_state.name;

  // SQLite allows a target table or alias named "excluded" to shadow the excluded pseudo-table.
  std::optional<SourceState> excluded_state;
  std::optional<BoundTableSource> excluded_table_source;
  if (!NamesEqual(effective_target_qual, "excluded")) {
    if (auto excl = PublishUpsertExcludedSource(output.target); !excl.has_value()) {
      return std::unexpected(excl.error());
    }
    output.excluded_source_id = source_scope_.states.back().id;
    output.excluded_source_column_begin = source_scope_.states.back().source_column_begin;
    excluded_state = std::move(source_scope_.states.back());
    excluded_table_source = std::move(source_scope_.table_sources.back());
    source_scope_.states.pop_back();
    source_scope_.table_sources.pop_back();
  }

  output.upserts.reserve(insert.upserts.size());
  for (const UpsertClause& clause : insert.upserts) {
    BoundUpsertClause bound_clause{
        .target_kind = BoundUpsertTargetKind::CatchAll,
        .target_index = std::nullopt,
        .is_do_update = clause.is_do_update,
        .changes_rowid = false,
    };

    if (!clause.conflict_target.empty()) {
      if (auto resolved =
              ResolveUpsertConflictTarget(clause, output.target, target_state, bound_clause);
          !resolved.has_value()) {
        return std::unexpected(resolved.error());
      }
    }

    if (clause.is_do_update) {
      struct ScopedExcludedPush {
        SourceBindingScope& scope;
        std::optional<SourceState>& state;
        std::optional<BoundTableSource>& table_src;
        bool pushed = false;
        ~ScopedExcludedPush() {
          if (pushed) {
            state = std::move(scope.states.back());
            table_src = std::move(scope.table_sources.back());
            scope.states.pop_back();
            scope.table_sources.pop_back();
          }
        }
      };
      ScopedExcludedPush excluded_guard{
          .scope = source_scope_,
          .state = excluded_state,
          .table_src = excluded_table_source,
      };
      if (excluded_state.has_value() && excluded_table_source.has_value()) {
        source_scope_.states.push_back(std::move(*excluded_state));
        source_scope_.table_sources.push_back(std::move(*excluded_table_source));
        excluded_state.reset();
        excluded_table_source.reset();
        excluded_guard.pushed = true;
      }
      if (auto updated = BindUpsertDoUpdate(clause, output.target, bound_clause);
          !updated.has_value()) {
        return std::unexpected(updated.error());
      }
    }

    output.upserts.push_back(std::move(bound_clause));
  }
  return {};
}

BindExpected<std::optional<BoundMutationField>> StatementBinder::LookupMutationField(
    const BoundMutationTarget& target, SourceSpan name_span) {
  BindExpected<std::string> name = Dequote(name_span);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  const std::optional<ColumnId> column = catalog_->FindColumn(target.table, *name);
  if (column.has_value()) {
    return std::optional{BoundMutationField{
        .column = column,
        .rowid = target.rowid_alias == *column,
    }};
  }
  if (!target.without_rowid && IsRowIdName(*name)) {
    return std::optional{BoundMutationField{
        .column = target.rowid_alias,
        .rowid = true,
    }};
  }
  return std::optional<BoundMutationField>{};
}

BindExpected<BoundMutationField> StatementBinder::ResolveMutationField(
    const BoundMutationTarget& target, SourceSpan name_span) {
  auto field = LookupMutationField(target, name_span);
  if (!field.has_value()) {
    return std::unexpected(field.error());
  }
  if (field->has_value()) {
    return field->value();
  }
  auto name = Dequote(name_span);
  if (!name.has_value()) {
    return std::unexpected(name.error());
  }
  return std::unexpected(
      SchemaLookupError(BindErrorCode::NoSuchColumn, name_span, "no such column: " + *name));
}

bool StatementBinder::SameMutationField(const BoundMutationField& left,
                                        const BoundMutationField& right) noexcept {
  if (left.rowid || right.rowid) {
    return left.rowid && right.rowid;
  }
  return left.column == right.column;
}

void StatementBinder::MarkInsertEffectiveness(std::span<BoundInsertValue> values) noexcept {
  for (std::size_t current = 0; current < values.size(); ++current) {
    if (values[current].target.rowid) {
      for (std::size_t prior = 0; prior < current; ++prior) {
        if (SameMutationField(values[prior].target, values[current].target)) {
          values[prior].effective = false;
        }
      }
      continue;
    }
    for (std::size_t prior = 0; prior < current; ++prior) {
      if (SameMutationField(values[prior].target, values[current].target)) {
        values[current].effective = false;
        break;
      }
    }
  }
}

void StatementBinder::MarkInsertTargetEffectiveness(
    std::span<BoundInsertTargetField> fields) noexcept {
  for (std::size_t current = 0; current < fields.size(); ++current) {
    if (fields[current].target.rowid) {
      for (std::size_t prior = 0; prior < current; ++prior) {
        if (SameMutationField(fields[prior].target, fields[current].target)) {
          fields[prior].effective = false;
        }
      }
      continue;
    }
    for (std::size_t prior = 0; prior < current; ++prior) {
      if (SameMutationField(fields[prior].target, fields[current].target)) {
        fields[current].effective = false;
        break;
      }
    }
  }
}

void StatementBinder::MarkUpdateEffectiveness(
    std::span<BoundUpdateAssignment> assignments) noexcept {
  for (std::size_t current = 0; current < assignments.size(); ++current) {
    for (std::size_t prior = 0; prior < current; ++prior) {
      if (SameMutationField(assignments[prior].target, assignments[current].target)) {
        assignments[prior].effective = false;
      }
    }
  }
}

}  // namespace modern_sqlite::binder_detail
