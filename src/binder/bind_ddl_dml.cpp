#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindSelectResult StatementBinder::RunSelect() {
  if (!std::holds_alternative<SelectStatement>(tree_.statement())) {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidInput, {}, "syntax tree is not a SELECT statement"));
  }
  const auto& select = std::get<SelectStatement>(tree_.statement());
  if (!ValidateTree(select)) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, select.span,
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
  return BoundSelect(std::move(impl_));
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
  if (std::holds_alternative<CreateTableStatement>(tree_.statement())) {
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
  const SourceSpan span =
      std::visit([](const auto& statement) { return statement.span; }, tree_.statement());
  return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                     "statement execution is not supported"));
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

  auto output = std::make_unique<BoundInsert::Impl>();
  output->target = std::move(*target);
  output->explicit_columns = !insert.columns.empty();
  if (std::holds_alternative<InsertDefaultValuesSource>(insert.source)) {
    if (!insert.columns.empty()) {
      return std::unexpected(
          BinderError(BindErrorCode::kColumnCountMismatch, insert.span,
                      "0 values for " + std::to_string(insert.columns.size()) + " columns"));
    }
    output->default_values = true;
    if (auto defaults = MaterializeInsertDefaults(*output); !defaults.has_value()) {
      return std::unexpected(std::move(defaults.error()));
    }
    MoveCommon(*output);
    return BoundInsert(std::move(output));
  }

  const auto& values = std::get<InsertValuesSource>(insert.source).values;
  const std::size_t target_count =
      insert.columns.empty() ? output->target.columns.size() : insert.columns.size();
  if (values.size() != target_count) {
    return std::unexpected(BinderError(BindErrorCode::kColumnCountMismatch, insert.span,
                                       std::to_string(values.size()) + " values for " +
                                           std::to_string(target_count) + " columns"));
  }

  output->values.reserve(values.size());
  for (std::size_t index = 0; index < values.size(); ++index) {
    BindExpected<BoundMutationField> field =
        insert.columns.empty() ? BindExpected<BoundMutationField>{BoundMutationField{
                                     .column = ColumnId{index},
                                     .rowid = output->target.rowid_alias == ColumnId{index},
                                 }}
                               : ResolveMutationField(output->target, insert.columns[index]);
    if (!field.has_value()) {
      return std::unexpected(std::move(field.error()));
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
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(update.table);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (auto source = PublishMutationSource(*target); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }

  auto output = std::make_unique<BoundUpdate::Impl>();
  output->target = std::move(*target);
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
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, assignment.column,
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
  BindExpected<BoundMutationTarget> target = ResolveMutationTarget(delete_statement.table);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (auto source = PublishMutationSource(*target); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }

  auto output = std::make_unique<BoundDelete::Impl>();
  output->target = std::move(*target);
  if (delete_statement.where.has_value()) {
    BindExpected<BoundExpressionId> where = BindExpression(
        *delete_statement.where, BindScope{.source_columns = true, .result_aliases = false});
    if (!where.has_value()) {
      return std::unexpected(std::move(where.error()));
    }
    output->where = *where;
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
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, table.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view table_name = parts->back();
  if (HasSqlitePrefix(table_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kObjectNameReserved, table.name.span,
                          "object name reserved for internal use: " + std::string{table_name}));
  }
  if (catalog_->FindIndex(table_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kTableAlreadyExists, table.name.span,
                          "there is already an index named " + std::string{table_name}));
  }

  auto output = std::make_unique<BoundCreateTable::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->table_name = std::string{table_name};
  output->if_not_exists = table.if_not_exists;
  if (catalog_->FindTable(table_name).has_value()) {
    if (!table.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kTableAlreadyExists, table.name.span,
                            "table " + std::string{table_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateTable(std::move(output));
  }

  if (table.temporary || table.without_rowid || table.strict || !table.constraints.empty()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, table.span,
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
  std::optional<ColumnId> rowid_alias;
  for (std::size_t index = 0; index < table.columns.size(); ++index) {
    const ColumnDefinition& column = table.columns[index];
    BindExpected<std::string> column_name = Dequote(column.name);
    if (!column_name.has_value()) {
      return std::unexpected(std::move(column_name.error()));
    }
    if (std::ranges::any_of(column_names, [&column_name](const std::string& existing) {
          return NamesEqual(existing, *column_name);
        })) {
      return std::unexpected(BinderError(BindErrorCode::kDuplicateColumn, column.name,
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
    const TypeAffinity affinity = DetermineTypeAffinity(
        declared_type.has_value() ? std::optional<std::string_view>{*declared_type} : std::nullopt);
    bool not_null = false;
    bool primary_key = false;
    std::optional<SourceSpan> default_expression;
    for (const ColumnConstraint& constraint : column.constraints) {
      if (constraint.name.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                           "named constraints are not supported"));
      }
      if (const auto* null_value = std::get_if<NullColumnConstraint>(&constraint.payload);
          null_value != nullptr) {
        if (!IsDefaultAbort(null_value->conflict)) {
          return std::unexpected(UnsupportedConflict(constraint.span));
        }
        continue;
      }
      if (const auto* not_null_constraint =
              std::get_if<NotNullColumnConstraint>(&constraint.payload);
          not_null_constraint != nullptr) {
        if (!IsDefaultAbort(not_null_constraint->conflict)) {
          return std::unexpected(UnsupportedConflict(constraint.span));
        }
        not_null = true;
        continue;
      }
      if (const auto* key = std::get_if<PrimaryKeyColumnConstraint>(&constraint.payload);
          key != nullptr) {
        if (primary_key || rowid_alias.has_value() || key->order == SortOrder::kDescending ||
            !IsDefaultAbort(key->conflict) || key->autoincrement || !declared_type.has_value() ||
            !NamesEqual(*declared_type, "INTEGER")) {
          return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                             "only one INTEGER PRIMARY KEY column is supported"));
        }
        primary_key = true;
        rowid_alias = ColumnId{index};
        continue;
      }
      if (const auto* default_constraint =
              std::get_if<DefaultColumnConstraint>(&constraint.payload);
          default_constraint != nullptr) {
        auto validated = ValidateCreateDefault(default_constraint->expression, *column_name);
        if (!validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        default_expression = tree_.expression(default_constraint->expression).span;
        continue;
      }
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, constraint.span,
                                         "column constraint is not supported"));
    }

    output->columns.push_back(BoundCreateColumn{
        .column = ColumnId{index},
        .name = std::move(*column_name),
        .declared_type = std::move(declared_type),
        .affinity = affinity,
        .not_null = not_null,
        .default_expression = default_expression,
        .rowid_alias = primary_key,
    });
  }
  output->rowid_alias = rowid_alias;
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
  if (index_parts->empty() || index_parts->size() > 2U ||
      (index_parts->size() == 2U && !NamesEqual(index_parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.name.span,
                                       "only the main schema is writable"));
  }
  BindExpected<DecodedNameParts> table_parts = NameParts(index.table);
  if (!table_parts.has_value()) {
    return std::unexpected(std::move(table_parts.error()));
  }
  if (table_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.table.span,
                                       "CREATE INDEX table names must be unqualified"));
  }

  const std::string_view index_name = index_parts->back();
  const std::string_view table_name = table_parts->back();
  const std::optional<TableId> table_id = catalog_->FindTable(table_name);
  if (!table_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, index.table.span,
                                             "no such table: main." + std::string{table_name}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  if (table.without_rowid || HasSqlitePrefix(table.name)) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.table.span,
                                       "table shape is not supported for CREATE INDEX"));
  }
  if (HasSqlitePrefix(index_name)) {
    return std::unexpected(
        BinderError(BindErrorCode::kObjectNameReserved, index.name.span,
                    "object name reserved for internal use: " + std::string{index_name}));
  }
  if (catalog_->FindTable(index_name).has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::kTableAlreadyExists, index.name.span,
                    "there is already a table named " + std::string{index_name}));
  }

  auto output = std::make_unique<BoundCreateIndex::Impl>();
  output->source.assign(tree_.source().bytes());
  output->catalog = catalog_;
  output->table = *table_id;
  output->table_root_page = table.root_page;
  output->index_name = std::string{index_name};
  output->table_name = table.name;
  output->unique = index.unique;
  output->unique_not_null = index.unique;
  output->if_not_exists = index.if_not_exists;

  if (catalog_->FindIndex(index_name).has_value()) {
    if (!index.if_not_exists) {
      return std::unexpected(BinderError(BindErrorCode::kIndexAlreadyExists, index.name.span,
                                         "index " + std::string{index_name} + " already exists"));
    }
    output->no_op = true;
    return BoundCreateIndex(std::move(output));
  }

  if (index.where.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, index.span,
                                       "partial indexes are not supported"));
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
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, term.span,
                                         "index expressions are not supported"));
    }
    BindExpected<DecodedNameParts> column_parts = NameParts(identifier->name);
    if (!column_parts.has_value()) {
      return std::unexpected(std::move(column_parts.error()));
    }
    if (column_parts->size() != 1U) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, term.span,
                                         "qualified index terms are not supported"));
    }
    const std::optional<ColumnId> column_id =
        catalog_->FindColumn(*table_id, column_parts->front());
    if (!column_id.has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kNoSuchColumn, term.span,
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
      return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, term.span,
                                         "no such collation sequence: " + collation_name));
    }
    const bool rowid = table.rowid_alias == *column_id;
    const bool not_null = rowid || column.effective_not_null_conflict.has_value();
    output->unique_not_null = output->unique_not_null && not_null;
    output->terms.push_back(BoundCreateIndexTerm{
        .column = *column_id,
        .affinity = column.affinity,
        .collation_name = std::move(collation_name),
        .order =
            term.order == SortOrder::kDescending ? SortOrder::kDescending : SortOrder::kAscending,
        .rowid = rowid,
    });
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
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, analyze.span,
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
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, analyze.target->span,
                                         "only the main schema can be analyzed"));
    }
    if (parts->size() == 1U && NamesEqual(parts->front(), catalog_->schema_name())) {
      output->scope = BoundAnalyzeScope::kDatabase;
    } else {
      const std::string_view object_name = parts->back();
      selected_index = catalog_->FindIndex(object_name);
      if (selected_index.has_value()) {
        output->scope = BoundAnalyzeScope::kIndex;
        output->scope_name = catalog_->index(*selected_index).name;
      } else {
        selected_table = catalog_->FindTable(object_name);
        if (!selected_table.has_value()) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::kNoSuchTable, analyze.target->span,
                                "no such table or index: " + std::string{object_name}));
        }
        if (HasSqlitePrefix(catalog_->table(*selected_table).name)) {
          return std::unexpected(
              BinderError(BindErrorCode::kNoSuchTable, analyze.target->span,
                          "no such table or index: " + std::string{object_name}));
        }
        output->scope = BoundAnalyzeScope::kTable;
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
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, analyze.span,
                                         "catalog index metadata is invalid for ANALYZE"));
    }
    BoundAnalyzeIndex bound{
        .root_page = index.root_page,
        .table_name = table.name,
        .index_name = table.without_rowid && index.origin == IndexOrigin::kPrimaryKey ? table.name
                                                                                      : index.name,
        .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
        .columns = {},
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .primary_without_rowid = table.without_rowid && index.origin == IndexOrigin::kPrimaryKey,
        .partial = index.partial_predicate.has_value(),
    };
    bound.columns.reserve(index.terms.size());
    for (const CatalogIndexTerm& term : index.terms) {
      if (FindRegisteredCollation(term.collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, analyze.span,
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
        return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, analyze.span,
                                           "catalog table metadata is invalid for ANALYZE"));
      }
      output->tables.push_back(BoundAnalyzeTable{
          .root_page = table.root_page,
          .table_name = table.name,
          .record_field_count = static_cast<std::uint32_t>(table.columns.size()),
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
        BinderError(BindErrorCode::kInvalidInput, {}, "catalog snapshot is null"));
  }
  if (!LimitsAreRepresentable()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidInput, {}, "binder limit exceeds bound ID range"));
  }
  if (FindRegisteredCollation("BINARY") == nullptr) {
    return std::unexpected(
        BinderError(BindErrorCode::kInvalidInput, {}, "BINARY collation is not registered"));
  }
  if (std::ranges::any_of(environment_.collations(),
                          [](const Collation* collation) { return collation == nullptr; })) {
    return std::unexpected(BinderError(BindErrorCode::kInvalidInput, {},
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
        return std::unexpected(BinderError(BindErrorCode::kTableAlreadyExists, cte.name,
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
      return std::unexpected(BinderError(BindErrorCode::kInternalInvariant, query.span,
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
    const QualifiedName& name) {
  BindExpected<DecodedNameParts> parts = NameParts(name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, name.span,
                                             "no such table: " + std::string{SpanText(name.span)}));
  }
  const std::string_view requested_name = parts->back();
  if (IsSchemaTableName(requested_name)) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                       "sqlite_schema mutation is not supported"));
  }
  const std::optional<TableId> table_id = catalog_->FindTable(requested_name);
  if (!table_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, name.span,
                                             "no such table: " + std::string{requested_name}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  if (table.without_rowid || table.strict || table.autoincrement ||
      !table.check_constraints.empty()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                       "table shape is not supported for mutation"));
  }
  if (table.rowid_primary_key_conflict != ConflictAction::kDefault &&
      table.rowid_primary_key_conflict != ConflictAction::kAbort) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                       "rowid conflict action is not supported"));
  }

  BoundMutationTarget target{
      .table = *table_id,
      .root_page = table.root_page,
      .span = name.span,
      .rowid_alias = table.rowid_alias,
  };
  target.columns.reserve(table.columns.size());
  for (std::size_t index = 0; index < table.columns.size(); ++index) {
    const CatalogColumn& column = table.columns[index];
    if (column.effective_not_null_conflict.has_value() &&
        *column.effective_not_null_conflict != ConflictAction::kDefault &&
        *column.effective_not_null_conflict != ConflictAction::kAbort) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                         "NOT NULL conflict action is not supported"));
    }
    if (column.default_expression.has_value() && column.missing_record_value == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, name.span,
                                         "non-constant column defaults are not supported"));
    }
    target.columns.push_back(BoundMutationColumn{
        .column = ColumnId{index},
        .name = column.name,
        .declared_type = column.declared_type.has_value()
                             ? std::optional<std::string_view>{*column.declared_type}
                             : std::nullopt,
        .affinity = column.affinity,
        .not_null = column.effective_not_null_conflict.has_value(),
        .rowid_alias = table.rowid_alias == ColumnId{index},
    });
  }
  const std::span<const IndexId> table_indexes = catalog_->table_indexes(*table_id);
  target.indexes.reserve(table_indexes.size());
  for (const IndexId index_id : table_indexes) {
    const CatalogIndex& index = catalog_->index(index_id);
    const bool conflict_supported = !index.conflict_action.has_value() ||
                                    *index.conflict_action == ConflictAction::kDefault ||
                                    *index.conflict_action == ConflictAction::kAbort;
    if (index.partial_predicate.has_value() || index.key_term_count == 0U ||
        index.key_term_count > std::numeric_limits<std::uint32_t>::max() ||
        index.terms.size() != index.key_term_count + 1U || !conflict_supported ||
        !std::holds_alternative<RowIdIndexTerm>(index.terms.back().target)) {
      return std::unexpected(BinderError(BindErrorCode::kIndexedTableUnsupported, name.span,
                                         "index shape is not supported for mutation"));
    }
    BoundIndexMaintenance maintenance{
        .index = index_id,
        .root_page = index.root_page,
        .unique = index.unique,
        .unique_not_null = index.unique_not_null,
        .key_term_count = static_cast<std::uint32_t>(index.key_term_count),
    };
    maintenance.terms.reserve(index.terms.size());
    for (std::size_t term_index = 0; term_index < index.terms.size(); ++term_index) {
      const CatalogIndexTerm& term = index.terms[term_index];
      if (FindRegisteredCollation(term.collation_name) == nullptr) {
        return std::unexpected(BinderError(BindErrorCode::kNoSuchCollation, name.span,
                                           "no such collation sequence: " + term.collation_name));
      }
      BoundIndexTerm bound_term{
          .collation_name = term.collation_name,
          .order = term.order,
      };
      if (term_index < index.key_term_count) {
        const auto* column = std::get_if<ColumnId>(&term.target);
        if (column == nullptr || column->value >= table.columns.size()) {
          return std::unexpected(BinderError(BindErrorCode::kIndexedTableUnsupported, name.span,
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
      .kind = BoundSourceKind::kCatalogTable,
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
      SchemaLookupError(BindErrorCode::kNoSuchColumn, name_span, "no such column: " + *name));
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
  return conflict == ConflictAction::kDefault || conflict == ConflictAction::kAbort;
}

BindError StatementBinder::UnsupportedConflict(SourceSpan span) {
  return BinderError(BindErrorCode::kUnsupportedFeature, span,
                     "non-default conflict actions are not supported");
}

BindExpected<void> StatementBinder::ValidateCreateDefault(ExpressionId id,
                                                          std::string_view column_name) const {
  const SourceSpan span = tree_.expression(id).span;
  while (true) {
    const auto& payload = tree_.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    if (const auto* unary = std::get_if<UnaryExpression>(&payload);
        unary != nullptr &&
        (unary->op == UnaryOperator::kPositive || unary->op == UnaryOperator::kNegative)) {
      id = unary->operand;
      continue;
    }
    if (const auto* literal = std::get_if<LiteralExpression>(&payload); literal != nullptr) {
      auto validated = ValidateLiteralToken(*literal, true);
      if (!validated.has_value()) {
        return std::unexpected(std::move(validated.error()));
      }
      if (literal->kind == LiteralKind::kCurrentDate ||
          literal->kind == LiteralKind::kCurrentTime ||
          literal->kind == LiteralKind::kCurrentTimestamp) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                           "current-time defaults are not supported"));
      }
      return {};
    }
    const auto* identifier = std::get_if<IdentifierExpression>(&payload);
    if (identifier != nullptr && internal::DefaultBooleanValue(tree_, *identifier).has_value()) {
      return {};
    }
    if (identifier != nullptr || std::holds_alternative<VariableExpression>(payload)) {
      return std::unexpected(BinderError(
          BindErrorCode::InvalidDefault, span,
          "default value of column [" + std::string{column_name} + "] is not constant"));
    }
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "default value must be a constant literal"));
  }
}

BindExpected<void> StatementBinder::MaterializeInsertDefaults(BoundInsert::Impl& insert) {
  if (!insert.default_values && !insert.explicit_columns) {
    return {};
  }
  std::vector<bool> supplied(insert.explicit_columns ? insert.target.columns.size() : 0U, false);
  if (insert.explicit_columns) {
    for (const BoundInsertValue& value : insert.values) {
      if (value.target.column.has_value()) {
        supplied[value.target.column->value] = true;
      }
    }
  }
  std::optional<BindError> value_error;
  for (BoundMutationColumn& column : insert.target.columns) {
    if (column.rowid_alias || (!supplied.empty() && supplied[column.column.value])) {
      continue;
    }
    const auto& expression =
        catalog_->column(insert.target.table, column.column).default_expression;
    if (!expression.has_value()) {
      continue;
    }
    auto materialized = MaterializeConstantDefault(catalog_->definition(expression->definition),
                                                   expression->expression, column.affinity,
                                                   ConstantSyntaxOrigin::Schema);
    if (!materialized.has_value()) {
      BindError error = std::move(materialized.error());
      error.span = insert.target.span;
      if (!error.value_requirement) {
        return std::unexpected(std::move(error));
      }
      value_error = std::move(error);
      continue;
    }
    column.default_value = std::move(*materialized);
  }
  if (value_error.has_value()) {
    return std::unexpected(std::move(*value_error));
  }
  return {};
}

BindExpected<SqlValue> StatementBinder::MaterializeSyntaxConstant(const SyntaxTree& tree,
                                                                  ExpressionId id,
                                                                  ConstantSyntaxOrigin origin) {
  compiler_detail::ContinuationStack<ExpressionId> negations;
  std::optional<SqlValue> signed_literal;
  while (true) {
    const auto& payload = tree.expression(id).payload;
    if (const auto* parenthesized = std::get_if<ParenthesizedExpression>(&payload);
        parenthesized != nullptr) {
      id = parenthesized->inner;
      continue;
    }
    const auto* unary = std::get_if<UnaryExpression>(&payload);
    if (unary == nullptr ||
        (unary->op != UnaryOperator::kPositive && unary->op != UnaryOperator::kNegative)) {
      break;
    }
    if (unary->op == UnaryOperator::kNegative) {
      const auto* literal = internal::UnaryNumericLiteral(tree, unary->operand);
      if (literal != nullptr &&
          (literal->kind == LiteralKind::kInteger || literal->kind == LiteralKind::kReal)) {
        if (auto validated = ValidateLiteralToken(tree, *literal, true); !validated.has_value()) {
          return std::unexpected(std::move(validated.error()));
        }
        auto materialized = MaterializeBoundLiteral(
            {.kind = literal->kind, .token = Utf8View{SpanText(tree, literal->token)}},
            literal->token, true);
        if (!materialized.has_value()) {
          return std::unexpected(std::move(materialized.error()));
        }
        signed_literal.emplace(std::move(*materialized));
        break;
      }
      negations.Push(ExpressionId{id});
    }
    id = unary->operand;
  }
  BindExpected<SqlValue> value = signed_literal.has_value()
                                     ? std::move(*signed_literal)
                                     : MaterializeSyntaxConstantLeaf(tree, id, origin);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  if (!negations.empty()) {
    const SqlValue zero = SqlValue::Integer(0);
    while (!negations.empty()) {
      static_cast<void>(negations.Pop());
      SqlValue result;
      SqlValueAccess::Subtract(result, zero, *value);
      value = std::move(result);
    }
  }
  return value;
}

BindExpected<SqlValue> StatementBinder::MaterializeSyntaxConstantLeaf(const SyntaxTree& tree,
                                                                      ExpressionId id,
                                                                      ConstantSyntaxOrigin origin) {
  const Expression& expression = tree.expression(id);
  if (const auto* literal = std::get_if<LiteralExpression>(&expression.payload);
      literal != nullptr) {
    const std::string_view token = SpanText(tree, literal->token);
    if (origin == ConstantSyntaxOrigin::Schema && literal->kind == LiteralKind::kNull &&
        IsExactlyTokenKind(token, TokenKind::kVariable)) {
      return SqlValue{};
    }
    BindExpected<void> validated = ValidateLiteralToken(tree, *literal, true);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    if (literal->kind == LiteralKind::kCurrentDate || literal->kind == LiteralKind::kCurrentTime ||
        literal->kind == LiteralKind::kCurrentTimestamp) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                         "current-time defaults are not supported"));
    }
    return MaterializeLiteralValue(literal->kind, token, literal->token);
  }
  if (const auto* identifier = std::get_if<IdentifierExpression>(&expression.payload);
      identifier != nullptr) {
    if (const auto boolean = internal::DefaultBooleanValue(tree, *identifier);
        boolean.has_value()) {
      return SqlValue::Integer(*boolean ? 1 : 0);
    }
  }
  return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expression.span,
                                     "default value must be a constant literal"));
}

BindExpected<std::shared_ptr<const SqlValue>> StatementBinder::MaterializeConstantDefault(
    const SyntaxTree& tree, ExpressionId id, TypeAffinity affinity, ConstantSyntaxOrigin origin) {
  BindExpected<SqlValue> value = MaterializeSyntaxConstant(tree, id, origin);
  if (!value.has_value()) {
    return std::unexpected(std::move(value.error()));
  }
  return std::make_shared<const SqlValue>(ApplyAffinity(std::move(*value), affinity));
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
           (subquery->kind == SubqueryKind::kScalar || subquery->kind == SubqueryKind::kExists ||
            subquery->kind == SubqueryKind::kMembership);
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
  return false;
}

}  // namespace modern_sqlite::binder_detail
