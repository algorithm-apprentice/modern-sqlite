#include "modern_sqlite/syntax/parser.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindSelectResult StatementBinder::RunSelect() {
  if (!std::holds_alternative<SelectStatement>(tree_.statement())) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "syntax tree is not a SELECT statement"));
  }
  const auto& select = std::get<SelectStatement>(tree_.statement());
  if (!ValidateTree(select)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, select.span,
                                       "syntax tree contains an invalid reference"));
  }
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  if (auto bound = BindQueryWithSourceTypeInfo(select, true); !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<BoundTableSource>{}.swap(source_scope_.table_sources);
  return BoundSelect(std::move(owned_impl_));
}

BindStatementResult StatementBinder::RunStatement() {
  if (std::holds_alternative<SelectStatement>(tree_.statement())) {
    BindSelectResult select = RunSelect();
    if (!select.has_value()) {
      return std::unexpected(std::move(select.error()));
    }
    return BoundStatement{std::in_place_type<BoundSelect>, std::move(*select)};
  }
  if (std::holds_alternative<InsertStatement>(tree_.statement())) {
    BindExpected<BoundInsert> insert = RunInsert();
    if (!insert.has_value()) {
      return std::unexpected(std::move(insert.error()));
    }
    return BoundStatement{std::in_place_type<BoundInsert>, std::move(*insert)};
  }
  if (std::holds_alternative<UpdateStatement>(tree_.statement())) {
    BindExpected<BoundUpdate> update = RunUpdate();
    if (!update.has_value()) {
      return std::unexpected(std::move(update.error()));
    }
    return BoundStatement{std::in_place_type<BoundUpdate>, std::move(*update)};
  }
  if (std::holds_alternative<DeleteStatement>(tree_.statement())) {
    BindExpected<BoundDelete> delete_statement = RunDelete();
    if (!delete_statement.has_value()) {
      return std::unexpected(std::move(delete_statement.error()));
    }
    return BoundStatement{std::in_place_type<BoundDelete>, std::move(*delete_statement)};
  }
  if (const auto* create_table = std::get_if<CreateTableStatement>(&tree_.statement());
      create_table != nullptr) {
    if (create_table->as_query.has_value()) {
      BindExpected<BoundCreateTableAsSelect> ctas = RunCreateTableAsSelect();
      if (!ctas.has_value()) {
        return std::unexpected(std::move(ctas.error()));
      }
      return BoundStatement{std::in_place_type<BoundCreateTableAsSelect>, std::move(*ctas)};
    }
    BindExpected<BoundCreateTable> create = RunCreateTable();
    if (!create.has_value()) {
      return std::unexpected(std::move(create.error()));
    }
    return BoundStatement{std::in_place_type<BoundCreateTable>, std::move(*create)};
  }
  if (std::holds_alternative<CreateIndexStatement>(tree_.statement())) {
    BindExpected<BoundCreateIndex> create = RunCreateIndex();
    if (!create.has_value()) {
      return std::unexpected(std::move(create.error()));
    }
    return BoundStatement{std::in_place_type<BoundCreateIndex>, std::move(*create)};
  }
  if (std::holds_alternative<CreateViewStatement>(tree_.statement())) {
    BindExpected<BoundSchemaDdl> view = RunCreateView();
    if (!view.has_value()) {
      return std::unexpected(std::move(view.error()));
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*view)};
  }
  if (std::holds_alternative<CreateTriggerStatement>(tree_.statement())) {
    BindExpected<BoundSchemaDdl> trigger = RunCreateTrigger();
    if (!trigger.has_value()) {
      return std::unexpected(std::move(trigger.error()));
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*trigger)};
  }
  if (std::holds_alternative<CreateVirtualTableStatement>(tree_.statement())) {
    BindExpected<BoundCreateVirtualTable> vtab = RunCreateVirtualTable();
    if (!vtab.has_value()) {
      return std::unexpected(std::move(vtab.error()));
    }
    return BoundStatement{std::in_place_type<BoundCreateVirtualTable>, std::move(*vtab)};
  }
  if (const auto* drop = std::get_if<DropStatement>(&tree_.statement()); drop != nullptr) {
    if (drop->kind == DropObjectKind::Table || drop->kind == DropObjectKind::Index) {
      BindExpected<BoundDropObject> dropped =
          drop->kind == DropObjectKind::Table ? RunDropTable() : RunDropIndex();
      if (!dropped.has_value()) {
        return std::unexpected(std::move(dropped.error()));
      }
      return BoundStatement{std::in_place_type<BoundDropObject>, std::move(*dropped)};
    }
    BindExpected<BoundSchemaDdl> ddl =
        drop->kind == DropObjectKind::View ? RunDropView() : RunDropTrigger();
    if (!ddl.has_value()) {
      return std::unexpected(std::move(ddl.error()));
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*ddl)};
  }
  if (std::holds_alternative<ReindexStatement>(tree_.statement())) {
    BindExpected<BoundReindex> reindex = RunReindex();
    if (!reindex.has_value()) {
      return std::unexpected(std::move(reindex.error()));
    }
    return BoundStatement{std::in_place_type<BoundReindex>, std::move(*reindex)};
  }
  if (std::holds_alternative<PragmaStatement>(tree_.statement())) {
    BindExpected<BoundPragma> pragma = RunPragma();
    if (!pragma.has_value()) {
      return std::unexpected(std::move(pragma.error()));
    }
    return BoundStatement{std::in_place_type<BoundPragma>, std::move(*pragma)};
  }
  if (std::holds_alternative<AlterTableStatement>(tree_.statement())) {
    BindExpected<BoundAlterTable> alter = RunAlterTable();
    if (!alter.has_value()) {
      return std::unexpected(std::move(alter.error()));
    }
    return BoundStatement{std::in_place_type<BoundAlterTable>, std::move(*alter)};
  }
  if (std::holds_alternative<AnalyzeStatement>(tree_.statement())) {
    BindExpected<BoundAnalyze> analyze = RunAnalyze();
    if (!analyze.has_value()) {
      return std::unexpected(std::move(analyze.error()));
    }
    return BoundStatement{std::in_place_type<BoundAnalyze>, std::move(*analyze)};
  }
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(std::move(environment.error()));
  }
  if (const auto* begin = std::get_if<BeginTransactionStatement>(&tree_.statement());
      begin != nullptr) {
    return BoundStatement{BoundBeginTransaction{.mode = begin->mode}};
  }
  if (const auto* commit = std::get_if<CommitTransactionStatement>(&tree_.statement());
      commit != nullptr) {
    return BoundStatement{BoundCommitTransaction{.syntax = commit->syntax}};
  }
  if (std::holds_alternative<RollbackTransactionStatement>(tree_.statement())) {
    return BoundStatement{BoundRollbackTransaction{}};
  }
  if (const auto* savepoint = std::get_if<SavepointStatement>(&tree_.statement());
      savepoint != nullptr) {
    BindExpected<std::string> name = Dequote(savepoint->name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    return BoundStatement{BoundSavepoint{.name = std::move(*name)}};
  }
  if (const auto* release = std::get_if<ReleaseSavepointStatement>(&tree_.statement());
      release != nullptr) {
    BindExpected<std::string> name = Dequote(release->name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    return BoundStatement{BoundReleaseSavepoint{.name = std::move(*name)}};
  }
  if (const auto* rollback = std::get_if<RollbackToSavepointStatement>(&tree_.statement());
      rollback != nullptr) {
    BindExpected<std::string> name = Dequote(rollback->name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    return BoundStatement{BoundRollbackToSavepoint{.name = std::move(*name)}};
  }
  if (const auto* attach = std::get_if<AttachDatabaseStatement>(&tree_.statement());
      attach != nullptr) {
    BindExpected<std::string> schema_name = Dequote(attach->schema_name);
    if (!schema_name.has_value()) {
      return std::unexpected(std::move(schema_name.error()));
    }
    const Expression& expr = tree_.expression(attach->file_expression);
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
        lit != nullptr && lit->kind == LiteralKind::String) {
      auto decoded = Dequote(lit->token);
      if (!decoded.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                           "invalid ATTACH database path literal"));
      }
      return BoundStatement{BoundAttachDatabase{
          .literal_path = std::move(*decoded),
          .schema_name = std::move(*schema_name),
      }};
    }
    std::string select_sql = "SELECT ";
    select_sql.append(SpanText(expr.span));
    auto parsed = ParseOne(Utf8View{select_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                         "invalid ATTACH filename expression"));
    }
    auto bound_query = BindStatement(std::move(*parsed->tree), catalog_, environment_, options_);
    if (!bound_query.has_value()) {
      return std::unexpected(std::move(bound_query.error()));
    }
    auto* sel = std::get_if<BoundSelect>(&*bound_query);
    if (sel == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                         "ATTACH filename must be a scalar expression"));
    }
    std::vector<std::optional<std::string>> param_names;
    param_names.reserve(sel->parameters().size());
    for (const BoundParameter& param : sel->parameters()) {
      param_names.push_back(param.name);
    }
    return BoundStatement{BoundAttachDatabase{
        .path_query = std::move(*sel),
        .parameter_names = std::move(param_names),
        .schema_name = std::move(*schema_name),
    }};
  }
  if (const auto* detach = std::get_if<DetachDatabaseStatement>(&tree_.statement());
      detach != nullptr) {
    BindExpected<std::string> schema_name = Dequote(detach->schema_name);
    if (!schema_name.has_value()) {
      return std::unexpected(std::move(schema_name.error()));
    }
    return BoundStatement{BoundDetachDatabase{.schema_name = std::move(*schema_name)}};
  }
  if (const auto* vacuum = std::get_if<VacuumStatement>(&tree_.statement()); vacuum != nullptr) {
    std::uint16_t db_index = kMainDatabaseIndex;
    std::string schema_name{catalog_->schema_name()};
    if (vacuum->schema_name.has_value()) {
      BindExpected<std::string> decoded_schema = Dequote(*vacuum->schema_name);
      if (!decoded_schema.has_value()) {
        return std::unexpected(std::move(decoded_schema.error()));
      }
      const auto resolved = catalog_->FindSchemaDatabaseIndex(*decoded_schema);
      if (!resolved.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchTable, *vacuum->schema_name,
                                           "unknown database " + *decoded_schema));
      }
      db_index = *resolved;
      const auto canonical = catalog_->SchemaNameForDatabase(db_index);
      schema_name = canonical.has_value() ? std::string{*canonical} : std::move(*decoded_schema);
    }
    if (!vacuum->into_expression.has_value()) {
      return BoundStatement{BoundVacuum{
          .database_index = db_index,
          .schema_name = std::move(schema_name),
          .has_into = false,
      }};
    }
    const Expression& expr = tree_.expression(*vacuum->into_expression);
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
        lit != nullptr && lit->kind == LiteralKind::String) {
      auto decoded = Dequote(lit->token);
      if (!decoded.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                           "invalid VACUUM INTO filename literal"));
      }
      return BoundStatement{BoundVacuum{
          .database_index = db_index,
          .schema_name = std::move(schema_name),
          .has_into = true,
          .into_literal_path = std::move(*decoded),
      }};
    }
    std::string select_sql = "SELECT ";
    select_sql.append(SpanText(expr.span));
    auto parsed = ParseOne(Utf8View{select_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                         "invalid VACUUM INTO filename expression"));
    }
    auto bound_query = BindStatement(std::move(*parsed->tree), catalog_, environment_, options_);
    if (!bound_query.has_value()) {
      return std::unexpected(std::move(bound_query.error()));
    }
    auto* sel = std::get_if<BoundSelect>(&*bound_query);
    if (sel == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, expr.span,
                                         "VACUUM INTO filename must be a scalar expression"));
    }
    std::vector<std::optional<std::string>> param_names;
    param_names.reserve(sel->parameters().size());
    for (const BoundParameter& param : sel->parameters()) {
      param_names.push_back(param.name);
    }
    return BoundStatement{BoundVacuum{
        .database_index = db_index,
        .schema_name = std::move(schema_name),
        .has_into = true,
        .into_path_query = std::move(*sel),
        .parameter_names = std::move(param_names),
    }};
  }
  const SourceSpan span =
      std::visit([](const auto& statement) { return statement.span; }, tree_.statement());
  return std::unexpected(
      BinderError(BindErrorCode::UnsupportedFeature, span, "statement execution is not supported"));
}

BindExpected<BoundInsert> StatementBinder::RunInsert() {
  const auto& insert = std::get<InsertStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (insert.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*insert.with_clause); !pushed.has_value()) {
      return std::unexpected(std::move(pushed.error()));
    }
  }
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(insert.table);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (!insert.upserts.empty() || !insert.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, insert.span,
                                       "UPSERT and RETURNING require session execution"));
  }

  auto output = std::make_unique<BoundInsert::Impl>();
  output->target = std::move(*target);
  output->conflict = (insert.conflict == ConflictAction::Default && trigger_context_ != nullptr)
                         ? trigger_context_->conflict_override
                         : insert.conflict;
  output->explicit_columns = !insert.columns.empty();
  if (std::holds_alternative<InsertDefaultValuesSource>(insert.source)) {
    if (!insert.columns.empty()) {
      return std::unexpected(
          BinderError(BindErrorCode::ColumnCountMismatch, insert.span,
                      "0 values for " + std::to_string(insert.columns.size()) + " columns"));
    }
    output->default_values = true;
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(std::move(defaults.error()));
    }
    if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
      return std::unexpected(std::move(checks.error()));
    }
    if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
        !partials.has_value()) {
      return std::unexpected(std::move(partials.error()));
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
    if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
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
      return std::unexpected(std::move(bound_select.error()));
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
        return std::unexpected(std::move(field.error()));
      }
      if (!insert.columns.empty()) {
        if (auto ok = check_not_generated_insert(*field, insert.columns[index]); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
      output->target_fields.push_back(BoundInsertTargetField{.target = *field});
    }
    MarkInsertTargetEffectiveness(output->target_fields);
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(std::move(defaults.error()));
    }
    if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
      return std::unexpected(std::move(checks.error()));
    }
    if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
        !partials.has_value()) {
      return std::unexpected(std::move(partials.error()));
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
      return std::unexpected(std::move(field.error()));
    }
    if (!insert.columns.empty()) {
      if (auto ok = check_not_generated_insert(*field, insert.columns[index]); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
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
      return std::unexpected(std::move(expression.error()));
    }
    bound.expression = *expression;
  }
  if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
    return std::unexpected(std::move(defaults.error()));
  }
  if (auto gen = BindTargetGeneratedColumns(output->target, true); !gen.has_value()) {
    return std::unexpected(std::move(gen.error()));
  }
  if (auto checks = BindTargetCheckConstraints(output->target, true); !checks.has_value()) {
    return std::unexpected(std::move(checks.error()));
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, true);
      !partials.has_value()) {
    return std::unexpected(std::move(partials.error()));
  }
  MoveCommon(*output);
  return BoundInsert(std::move(output));
}

BindExpected<BoundUpdate> StatementBinder::RunUpdate() {
  const auto& update = std::get<UpdateStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (update.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*update.with_clause); !pushed.has_value()) {
      return std::unexpected(std::move(pushed.error()));
    }
  }
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(update.table, update.index_hint);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (!update.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, update.span,
                                       "RETURNING requires session execution"));
  }
  if (auto source = PublishMutationSource(*target); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }

  auto output = std::make_unique<BoundUpdate::Impl>();
  output->target = std::move(*target);
  output->conflict = (update.conflict == ConflictAction::Default && trigger_context_ != nullptr)
                         ? trigger_context_->conflict_override
                         : update.conflict;
  output->target.check_source_column_begin = 0U;
  output->target.check_source_id = source_scope_.table_sources.front().id;
  output->assignments.reserve(update.assignments.size());
  std::optional<std::size_t> missing_target;
  for (const UpdateAssignment& assignment : update.assignments) {
    auto field = LookupMutationField(output->target, assignment.column);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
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
  for (std::size_t index = 0; index < update.assignments.size(); ++index) {
    const UpdateAssignment& assignment = update.assignments[index];
    BoundUpdateAssignment& bound = output->assignments[index];
    BindScope scope{
        .source_columns = true,
        .result_aliases = false,
        .requires_value = bound.effective && !missing_target.has_value(),
    };
    const BindingArenaCheckpoint checkpoint = SaveBindingArena();
    auto expression = BindMutationRhs(assignment.expression, scope);
    if (!expression.has_value() && expression.error().value_requirement && scope.requires_value) {
      const std::size_t position = priority(bound.target);
      if (!value_error.has_value() || position < value_error->first) {
        value_error.emplace(position, std::move(expression.error()));
      }
      RestoreBindingArena(checkpoint);
      scope.requires_value = false;
      expression = BindMutationRhs(assignment.expression, scope);
    }
    if (!expression.has_value()) {
      return std::unexpected(std::move(expression.error()));
    }
    bound.expression = *expression;
    if (missing_target == index) {
      auto rejected = ResolveMutationField(output->target, assignment.column);
      if (!rejected.has_value()) {
        return std::unexpected(std::move(rejected.error()));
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
      return std::unexpected(std::move(where.error()));
    }
    output->where = *where;
  }
  if (value_error.has_value()) {
    return std::unexpected(std::move(value_error->second));
  }
  if (auto defaults = BindUpdateNotNullDefaults(*output); !defaults.has_value()) {
    return std::unexpected(std::move(defaults.error()));
  }
  if (auto gen = BindTargetGeneratedColumns(output->target, false); !gen.has_value()) {
    return std::unexpected(std::move(gen.error()));
  }
  if (auto checks = BindTargetCheckConstraints(output->target, false); !checks.has_value()) {
    return std::unexpected(std::move(checks.error()));
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, false);
      !partials.has_value()) {
    return std::unexpected(std::move(partials.error()));
  }
  MoveCommon(*output);
  return BoundUpdate(std::move(output));
}

BindExpected<BoundDelete> StatementBinder::RunDelete() {
  const auto& delete_statement = std::get<DeleteStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  const ScopedCteRestore restore_cte{.active = active_cte_scope_, .previous = active_cte_scope_};
  if (delete_statement.with_clause.has_value()) {
    if (auto pushed = PushCteScope(*delete_statement.with_clause); !pushed.has_value()) {
      return std::unexpected(std::move(pushed.error()));
    }
  }
  BindExpected<BoundMutationTarget> target =
      ResolveMutationTarget(delete_statement.table, delete_statement.index_hint);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (!delete_statement.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, delete_statement.span,
                                       "RETURNING requires session execution"));
  }
  if (auto source = PublishMutationSource(*target); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }

  auto output = std::make_unique<BoundDelete::Impl>();
  output->target = std::move(*target);
  output->target.check_source_column_begin = 0U;
  output->target.check_source_id = source_scope_.table_sources.front().id;
  if (delete_statement.where.has_value()) {
    BindExpected<BoundExpressionId> where = BindExpression(
        *delete_statement.where, BindScope{.source_columns = true, .result_aliases = false});
    if (!where.has_value()) {
      return std::unexpected(std::move(where.error()));
    }
    output->where = *where;
  }
  if (output->target.has_virtual_columns && !output->target.indexes.empty()) {
    if (auto gen = BindTargetGeneratedColumns(output->target, false); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
  }
  if (auto partials = BindTargetPartialIndexPredicates(output->target, false);
      !partials.has_value()) {
    return std::unexpected(std::move(partials.error()));
  }
  MoveCommon(*output);
  return BoundDelete(std::move(output));
}

BindExpected<BoundCreateTable> StatementBinder::RunCreateTable() {
  const auto& table = std::get<CreateTableStatement>(tree_.statement());
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(std::move(initialized.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(table.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, table.name.span, "invalid table name"));
  }
  std::uint16_t target_db_index = kMainDatabaseIndex;
  std::string target_schema_name{catalog_->schema_name()};
  if (table.temporary) {
    if (parts->size() == 2U && !IsTempSchemaName(parts->front())) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, table.name.span,
                                         "temporary table name must be unqualified"));
    }
    target_db_index = kTempDatabaseIndex;
    target_schema_name = "temp";
  } else if (parts->size() == 2U) {
    const auto resolved_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!resolved_db.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, table.name.span,
                                               "unknown database " + std::string{parts->front()}));
    }
    target_db_index = *resolved_db;
    const auto sname = catalog_->SchemaNameForDatabase(target_db_index);
    target_schema_name = sname.has_value() ? std::string{*sname} : std::string{parts->front()};
  }
  const std::string_view table_name = parts->back();
  if (HasSqlitePrefix(table_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::ObjectNameReserved, table.name.span,
                          "object name reserved for internal use: " + std::string{table_name}));
  }
  if (catalog_->FindIndex(table_name, target_db_index).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::TableAlreadyExists, table.name.span,
                          "there is already an index named " + std::string{table_name}));
  }

  auto output = std::make_unique<BoundCreateTable::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->database_index = target_db_index;
  output->schema_name = target_schema_name;
  output->table_name = std::string{table_name};
  output->if_not_exists = table.if_not_exists;
  const bool conflict_view = (target_db_index == kMainDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Main).has_value()) ||
                             (target_db_index == kTempDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Temp).has_value());
  const bool conflict_vtab =
      target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(table_name).has_value();
  if (catalog_->FindTable(table_name, target_db_index).has_value() || conflict_view ||
      conflict_vtab) {
    if (!table.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::TableAlreadyExists, table.name.span,
                            "table " + std::string{table_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateTable(std::move(output));
  }

  if (table.without_rowid) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, table.span,
                                       "CREATE TABLE shape is not supported"));
  }

  const std::size_t retained_begin = table.name.parts.back().begin().value();
  const std::size_t retained_end = table.span.end().value();
  output->canonical_sql = "CREATE TABLE ";
  output->canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  output->columns.reserve(table.columns.size());

  std::vector<std::string> column_names;
  column_names.reserve(table.columns.size());
  std::vector<std::string> column_collations;
  column_collations.reserve(table.columns.size());
  std::vector<bool> column_not_null(table.columns.size(), false);
  std::vector<bool> column_is_generated(table.columns.size(), false);
  std::vector<std::optional<ExpressionId>> column_generated_expr(table.columns.size());
  std::size_t non_generated_count = 0;
  for (std::size_t index = 0; index < table.columns.size(); ++index) {
    const ColumnDefinition& column = table.columns[index];
    BindExpected<std::string> column_name = Dequote(column.name);
    if (!column_name.has_value()) {
      return std::unexpected(std::move(column_name.error()));
    }
    if (std::ranges::any_of(column_names, [&column_name](const std::string& existing) {
          return NamesEqual(existing, *column_name);
        })) {
      return std::unexpected(BinderError(BindErrorCode::DuplicateColumn, column.name,
                                         "duplicate column name: " + *column_name));
    }
    column_names.push_back(*column_name);

    std::optional<std::string> declared_type;
    if (column.type_name.has_value()) {
      BindExpected<std::string> decoded_type = Dequote(*column.type_name);
      if (!decoded_type.has_value()) {
        return std::unexpected(std::move(decoded_type.error()));
      }
      declared_type = std::move(*decoded_type);
    }
    TypeAffinity affinity = TypeAffinity::Blob;
    if (table.strict) {
      if (!declared_type.has_value()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, column.name,
                        "missing datatype for " + std::string{table_name} + "." + *column_name));
      }
      if (NamesEqual(*declared_type, "INT") || NamesEqual(*declared_type, "INTEGER")) {
        affinity = TypeAffinity::Integer;
      } else if (NamesEqual(*declared_type, "REAL")) {
        affinity = TypeAffinity::Real;
      } else if (NamesEqual(*declared_type, "TEXT")) {
        affinity = TypeAffinity::Text;
      } else if (NamesEqual(*declared_type, "BLOB") || NamesEqual(*declared_type, "ANY")) {
        affinity = TypeAffinity::Blob;
      } else {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, *column.type_name,
                                           "unknown datatype for " + std::string{table_name} + "." +
                                               *column_name + ": \"" + *declared_type + "\""));
      }
    } else {
      affinity = DetermineTypeAffinity(declared_type.has_value()
                                           ? std::optional<std::string_view>{*declared_type}
                                           : std::nullopt);
    }
    bool not_null = false;
    std::string collation_name = "BINARY";
    std::optional<SourceSpan> default_expression;
    for (const ColumnConstraint& constraint : column.constraints) {
      if (std::holds_alternative<NullColumnConstraint>(constraint.payload)) {
        continue;
      }
      if (std::holds_alternative<NotNullColumnConstraint>(constraint.payload)) {
        not_null = true;
        continue;
      }
      if (const auto* collate = std::get_if<CollateColumnConstraint>(&constraint.payload);
          collate != nullptr) {
        BindExpected<std::string> decoded = Dequote(collate->collation);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        if (FindRegisteredCollation(*decoded) == nullptr) {
          return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, collate->collation,
                                             "no such collation sequence: " + *decoded));
        }
        collation_name = std::move(*decoded);
        continue;
      }
      if (const auto* default_constraint =
              std::get_if<DefaultColumnConstraint>(&constraint.payload);
          default_constraint != nullptr) {
        if (column_is_generated[index]) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "cannot use DEFAULT on a generated column"));
        }
        auto validated = ValidateCreateDefault(default_constraint->expression, *column_name);
        if (!validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        default_expression = tree_.expression(default_constraint->expression).span;
        continue;
      }
      if (const auto* generated = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
          generated != nullptr) {
        if (column_is_generated[index] || default_expression.has_value()) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "error in generated column \"" + *column_name + "\""));
        }
        column_is_generated[index] = true;
        column_generated_expr[index] = generated->expression;
        continue;
      }
      if (std::holds_alternative<PrimaryKeyColumnConstraint>(constraint.payload) ||
          std::holds_alternative<UniqueColumnConstraint>(constraint.payload) ||
          std::holds_alternative<CheckColumnConstraint>(constraint.payload) ||
          std::holds_alternative<ForeignKeyColumnConstraint>(constraint.payload) ||
          std::holds_alternative<DeferrableColumnConstraint>(constraint.payload)) {
        continue;
      }
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, constraint.span,
                                         "column constraint is not supported"));
    }
    if (!column_is_generated[index]) {
      ++non_generated_count;
    }

    column_collations.push_back(std::move(collation_name));
    column_not_null[index] = not_null;
    output->columns.push_back(BoundCreateColumn{
        .column = ColumnId{index},
        .name = std::move(*column_name),
        .declared_type = std::move(declared_type),
        .affinity = affinity,
        .not_null = not_null,
        .default_expression = default_expression,
        .rowid_alias = false,
    });
  }

  struct PendingAutoIndex {
    std::string name;
    bool is_primary_key = false;
    ConflictAction conflict = ConflictAction::Default;
    std::vector<BoundCreateIndexTerm> terms;
  };
  std::vector<PendingAutoIndex> pending_indexes;
  bool primary_seen = false;
  std::optional<ColumnId> rowid_alias;
  bool autoincrement = false;

  const auto add_auto_index = [&](bool is_pk, ConflictAction conflict,
                                  std::vector<BoundCreateIndexTerm> terms,
                                  SourceSpan span) -> BindExpected<void> {
    for (PendingAutoIndex& existing : pending_indexes) {
      if (existing.terms.size() != terms.size()) {
        continue;
      }
      bool same = true;
      for (std::size_t t = 0; t < terms.size(); ++t) {
        if (existing.terms[t].column != terms[t].column ||
            !NamesEqual(existing.terms[t].collation_name, terms[t].collation_name)) {
          same = false;
          break;
        }
      }
      if (!same) {
        continue;
      }
      if (existing.conflict == ConflictAction::Default) {
        existing.conflict = conflict;
      } else if (conflict != ConflictAction::Default && conflict != existing.conflict) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, span,
                        "conflicting ON CONFLICT clauses on equivalent constraints"));
      }
      if (is_pk) {
        existing.is_primary_key = true;
      }
      return {};
    }
    const std::size_t ordinal = pending_indexes.size() + 1U;
    pending_indexes.push_back(PendingAutoIndex{
        .name = "sqlite_autoindex_" + std::string{table_name} + "_" + std::to_string(ordinal),
        .is_primary_key = is_pk,
        .conflict = conflict,
        .terms = std::move(terms),
    });
    return {};
  };

  const auto resolve_constraint_term =
      [&](const IndexedTerm& term) -> BindExpected<BoundCreateIndexTerm> {
    ExpressionId expr_id = term.expression;
    std::optional<SourceSpan> collation_span = term.collation;
    while (true) {
      const Expression& expr = tree_.expression(expr_id);
      if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload);
          paren != nullptr) {
        expr_id = paren->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expr.payload); collate != nullptr) {
        if (!collation_span.has_value()) {
          collation_span = collate->collation;
        }
        expr_id = collate->operand;
        continue;
      }
      break;
    }
    const Expression& expr = tree_.expression(expr_id);
    std::optional<std::string> col_name;
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
      BindExpected<DecodedNameParts> col_parts = NameParts(ident->name);
      if (!col_parts.has_value()) {
        return std::unexpected(std::move(col_parts.error()));
      }
      if (col_parts->size() != 1U) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, term.span,
                        "qualified column names are not allowed in constraints"));
      }
      col_name = std::string{col_parts->front()};
    } else if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
               lit != nullptr && lit->kind == LiteralKind::String) {
      BindExpected<std::string> decoded = Dequote(lit->token);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      col_name = std::move(*decoded);
    } else {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, term.span,
                                         "expressions prohibited in PRIMARY KEY and UNIQUE"));
    }
    std::optional<ColumnId> col_id;
    for (std::size_t idx = 0; idx < column_names.size(); ++idx) {
      if (NamesEqual(column_names[idx], *col_name)) {
        col_id = ColumnId{idx};
        break;
      }
    }
    if (!col_id.has_value()) {
      return std::unexpected(
          BinderError(BindErrorCode::NoSuchColumn, term.span, "no such column: " + *col_name));
    }
    std::string collation = column_collations[col_id->value];
    if (collation_span.has_value()) {
      BindExpected<std::string> decoded = Dequote(*collation_span);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      if (FindRegisteredCollation(*decoded) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, *collation_span,
                                           "no such collation sequence: " + *decoded));
      }
      collation = std::move(*decoded);
    }
    return BoundCreateIndexTerm{
        .column = *col_id,
        .affinity = output->columns[col_id->value].affinity,
        .collation_name = std::move(collation),
        .order = term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
        .rowid = false,
    };
  };

  const auto register_primary = [&](std::vector<BoundCreateIndexTerm> terms,
                                    ConflictAction conflict, bool has_autoinc,
                                    std::optional<ColumnId> possible_alias, bool declared_desc,
                                    SourceSpan span) -> BindExpected<void> {
    if (primary_seen) {
      return std::unexpected(
          BinderError(BindErrorCode::DuplicateColumn, span,
                      "table \"" + std::string{table_name} + "\" has more than one primary key"));
    }
    primary_seen = true;
    for (const BoundCreateIndexTerm& term : terms) {
      if (column_is_generated[term.column.value]) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, span,
                                           "generated columns cannot be part of the PRIMARY KEY"));
      }
    }
    bool is_rowid_alias = false;
    if (possible_alias.has_value() && terms.size() == 1U && !declared_desc) {
      const BoundCreateColumn& col = output->columns[possible_alias->value];
      is_rowid_alias = col.declared_type.has_value() && NamesEqual(*col.declared_type, "INTEGER");
    }
    if (has_autoinc && !is_rowid_alias) {
      return std::unexpected(
          BinderError(BindErrorCode::InvalidInput, span,
                      "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY"));
    }
    if (is_rowid_alias) {
      rowid_alias = *possible_alias;
      autoincrement = has_autoinc;
      output->columns[possible_alias->value].rowid_alias = true;
      return {};
    }
    if (table.strict) {
      for (const BoundCreateIndexTerm& term : terms) {
        column_not_null[term.column.value] = true;
        output->columns[term.column.value].not_null = true;
      }
    }
    return add_auto_index(true, conflict, std::move(terms), span);
  };

  for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
    for (const ColumnConstraint& constraint : table.columns[col_idx].constraints) {
      if (const auto* key = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
          key != nullptr) {
        std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
            .column = ColumnId{col_idx},
            .affinity = output->columns[col_idx].affinity,
            .collation_name = column_collations[col_idx],
            .order =
                key->order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
            .rowid = false,
        }};
        if (auto ok = register_primary(std::move(terms), key->conflict, key->autoincrement,
                                       ColumnId{col_idx}, key->order == SortOrder::Descending,
                                       constraint.span);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* unique = std::get_if<UniqueColumnConstraint>(&constraint.payload);
                 unique != nullptr) {
        std::vector<BoundCreateIndexTerm> terms{BoundCreateIndexTerm{
            .column = ColumnId{col_idx},
            .affinity = output->columns[col_idx].affinity,
            .collation_name = column_collations[col_idx],
            .order = SortOrder::Ascending,
            .rowid = false,
        }};
        if (auto ok = add_auto_index(false, unique->conflict, std::move(terms), constraint.span);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                 check != nullptr) {
        if (auto ok = ValidateCreateCheckExpression(check->expression, column_names);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      } else if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&constraint.payload);
                 fk != nullptr) {
        auto parent_table = Dequote(fk->clause.parent_table);
        if (!parent_table.has_value()) {
          return std::unexpected(std::move(parent_table.error()));
        }
        if (!fk->clause.parent_columns.empty() && fk->clause.parent_columns.size() != 1U) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "foreign key on " + column_names[col_idx] +
                                                 " should reference only one column of table " +
                                                 *parent_table));
        }
        for (const SourceSpan col_span : fk->clause.parent_columns) {
          auto pcol = Dequote(col_span);
          if (!pcol.has_value()) {
            return std::unexpected(std::move(pcol.error()));
          }
        }
      }
    }
  }

  for (const TableConstraint& constraint : table.constraints) {
    if (const auto* primary = std::get_if<PrimaryKeyTableConstraint>(&constraint.payload);
        primary != nullptr) {
      std::vector<BoundCreateIndexTerm> terms;
      terms.reserve(primary->terms.size());
      for (const IndexedTerm& term : primary->terms) {
        auto resolved = resolve_constraint_term(term);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        terms.push_back(std::move(*resolved));
      }
      const std::optional<ColumnId> alias =
          terms.size() == 1U ? std::optional<ColumnId>{terms.front().column} : std::nullopt;
      if (auto ok = register_primary(std::move(terms), primary->conflict, primary->autoincrement,
                                     alias, false, constraint.span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* unique = std::get_if<UniqueTableConstraint>(&constraint.payload);
               unique != nullptr) {
      std::vector<BoundCreateIndexTerm> terms;
      terms.reserve(unique->terms.size());
      for (const IndexedTerm& term : unique->terms) {
        auto resolved = resolve_constraint_term(term);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        terms.push_back(std::move(*resolved));
      }
      if (auto ok = add_auto_index(false, unique->conflict, std::move(terms), constraint.span);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* check = std::get_if<CheckTableConstraint>(&constraint.payload);
               check != nullptr) {
      if (auto ok = ValidateCreateCheckExpression(check->expression, column_names);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&constraint.payload);
               fk != nullptr) {
      if (!fk->clause.parent_columns.empty() &&
          fk->clause.parent_columns.size() != fk->columns.size()) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, constraint.span,
                        "number of columns in foreign key does not match the number of columns in "
                        "the referenced table"));
      }
      auto parent_table = Dequote(fk->clause.parent_table);
      if (!parent_table.has_value()) {
        return std::unexpected(std::move(parent_table.error()));
      }
      for (const SourceSpan col_span : fk->columns) {
        auto col_name = Dequote(col_span);
        if (!col_name.has_value()) {
          return std::unexpected(std::move(col_name.error()));
        }
        bool found = false;
        for (const std::string& existing : column_names) {
          if (NamesEqual(existing, *col_name)) {
            found = true;
            break;
          }
        }
        if (!found) {
          return std::unexpected(
              BinderError(BindErrorCode::NoSuchColumn, col_span,
                          "unknown column \"" + *col_name + "\" in foreign key definition"));
        }
      }
      for (const SourceSpan col_span : fk->clause.parent_columns) {
        auto pcol = Dequote(col_span);
        if (!pcol.has_value()) {
          return std::unexpected(std::move(pcol.error()));
        }
      }
    }
  }

  if (non_generated_count == 0U) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, table.span,
                                       "must have at least one non-generated column"));
  }
  std::vector<std::vector<bool>> gen_deps(table.columns.size());
  for (std::size_t col_idx = 0; col_idx < table.columns.size(); ++col_idx) {
    if (column_generated_expr[col_idx].has_value()) {
      if (auto ok =
              ValidateCreateGeneratedExpression(*column_generated_expr[col_idx], column_names);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      gen_deps[col_idx].assign(table.columns.size(), false);
      std::vector<ExpressionId> stack{*column_generated_expr[col_idx]};
      while (!stack.empty()) {
        const ExpressionId eid = stack.back();
        stack.pop_back();
        const Expression& e = tree_.expression(eid);
        if (const auto* ident = std::get_if<IdentifierExpression>(&e.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          if (auto cname = Dequote(ident->name.parts.front()); cname.has_value()) {
            for (std::size_t k = 0; k < column_names.size(); ++k) {
              if (NamesEqual(column_names[k], *cname)) {
                gen_deps[col_idx][k] = true;
                break;
              }
            }
          }
        } else if (const auto* lit = std::get_if<LiteralExpression>(&e.payload);
                   lit != nullptr && lit->kind == LiteralKind::String) {
          const std::string_view tok = SpanText(lit->token);
          if (!tok.empty() && tok.front() == '"') {
            if (auto cname = Dequote(lit->token); cname.has_value()) {
              for (std::size_t k = 0; k < column_names.size(); ++k) {
                if (NamesEqual(column_names[k], *cname)) {
                  gen_deps[col_idx][k] = true;
                  break;
                }
              }
            }
          }
        } else if (const auto* p = std::get_if<ParenthesizedExpression>(&e.payload); p != nullptr) {
          stack.push_back(p->inner);
        } else if (const auto* u = std::get_if<UnaryExpression>(&e.payload); u != nullptr) {
          stack.push_back(u->operand);
        } else if (const auto* b = std::get_if<BinaryExpression>(&e.payload); b != nullptr) {
          stack.push_back(b->left);
          stack.push_back(b->right);
        } else if (const auto* c = std::get_if<CollateExpression>(&e.payload); c != nullptr) {
          stack.push_back(c->operand);
        } else if (const auto* ca = std::get_if<CastExpression>(&e.payload); ca != nullptr) {
          stack.push_back(ca->operand);
        } else if (const auto* nt = std::get_if<NullTestExpression>(&e.payload); nt != nullptr) {
          stack.push_back(nt->operand);
        } else if (const auto* bt = std::get_if<BetweenExpression>(&e.payload); bt != nullptr) {
          stack.push_back(bt->operand);
          stack.push_back(bt->low);
          stack.push_back(bt->high);
        } else if (const auto* in_e = std::get_if<InExpression>(&e.payload); in_e != nullptr) {
          stack.push_back(in_e->operand);
          for (const ExpressionId v : in_e->values) {
            stack.push_back(v);
          }
        } else if (const auto* ce = std::get_if<CaseExpression>(&e.payload); ce != nullptr) {
          if (ce->base.has_value()) {
            stack.push_back(*ce->base);
          }
          for (const CaseWhenClause& br : ce->branches) {
            stack.push_back(br.when);
            stack.push_back(br.then);
          }
          if (ce->else_expression.has_value()) {
            stack.push_back(*ce->else_expression);
          }
        } else if (const auto* fn = std::get_if<FunctionCallExpression>(&e.payload);
                   fn != nullptr) {
          for (const ExpressionId arg : fn->arguments) {
            stack.push_back(arg);
          }
        }
      }
    }
  }
  {
    std::vector<bool> available(table.columns.size(), true);
    std::size_t remaining = 0U;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (column_is_generated[c]) {
        available[c] = false;
        ++remaining;
      }
    }
    while (remaining > 0U) {
      bool progressed = false;
      for (std::size_t c = 0; c < table.columns.size(); ++c) {
        if (available[c]) {
          continue;
        }
        bool ready = true;
        for (std::size_t d = 0; d < gen_deps[c].size(); ++d) {
          if (gen_deps[c][d] && !available[d]) {
            ready = false;
            break;
          }
        }
        if (ready) {
          available[c] = true;
          --remaining;
          progressed = true;
        }
      }
      if (!progressed) {
        for (std::size_t c = 0; c < table.columns.size(); ++c) {
          if (!available[c]) {
            return std::unexpected(
                BinderError(BindErrorCode::InvalidInput, table.columns[c].span,
                            "generated column loop on \"" + column_names[c] + "\""));
          }
        }
      }
    }
  }

  output->auto_indexes.reserve(pending_indexes.size());
  for (PendingAutoIndex& pending : pending_indexes) {
    bool all_not_null = true;
    for (BoundCreateIndexTerm& term : pending.terms) {
      term.rowid = rowid_alias.has_value() && term.column == *rowid_alias;
      if (!term.rowid && !column_not_null[term.column.value]) {
        all_not_null = false;
      }
    }
    output->auto_indexes.push_back(BoundCreateAutoIndex{
        .name = std::move(pending.name),
        .is_primary_key = pending.is_primary_key,
        .unique_not_null = all_not_null,
        .terms = std::move(pending.terms),
    });
  }
  output->rowid_alias = rowid_alias;
  output->autoincrement = autoincrement;
  output->creates_sqlite_sequence =
      autoincrement && !catalog_->FindTable("sqlite_sequence", target_db_index).has_value();
  return BoundCreateTable(std::move(output));
}

BindExpected<BoundCreateIndex> StatementBinder::RunCreateIndex() {
  const auto& index = std::get<CreateIndexStatement>(tree_.statement());
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(std::move(environment.error()));
  }

  BindExpected<DecodedNameParts> index_parts = NameParts(index.name);
  if (!index_parts.has_value()) {
    return std::unexpected(std::move(index_parts.error()));
  }
  if (index_parts->empty() || index_parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, index.name.span, "invalid index name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (index_parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(index_parts->front());
    if (!explicit_db.has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, index.name.span,
                            "unknown database " + std::string{index_parts->front()}));
    }
  }
  BindExpected<DecodedNameParts> table_parts = NameParts(index.table);
  if (!table_parts.has_value()) {
    return std::unexpected(std::move(table_parts.error()));
  }
  if (table_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, index.table.span,
                                       "CREATE INDEX table names must be unqualified"));
  }

  const std::string_view index_name = index_parts->back();
  const std::string_view table_name = table_parts->back();
  const std::optional<TableId> table_id = explicit_db.has_value()
                                              ? catalog_->FindTable(table_name, *explicit_db)
                                              : catalog_->FindTable(table_name);
  if (!table_id.has_value()) {
    const std::string prefix =
        explicit_db.has_value() ? (std::string{index_parts->front()} + ".") : std::string{"main."};
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, index.table.span,
                                             "no such table: " + prefix + std::string{table_name}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  const std::uint16_t target_db_index = table.database_index;
  if (table.without_rowid || HasSqlitePrefix(table.name)) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, index.table.span,
                                       "table shape is not supported for CREATE INDEX"));
  }
  if (HasSqlitePrefix(index_name)) {
    return std::unexpected(
        BinderError(BindErrorCode::ObjectNameReserved, index.name.span,
                    "object name reserved for internal use: " + std::string{index_name}));
  }
  const bool conflict_view = (target_db_index == kMainDatabaseIndex &&
                              catalog_->FindView(index_name, SchemaScope::Main).has_value()) ||
                             (target_db_index == kTempDatabaseIndex &&
                              catalog_->FindView(index_name, SchemaScope::Temp).has_value());
  const bool conflict_vtab =
      target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(index_name).has_value();
  if (catalog_->FindTable(index_name, target_db_index).has_value() || conflict_view ||
      conflict_vtab) {
    return std::unexpected(
        BinderError(BindErrorCode::TableAlreadyExists, index.name.span,
                    "there is already a table or view named " + std::string{index_name}));
  }

  auto output = std::make_unique<BoundCreateIndex::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->database_index = target_db_index;
  output->schema_name = table.schema_name;
  output->table = *table_id;
  output->table_root_page = table.root_page;
  output->index_name = std::string{index_name};
  output->table_name = table.name;
  output->unique = index.unique;
  output->unique_not_null = index.unique;
  output->if_not_exists = index.if_not_exists;

  if (catalog_->FindIndex(index_name, target_db_index).has_value()) {
    if (!index.if_not_exists) {
      return std::unexpected(BinderError(BindErrorCode::IndexAlreadyExists, index.name.span,
                                         "index " + std::string{index_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateIndex(std::move(output));
  }

  if (index.where.has_value()) {
    std::vector<std::string> column_names;
    column_names.reserve(table.columns.size());
    for (const CatalogColumn& col : table.columns) {
      column_names.push_back(col.name);
    }
    if (auto valid_where = ValidateCreatePartialIndexWhere(*index.where, table.name, column_names,
                                                           !table.without_rowid);
        !valid_where.has_value()) {
      return std::unexpected(std::move(valid_where.error()));
    }
  }

  output->terms.reserve(index.terms.size());
  for (const IndexedTerm& term : index.terms) {
    ExpressionId expression_id = term.expression;
    std::optional<SourceSpan> collation_span = term.collation;
    while (true) {
      const Expression& expression = tree_.expression(expression_id);
      if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
          parenthesized != nullptr) {
        expression_id = parenthesized->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
          collate != nullptr) {
        if (!collation_span.has_value()) {
          collation_span = collate->collation;
        }
        expression_id = collate->operand;
        continue;
      }
      break;
    }

    const Expression& expression = tree_.expression(expression_id);
    const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
    if (identifier == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, term.span,
                                         "index expressions are not supported"));
    }
    BindExpected<DecodedNameParts> column_parts = NameParts(identifier->name);
    if (!column_parts.has_value()) {
      return std::unexpected(std::move(column_parts.error()));
    }
    if (column_parts->size() != 1U) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, term.span,
                                         "qualified index terms are not supported"));
    }
    const std::optional<ColumnId> column_id =
        catalog_->FindColumn(*table_id, column_parts->front());
    if (!column_id.has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchColumn, term.span,
                            "no such column: " + std::string{column_parts->front()}));
    }
    const CatalogColumn& column = table.columns[column_id->value];
    std::string collation_name = column.collation_name;
    if (collation_span.has_value()) {
      BindExpected<std::string> decoded = Dequote(*collation_span);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      collation_name = std::move(*decoded);
    }
    if (FindRegisteredCollation(collation_name) == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, term.span,
                                         "no such collation sequence: " + collation_name));
    }
    const bool rowid = table.rowid_alias == *column_id;
    const bool not_null = rowid || column.effective_not_null_conflict.has_value();
    output->unique_not_null = output->unique_not_null && not_null;
    output->terms.push_back(BoundCreateIndexTerm{
        .column = *column_id,
        .affinity = column.affinity,
        .collation_name = std::move(collation_name),
        .order = term.order == SortOrder::Descending ? SortOrder::Descending : SortOrder::Ascending,
        .rowid = rowid,
    });
  }

  const bool indexes_virtual =
      std::ranges::any_of(output->terms, [&](const BoundCreateIndexTerm& t) {
        return t.column.value < table.columns.size() && table.columns[t.column.value].is_virtual();
      });
  if (indexes_virtual || index.where.has_value()) {
    if (auto bound = BindCreateIndexTargetAndPartial(index, *table_id, *output);
        !bound.has_value()) {
      return std::unexpected(std::move(bound.error()));
    }
  }

  const std::size_t retained_begin = index.name.parts.back().begin().value();
  const std::size_t retained_end = index.span.end().value();
  output->canonical_sql = index.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
  output->canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundCreateIndex(std::move(output));
}

BindExpected<BoundAnalyze> StatementBinder::RunAnalyze() {
  const auto& analyze = std::get<AnalyzeStatement>(tree_.statement());
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(std::move(environment.error()));
  }

  auto output = std::make_unique<BoundAnalyze::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  if (const std::optional<TableId> stat1 = catalog_->FindTable("sqlite_stat1"); stat1.has_value()) {
    const CatalogTable& table = catalog_->table(*stat1);
    if (table.without_rowid || table.root_page.value == 0U) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, analyze.span,
                                         "sqlite_stat1 has an unsupported table shape"));
    }
    output->stat1_root_page = table.root_page;
  }

  std::optional<TableId> selected_table;
  std::optional<IndexId> selected_index;
  if (analyze.target.has_value()) {
    BindExpected<DecodedNameParts> parts = NameParts(*analyze.target);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->empty() || parts->size() > 2U ||
        (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, analyze.target->span,
                                         "only the main schema can be analyzed"));
    }
    if (parts->size() == 1U && NamesEqual(parts->front(), catalog_->schema_name())) {
      output->scope = BoundAnalyzeScope::Database;
    } else {
      const std::string_view object_name = parts->back();
      selected_index = catalog_->FindIndex(object_name);
      if (selected_index.has_value()) {
        output->scope = BoundAnalyzeScope::Index;
        output->scope_name = catalog_->index(*selected_index).name;
      } else {
        selected_table = catalog_->FindTable(object_name);
        if (!selected_table.has_value()) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::NoSuchTable, analyze.target->span,
                                "no such table or index: " + std::string{object_name}));
        }
        if (HasSqlitePrefix(catalog_->table(*selected_table).name)) {
          return std::unexpected(
              BinderError(BindErrorCode::NoSuchTable, analyze.target->span,
                          "no such table or index: " + std::string{object_name}));
        }
        output->scope = BoundAnalyzeScope::Table;
        output->scope_name = catalog_->table(*selected_table).name;
      }
    }
  }

  const auto append_index = [&](IndexId index_id) -> BindExpected<void> {
    const CatalogIndex& index = catalog_->index(index_id);
    const CatalogTable& table = catalog_->table(index.table);
    if (index.root_page.value == 0U || index.key_term_count == 0U ||
        index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
        index.terms.size() < index.key_term_count ||
        index.terms.size() > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, analyze.span,
                                         "catalog index metadata is invalid for ANALYZE"));
    }
    BoundAnalyzeIndex bound{
        .root_page = index.root_page,
        .table_name = table.name,
        .index_name = table.without_rowid && index.origin == IndexOrigin::PrimaryKey ? table.name
                                                                                     : index.name,
        .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
        .columns = {},
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .primary_without_rowid = table.without_rowid && index.origin == IndexOrigin::PrimaryKey,
        .partial = index.partial_predicate.has_value(),
    };
    bound.columns.reserve(index.terms.size());
    for (const CatalogIndexTerm& term : index.terms) {
      if (FindRegisteredCollation(term.collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::NoSuchCollation, analyze.span,
                                           "no such collation sequence: " + term.collation_name));
      }
      bound.columns.push_back(BoundAnalyzeIndexColumn{
          .collation_name = term.collation_name,
          .order = term.order,
      });
    }
    output->indexes.push_back(std::move(bound));
    return {};
  };

  if (selected_index.has_value()) {
    if (auto appended = append_index(*selected_index); !appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    return BoundAnalyze(std::move(output));
  }

  const auto append_table = [&](TableId table_id) -> BindExpected<void> {
    const CatalogTable& table = catalog_->table(table_id);
    if (HasSqlitePrefix(table.name)) {
      return {};
    }
    bool has_nonpartial_index = false;
    for (const IndexId index_id : catalog_->table_indexes(table_id)) {
      const CatalogIndex& index = catalog_->index(index_id);
      has_nonpartial_index = has_nonpartial_index || !index.partial_predicate.has_value();
      if (auto appended = append_index(index_id); !appended.has_value()) {
        return appended;
      }
    }
    if (!has_nonpartial_index && !table.without_rowid) {
      if (table.columns.empty() ||
          table.columns.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, analyze.span,
                                           "catalog table metadata is invalid for ANALYZE"));
      }
      output->tables.push_back(BoundAnalyzeTable{
          .root_page = table.root_page,
          .table_name = table.name,
          .record_field_count = table.stored_column_count,
      });
    }
    return {};
  };

  if (selected_table.has_value()) {
    if (auto appended = append_table(*selected_table); !appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
    return BoundAnalyze(std::move(output));
  }

  for (std::size_t table = 0; table < catalog_->tables().size(); ++table) {
    if (auto appended = append_table(TableId{table}); !appended.has_value()) {
      return std::unexpected(std::move(appended.error()));
    }
  }
  return BoundAnalyze(std::move(output));
}

BindExpected<void> StatementBinder::ValidateEnvironment() const {
  if (catalog_ == nullptr) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "catalog snapshot is null"));
  }
  if (!LimitsAreRepresentable()) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "binder limit exceeds bound ID range"));
  }
  if (FindRegisteredCollation("BINARY") == nullptr) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "BINARY collation is not registered"));
  }
  if (std::ranges::any_of(environment_.collations(),
                          [](const Collation* collation) { return collation == nullptr; })) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, {},
                                       "collation registry contains a null descriptor"));
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateWithClauseDuplicates(const WithClause& with) const {
  std::vector<std::string> seen;
  seen.reserve(with.expressions.size());
  for (const CommonTableExpression& cte : with.expressions) {
    auto name = Dequote(cte.name);
    if (!name.has_value()) {
      return std::unexpected(std::move(name.error()));
    }
    for (const std::string& existing : seen) {
      if (NamesEqual(existing, *name)) {
        return std::unexpected(BinderError(BindErrorCode::TableAlreadyExists, cte.name,
                                           "duplicate WITH table name: " + *name));
      }
    }
    seen.push_back(std::move(*name));
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateAllWithClauseDuplicates() const {
  const auto check_optional = [&](const std::optional<WithClause>& with) -> BindExpected<void> {
    return with.has_value() ? ValidateWithClauseDuplicates(*with) : BindExpected<void>{};
  };
  if (const auto* select = std::get_if<SelectStatement>(&tree_.statement()); select != nullptr) {
    if (auto ok = check_optional(select->with_clause); !ok.has_value()) {
      return ok;
    }
  } else if (const auto* insert = std::get_if<InsertStatement>(&tree_.statement());
             insert != nullptr) {
    if (auto ok = check_optional(insert->with_clause); !ok.has_value()) {
      return ok;
    }
  } else if (const auto* update = std::get_if<UpdateStatement>(&tree_.statement());
             update != nullptr) {
    if (auto ok = check_optional(update->with_clause); !ok.has_value()) {
      return ok;
    }
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree_.statement()); del != nullptr) {
    if (auto ok = check_optional(del->with_clause); !ok.has_value()) {
      return ok;
    }
  }
  for (const SelectStatement& query : tree_.select_queries()) {
    if (auto ok = check_optional(query.with_clause); !ok.has_value()) {
      return ok;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::InitializeCommon() {
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return environment;
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return with_ok;
  }
  impl_->catalog = catalog_;
  impl_->registration_generation = environment_.registration_generation();
  parameter_bindings_.resize(tree_.expressions().size());
  query_source_preparations_.resize(tree_.select_queries().size());
  const bool native_values = HasMultirowValues();
  if (!native_values) {
    if (auto parameters = AssignParameters(); !parameters.has_value()) {
      return parameters;
    }
  }
  query_bindings_.resize(tree_.select_queries().size());
  impl_->nested_queries.reserve(tree_.select_queries().size());
  const auto* root = std::get_if<SelectStatement>(&tree_.statement());
  std::size_t core_count = root != nullptr ? root->compounds.size() + 1U : 0U;
  for (const SelectStatement& query : tree_.select_queries()) {
    const std::size_t count = query.compounds.size() + 1U;
    if (count > impl_->query_cores.max_size() - core_count) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, query.span,
                                         "bound query core arena size overflow"));
    }
    core_count += count;
  }
  impl_->query_cores.reserve(core_count);
  core_metadata_.reserve(core_count);
  if (native_values) {
    return NormalizeConstruction();
  }
  return {};
}

BindExpected<BoundMutationTarget> StatementBinder::ResolveMutationTarget(
    const QualifiedName& name, const IndexHint& index_hint) {
  BindExpected<DecodedNameParts> parts = NameParts(name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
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
  if (table.without_rowid) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, name.span,
                                       "table shape is not supported for mutation"));
  }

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
      return std::unexpected(std::move(requested_index.error()));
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
    if (index.key_term_count == 0U ||
        index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
        index.terms.size() != index.key_term_count + 1U ||
        !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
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
      if (term_index < index.key_term_count) {
        const auto* column = std::get_if<ColumnId>(&term.target);
        if (column == nullptr || column->value >= table.columns.size()) {
          return std::unexpected(BinderError(BindErrorCode::IndexedTableUnsupported, name.span,
                                             "index expression is not supported for mutation"));
        }
        if (target.rowid_alias == *column) {
          bound_term.rowid = true;
        } else {
          bound_term.column = *column;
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

BindExpected<void> StatementBinder::PublishMutationSource(const BoundMutationTarget& target) {
  auto id = AllocateSourceId(target.span);
  if (!id.has_value()) {
    return std::unexpected(std::move(id.error()));
  }
  const CatalogTable& table = catalog_->table(target.table);
  source_scope_.states.push_back(SourceState{
      .id = *id,
      .name = table.name,
      .alias = std::nullopt,
      .table = target.table,
      .schema_table = false,
      .source_column_count = target.columns.size(),
  });
  source_scope_.table_sources.push_back(BoundTableSource{
      .id = *id,
      .kind = BoundSourceKind::CatalogTable,
      .table = target.table,
      .span = target.span,
      .source_column_count = target.columns.size(),
  });
  impl_->source_columns.reserve(target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    impl_->source_columns.push_back(BoundSourceColumn{
        .source = source_scope_.table_sources.front().id,
        .rowid_alias = target.rowid_alias == column.column,
        .name = column.name,
        .declared_type = column.declared_type,
        .affinity = column.affinity,
        .collation_name = catalog_->column(target.table, column.column).collation_name,
        .catalog_column = column.column,
        .catalog_table = target.table,
        .source_column_begin = 0U,
    });
  }
  return {};
}

BindExpected<std::optional<BoundMutationField>> StatementBinder::LookupMutationField(
    const BoundMutationTarget& target, SourceSpan name_span) {
  BindExpected<std::string> name = Dequote(name_span);
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
  }
  const std::optional<ColumnId> column = catalog_->FindColumn(target.table, *name);
  if (column.has_value()) {
    return std::optional{BoundMutationField{
        .column = column,
        .rowid = target.rowid_alias == *column,
    }};
  }
  if (IsRowIdName(*name)) {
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
    return std::unexpected(std::move(field.error()));
  }
  if (field->has_value()) {
    return field->value();
  }
  auto name = Dequote(name_span);
  if (!name.has_value()) {
    return std::unexpected(std::move(name.error()));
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

bool StatementBinder::HasSqlitePrefix(std::string_view name) noexcept {
  constexpr std::string_view prefix = "sqlite_";
  if (name.size() < prefix.size()) {
    return false;
  }
  for (std::size_t index = 0; index < prefix.size(); ++index) {
    const auto byte = static_cast<std::uint8_t>(static_cast<unsigned char>(name[index]));
    if (SqliteToLower(byte) != static_cast<std::uint8_t>(prefix[index])) {
      return false;
    }
  }
  return true;
}

bool StatementBinder::IsDefaultAbort(ConflictAction conflict) noexcept {
  return conflict == ConflictAction::Default || conflict == ConflictAction::Abort;
}

BindExpected<BoundReindex> StatementBinder::RunReindex() {
  const auto& reindex = std::get<ReindexStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  const auto is_rebuildable_index = [&](IndexId id) {
    const CatalogIndex& idx = catalog_->index(id);
    const CatalogTable& tbl = catalog_->table(idx.table);
    return !(tbl.without_rowid && idx.root_page == tbl.root_page);
  };
  const auto is_known_collation = [&](std::string_view name) {
    if (NamesEqual(name, "BINARY") || NamesEqual(name, "NOCASE") || NamesEqual(name, "RTRIM")) {
      return true;
    }
    for (const Collation* coll : environment_.collations()) {
      if (coll != nullptr && NamesEqual(coll->name(), name)) {
        return true;
      }
    }
    return false;
  };
  std::vector<IndexId> targets;
  if (!reindex.target.has_value()) {
    const std::span<const CatalogIndex> all = catalog_->indexes();
    targets.reserve(all.size());
    for (std::size_t i = 0U; i < all.size(); ++i) {
      const IndexId id{i};
      if (is_rebuildable_index(id)) {
        targets.push_back(id);
      }
    }
  } else {
    BindExpected<DecodedNameParts> parts = NameParts(*reindex.target);
    if (!parts.has_value()) {
      return std::unexpected(std::move(parts.error()));
    }
    if (parts->empty() || parts->size() > 2U ||
        (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, reindex.target->span,
                                               "unable to identify the object to be reindexed"));
    }
    const std::string_view name = parts->back();
    if (parts->size() == 1U && is_known_collation(name)) {
      const std::span<const CatalogIndex> all = catalog_->indexes();
      for (std::size_t i = 0U; i < all.size(); ++i) {
        const IndexId id{i};
        if (!is_rebuildable_index(id)) {
          continue;
        }
        const CatalogIndex& idx = all[i];
        const bool uses_coll = std::ranges::any_of(idx.terms, [&](const CatalogIndexTerm& term) {
          return NamesEqual(term.collation_name, name);
        });
        if (uses_coll) {
          targets.push_back(id);
        }
      }
    } else if (const auto tid = catalog_->FindTable(name); tid.has_value()) {
      for (const IndexId id : catalog_->table_indexes(*tid)) {
        if (is_rebuildable_index(id)) {
          targets.push_back(id);
        }
      }
    } else if (const auto iid = catalog_->FindIndex(name); iid.has_value()) {
      if (is_rebuildable_index(*iid)) {
        targets.push_back(*iid);
      }
    } else {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, reindex.target->span,
                                               "unable to identify the object to be reindexed"));
    }
  }
  return BoundReindex{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .indexes = std::move(targets),
  };
}

BindError StatementBinder::UnsupportedConflict(SourceSpan span) {
  return BinderError(BindErrorCode::UnsupportedFeature, span,
                     "non-default conflict actions are not supported");
}

bool StatementBinder::LimitsAreRepresentable() const noexcept {
  constexpr std::size_t maximum = std::numeric_limits<std::uint32_t>::max();
  return options_.maximum_parameters <= maximum && options_.maximum_result_columns <= maximum &&
         options_.maximum_function_arguments <= maximum &&
         options_.maximum_aggregate_terms <= maximum;
}

bool StatementBinder::SpanIsValid(SourceSpan span) const noexcept {
  return span.end().value() <= tree_.source().size_bytes();
}

bool StatementBinder::IdIsValid(ExpressionId id) const noexcept {
  return id.value < tree_.expressions().size();
}

bool StatementBinder::QualifiedNameIsValid(const QualifiedName& name) const noexcept {
  if (!SpanIsValid(name.span) || name.parts.empty()) {
    return false;
  }
  return std::ranges::all_of(name.parts, [this](SourceSpan part) { return SpanIsValid(part); });
}

bool StatementBinder::ValidateSelectCore(const SelectCore& core) const noexcept {
  if (!SpanIsValid(core.span) || core.result_columns.empty()) {
    return false;
  }
  for (const ResultColumn& result : core.result_columns) {
    if (!SpanIsValid(result.span) || !IdIsValid(result.expression) ||
        (result.alias.has_value() && !SpanIsValid(*result.alias))) {
      return false;
    }
  }
  if (core.from.size() > kMaximumSelectSources ||
      !std::ranges::all_of(core.from, [this](const TableSource& source) {
        const bool valid_target =
            source.subquery.has_value()
                ? (source.subquery->value < tree_.select_queries().size() &&
                   source.subquery_span.has_value() && SpanIsValid(*source.subquery_span))
                : QualifiedNameIsValid(source.name);
        return SpanIsValid(source.span) && valid_target &&
               (!source.alias.has_value() || SpanIsValid(*source.alias)) &&
               (!source.on.has_value() || IdIsValid(*source.on)) &&
               (!source.using_clause.has_value() ||
                (SpanIsValid(source.using_clause->span) &&
                 std::ranges::all_of(source.using_clause->columns,
                                     [this](SourceSpan column) { return SpanIsValid(column); })));
      })) {
    return false;
  }
  if (core.where.has_value() && !IdIsValid(*core.where)) {
    return false;
  }
  if (!std::ranges::all_of(core.group_by, [this](ExpressionId id) { return IdIsValid(id); })) {
    return false;
  }
  if (core.having.has_value() && !IdIsValid(*core.having)) {
    return false;
  }
  const auto valid_spec = [this](const WindowSpecification& spec) {
    if (!SpanIsValid(spec.span) || (spec.base_name.has_value() && !SpanIsValid(*spec.base_name))) {
      return false;
    }
    if (!std::ranges::all_of(spec.partition_by,
                             [this](ExpressionId id) { return IdIsValid(id); }) ||
        !std::ranges::all_of(spec.order_by, [this](const OrderingTerm& term) {
          return SpanIsValid(term.span) && IdIsValid(term.expression);
        })) {
      return false;
    }
    if (spec.frame.has_value()) {
      const WindowFrameSpec& frame = *spec.frame;
      if (!SpanIsValid(frame.span) || !SpanIsValid(frame.start.span) ||
          !SpanIsValid(frame.end.span) ||
          (frame.start.offset.has_value() && !IdIsValid(*frame.start.offset)) ||
          (frame.end.offset.has_value() && !IdIsValid(*frame.end.offset))) {
        return false;
      }
    }
    return true;
  };
  return std::ranges::all_of(core.windows, [&](const NamedWindowDefinition& window) {
    return SpanIsValid(window.span) && SpanIsValid(window.name) && valid_spec(window.specification);
  });
}

bool StatementBinder::ValidateQueryCore(const QueryCore& core) const noexcept {
  if (const auto* select = std::get_if<SelectCore>(&core); select != nullptr) {
    return ValidateSelectCore(*select);
  }
  const auto* values = std::get_if<ValuesCore>(&core);
  if (values == nullptr || !SpanIsValid(values->span) || values->rows.empty()) {
    return false;
  }
  for (const std::vector<ExpressionId>& row : values->rows) {
    if (row.empty() ||
        !std::ranges::all_of(row, [this](ExpressionId id) { return IdIsValid(id); })) {
      return false;
    }
  }
  return true;
}

bool StatementBinder::ValidateWithClause(const WithClause& with) const noexcept {
  if (!SpanIsValid(with.span) || with.expressions.empty()) {
    return false;
  }
  for (const CommonTableExpression& cte : with.expressions) {
    if (!SpanIsValid(cte.span) || !SpanIsValid(cte.name) || !SpanIsValid(cte.query_span) ||
        cte.query.value >= tree_.select_queries().size()) {
      return false;
    }
    for (const SourceSpan column : cte.columns) {
      if (!SpanIsValid(column)) {
        return false;
      }
    }
  }
  return true;
}

bool StatementBinder::ValidateTree(const SelectStatement& select) const noexcept {
  if (!SpanIsValid(select.span) || !ValidateQueryCore(select.first)) {
    return false;
  }
  if (select.with_clause.has_value() && !ValidateWithClause(*select.with_clause)) {
    return false;
  }
  for (const CompoundTerm& term : select.compounds) {
    if (!SpanIsValid(term.span) || !ValidateQueryCore(term.core)) {
      return false;
    }
  }
  for (const OrderingTerm& term : select.order_by) {
    if (!SpanIsValid(term.span) || !IdIsValid(term.expression)) {
      return false;
    }
  }
  if (select.limit.has_value() &&
      (!SpanIsValid(select.limit->span) || !IdIsValid(select.limit->limit) ||
       (select.limit->offset.has_value() && !IdIsValid(*select.limit->offset)))) {
    return false;
  }
  for (const Expression& expression : tree_.expressions()) {
    if (!SpanIsValid(expression.span) || !ValidateExpression(expression)) {
      return false;
    }
  }
  return true;
}

bool StatementBinder::ValidateExpression(const Expression& expression) const noexcept {
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    return SpanIsValid(literal->token);
  }
  if (const auto* variable = std::get_if<VariableExpression>(&expression.payload);
      variable != nullptr) {
    return SpanIsValid(variable->token);
  }
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    return QualifiedNameIsValid(identifier->name);
  }
  if (const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
      wildcard != nullptr) {
    return SpanIsValid(wildcard->asterisk) &&
           (!wildcard->qualifier.has_value() || QualifiedNameIsValid(*wildcard->qualifier));
  }
  if (const auto* unary = std::get_if<UnaryExpression>(&expression.payload); unary != nullptr) {
    return SpanIsValid(unary->operator_span) && IdIsValid(unary->operand);
  }
  if (const auto* binary = std::get_if<BinaryExpression>(&expression.payload); binary != nullptr) {
    return SpanIsValid(binary->operator_span) && IdIsValid(binary->left) &&
           IdIsValid(binary->right);
  }
  if (const auto* call = std::get_if<FunctionCallExpression>(&expression.payload);
      call != nullptr) {
    const auto valid_over = [this](const WindowSpecification& spec) {
      if (!SpanIsValid(spec.span) ||
          (spec.base_name.has_value() && !SpanIsValid(*spec.base_name))) {
        return false;
      }
      if (!std::ranges::all_of(spec.partition_by,
                               [this](ExpressionId id) { return IdIsValid(id); }) ||
          !std::ranges::all_of(spec.order_by, [this](const OrderingTerm& term) {
            return SpanIsValid(term.span) && IdIsValid(term.expression);
          })) {
        return false;
      }
      if (spec.frame.has_value()) {
        const WindowFrameSpec& frame = *spec.frame;
        if (!SpanIsValid(frame.span) || !SpanIsValid(frame.start.span) ||
            !SpanIsValid(frame.end.span) ||
            (frame.start.offset.has_value() && !IdIsValid(*frame.start.offset)) ||
            (frame.end.offset.has_value() && !IdIsValid(*frame.end.offset))) {
          return false;
        }
      }
      return true;
    };
    return QualifiedNameIsValid(call->name) &&
           std::ranges::all_of(call->arguments,
                               [this](ExpressionId id) { return IdIsValid(id); }) &&
           std::ranges::all_of(call->order_by,
                               [this](const OrderingTerm& term) {
                                 return SpanIsValid(term.span) && IdIsValid(term.expression);
                               }) &&
           (!call->filter.has_value() || IdIsValid(*call->filter)) &&
           (!call->over.has_value() || valid_over(*call->over));
  }
  if (const auto* collate = std::get_if<CollateExpression>(&expression.payload);
      collate != nullptr) {
    return IdIsValid(collate->operand) && SpanIsValid(collate->keyword) &&
           SpanIsValid(collate->collation);
  }
  if (const auto* cast = std::get_if<CastExpression>(&expression.payload); cast != nullptr) {
    return IdIsValid(cast->operand) && SpanIsValid(cast->as_keyword) &&
           SpanIsValid(cast->type_name);
  }
  if (const auto* null_test = std::get_if<NullTestExpression>(&expression.payload);
      null_test != nullptr) {
    return IdIsValid(null_test->operand) && SpanIsValid(null_test->operator_span);
  }
  if (const auto* between = std::get_if<BetweenExpression>(&expression.payload);
      between != nullptr) {
    return IdIsValid(between->operand) && IdIsValid(between->low) && IdIsValid(between->high) &&
           SpanIsValid(between->operator_span) && SpanIsValid(between->and_span);
  }
  if (const auto* case_expr = std::get_if<CaseExpression>(&expression.payload);
      case_expr != nullptr) {
    return !case_expr->branches.empty() &&
           (!case_expr->base.has_value() || IdIsValid(*case_expr->base)) &&
           std::ranges::all_of(case_expr->branches,
                               [this](const CaseWhenClause& branch) {
                                 return IdIsValid(branch.when) && IdIsValid(branch.then);
                               }) &&
           (!case_expr->else_expression.has_value() || IdIsValid(*case_expr->else_expression));
  }
  if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&expression.payload);
      parenthesized != nullptr) {
    return IdIsValid(parenthesized->inner);
  }
  if (const auto* subquery = std::get_if<SubqueryExpression>(&expression.payload);
      subquery != nullptr) {
    return subquery->query.value < tree_.select_queries().size() &&
           (subquery->kind == SubqueryKind::Scalar || subquery->kind == SubqueryKind::Exists ||
            subquery->kind == SubqueryKind::Membership);
  }
  if (const auto* membership = std::get_if<InExpression>(&expression.payload);
      membership != nullptr) {
    return IdIsValid(membership->operand) && SpanIsValid(membership->operator_span) &&
           SpanIsValid(membership->list_span) &&
           !std::holds_alternative<WildcardExpression>(
               tree_.expression(membership->operand).payload) &&
           std::ranges::all_of(membership->values,
                               [this](ExpressionId id) { return IdIsValid(id); });
  }
  if (const auto* raise = std::get_if<RaiseExpression>(&expression.payload); raise != nullptr) {
    return !raise->message.has_value() || IdIsValid(*raise->message);
  }
  return false;
}

}  // namespace modern_sqlite::binder_detail
