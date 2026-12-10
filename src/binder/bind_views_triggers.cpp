#include <algorithm>
#include <functional>

#include "modern_sqlite/syntax/lexer.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<std::vector<std::string>> StatementBinder::PrepareViewColumns(ViewId view_id,
                                                                           SourceSpan span) {
  const CatalogView& view = catalog_->view(view_id);
  if (std::ranges::find(*active_views_, view_id) != active_views_->end()) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  child.restrict_to_main_schema_ = restrict_to_main_schema_ || view.scope == SchemaScope::Main;
  child.parameter_bindings_.resize(view_tree.expressions().size());
  child.query_source_preparations_.resize(view_tree.select_queries().size());
  child.query_bindings_.resize(view_tree.select_queries().size());
  if (auto with_ok = child.ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  if (child.NeedsConstructionNormalization()) {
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
      return std::unexpected(BinderError(BindErrorCode::ColumnCountMismatch, span,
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
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
                                       "view " + view.name + " is circularly defined"));
  }
  const SyntaxTree& view_tree = catalog_->definition(view.definition);
  const auto* create_view = std::get_if<CreateViewStatement>(&view_tree.statement());
  if (create_view == nullptr || create_view->query.value >= view_tree.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "catalog view definition is invalid"));
  }
  struct ActiveViewGuard {
    std::vector<ViewId>* stack;
    ~ActiveViewGuard() { stack->pop_back(); }
  };
  active_views_->push_back(view_id);
  const ActiveViewGuard guard{.stack = active_views_};

  StatementBinder child(view_tree, impl_, catalog_, environment_, options_, next_source_id_,
                        active_views_, next_values_producer_id_);
  child.restrict_to_main_schema_ = restrict_to_main_schema_ || view.scope == SchemaScope::Main;
  auto bound = child.BindViewRootAsNestedQuery(create_view->query, active_query_, span);
  if (!bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }
  core_metadata_.resize(impl_->query_cores.size());
  return *bound;
}

BindExpected<BoundQueryId> StatementBinder::BindTempSchemaSubquery(SourceSpan span,
                                                                   std::uint16_t database_index) {
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
  }
  constexpr std::array<std::string_view, 5U> kColNames = {"type", "name", "tbl_name", "rootpage",
                                                          "sql"};
  constexpr std::array<TypeAffinity, 5U> kColAffinities = {
      TypeAffinity::Text, TypeAffinity::Text, TypeAffinity::Text, TypeAffinity::Integer,
      TypeAffinity::Text};
  const auto append_lit = [&](SqlValue value,
                              TypeAffinity affinity) -> BindExpected<BoundExpressionId> {
    return AppendExpression(span, BoundLiteralExpression{.value = std::move(value)},
                            ExpressionProperties{.affinity = affinity, .collation = std::nullopt},
                            ExpressionFlagSource::ExplicitProperties);
  };

  std::vector<std::vector<BoundExpressionId>> rows;
  for (const CatalogTable& tbl : catalog_->tables()) {
    if (tbl.database_index != database_index) {
      continue;
    }
    std::vector<BoundExpressionId> row;
    row.reserve(5U);
    auto c0 = append_lit(SqlValue::Text("table"), TypeAffinity::Text);
    auto c1 = append_lit(SqlValue::Text(tbl.name), TypeAffinity::Text);
    auto c2 = append_lit(SqlValue::Text(tbl.name), TypeAffinity::Text);
    auto c3 = append_lit(SqlValue::Integer(static_cast<std::int64_t>(tbl.root_page.value)),
                         TypeAffinity::Integer);
    auto c4 = append_lit(
        SqlValue::Text(std::string{catalog_->definition(tbl.definition).source().bytes()}),
        TypeAffinity::Text);
    if (!c0.has_value() || !c1.has_value() || !c2.has_value() || !c3.has_value() ||
        !c4.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "unable to materialize schema table row"));
    }
    row.push_back(*c0);
    row.push_back(*c1);
    row.push_back(*c2);
    row.push_back(*c3);
    row.push_back(*c4);
    rows.push_back(std::move(row));
  }
  for (const CatalogIndex& idx : catalog_->indexes()) {
    if (idx.database_index != database_index) {
      continue;
    }
    std::vector<BoundExpressionId> row;
    row.reserve(5U);
    auto c0 = append_lit(SqlValue::Text("index"), TypeAffinity::Text);
    auto c1 = append_lit(SqlValue::Text(idx.name), TypeAffinity::Text);
    auto c2 = append_lit(SqlValue::Text(catalog_->table(idx.table).name), TypeAffinity::Text);
    auto c3 = append_lit(SqlValue::Integer(static_cast<std::int64_t>(idx.root_page.value)),
                         TypeAffinity::Integer);
    auto c4 = idx.origin == IndexOrigin::CreateIndex
                  ? append_lit(SqlValue::Text(std::string{
                                   catalog_->definition(idx.definition).source().bytes()}),
                               TypeAffinity::Text)
                  : append_lit(SqlValue{}, TypeAffinity::Text);
    if (!c0.has_value() || !c1.has_value() || !c2.has_value() || !c3.has_value() ||
        !c4.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                         "unable to materialize schema index row"));
    }
    row.push_back(*c0);
    row.push_back(*c1);
    row.push_back(*c2);
    row.push_back(*c3);
    row.push_back(*c4);
    rows.push_back(std::move(row));
  }
  if (database_index == kTempDatabaseIndex) {
    for (const CatalogView& view : catalog_->views()) {
      if (view.scope != SchemaScope::Temp) {
        continue;
      }
      std::vector<BoundExpressionId> row;
      row.reserve(5U);
      auto c0 = append_lit(SqlValue::Text("view"), TypeAffinity::Text);
      auto c1 = append_lit(SqlValue::Text(view.name), TypeAffinity::Text);
      auto c2 = append_lit(SqlValue::Text(view.name), TypeAffinity::Text);
      auto c3 = append_lit(SqlValue::Integer(0), TypeAffinity::Integer);
      auto c4 = append_lit(
          SqlValue::Text(std::string{catalog_->definition(view.definition).source().bytes()}),
          TypeAffinity::Text);
      if (!c0.has_value() || !c1.has_value() || !c2.has_value() || !c3.has_value() ||
          !c4.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                           "unable to materialize sqlite_temp_schema view row"));
      }
      row.push_back(*c0);
      row.push_back(*c1);
      row.push_back(*c2);
      row.push_back(*c3);
      row.push_back(*c4);
      rows.push_back(std::move(row));
    }
    for (const CatalogTrigger& trigger : catalog_->triggers()) {
      if (trigger.scope != SchemaScope::Temp) {
        continue;
      }
      std::vector<BoundExpressionId> row;
      row.reserve(5U);
      auto c0 = append_lit(SqlValue::Text("trigger"), TypeAffinity::Text);
      auto c1 = append_lit(SqlValue::Text(trigger.name), TypeAffinity::Text);
      auto c2 = append_lit(SqlValue::Text(trigger.target_name), TypeAffinity::Text);
      auto c3 = append_lit(SqlValue::Integer(0), TypeAffinity::Integer);
      auto c4 = append_lit(
          SqlValue::Text(std::string{catalog_->definition(trigger.definition).source().bytes()}),
          TypeAffinity::Text);
      if (!c0.has_value() || !c1.has_value() || !c2.has_value() || !c3.has_value() ||
          !c4.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                           "unable to materialize sqlite_temp_schema trigger row"));
      }
      row.push_back(*c0);
      row.push_back(*c1);
      row.push_back(*c2);
      row.push_back(*c3);
      row.push_back(*c4);
      rows.push_back(std::move(row));
    }
  }

  const BoundQueryId id{static_cast<std::uint32_t>(impl_->nested_queries.size() + 1U)};
  const std::size_t core_begin = impl_->query_cores.size();
  std::vector<BoundResultColumn> results;
  results.reserve(5U);

  if (rows.empty()) {
    for (std::size_t i = 0; i < 5U; ++i) {
      auto null_expr = append_lit(SqlValue{}, kColAffinities[i]);
      if (!null_expr.has_value()) {
        return std::unexpected(std::move(null_expr.error()));
      }
      results.push_back(BoundResultColumn{
          .expression = *null_expr,
          .name = std::string{kColNames[i]},
          .affinity = kColAffinities[i],
      });
    }
    auto where_false = append_lit(SqlValue::Integer(0), TypeAffinity::Integer);
    if (!where_false.has_value()) {
      return std::unexpected(std::move(where_false.error()));
    }
    impl_->query_cores.emplace_back(BoundSelectCore{
        .result_columns = results,
        .where = *where_false,
    });
  } else {
    for (std::size_t i = 0; i < 5U; ++i) {
      results.push_back(BoundResultColumn{
          .expression = rows.front()[i],
          .name = std::string{kColNames[i]},
          .affinity = kColAffinities[i],
      });
    }
    impl_->query_cores.emplace_back(BoundValuesCore{
        .rows = std::move(rows),
        .result_columns = results,
        .schedule = BoundValuesEvaluationSchedule::ConsumerFiltered,
    });
  }
  core_metadata_.resize(impl_->query_cores.size());
  impl_->nested_queries.push_back(BoundQuery{
      .id = id,
      .parent = active_query_,
      .destination = BoundQueryDestination::Materialized,
      .core_begin = core_begin,
      .core_count = 1U,
      .output_columns = std::move(results),
  });
  return id;
}

BindExpected<BoundQueryId> StatementBinder::BindViewRootAsNestedQuery(SelectQueryId view_query,
                                                                      BoundQueryId parent_query,
                                                                      SourceSpan span) {
  if (impl_->nested_queries.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound query identity overflow"));
  }
  if (auto with_ok = ValidateAllWithClauseDuplicates(); !with_ok.has_value()) {
    return std::unexpected(std::move(with_ok.error()));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, span,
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
      .destination = BoundQueryDestination::Materialized,
  });
  const std::size_t expr_begin = impl_->expressions.size();
  active_query_ = id;
  outer_scope_ = nullptr;
  definition_name_scope_ = nullptr;
  active_syntax_query_flag_ = false;
  active_syntax_function_flag_ = false;
  active_on_origin_.reset();

  if (NeedsConstructionNormalization()) {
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
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expr.span,
                                         "parameters are not allowed in views"));
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(view.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, view.name.span,
                                       "only the main and temp schemas are writable"));
  }
  SchemaScope target_scope = view.temporary ? SchemaScope::Temp : SchemaScope::Main;
  if (parts->size() == 2U) {
    if (view.temporary) {
      if (!IsTempSchemaName(parts->front())) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, view.name.span,
                                           "temporary view name must be unqualified"));
      }
      target_scope = SchemaScope::Temp;
    } else if (IsTempSchemaName(parts->front())) {
      target_scope = SchemaScope::Temp;
    } else if (NamesEqual(parts->front(), catalog_->schema_name())) {
      target_scope = SchemaScope::Main;
    } else {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, view.name.span,
                                         "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view view_name = parts->back();
  if (HasSqlitePrefix(view_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::ObjectNameReserved, view.name.span,
                          "object name reserved for internal use: " + std::string{view_name}));
  }
  if (target_scope == SchemaScope::Main) {
    // Reject persistent views that explicitly reference temp schema objects.
    const auto check_core_for_temp_ref = [&](const QueryCore& qcore) -> BindExpected<void> {
      const auto* sc = std::get_if<SelectCore>(&qcore);
      if (sc == nullptr) {
        return {};
      }
      for (const TableSource& src : sc->from) {
        if (src.subquery.has_value() || src.name.parts.empty()) {
          continue;
        }
        auto src_parts = NameParts(src.name);
        if (!src_parts.has_value()) {
          continue;
        }
        if ((src_parts->size() == 2U && IsTempSchemaName(src_parts->front())) ||
            (src_parts->size() == 1U && IsTempSchemaTableName(src_parts->front()))) {
          return std::unexpected(BinderError(
              BindErrorCode::UnsupportedFeature, src.name.span,
              "view " + std::string{view_name} + " cannot reference objects in database temp"));
        }
      }
      return {};
    };
    for (const SelectStatement& sq : tree_.select_queries()) {
      if (auto ok = check_core_for_temp_ref(sq.first); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      for (const CompoundTerm& term : sq.compounds) {
        if (auto ok = check_core_for_temp_ref(term.core); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
    }
    if (catalog_->FindIndex(view_name).has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::ViewAlreadyExists, view.name.span,
                            "there is already an index named " + std::string{view_name}));
    }
    if (catalog_->FindTable(view_name).has_value() ||
        catalog_->FindView(view_name, SchemaScope::Main).has_value() ||
        catalog_->FindVirtualTable(view_name).has_value()) {
      if (!view.if_not_exists) {
        return std::unexpected(
            SchemaLookupError(BindErrorCode::ViewAlreadyExists, view.name.span,
                              "view " + std::string{view_name} + " already exists"));
      }
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::CreateView,
          .scope = SchemaScope::Main,
          .object_type = "view",
          .object_name = std::string{view_name},
          .target_name = std::string{view_name},
          .no_op = true,
      };
    }
  } else {
    if (catalog_->FindView(view_name, SchemaScope::Temp).has_value()) {
      if (!view.if_not_exists) {
        return std::unexpected(
            SchemaLookupError(BindErrorCode::ViewAlreadyExists, view.name.span,
                              "view " + std::string{view_name} + " already exists"));
      }
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::CreateView,
          .scope = SchemaScope::Temp,
          .object_type = "view",
          .object_name = std::string{view_name},
          .target_name = std::string{view_name},
          .no_op = true,
      };
    }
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
      .kind = BoundSchemaDdlKind::CreateView,
      .scope = target_scope,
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
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, drop.name.span,
                                       "only the main and temp schemas are writable"));
  }
  std::optional<SchemaScope> explicit_scope;
  if (parts->size() == 2U) {
    if (IsTempSchemaName(parts->front())) {
      explicit_scope = SchemaScope::Temp;
    } else if (NamesEqual(parts->front(), catalog_->schema_name())) {
      explicit_scope = SchemaScope::Main;
    } else {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, drop.name.span,
                                         "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view view_name = parts->back();
  if (!explicit_scope.has_value() || *explicit_scope == SchemaScope::Temp) {
    if (const auto temp_existing = catalog_->FindView(view_name, SchemaScope::Temp);
        temp_existing.has_value()) {
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::DropView,
          .scope = SchemaScope::Temp,
          .object_type = "view",
          .object_name = catalog_->view(*temp_existing).name,
          .no_op = false,
      };
    }
    if (explicit_scope == SchemaScope::Temp) {
      if (!drop.if_exists) {
        return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchView, drop.name.span,
                                                 "no such view: temp." + std::string{view_name}));
      }
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::DropView,
          .scope = SchemaScope::Temp,
          .object_type = "view",
          .object_name = std::string{view_name},
          .no_op = true,
      };
    }
  }
  if (catalog_->FindTable(view_name).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::NoSuchView, drop.name.span,
                          "use DROP TABLE to delete table " + std::string{view_name}));
  }
  const std::optional<ViewId> existing = catalog_->FindView(view_name, SchemaScope::Main);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchView, drop.name.span,
                                               "no such view: " + std::string{view_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::DropView,
        .scope = SchemaScope::Main,
        .object_type = "view",
        .object_name = std::string{view_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::DropView,
      .scope = SchemaScope::Main,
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
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expr.span,
                                         "trigger cannot use variables"));
    }
  }
  BindExpected<DecodedNameParts> name_parts = NameParts(trigger.name);
  if (!name_parts.has_value()) {
    return std::unexpected(std::move(name_parts.error()));
  }
  if (name_parts->empty() || name_parts->size() > 2U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, trigger.name.span,
                                       "only the main and temp schemas are writable"));
  }
  SchemaScope trigger_scope = trigger.temporary ? SchemaScope::Temp : SchemaScope::Main;
  if (name_parts->size() == 2U) {
    if (trigger.temporary) {
      if (!IsTempSchemaName(name_parts->front())) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, trigger.name.span,
                                           "temporary trigger name must be unqualified"));
      }
      trigger_scope = SchemaScope::Temp;
    } else if (IsTempSchemaName(name_parts->front())) {
      trigger_scope = SchemaScope::Temp;
    } else if (NamesEqual(name_parts->front(), catalog_->schema_name())) {
      trigger_scope = SchemaScope::Main;
    } else {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, trigger.name.span,
                                         "unknown database " + std::string{name_parts->front()}));
    }
  }
  const std::string_view trigger_name = name_parts->back();
  if (HasSqlitePrefix(trigger_name)) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::ObjectNameReserved, trigger.name.span,
                          "object name reserved for internal use: " + std::string{trigger_name}));
  }
  if (catalog_->FindTrigger(trigger_name, trigger_scope).has_value()) {
    if (!trigger.if_not_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::TriggerAlreadyExists, trigger.name.span,
                            "trigger " + std::string{trigger_name} + " already exists"));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::CreateTrigger,
        .scope = trigger_scope,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  BindExpected<DecodedNameParts> target_parts = NameParts(trigger.target);
  if (!target_parts.has_value()) {
    return std::unexpected(std::move(target_parts.error()));
  }
  if (target_parts->empty() || target_parts->size() > 2U) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::NoSuchTable, trigger.target.span,
                          "no such table: " + std::string{SpanText(trigger.target.span)}));
  }
  if (trigger_scope == SchemaScope::Main && target_parts->size() != 1U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, trigger.target.span,
                                       "CREATE TRIGGER target table must be unqualified"));
  }
  const std::string_view target_req = target_parts->back();
  std::optional<TableId> target_table;
  std::optional<ViewId> target_view;
  SchemaScope resolved_target_scope = SchemaScope::Main;
  if (target_parts->size() == 2U) {
    if (IsTempSchemaName(target_parts->front())) {
      target_table = catalog_->FindTable(target_req, kTempDatabaseIndex);
      if (!target_table.has_value()) {
        target_view = catalog_->FindView(target_req, SchemaScope::Temp);
      }
      resolved_target_scope = SchemaScope::Temp;
    } else if (NamesEqual(target_parts->front(), catalog_->schema_name())) {
      target_table = catalog_->FindTable(target_req, kMainDatabaseIndex);
      if (!target_table.has_value()) {
        target_view = catalog_->FindView(target_req, SchemaScope::Main);
      }
      resolved_target_scope = SchemaScope::Main;
    } else {
      return std::unexpected(SchemaLookupError(
          BindErrorCode::NoSuchTable, trigger.target.span,
          "no such table: " + std::string{target_parts->front()} + "." + std::string{target_req}));
    }
  } else if (trigger_scope == SchemaScope::Temp) {
    if (const auto tt = catalog_->FindTable(target_req, kTempDatabaseIndex); tt.has_value()) {
      target_table = tt;
      resolved_target_scope = SchemaScope::Temp;
    } else if (const auto tv = catalog_->FindView(target_req, SchemaScope::Temp); tv.has_value()) {
      target_view = tv;
      resolved_target_scope = SchemaScope::Temp;
    } else {
      target_table = catalog_->FindTable(target_req, kMainDatabaseIndex);
      if (!target_table.has_value()) {
        target_view = catalog_->FindView(target_req, SchemaScope::Main);
      }
      resolved_target_scope = SchemaScope::Main;
    }
  } else {
    target_table = catalog_->FindTable(target_req, kMainDatabaseIndex);
    if (!target_table.has_value()) {
      target_view = catalog_->FindView(target_req, SchemaScope::Main);
    }
    resolved_target_scope = SchemaScope::Main;
  }
  if (!target_table.has_value() && !target_view.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, trigger.target.span,
                                             "no such table: main." + std::string{target_req}));
  }
  if (target_table.has_value()) {
    if (HasSqlitePrefix(catalog_->table(*target_table).name)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, trigger.target.span,
                                         "cannot create trigger on system table"));
    }
    if (trigger.timing == TriggerTiming::InsteadOf) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, trigger.span,
                      "cannot create INSTEAD OF trigger on table: " + std::string{target_req}));
    }
  } else {
    if (trigger.timing != TriggerTiming::InsteadOf) {
      const std::string timing_name = trigger.timing == TriggerTiming::Before ? "BEFORE" : "AFTER";
      return std::unexpected(BinderError(
          BindErrorCode::UnsupportedFeature, trigger.span,
          "cannot create " + timing_name + " trigger on view: " + std::string{target_req}));
    }
  }
  for (const TriggerBodyStatement& body_stmt : trigger.body) {
    const auto check_unqualified = [](const QualifiedName& qname) -> BindExpected<void> {
      if (qname.parts.size() != 1U) {
        return std::unexpected(BinderError(
            BindErrorCode::UnsupportedFeature, qname.span,
            "qualified table names are not allowed on INSERT, UPDATE, and DELETE statements "
            "within triggers"));
      }
      return {};
    };
    if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
      if (!ins->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, ins->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(ins->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
      if (!upd->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, upd->span,
                                           "cannot use RETURNING in a trigger"));
      }
      if (auto ok = check_unqualified(upd->table); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    } else if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
      if (!del->returning.empty()) {
        return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, del->span,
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
      .kind = BoundSchemaDdlKind::CreateTrigger,
      .scope = trigger_scope,
      .target_scope = resolved_target_scope,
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
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, drop.name.span,
                                       "only the main and temp schemas are writable"));
  }
  std::optional<SchemaScope> explicit_scope;
  if (parts->size() == 2U) {
    if (IsTempSchemaName(parts->front())) {
      explicit_scope = SchemaScope::Temp;
    } else if (NamesEqual(parts->front(), catalog_->schema_name())) {
      explicit_scope = SchemaScope::Main;
    } else {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, drop.name.span,
                                         "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view trigger_name = parts->back();
  if (!explicit_scope.has_value() || *explicit_scope == SchemaScope::Temp) {
    if (const auto temp_existing = catalog_->FindTrigger(trigger_name, SchemaScope::Temp);
        temp_existing.has_value()) {
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::DropTrigger,
          .scope = SchemaScope::Temp,
          .object_type = "trigger",
          .object_name = catalog_->trigger(*temp_existing).name,
          .no_op = false,
      };
    }
    if (explicit_scope == SchemaScope::Temp) {
      if (!drop.if_exists) {
        return std::unexpected(
            SchemaLookupError(BindErrorCode::NoSuchTrigger, drop.name.span,
                              "no such trigger: temp." + std::string{trigger_name}));
      }
      return BoundSchemaDdl{
          .catalog = catalog_,
          .required_catalog_version = catalog_->version(),
          .kind = BoundSchemaDdlKind::DropTrigger,
          .scope = SchemaScope::Temp,
          .object_type = "trigger",
          .object_name = std::string{trigger_name},
          .no_op = true,
      };
    }
  }
  const std::optional<TriggerId> existing = catalog_->FindTrigger(trigger_name, SchemaScope::Main);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTrigger, drop.name.span,
                                               "no such trigger: " + std::string{trigger_name}));
    }
    return BoundSchemaDdl{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundSchemaDdlKind::DropTrigger,
        .scope = SchemaScope::Main,
        .object_type = "trigger",
        .object_name = std::string{trigger_name},
        .no_op = true,
    };
  }
  return BoundSchemaDdl{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundSchemaDdlKind::DropTrigger,
      .scope = SchemaScope::Main,
      .object_type = "trigger",
      .object_name = catalog_->trigger(*existing).name,
      .no_op = false,
  };
}

}  // namespace modern_sqlite::binder_detail
