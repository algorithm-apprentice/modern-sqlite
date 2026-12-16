#include "modern_sqlite/syntax/parser.hpp"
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

BindSelectResult StatementBinder::RunSelect() {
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
    return std::unexpected(std::move(initialized.error()));
  }
  if (auto bound = BindQueryWithSourceTypeInfo(select, true); !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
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
  if (!insert.returning.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, insert.span,
                                       "RETURNING requires session execution"));
  }
  if (insert.alias.has_value()) {
    auto decoded_alias = Dequote(*insert.alias);
    if (!decoded_alias.has_value()) {
      return std::unexpected(std::move(decoded_alias.error()));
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
    if (!insert.upserts.empty()) {
      if (auto upserts = BindInsertUpserts(insert, *output); !upserts.has_value()) {
        return std::unexpected(std::move(upserts.error()));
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
  if (!insert.upserts.empty()) {
    if (auto upserts = BindInsertUpserts(insert, *output); !upserts.has_value()) {
      return std::unexpected(std::move(upserts.error()));
    }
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
  if (!update.from.empty()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, update.span,
                                       "UPDATE FROM requires session execution"));
  }
  if (auto source = PublishMutationSource(*target, update.alias); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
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
  if (auto source = PublishMutationSource(*target, delete_statement.alias); !source.has_value()) {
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
      return std::unexpected(std::move(name.error()));
    }
    return {};
  }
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
  if (impl_->recycled_query_source_preparations.capacity() != 0U) {
    query_source_preparations_ = std::move(impl_->recycled_query_source_preparations);
    query_source_preparations_.clear();
  }
  query_source_preparations_.resize(tree_.select_queries().size());
  const bool native_values = HasMultirowValues();
  if (!native_values && (has_params || tree_.needs_construction_normalization())) {
    if (auto parameters = AssignParameters(
            std::span<ParameterOccurrence>{precollected_params.data(), precollected_params.size()},
            params_sorted);
        !parameters.has_value()) {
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
  const std::size_t est_expressions = tree_.expressions().size() + 4U;
  impl_->expressions.reserve(est_expressions);
  impl_->expression_origins.reserve(est_expressions);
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
    return std::unexpected(std::move(id.error()));
  }
  std::optional<std::string_view> decoded_alias;
  if (alias.has_value()) {
    const std::string_view raw = SpanText(*alias);
    if (!IsQuotedToken(raw)) [[likely]] {
      decoded_alias = InternSyntaxSlice(raw);
    } else {
      auto decoded = Dequote(*alias);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      decoded_alias = InternSourceString(*decoded);
    }
  }
  const CatalogTable& table = catalog_->table(target.table);
  const std::size_t col_begin = impl_->source_columns.size();
  source_scope_.states.push_back(SourceState{
      .id = *id,
      .name = table.name,
      .alias = decoded_alias,
      .table = target.table,
      .schema_table = false,
      .source_column_begin = col_begin,
      .source_column_count = target.columns.size(),
  });
  source_scope_.table_sources.push_back(BoundTableSource{
      .id = *id,
      .kind = BoundSourceKind::CatalogTable,
      .table = target.table,
      .span = target.span,
      .source_column_count = target.columns.size(),
  });
  impl_->source_columns.reserve(col_begin + target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    const CatalogColumn& cat_col = catalog_->column(target.table, column.column);
    impl_->source_columns.push_back(BoundSourceColumn{
        .source = *id,
        .rowid_alias = target.rowid_alias == column.column,
        .name = column.name,
        .declared_type = column.declared_type,
        .affinity = column.affinity,
        .collation_name = cat_col.collation_name,
        .catalog_column = column.column,
        .catalog_table = target.table,
        .source_column_begin = col_begin,
        .is_virtual_column = cat_col.is_virtual(),
    });
  }
  return {};
}

BindExpected<void> StatementBinder::PublishUpsertExcludedSource(const BoundMutationTarget& target) {
  auto id = AllocateSourceId(target.span);
  if (!id.has_value()) {
    return std::unexpected(std::move(id.error()));
  }
  const std::size_t col_begin = impl_->source_columns.size();
  source_scope_.states.push_back(SourceState{
      .id = *id,
      .name = "excluded",
      .alias = std::nullopt,
      .table = target.table,
      .schema_table = false,
      .upsert_excluded = true,
      .source_column_begin = col_begin,
      .source_column_count = target.columns.size(),
  });
  source_scope_.table_sources.push_back(BoundTableSource{
      .id = *id,
      .kind = BoundSourceKind::CatalogTable,
      .table = target.table,
      .span = target.span,
      .source_column_count = target.columns.size(),
  });
  impl_->source_columns.reserve(col_begin + target.columns.size());
  for (const BoundMutationColumn& column : target.columns) {
    impl_->source_columns.push_back(BoundSourceColumn{
        .source = *id,
        .rowid_alias = target.rowid_alias == column.column,
        .name = column.name,
        .declared_type = column.declared_type,
        .affinity = column.affinity,
        .collation_name = catalog_->column(target.table, column.column).collation_name,
        .catalog_column = column.column,
        .catalog_table = std::nullopt,
        .source_column_begin = col_begin,
    });
  }
  return {};
}

BindExpected<void> StatementBinder::BindInsertUpserts(const InsertStatement& insert,
                                                      BoundInsert::Impl& output) {
  if (auto source = PublishMutationSource(output.target, insert.alias); !source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }
  const SourceState target_state = source_scope_.states.back();
  output.target_source_id = target_state.id;
  output.target_source_column_begin = target_state.source_column_begin;
  const std::string_view effective_target_qual =
      target_state.alias.has_value() ? *target_state.alias : target_state.name;
  const CatalogTable& table = catalog_->table(output.target.table);
  const UpsertQualifierStrip target_strip{
      .schema = table.schema_name,
      .qualifier = effective_target_qual,
  };
  const UpsertQualifierStrip catalog_table_strip{
      .schema = table.schema_name,
      .qualifier = table.name,
  };

  // SQLite allows a target table or alias named "excluded" to shadow the excluded pseudo-table.
  std::optional<SourceState> excluded_state;
  std::optional<BoundTableSource> excluded_table_source;
  if (!NamesEqual(effective_target_qual, "excluded")) {
    if (auto excl = PublishUpsertExcludedSource(output.target); !excl.has_value()) {
      return std::unexpected(std::move(excl.error()));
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
          return std::unexpected(std::move(validated.error()));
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
            return std::unexpected(std::move(parts.error()));
          }
          if (parts->size() >= 2U) {
            const SourceQualification qual{
                .schema = parts->size() == 3U ? std::optional<std::string_view>{(*parts)[0]}
                                              : std::nullopt,
                .name = (*parts)[parts->size() - 2U],
            };
            if (!QualifiedSourceMatches(target_state, qual)) {
              return std::unexpected(
                  SchemaLookupError(BindErrorCode::NoSuchColumn, inner.span,
                                    "no such column: " + std::string{SpanText(inner.span)}));
            }
          }
          const std::string_view col_name = parts->back();
          if (const auto col_id = catalog_->FindColumn(output.target.table, col_name);
              col_id.has_value()) {
            info.column = *col_id;
            info.is_rowid =
                output.target.rowid_alias.has_value() && *output.target.rowid_alias == *col_id;
            info.collation = table.columns[col_id->value].collation_name;
            bound_clause.conflict_target_fields.push_back(BoundMutationField{
                .column = col_id,
                .rowid = info.is_rowid,
            });
          } else if (!table.without_rowid && IsRowIdName(col_name)) {
            info.is_rowid = true;
            info.column = output.target.rowid_alias;
            info.collation = "BINARY";
            bound_clause.conflict_target_fields.push_back(BoundMutationField{
                .column = output.target.rowid_alias,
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
            return std::unexpected(std::move(decoded.error()));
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
        for (std::size_t idx_pos = 0U; idx_pos < output.target.indexes.size(); ++idx_pos) {
          const CatalogIndex& idx = catalog_->index(output.target.indexes[idx_pos].index);
          if (!idx.unique || idx.key_term_count != terms.size()) {
            continue;
          }
          if (idx.partial_predicate.has_value()) {
            if (!clause.target_where.has_value()) {
              continue;
            }
            const SyntaxTree& def_tree = catalog_->definition(idx.partial_predicate->definition);
            const std::string_view idx_pred =
                Slice(def_tree.source(),
                      def_tree.expression(idx.partial_predicate->expression).span)
                    .value_or(Utf8View{})
                    .bytes();
            const std::string_view target_pred =
                SpanText(tree_.expression(*clause.target_where).span);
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
                  if (const auto* p = std::get_if<ParenthesizedExpression>(&e.payload);
                      p != nullptr) {
                    idx_unwrapped = p->inner;
                  } else if (const auto* c = std::get_if<CollateExpression>(&e.payload);
                             c != nullptr) {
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
        auto field = LookupMutationField(output.target, assignment.column);
        if (!field.has_value()) {
          return std::unexpected(std::move(field.error()));
        }
        BoundMutationField resolved;
        if (field->has_value()) {
          resolved = field->value();
          if (resolved.column.has_value() &&
              resolved.column->value < output.target.columns.size() &&
              output.target.columns[resolved.column->value].generated_kind !=
                  GeneratedColumnKind::None) {
            return std::unexpected(BinderError(
                BindErrorCode::InvalidInput, assignment.column,
                "cannot UPDATE generated column \"" +
                    std::string{output.target.columns[resolved.column->value].name} + "\""));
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
        if (!expression.has_value() && expression.error().value_requirement &&
            scope.requires_value) {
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
          auto rejected = ResolveMutationField(output.target, assignment.column);
          if (!rejected.has_value()) {
            return std::unexpected(std::move(rejected.error()));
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
          return std::unexpected(std::move(where.error()));
        }
        bound_clause.where = *where;
      }
      if (value_error.has_value()) {
        return std::unexpected(std::move(value_error->second));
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
    return std::unexpected(std::move(name.error()));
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
