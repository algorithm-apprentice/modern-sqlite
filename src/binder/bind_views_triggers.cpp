#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<std::vector<std::string>> StatementBinder::PrepareViewColumns(ViewId view_id,
                                                                           SourceSpan span) {
  const CatalogView& view = catalog_->view(view_id);
  if (std::ranges::find(*active_views_, view_id) != active_views_->end()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  child.parameter_bindings_.resize(view_tree.expressions().size());
  child.query_source_preparations_.resize(view_tree.select_queries().size());
  child.query_bindings_.resize(view_tree.select_queries().size());
  if (auto with_ok = child.ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  if (child.HasMultirowValues()) {
    if (auto norm = child.NormalizeConstruction(); !norm.has_value()) {
      return std::unexpected(std::move(norm.error()));
    }
  }
  const SelectStatement& query = view_tree.select_query(create_view->query);
  PreparedQuerySources& prepared = child.query_source_preparations_[create_view->query.value];
  if (auto expanded =
          child.PrepareSources(SourceQueryPreparation{.syntax = &query, .prepared = &prepared});
      !expanded.has_value()) {
    return std::unexpected(std::move(expanded.error()));
  }
  auto columns = child.PrepareDerivedTableColumns(create_view->query);
  if (!columns.has_value()) {
    return std::unexpected(std::move(columns.error()));
  }
  if (!view.column_names.empty()) {
    if (view.column_names.size() != columns->size()) {
      return std::unexpected(BinderError(BindErrorCode::kColumnCountMismatch, span,
                                         "expected " + std::to_string(view.column_names.size()) +
                                             " columns for '" + view.name + "' but got " +
                                             std::to_string(columns->size())));
    }
    *columns = view.column_names;
    DeduplicateDerivedColumnNames(*columns);
  }
  return columns;
}

BindExpected<BoundQueryId> StatementBinder::BindViewSubquery(ViewId view_id, SourceSpan span) {
  const CatalogView& view = catalog_->view(view_id);
  if (std::ranges::find(*active_views_, view_id) != active_views_->end()) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  auto bound = child.BindViewRootAsNestedQuery(create_view->query, active_query_, span);
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  core_metadata_.resize(impl_->query_cores.size());
  return *bound;
}

BindExpected<BoundQueryId> StatementBinder::BindViewRootAsNestedQuery(SelectQueryId view_query,
                                                                      BoundQueryId parent_query,
                                                                      SourceSpan span) {
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::kInternalInvariant, span, "bound query identity overflow"));
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, span,
                                         "parameters are not allowed in views"));
    }
  }
  parameter_bindings_.resize(tree_.expressions().size());
  query_source_preparations_.resize(tree_.select_queries().size());
  query_bindings_.resize(tree_.select_queries().size());
  core_metadata_.resize(impl_->query_cores.size());

  const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  impl_->nested_queries.push_back(BoundQuery{
      .id = id,
      .parent = parent_query,
      .destination = BoundQueryDestination::kMaterialized,
  });
  const std::size_t expr_begin = impl_->expressions.size();
  active_query_ = id;
  outer_scope_ = nullptr;
  definition_name_scope_ = nullptr;
  active_syntax_query_flag_ = false;
  active_syntax_function_flag_ = false;
  active_on_origin_.reset();

  if (HasMultirowValues()) {
    if (auto norm = NormalizeConstruction(); !norm.has_value()) {
      return std::unexpected(std::move(norm.error()));
    }
  }

  if (auto bound = BindQueryWithSourceTypeInfo(tree_.select_query(view_query), false, view_query);
      !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  for (std::size_t idx = expr_begin; idx < impl_->expression_origins.size(); ++idx) {
    impl_->expression_origins[idx].reset();
  }
  return id;
}

BindExpected<BoundSchemaDdl> StatementBinder::RunCreateView() {
  const auto& view = std::get<CreateViewStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  if (view.temporary) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, view.span,
                                       "TEMPORARY views are not supported"));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expr.span,
                                         "parameters are not allowed in views"));
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(view.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, view.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view view_name = parts->back();
  if (HasSqlitePrefix(view_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kObjectNameReserved, view.name.span,
                          "object name reserved for internal use: " + std::string{view_name}));
  }
  if (catalog_->FindIndex(view_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kViewAlreadyExists, view.name.span,
                          "there is already an index named " + std::string{view_name}));
  }
  if (catalog_->FindTable(view_name).has_value() || catalog_->FindView(view_name).has_value()) {
    if (!view.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kViewAlreadyExists, view.name.span,
                            "view " + std::string{view_name} + " already exists"));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kCreateView,
        .object_type = "view",
        .object_name = std::string{view_name},
        .target_name = std::string{view_name},
        .no_op = true,
    };
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  const std::size_t retained_begin = view.name.parts.back().begin().value();
  const std::size_t retained_end = view.span.end().value();
  std::string canonical_sql = "CREATE VIEW ";
  canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kCreateView,
      .object_type = "view",
      .object_name = std::string{view_name},
      .target_name = std::string{view_name},
      .canonical_sql = std::move(canonical_sql),
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunDropView() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, drop.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view view_name = parts->back();
  if (catalog_->FindTable(view_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kNoSuchView, drop.name.span,
                          "use DROP TABLE to delete table " + std::string{view_name}));
  }
  const std::optional<ViewId> existing = catalog_->FindView(view_name);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchView, drop.name.span,
                                               "no such view: " + std::string{view_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kDropView,
        .object_type = "view",
        .object_name = std::string{view_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kDropView,
      .object_type = "view",
      .object_name = catalog_->view(*existing).name,
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunCreateTrigger() {
  const auto& trigger = std::get<CreateTriggerStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  if (trigger.temporary) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.span,
                                       "TEMPORARY triggers are not supported"));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, expr.span,
                                         "trigger cannot use variables"));
    }
  }
  BindExpected<DecodedNameParts> name_parts = NameParts(trigger.name);
  if (!name_parts.has_value()) {
    return std::unexpected(std::move(name_parts.error()));
  }
  if (name_parts->empty() || name_parts->size() > 2U ||
      (name_parts->size() == 2U && !NamesEqual(name_parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view trigger_name = name_parts->back();
  if (HasSqlitePrefix(trigger_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::kObjectNameReserved, trigger.name.span,
                          "object name reserved for internal use: " + std::string{trigger_name}));
  }
  if (catalog_->FindTrigger(trigger_name).has_value()) {
    if (!trigger.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::kTriggerAlreadyExists, trigger.name.span,
                            "trigger " + std::string{trigger_name} + " already exists"));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kCreateTrigger,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  BindExpected<DecodedNameParts> target_parts = NameParts(trigger.target);
  if (!target_parts.has_value()) {
    return std::unexpected(std::move(target_parts.error()));
  }
  if (target_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.target.span,
                                       "CREATE TRIGGER target table must be unqualified"));
  }
  const std::string_view target_req = target_parts->front();
  const std::optional<TableId> target_table = catalog_->FindTable(target_req);
  const std::optional<ViewId> target_view = catalog_->FindView(target_req);
  if (!target_table.has_value() && !target_view.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, trigger.target.span,
                                             "no such table: main." + std::string{target_req}));
  }
  if (target_table.has_value()) {
    if (HasSqlitePrefix(catalog_->table(*target_table).name)) {
      return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, trigger.target.span,
                                         "cannot create trigger on system table"));
    }
    if (trigger.timing == TriggerTiming::kInsteadOf) {
      return std::unexpected(
          BinderError(BindErrorCode::kUnsupportedFeature, trigger.span,
                      "cannot create INSTEAD OF trigger on table: " + std::string{target_req}));
    }
  } else {
    if (trigger.timing != TriggerTiming::kInsteadOf) {
      const std::string timing_name = trigger.timing == TriggerTiming::kBefore ? "BEFORE" : "AFTER";
      return std::unexpected(BinderError(
          BindErrorCode::kUnsupportedFeature, trigger.span,
          "cannot create " + timing_name + " trigger on view: " + std::string{target_req}));
    }
  }
  for (const TriggerBodyStatement& body_stmt : trigger.body) {
    const auto check_unqualified = [](const QualifiedName& qname) -> BindExpected<void> {
      if (qname.parts.size() != 1U) {
        return std::unexpected(BinderError(
            BindErrorCode::kUnsupportedFeature, qname.span,
            "qualified table names are not allowed on INSERT, UPDATE, and DELETE statements "
            "within triggers"));
      }
      return {};
    };
    if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
      if (!ins->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, ins->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(ins->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
      if (!upd->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, upd->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(upd->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
      if (!del->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, del->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(del->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  const std::string canonical_target = target_table.has_value()
                                           ? catalog_->table(*target_table).name
                                           : catalog_->view(*target_view).name;
  const std::size_t retained_begin = trigger.name.parts.back().begin().value();
  const std::size_t retained_end = trigger.span.end().value();
  std::string canonical_sql = "CREATE TRIGGER ";
  canonical_sql.append(
      tree_.source().bytes().substr(retained_begin, retained_end - retained_begin));
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kCreateTrigger,
      .object_type = "trigger",
      .object_name = std::string{trigger_name},
      .target_name = canonical_target,
      .canonical_sql = std::move(canonical_sql),
      .no_op = false,
  };
}

BindExpected<BoundSchemaDdl> StatementBinder::RunDropTrigger() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, drop.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view trigger_name = parts->back();
  const std::optional<TriggerId> existing = catalog_->FindTrigger(trigger_name);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTrigger, drop.name.span,
                                               "no such trigger: " + std::string{trigger_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::kDropTrigger,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::kDropTrigger,
      .object_type = "trigger",
      .object_name = catalog_->trigger(*existing).name,
      .no_op = false,
  };
}

BindExpected<BoundPragma> StatementBinder::RunPragma() {
  const auto& pragma = std::get<PragmaStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(pragma.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, pragma.name.span,
                                       "PRAGMA schema is not supported"));
  }
  const std::string_view name = parts->back();
  if (NamesEqual(name, "foreign_key_check")) {
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      auto raw = Dequote(*pragma.value);
      std::string target = raw.has_value() ? std::move(*raw) : std::string{SpanText(*pragma.value)};
      if (!catalog_->FindTable(target).has_value() && !catalog_->FindView(target).has_value()) {
        return std::unexpected(SchemaLookupError(BindErrorCode::kNoSuchTable, *pragma.value,
                                                 "no such table: " + target));
      }
      target_name = std::move(target);
    }
    return BoundPragma{
        .kind = BoundPragmaKind::kForeignKeyCheck,
        .bool_value = std::nullopt,
        .target_name = std::move(target_name),
    };
  }
  BoundPragmaKind kind = BoundPragmaKind::kRecursiveTriggers;
  if (NamesEqual(name, "recursive_triggers")) {
    kind = BoundPragmaKind::kRecursiveTriggers;
  } else if (NamesEqual(name, "foreign_keys")) {
    kind = BoundPragmaKind::kForeignKeys;
  } else if (NamesEqual(name, "defer_foreign_keys")) {
    kind = BoundPragmaKind::kDeferForeignKeys;
  } else {
    return std::unexpected(BinderError(BindErrorCode::kUnsupportedFeature, pragma.name.span,
                                       "PRAGMA " + std::string{name} + " is not supported"));
  }
  if (!pragma.has_value || !pragma.value.has_value()) {
    return BoundPragma{.kind = kind, .bool_value = std::nullopt};
  }
  const SourceSpan value_span = *pragma.value;
  auto raw = Dequote(value_span);
  const std::string_view val_text = raw.has_value() ? std::string_view{*raw} : SpanText(value_span);
  if (NamesEqual(val_text, "on") || NamesEqual(val_text, "true") || NamesEqual(val_text, "yes")) {
    return BoundPragma{.kind = kind, .bool_value = true};
  }
  if (NamesEqual(val_text, "off") || NamesEqual(val_text, "false") || NamesEqual(val_text, "no")) {
    return BoundPragma{.kind = kind, .bool_value = false};
  }
  // Parse optional sign + whitespace + numeric prefix (matching SQLite boolean PRAGMA rules).
  std::string cleaned;
  cleaned.reserve(val_text.size());
  std::size_t pos = 0U;
  while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
    ++pos;
  }
  if (pos < val_text.size() && (val_text[pos] == '+' || val_text[pos] == '-')) {
    if (val_text[pos] == '-') {
      cleaned.push_back('-');
    }
    ++pos;
    while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
      ++pos;
    }
  }
  cleaned.append(val_text.substr(pos));
  std::int64_t parsed_int = 0;
  const auto [ptr, ec] =
      std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), parsed_int);
  if (ec == std::errc{} && ptr != cleaned.data()) {
    return BoundPragma{.kind = kind, .bool_value = parsed_int != 0};
  }
  return BoundPragma{.kind = kind, .bool_value = false};
}

}  // namespace modern_sqlite::binder_detail
