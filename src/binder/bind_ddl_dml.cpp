#include "modern_sqlite/syntax/parser.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindSelectResult StatementBinder::RunSelect() {
  auto bound = RunSelectInternal();
  if (!bound.has_value()) {
    return std::unexpected(TakeFailure());
  }
  return std::move(*bound);
}

BindExpected<BoundSelect> StatementBinder::RunSelectInternal() {
  if (!std::holds_alternative<SelectStatement>(tree_.statement())) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "syntax tree is not a SELECT statement"));
  }
  const auto& select = std::get<SelectStatement>(tree_.statement());
#ifndef NDEBUG
  if (!ValidateTree(select)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, select.span,
                                       "syntax tree contains an invalid reference"));
  }
#endif
  BindExpected<void> initialized = InitializeCommon();
  if (!initialized.has_value()) {
    return std::unexpected(initialized.error());
  }
  if (auto bound = BindQueryWithSourceTypeInfo(select, true); !bound.has_value()) {
    return std::unexpected(bound.error());
  }
  std::vector<BoundTableSource>{}.swap(source_scope_.table_sources);
  for (CoreBindingMetadata& meta : core_metadata_) {
    if (impl_->recycled_source_states_count < impl_->recycled_source_states.size() &&
        meta.source_states.capacity() > 0U && meta.source_states.capacity() <= 16U) {
      meta.source_states.clear();
      impl_->recycled_source_states[impl_->recycled_source_states_count++] =
          std::move(meta.source_states);
    }
    if (impl_->recycled_result_definitions_count < impl_->recycled_result_definitions.size() &&
        meta.result_definitions.capacity() > 0U && meta.result_definitions.capacity() <= 32U) {
      meta.result_definitions.clear();
      impl_->recycled_result_definitions[impl_->recycled_result_definitions_count++] =
          std::move(meta.result_definitions);
    }
  }
  const auto salvage_query_prep = [&](PreparedQuerySources& qprep) noexcept {
    const auto salvage_core = [&](PreparedSelectCore& cprep) noexcept {
      for (PreparedTableSource& src : cprep.sources) {
        if (impl_->recycled_subquery_columns_count < impl_->recycled_subquery_columns.size() &&
            src.definition.subquery_columns.capacity() > 0U &&
            src.definition.subquery_columns.capacity() <= 16U) {
          src.definition.subquery_columns.clear();
          impl_->recycled_subquery_columns[impl_->recycled_subquery_columns_count++] =
              std::move(src.definition.subquery_columns);
        }
      }
    };
    salvage_core(qprep.first);
    for (PreparedSelectCore& comp : qprep.compounds) {
      salvage_core(comp);
    }
  };
  salvage_query_prep(root_source_preparation_);
  for (PreparedQuerySources& qprep : query_source_preparations_) {
    salvage_query_prep(qprep);
  }
  if (impl_->recycled_query_source_preparations.capacity() == 0U &&
      query_source_preparations_.capacity() > 0U && query_source_preparations_.capacity() <= 4U) {
    query_source_preparations_.clear();
    impl_->recycled_query_source_preparations = std::move(query_source_preparations_);
  }
  if (impl_->recycled_pending_aggregates.capacity() == 0U && pending_aggregates_.capacity() > 0U &&
      pending_aggregates_.capacity() <= 16U) {
    pending_aggregates_.clear();
    impl_->recycled_pending_aggregates = std::move(pending_aggregates_);
  }
  if (cte_.has_value() && !impl_->recycled_cte_state.has_value()) {
    cte_->scopes.clear_and_trim(4U);
    cte_->expanding.clear_and_trim(8U);
    cte_->prep_stack.clear_and_trim(8U);
    cte_->recursive_tables.clear();
    impl_->recycled_cte_state = std::move(cte_);
  }
  impl_->catalog = std::move(catalog_);
  return BoundSelect(std::move(owned_impl_));
}

BindStatementResult StatementBinder::RunStatement() {
  auto bound = RunStatementInternal();
  if (!bound.has_value()) {
    return std::unexpected(TakeFailure());
  }
  return std::move(*bound);
}

BindExpected<BoundStatement> StatementBinder::RunStatementInternal() {
  if (std::holds_alternative<SelectStatement>(tree_.statement())) {
    BindExpected<BoundSelect> select = RunSelectInternal();
    if (!select.has_value()) {
      return std::unexpected(select.error());
    }
    return BoundStatement{std::in_place_type<BoundSelect>, std::move(*select)};
  }
  if (std::holds_alternative<InsertStatement>(tree_.statement())) {
    BindExpected<BoundInsert> insert = RunInsert();
    if (!insert.has_value()) {
      return std::unexpected(insert.error());
    }
    return BoundStatement{std::in_place_type<BoundInsert>, std::move(*insert)};
  }
  if (std::holds_alternative<UpdateStatement>(tree_.statement())) {
    BindExpected<BoundUpdate> update = RunUpdate();
    if (!update.has_value()) {
      return std::unexpected(update.error());
    }
    return BoundStatement{std::in_place_type<BoundUpdate>, std::move(*update)};
  }
  if (std::holds_alternative<DeleteStatement>(tree_.statement())) {
    BindExpected<BoundDelete> delete_statement = RunDelete();
    if (!delete_statement.has_value()) {
      return std::unexpected(delete_statement.error());
    }
    return BoundStatement{std::in_place_type<BoundDelete>, std::move(*delete_statement)};
  }
  if (const auto* create_table = std::get_if<CreateTableStatement>(&tree_.statement());
      create_table != nullptr) {
    if (create_table->as_query.has_value()) {
      BindExpected<BoundCreateTableAsSelect> ctas = RunCreateTableAsSelect();
      if (!ctas.has_value()) {
        return std::unexpected(ctas.error());
      }
      return BoundStatement{std::in_place_type<BoundCreateTableAsSelect>, std::move(*ctas)};
    }
    BindExpected<BoundCreateTable> create = RunCreateTable();
    if (!create.has_value()) {
      return std::unexpected(create.error());
    }
    return BoundStatement{std::in_place_type<BoundCreateTable>, std::move(*create)};
  }
  if (std::holds_alternative<CreateIndexStatement>(tree_.statement())) {
    BindExpected<BoundCreateIndex> create = RunCreateIndex();
    if (!create.has_value()) {
      return std::unexpected(create.error());
    }
    return BoundStatement{std::in_place_type<BoundCreateIndex>, std::move(*create)};
  }
  if (std::holds_alternative<CreateViewStatement>(tree_.statement())) {
    BindExpected<BoundSchemaDdl> view = RunCreateView();
    if (!view.has_value()) {
      return std::unexpected(view.error());
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*view)};
  }
  if (std::holds_alternative<CreateTriggerStatement>(tree_.statement())) {
    BindExpected<BoundSchemaDdl> trigger = RunCreateTrigger();
    if (!trigger.has_value()) {
      return std::unexpected(trigger.error());
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*trigger)};
  }
  if (std::holds_alternative<CreateVirtualTableStatement>(tree_.statement())) {
    BindExpected<BoundCreateVirtualTable> vtab = RunCreateVirtualTable();
    if (!vtab.has_value()) {
      return std::unexpected(vtab.error());
    }
    return BoundStatement{std::in_place_type<BoundCreateVirtualTable>, std::move(*vtab)};
  }
  if (const auto* drop = std::get_if<DropStatement>(&tree_.statement()); drop != nullptr) {
    if (drop->kind == DropObjectKind::Table || drop->kind == DropObjectKind::Index) {
      BindExpected<BoundDropObject> dropped =
          drop->kind == DropObjectKind::Table ? RunDropTable() : RunDropIndex();
      if (!dropped.has_value()) {
        return std::unexpected(dropped.error());
      }
      return BoundStatement{std::in_place_type<BoundDropObject>, std::move(*dropped)};
    }
    BindExpected<BoundSchemaDdl> ddl =
        drop->kind == DropObjectKind::View ? RunDropView() : RunDropTrigger();
    if (!ddl.has_value()) {
      return std::unexpected(ddl.error());
    }
    return BoundStatement{std::in_place_type<BoundSchemaDdl>, std::move(*ddl)};
  }
  if (std::holds_alternative<ReindexStatement>(tree_.statement())) {
    BindExpected<BoundReindex> reindex = RunReindex();
    if (!reindex.has_value()) {
      return std::unexpected(reindex.error());
    }
    return BoundStatement{std::in_place_type<BoundReindex>, std::move(*reindex)};
  }
  if (std::holds_alternative<PragmaStatement>(tree_.statement())) {
    BindExpected<BoundPragma> pragma = RunPragma();
    if (!pragma.has_value()) {
      return std::unexpected(pragma.error());
    }
    return BoundStatement{std::in_place_type<BoundPragma>, std::move(*pragma)};
  }
  if (std::holds_alternative<AlterTableStatement>(tree_.statement())) {
    BindExpected<BoundAlterTable> alter = RunAlterTable();
    if (!alter.has_value()) {
      return std::unexpected(alter.error());
    }
    return BoundStatement{std::in_place_type<BoundAlterTable>, std::move(*alter)};
  }
  if (std::holds_alternative<AnalyzeStatement>(tree_.statement())) {
    BindExpected<BoundAnalyze> analyze = RunAnalyze();
    if (!analyze.has_value()) {
      return std::unexpected(analyze.error());
    }
    return BoundStatement{std::in_place_type<BoundAnalyze>, std::move(*analyze)};
  }
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(environment.error());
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
      return std::unexpected(name.error());
    }
    return BoundStatement{BoundSavepoint{.name = std::move(*name)}};
  }
  if (const auto* release = std::get_if<ReleaseSavepointStatement>(&tree_.statement());
      release != nullptr) {
    BindExpected<std::string> name = Dequote(release->name);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    return BoundStatement{BoundReleaseSavepoint{.name = std::move(*name)}};
  }
  if (const auto* rollback = std::get_if<RollbackToSavepointStatement>(&tree_.statement());
      rollback != nullptr) {
    BindExpected<std::string> name = Dequote(rollback->name);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    return BoundStatement{BoundRollbackToSavepoint{.name = std::move(*name)}};
  }
  if (const auto* attach = std::get_if<AttachDatabaseStatement>(&tree_.statement());
      attach != nullptr) {
    BindExpected<std::string> schema_name = Dequote(attach->schema_name);
    if (!schema_name.has_value()) {
      return std::unexpected(schema_name.error());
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
      return std::unexpected(RecordFailure(std::move(bound_query.error())));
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
      return std::unexpected(schema_name.error());
    }
    return BoundStatement{BoundDetachDatabase{.schema_name = std::move(*schema_name)}};
  }
  if (const auto* vacuum = std::get_if<VacuumStatement>(&tree_.statement()); vacuum != nullptr) {
    std::uint16_t db_index = kMainDatabaseIndex;
    std::string schema_name{catalog_->schema_name()};
    if (vacuum->schema_name.has_value()) {
      BindExpected<std::string> decoded_schema = Dequote(*vacuum->schema_name);
      if (!decoded_schema.has_value()) {
        return std::unexpected(decoded_schema.error());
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
      return std::unexpected(RecordFailure(std::move(bound_query.error())));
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

BindExpected<BoundAnalyze> StatementBinder::RunAnalyze() {
  const auto& analyze = std::get<AnalyzeStatement>(tree_.statement());
  BindExpected<void> environment = ValidateEnvironment();
  if (!environment.has_value()) {
    return std::unexpected(environment.error());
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
      return std::unexpected(parts.error());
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
      return std::unexpected(appended.error());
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
      return std::unexpected(appended.error());
    }
    return BoundAnalyze(std::move(output));
  }

  for (std::size_t table = 0; table < catalog_->tables().size(); ++table) {
    if (auto appended = append_table(TableId{table}); !appended.has_value()) {
      return std::unexpected(appended.error());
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
  const auto colls = environment_.collations();
  if (colls.size() == 3U && colls[0] == &BinaryCollation() && colls[1] == &NoCaseCollation() &&
      colls[2] == &RTrimCollation()) [[likely]] {
    return {};
  }
  if (FindRegisteredCollation("BINARY") == nullptr) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, {}, "BINARY collation is not registered"));
  }
  if (std::ranges::any_of(colls, [](const Collation* collation) { return collation == nullptr; })) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, {},
                                       "collation registry contains a null descriptor"));
  }
  return {};
}

BindExpected<void> StatementBinder::ValidateWithClauseDuplicates(const WithClause& with) const {
  if (with.expressions.empty()) {
    return {};
  }
  if (with.expressions.size() == 1U) {
    const SourceSpan name_span = with.expressions.front().name;
    if (!IsQuotedToken(SpanText(name_span))) [[likely]] {
      return {};
    }
    auto name = Dequote(name_span);
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    return {};
  }
  std::vector<std::string> seen;
  seen.reserve(with.expressions.size());
  for (const CommonTableExpression& cte : with.expressions) {
    auto name = Dequote(cte.name);
    if (!name.has_value()) {
      return std::unexpected(name.error());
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
  const auto* root_select = std::get_if<SelectStatement>(&tree_.statement());
  const bool may_have_with = !tree_.select_queries().empty() || root_select == nullptr ||
                             root_select->with_clause.has_value();
  if (may_have_with) {
    if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
      return with_ok;
    }
  }
  if (!detached_syntax_tree_ && root_select == nullptr) {
    impl_->catalog = catalog_;
  }
  impl_->registration_generation = environment_.registration_generation();
  compiler_detail::SmallVector<ParameterOccurrence, 8U> precollected_params;
  bool params_sorted = true;
  const bool has_params = tree_.has_variables();
  const bool has_subquery_expr = tree_.has_subquery_expressions();
  const auto exprs = tree_.expressions();
  if (has_params) {
    std::size_t last_param_begin = 0U;
    for (std::size_t index = 0; index < exprs.size(); ++index) {
      const Expression& expression = exprs[index];
      if (const auto* variable = std::get_if<VariableExpression>(&expression.payload);
          variable != nullptr) {
        const std::size_t begin = variable->token.begin().value();
        if (!precollected_params.empty() && begin < last_param_begin) {
          params_sorted = false;
        }
        last_param_begin = begin;
        precollected_params.push_back(ParameterOccurrence{
            .expression = ExpressionId{index},
            .span = variable->token,
        });
      }
    }
  }
  has_parameters_ = has_params;
  has_subquery_expressions_ = has_subquery_expr;
  if (has_params) {
    parameter_bindings_.resize(exprs.size());
  }
  const std::size_t nested_query_count = tree_.select_queries().size();
  if (nested_query_count != 0U) {
    if (impl_->recycled_query_source_preparations.capacity() != 0U) {
      query_source_preparations_ = std::move(impl_->recycled_query_source_preparations);
      query_source_preparations_.clear();
    }
    query_source_preparations_.resize(nested_query_count);
    query_bindings_.resize(nested_query_count);
    impl_->nested_queries.reserve(nested_query_count);
  }
  const bool native_values = HasMultirowValues();
  if (!native_values &&
      (has_params || tree_.needs_construction_normalization() ||
       (tree_.has_function_calls() && options_.maximum_function_arguments < 8U))) {
    if (auto parameters = AssignParameters(
            std::span<ParameterOccurrence>{precollected_params.data(), precollected_params.size()},
            params_sorted);
        !parameters.has_value()) {
      return parameters;
    }
  }
  const auto* root = root_select;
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
  const std::size_t est_expressions = tree_.expressions().size() + 4U;
  impl_->expressions.reserve(est_expressions);
  impl_->expression_origins.reserve(est_expressions);
  if (native_values) {
    return NormalizeConstruction();
  }
  return {};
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
    return std::unexpected(env.error());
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
      return std::unexpected(parts.error());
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
  return MakeBindError(BindErrorCode::UnsupportedFeature, span,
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
           IdIsValid(binary->right) && (!binary->escape.has_value() || IdIsValid(*binary->escape));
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
