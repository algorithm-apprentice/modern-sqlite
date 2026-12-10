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

BindExpected<BoundPragma> StatementBinder::RunPragma() {
  const auto& pragma = std::get<PragmaStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(pragma.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, pragma.name.span, "invalid PRAGMA name"));
  }
  const bool schema_qualified = parts->size() == 2U;
  std::optional<SchemaScope> pragma_scope;
  std::optional<std::string> attached_schema_name;
  if (schema_qualified) {
    if (IsTempSchemaName(parts->front())) {
      pragma_scope = SchemaScope::Temp;
    } else if (NamesEqual(parts->front(), catalog_->schema_name())) {
      pragma_scope = SchemaScope::Main;
    } else if (const auto db_idx = catalog_->FindSchemaDatabaseIndex(parts->front());
               db_idx.has_value()) {
      const auto sname = catalog_->SchemaNameForDatabase(*db_idx);
      attached_schema_name = sname.has_value() ? std::string{*sname} : std::string{parts->front()};
    } else {
      return std::unexpected(BinderError(BindErrorCode::NoSuchTable, pragma.name.span,
                                         "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view name = parts->back();

  const auto read_arg_text = [&]() -> std::optional<std::string> {
    if (!pragma.has_value || !pragma.value.has_value()) {
      return std::nullopt;
    }
    auto raw = Dequote(*pragma.value);
    if (raw.has_value()) {
      return std::move(*raw);
    }
    return std::string{SpanText(*pragma.value)};
  };

  // Parses SQLite PRAGMA integer arguments (optional whitespace, optional +/- sign, optional 0x/0X
  // hex prefix). If `clamp_int32` is true, out-of-range signed 32-bit values return 0 (matching
  // SQLite's 32-bit integer PRAGMA parser behavior for header/option PRAGMAs).
  const auto parse_int_prefix = [](std::string_view text,
                                   bool clamp_int32) -> std::optional<std::int64_t> {
    std::size_t pos = 0U;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
      ++pos;
    }
    bool negative = false;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
      negative = (text[pos] == '-');
      ++pos;
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
        ++pos;
      }
    }
    int base = 10;
    if (pos + 2U <= text.size() && text[pos] == '0' &&
        (text[pos + 1U] == 'x' || text[pos + 1U] == 'X')) {
      base = 16;
      pos += 2U;
    }
    if (pos >= text.size()) {
      return std::nullopt;
    }
    std::uint64_t mag = 0U;
    const auto [ptr, ec] = std::from_chars(text.data() + pos, text.data() + text.size(), mag, base);
    if (ptr == text.data() + pos) {
      return std::nullopt;
    }
    if (ec == std::errc::result_out_of_range) {
      return clamp_int32 ? std::optional<std::int64_t>{0} : std::nullopt;
    }
    if (clamp_int32) {
      constexpr std::uint64_t kMaxPos = 2147483647ULL;
      constexpr std::uint64_t kMaxNeg = 2147483648ULL;
      if (base == 16 && !negative) {
        if (mag > 0xFFFFFFFFULL) {
          return std::int64_t{0};
        }
        return static_cast<std::int64_t>(
            static_cast<std::int32_t>(static_cast<std::uint32_t>(mag)));
      }
      if (negative) {
        if (mag > kMaxNeg) {
          return std::int64_t{0};
        }
        return mag == kMaxNeg ? static_cast<std::int64_t>(-2147483648LL)
                              : -static_cast<std::int64_t>(mag);
      }
      if (mag > kMaxPos) {
        return std::int64_t{0};
      }
      return static_cast<std::int64_t>(mag);
    }
    if (negative) {
      constexpr std::uint64_t kMaxNeg64 = 9223372036854775808ULL;
      if (mag >= kMaxNeg64) {
        return (std::numeric_limits<std::int64_t>::min)();
      }
      return -static_cast<std::int64_t>(mag);
    }
    constexpr std::uint64_t kMaxPos64 = 9223372036854775807ULL;
    return mag >= kMaxPos64 ? (std::numeric_limits<std::int64_t>::max)()
                            : static_cast<std::int64_t>(mag);
  };

  const auto parse_bool = [&](std::string_view val_text) -> bool {
    if (NamesEqual(val_text, "on") || NamesEqual(val_text, "true") || NamesEqual(val_text, "yes")) {
      return true;
    }
    if (NamesEqual(val_text, "off") || NamesEqual(val_text, "false") ||
        NamesEqual(val_text, "no")) {
      return false;
    }
    std::size_t pos = 0U;
    while (pos < val_text.size() && (val_text[pos] == ' ' || val_text[pos] == '\t')) {
      ++pos;
    }
    // SQLite's grammar accepts `+1` as positive number (true) while `-1` returns false in
    // boolean PRAGMA parsing because `-` is not a digit.
    if (pos < val_text.size() && val_text[pos] == '-') {
      return false;
    }
    const auto parsed = parse_int_prefix(val_text, false);
    return parsed.has_value() && *parsed != 0;
  };

  const bool has_arg = pragma.has_value && pragma.value.has_value();

  const auto table_or_view_exists = [&](std::string_view tbl) -> bool {
    if (schema_qualified) {
      const std::optional<std::uint16_t> db_idx =
          attached_schema_name.has_value()
              ? catalog_->FindSchemaDatabaseIndex(*attached_schema_name)
              : std::optional<std::uint16_t>{
                    pragma_scope == SchemaScope::Temp ? kTempDatabaseIndex : kMainDatabaseIndex};
      if (!db_idx.has_value()) {
        return false;
      }
      if (catalog_->FindTable(tbl, *db_idx).has_value()) {
        return true;
      }
      return (*db_idx == kMainDatabaseIndex || *db_idx == kTempDatabaseIndex) &&
             catalog_
                 ->FindView(tbl,
                            *db_idx == kTempDatabaseIndex ? SchemaScope::Temp : SchemaScope::Main)
                 .has_value();
    }
    return catalog_->FindTable(tbl).has_value() || catalog_->FindView(tbl).has_value();
  };

  if (NamesEqual(name, "foreign_key_check")) {
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      if (auto arg = read_arg_text(); arg.has_value()) {
        if (!table_or_view_exists(*arg)) {
          return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, *pragma.value,
                                                   "no such table: " + *arg));
        }
        target_name = std::move(*arg);
      }
    }
    return BoundPragma{
        .kind = BoundPragmaKind::ForeignKeyCheck,
        .target_name = std::move(target_name),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  if (NamesEqual(name, "integrity_check") || NamesEqual(name, "quick_check")) {
    const BoundPragmaKind kind = NamesEqual(name, "integrity_check")
                                     ? BoundPragmaKind::IntegrityCheck
                                     : BoundPragmaKind::QuickCheck;
    std::optional<std::int64_t> max_errors;
    std::optional<std::string> target_name;
    if (pragma.has_value && pragma.value.has_value()) {
      const SourceSpan value_span = *pragma.value;
      const std::string_view raw_span = SpanText(value_span);
      const bool quoted =
          !raw_span.empty() && (raw_span.front() == '\'' || raw_span.front() == '"' ||
                                raw_span.front() == '`' || raw_span.front() == '[');
      const auto arg = read_arg_text();
      if (!quoted && arg.has_value()) {
        max_errors = parse_int_prefix(*arg, true);
      }
      if (!max_errors.has_value() && arg.has_value()) {
        if (!table_or_view_exists(*arg) && !IsSchemaTableName(*arg)) {
          return std::unexpected(
              SchemaLookupError(BindErrorCode::NoSuchTable, value_span, "no such table: " + *arg));
        }
        target_name = *arg;
      }
    }
    return BoundPragma{
        .kind = kind,
        .int_value = max_errors,
        .target_name = std::move(target_name),
        .schema_scope = pragma_scope,
        .attached_schema_name = attached_schema_name,
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  // Boolean connection flags.
  if (NamesEqual(name, "recursive_triggers") || NamesEqual(name, "foreign_keys") ||
      NamesEqual(name, "defer_foreign_keys") || NamesEqual(name, "reverse_unordered_selects")) {
    const BoundPragmaKind kind =
        NamesEqual(name, "recursive_triggers")   ? BoundPragmaKind::RecursiveTriggers
        : NamesEqual(name, "foreign_keys")       ? BoundPragmaKind::ForeignKeys
        : NamesEqual(name, "defer_foreign_keys") ? BoundPragmaKind::DeferForeignKeys
                                                 : BoundPragmaKind::ReverseUnorderedSelects;
    std::optional<bool> bval;
    if (const auto arg = read_arg_text(); arg.has_value()) {
      bval = parse_bool(*arg);
    }
    return BoundPragma{
        .kind = kind,
        .bool_value = bval,
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }

  // Schema introspection PRAGMAs taking an optional target name (unknown target -> 0 rows).
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 7U> kTargetPragmas = {{
      {"table_info", BoundPragmaKind::TableInfo},
      {"table_xinfo", BoundPragmaKind::TableXInfo},
      {"index_list", BoundPragmaKind::IndexList},
      {"index_info", BoundPragmaKind::IndexInfo},
      {"index_xinfo", BoundPragmaKind::IndexXInfo},
      {"foreign_key_list", BoundPragmaKind::ForeignKeyList},
      {"table_list", BoundPragmaKind::TableList},
  }};
  for (const auto& [pragma_name, kind] : kTargetPragmas) {
    if (NamesEqual(name, pragma_name)) {
      return BoundPragma{
          .kind = kind,
          .target_name = read_arg_text(),
          .schema_scope = pragma_scope,
          .attached_schema_name = std::move(attached_schema_name),
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 6U> kNoArgListPragmas = {{
      {"database_list", BoundPragmaKind::DatabaseList},
      {"compile_options", BoundPragmaKind::CompileOptions},
      {"collation_list", BoundPragmaKind::CollationList},
      {"function_list", BoundPragmaKind::FunctionList},
      {"module_list", BoundPragmaKind::ModuleList},
      {"pragma_list", BoundPragmaKind::PragmaList},
  }};
  for (const auto& [pragma_name, kind] : kNoArgListPragmas) {
    if (NamesEqual(name, pragma_name)) {
      return BoundPragma{
          .kind = kind,
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }

  // Text-argument PRAGMAs.
  const auto text_pragma = [&](BoundPragmaKind kind) -> BoundPragma {
    return BoundPragma{
        .kind = kind,
        .text_value = read_arg_text(),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  };
  if (NamesEqual(name, "journal_mode")) {
    return text_pragma(BoundPragmaKind::JournalMode);
  }
  if (NamesEqual(name, "wal_checkpoint")) {
    return text_pragma(BoundPragmaKind::WalCheckpoint);
  }
  if (NamesEqual(name, "synchronous") || NamesEqual(name, "auto_vacuum")) {
    std::optional<std::string> text = read_arg_text();
    const std::optional<std::int64_t> ival =
        text.has_value() ? parse_int_prefix(*text, true) : std::nullopt;
    return BoundPragma{
        .kind = NamesEqual(name, "synchronous") ? BoundPragmaKind::Synchronous
                                                : BoundPragmaKind::AutoVacuum,
        .int_value = ival,
        .text_value = std::move(text),
        .schema_scope = pragma_scope,
        .attached_schema_name = std::move(attached_schema_name),
        .has_argument = has_arg,
        .schema_qualified = schema_qualified,
    };
  }
  if (NamesEqual(name, "encoding")) {
    return text_pragma(BoundPragmaKind::Encoding);
  }

  // Integer-argument / read-only storage & header PRAGMAs.
  constexpr std::array<std::pair<std::string_view, BoundPragmaKind>, 11U> kIntPragmas = {{
      {"wal_autocheckpoint", BoundPragmaKind::WalAutoCheckpoint},
      {"page_size", BoundPragmaKind::PageSize},
      {"cache_size", BoundPragmaKind::CacheSize},
      {"page_count", BoundPragmaKind::PageCount},
      {"freelist_count", BoundPragmaKind::FreelistCount},
      {"incremental_vacuum", BoundPragmaKind::IncrementalVacuum},
      {"optimize", BoundPragmaKind::Optimize},
      {"user_version", BoundPragmaKind::UserVersion},
      {"schema_version", BoundPragmaKind::SchemaVersion},
      {"application_id", BoundPragmaKind::ApplicationId},
      {"busy_timeout", BoundPragmaKind::BusyTimeout},
  }};
  for (const auto& [pragma_name, kind] : kIntPragmas) {
    if (NamesEqual(name, pragma_name)) {
      std::optional<std::int64_t> ival;
      if (const auto arg = read_arg_text(); arg.has_value()) {
        ival = parse_int_prefix(*arg, true);
      }
      return BoundPragma{
          .kind = kind,
          .int_value = ival,
          .schema_scope = pragma_scope,
          .attached_schema_name = std::move(attached_schema_name),
          .has_argument = has_arg,
          .schema_qualified = schema_qualified,
      };
    }
  }

  // Unrecognized PRAGMA names are silent no-ops in SQLite.
  return BoundPragma{.kind = BoundPragmaKind::NoOp};
}

BindExpected<BoundAlterTable> StatementBinder::RunAlterTable() {
  const auto& alter = std::get<AlterTableStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  for (const Expression& expr : tree_.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, expr.span,
                                         "parameters are not allowed in ALTER TABLE"));
    }
  }
  BindExpected<DecodedNameParts> parts = NameParts(alter.table);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, alter.table.span, "invalid table name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!explicit_db.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, alter.table.span,
                                               "unknown database " + std::string{parts->front()}));
    }
  }
  const std::string_view table_req = parts->back();
  if ((!explicit_db.has_value() || *explicit_db == kMainDatabaseIndex) &&
      !catalog_->FindTable(table_req, kTempDatabaseIndex).has_value() &&
      catalog_->FindView(table_req, SchemaScope::Main).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::InvalidInput, alter.table.span,
                          "view " + std::string{table_req} + " may not be altered"));
  }
  if ((!explicit_db.has_value() || *explicit_db == kTempDatabaseIndex) &&
      catalog_->FindView(table_req, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::InvalidInput, alter.table.span,
                          "view " + std::string{table_req} + " may not be altered"));
  }
  const std::optional<TableId> table_id = explicit_db.has_value()
                                              ? catalog_->FindTable(table_req, *explicit_db)
                                              : catalog_->FindTable(table_req);
  if (!table_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, alter.table.span,
                                             "no such table: " + std::string{table_req}));
  }
  const CatalogTable& table = catalog_->table(*table_id);
  const std::uint16_t target_db_index = table.database_index;
  if (HasSqlitePrefix(table.name)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, alter.table.span,
                                       "table " + table.name + " may not be altered"));
  }

  const auto is_quoted_span = [&](SourceSpan span) -> bool {
    const std::string_view raw = SpanText(span);
    return !raw.empty() &&
           (raw.front() == '"' || raw.front() == '\'' || raw.front() == '`' || raw.front() == '[');
  };

  if (const auto* rename_tbl = std::get_if<AlterTableRenameTable>(&alter.action);
      rename_tbl != nullptr) {
    auto new_name = Dequote(rename_tbl->new_name);
    if (!new_name.has_value()) {
      return std::unexpected(std::move(new_name.error()));
    }
    if (HasSqlitePrefix(*new_name)) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::ObjectNameReserved, rename_tbl->new_name,
                            "object name reserved for internal use: " + *new_name));
    }
    const bool view_conflict = (target_db_index == kMainDatabaseIndex &&
                                catalog_->FindView(*new_name, SchemaScope::Main).has_value()) ||
                               (target_db_index == kTempDatabaseIndex &&
                                catalog_->FindView(*new_name, SchemaScope::Temp).has_value());
    const bool vtab_conflict =
        target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(*new_name).has_value();
    if (catalog_->FindTable(*new_name, target_db_index).has_value() || view_conflict ||
        vtab_conflict || catalog_->FindIndex(*new_name, target_db_index).has_value()) {
      return std::unexpected(SchemaLookupError(
          BindErrorCode::TableAlreadyExists, rename_tbl->new_name,
          "there is already another table or index with this name: " + *new_name));
    }
    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::RenameTable,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .new_table_name = std::move(*new_name),
        .quote_new_table_name = is_quoted_span(rename_tbl->new_name),
    };
  }

  if (const auto* rename_col = std::get_if<AlterTableRenameColumn>(&alter.action);
      rename_col != nullptr) {
    auto old_name = Dequote(rename_col->old_name);
    if (!old_name.has_value()) {
      return std::unexpected(std::move(old_name.error()));
    }
    auto new_name = Dequote(rename_col->new_name);
    if (!new_name.has_value()) {
      return std::unexpected(std::move(new_name.error()));
    }
    const std::optional<ColumnId> col_id = catalog_->FindColumn(*table_id, *old_name);
    if (!col_id.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, rename_col->old_name,
                                               "no such column: \"" + *old_name + "\""));
    }
    if (!table.without_rowid) {
      if (IsRowIdName(*old_name)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, rename_col->old_name,
                                           "cannot rename from rowid alias: " + *old_name));
      }
      if (IsRowIdName(*new_name)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, rename_col->new_name,
                                           "cannot rename to rowid alias: " + *new_name));
      }
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (c != col_id->value && NamesEqual(table.columns[c].name, *new_name)) {
        return std::unexpected(SchemaLookupError(BindErrorCode::DuplicateColumn,
                                                 rename_col->new_name,
                                                 "duplicate column name: " + *new_name));
      }
    }
    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::RenameColumn,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .old_column_index = col_id->value,
        .old_column_name = table.columns[col_id->value].name,
        .new_column_name = std::move(*new_name),
        .quote_new_column_name = is_quoted_span(rename_col->new_name),
    };
  }

  if (const auto* add_col = std::get_if<AlterTableAddColumn>(&alter.action); add_col != nullptr) {
    const ColumnDefinition& column = add_col->column;
    auto col_name = Dequote(column.name);
    if (!col_name.has_value()) {
      return std::unexpected(std::move(col_name.error()));
    }
    if (catalog_->FindColumn(*table_id, *col_name).has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::DuplicateColumn, column.name,
                                               "duplicate column name: " + *col_name));
    }
    if (!table.without_rowid && IsRowIdName(*col_name)) {
      return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.name,
                                         "cannot add rowid alias: " + *col_name));
    }
    std::optional<std::string> declared_type;
    if (column.type_name.has_value()) {
      auto raw_type = Dequote(*column.type_name);
      declared_type =
          raw_type.has_value() ? std::move(*raw_type) : std::string{SpanText(*column.type_name)};
    }
    if (table.strict) {
      if (!declared_type.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.name,
                                           "missing datatype for " + table.name + "." + *col_name));
      }
      if (!NamesEqual(*declared_type, "INT") && !NamesEqual(*declared_type, "INTEGER") &&
          !NamesEqual(*declared_type, "REAL") && !NamesEqual(*declared_type, "TEXT") &&
          !NamesEqual(*declared_type, "BLOB") && !NamesEqual(*declared_type, "ANY")) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, *column.type_name,
                                           "unknown datatype for " + table.name + "." + *col_name +
                                               ": \"" + *declared_type + "\""));
      }
    }

    std::vector<std::string> all_column_names;
    all_column_names.reserve(table.columns.size() + 1U);
    for (const CatalogColumn& existing : table.columns) {
      all_column_names.push_back(existing.name);
    }
    all_column_names.push_back(*col_name);

    bool has_not_null = false;
    bool has_references = false;
    bool has_check = false;
    bool has_generated = false;
    bool generated_stored = false;
    std::optional<ExpressionId> generated_expr;
    std::optional<ExpressionId> default_expr;
    for (const ColumnConstraint& constraint : column.constraints) {
      if (std::holds_alternative<PrimaryKeyColumnConstraint>(constraint.payload)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                           "Cannot add a PRIMARY KEY column"));
      }
      if (std::holds_alternative<UniqueColumnConstraint>(constraint.payload)) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                           "Cannot add a UNIQUE column"));
      }
      if (std::holds_alternative<NotNullColumnConstraint>(constraint.payload)) {
        has_not_null = true;
      } else if (const auto* collate = std::get_if<CollateColumnConstraint>(&constraint.payload);
                 collate != nullptr) {
        auto coll_name = Dequote(collate->collation);
        if (!coll_name.has_value()) {
          return std::unexpected(std::move(coll_name.error()));
        }
        if (auto coll = InternCollation(*coll_name, collate->collation); !coll.has_value()) {
          return std::unexpected(std::move(coll.error()));
        }
      } else if (const auto* def = std::get_if<DefaultColumnConstraint>(&constraint.payload);
                 def != nullptr) {
        if (auto ok = ValidateCreateDefault(def->expression, *col_name); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        default_expr = def->expression;
      } else if (const auto* check = std::get_if<CheckColumnConstraint>(&constraint.payload);
                 check != nullptr) {
        if (auto ok = ValidateCreateCheckExpression(check->expression, all_column_names,
                                                    !table.without_rowid);
            !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
        has_check = true;
      } else if (const auto* gen = std::get_if<GeneratedColumnConstraint>(&constraint.payload);
                 gen != nullptr) {
        if (has_generated) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, constraint.span,
                                             "multiple generated column constraints"));
        }
        has_generated = true;
        generated_stored = gen->storage == GeneratedColumnStorage::Stored;
        generated_expr = gen->expression;
      } else if (std::holds_alternative<ForeignKeyColumnConstraint>(constraint.payload)) {
        has_references = true;
      }
    }

    bool requires_empty = false;
    std::string non_empty_error;
    bool fk_non_null_default = false;
    bool needs_row_check = has_check || table.strict;

    if (has_generated) {
      if (default_expr.has_value()) {
        return std::unexpected(BinderError(BindErrorCode::InvalidInput, column.span,
                                           "cannot use DEFAULT on a generated column"));
      }
      if (auto ok = ValidateCreateGeneratedExpression(*generated_expr, all_column_names);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      // Check for direct self-reference to the newly added column.
      std::vector<ExpressionId> worklist{*generated_expr};
      while (!worklist.empty()) {
        const ExpressionId cur_id = worklist.back();
        worklist.pop_back();
        const Expression& cur_expr = tree_.expression(cur_id);
        if (const auto* ident = std::get_if<IdentifierExpression>(&cur_expr.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          if (auto ref_name = Dequote(ident->name.parts.front());
              ref_name.has_value() && NamesEqual(*ref_name, *col_name)) {
            return std::unexpected(BinderError(BindErrorCode::InvalidInput, cur_expr.span,
                                               "generated column loop on \"" + *col_name + "\""));
          }
          continue;
        }
        if (const auto* lit = std::get_if<LiteralExpression>(&cur_expr.payload); lit != nullptr) {
          const std::string_view tok = SpanText(lit->token);
          if (lit->kind == LiteralKind::String && !tok.empty() && tok.front() == '"') {
            if (auto ref_name = Dequote(lit->token);
                ref_name.has_value() && NamesEqual(*ref_name, *col_name)) {
              return std::unexpected(BinderError(BindErrorCode::InvalidInput, cur_expr.span,
                                                 "generated column loop on \"" + *col_name + "\""));
            }
          }
          continue;
        }
        for (std::size_t child_idx = 0U;; ++child_idx) {
          const auto child = SourceExpressionChild(cur_id, child_idx);
          if (!child.has_value()) {
            break;
          }
          worklist.push_back(*child);
        }
      }
      if (generated_stored) {
        requires_empty = true;
        non_empty_error = "cannot add a STORED column";
      }
      if (has_not_null) {
        needs_row_check = true;
      }
    } else {
      bool default_is_null = true;
      bool default_is_constant = true;
      if (default_expr.has_value()) {
        auto materialized =
            MaterializeSyntaxConstant(tree_, *default_expr, ConstantSyntaxOrigin::Statement);
        if (!materialized.has_value()) {
          default_is_constant = false;
          default_is_null = false;
        } else {
          default_is_null = (materialized->type() == SqlValueType::Null);
        }
      }
      if (has_references && !default_is_null) {
        fk_non_null_default = true;
      }
      if (has_not_null && default_is_null) {
        requires_empty = true;
        non_empty_error = "Cannot add a NOT NULL column with default value NULL";
      } else if (!default_is_constant) {
        requires_empty = true;
        non_empty_error = "Cannot add a column with non-constant default";
      }
    }

    std::string_view col_sql = SpanText(column.span);
    while (!col_sql.empty() &&
           (col_sql.back() == ' ' || col_sql.back() == '\t' || col_sql.back() == '\n' ||
            col_sql.back() == '\r' || col_sql.back() == ';')) {
      col_sql.remove_suffix(1U);
    }

    return BoundAlterTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .kind = BoundAlterTableKind::AddColumn,
        .database_index = target_db_index,
        .schema_name = table.schema_name,
        .table_id = *table_id,
        .table_name = table.name,
        .column_def_sql = std::string{col_sql},
        .added_column_name = std::move(*col_name),
        .add_requires_empty_table = requires_empty,
        .add_non_empty_error = std::move(non_empty_error),
        .add_fk_non_null_default = fk_non_null_default,
        .add_needs_row_check = needs_row_check,
    };
  }

  const auto& drop_col = std::get<AlterTableDropColumn>(alter.action);
  auto col_name = Dequote(drop_col.column_name);
  if (!col_name.has_value()) {
    return std::unexpected(std::move(col_name.error()));
  }
  const std::optional<ColumnId> col_id = catalog_->FindColumn(*table_id, *col_name);
  if (!col_id.has_value()) {
    return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchColumn, drop_col.column_name,
                                             "no such column: \"" + *col_name + "\""));
  }
  if (!table.without_rowid && IsRowIdName(*col_name)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                       "cannot drop rowid alias: " + *col_name));
  }
  if (table.columns.size() <= 1U) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                    "cannot drop column \"" + *col_name + "\": no other columns exist"));
  }
  if (table.rowid_alias.has_value() && *table.rowid_alias == *col_id) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                       "cannot drop PRIMARY KEY column: \"" + *col_name + "\""));
  }
  if (const auto pk_idx_id = catalog_->primary_key_index(*table_id); pk_idx_id.has_value()) {
    const CatalogIndex& pk_idx = catalog_->index(*pk_idx_id);
    for (std::size_t t = 0; t < pk_idx.key_term_count; ++t) {
      if (const auto* cid = std::get_if<ColumnId>(&pk_idx.terms[t].target);
          cid != nullptr && *cid == *col_id) {
        return std::unexpected(
            BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                        "cannot drop PRIMARY KEY column: \"" + *col_name + "\""));
      }
    }
  }
  for (const IndexId idx_id : catalog_->table_indexes(*table_id)) {
    const CatalogIndex& idx = catalog_->index(idx_id);
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      if (const auto* cid = std::get_if<ColumnId>(&idx.terms[t].target);
          cid != nullptr && *cid == *col_id) {
        if (idx.unique && HasSqlitePrefix(idx.name)) {
          return std::unexpected(BinderError(BindErrorCode::InvalidInput, drop_col.column_name,
                                             "cannot drop UNIQUE column: \"" + *col_name + "\""));
        }
        return std::unexpected(BinderError(
            BindErrorCode::InvalidInput, drop_col.column_name,
            "error in index " + idx.name + " after drop column: no such column: " + *col_name));
      }
    }
  }
  const CatalogColumn& target_col = table.columns[col_id->value];
  return BoundAlterTable{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .kind = BoundAlterTableKind::DropColumn,
      .database_index = target_db_index,
      .schema_name = table.schema_name,
      .table_id = *table_id,
      .table_name = table.name,
      .drop_column_index = col_id->value,
      .drop_column_name = target_col.name,
      .drop_is_virtual = target_col.is_virtual(),
      .drop_storage_index = target_col.storage_index,
  };
}

namespace {

[[nodiscard]] bool HasSqliteStatPrefix(std::string_view text) noexcept {
  constexpr std::string_view kPrefix = "sqlite_stat";
  if (text.size() < kPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < kPrefix.size(); ++i) {
    char a = text[i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (a != kPrefix[i]) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool HasSqliteParametersPrefix(std::string_view text) noexcept {
  constexpr std::string_view kPrefix = "sqlite_parameters";
  if (text.size() < kPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < kPrefix.size(); ++i) {
    char a = text[i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (a != kPrefix[i]) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] TypeAffinity CastTargetToAffinity(CastTarget target) noexcept {
  switch (target) {
    case CastTarget::Integer:
      return TypeAffinity::Integer;
    case CastTarget::Real:
      return TypeAffinity::Real;
    case CastTarget::Numeric:
      return TypeAffinity::Numeric;
    case CastTarget::Text:
      return TypeAffinity::Text;
    case CastTarget::Blob:
      return TypeAffinity::Blob;
  }
  return TypeAffinity::Blob;
}

[[nodiscard]] bool IsNumericAffinity(TypeAffinity affinity) noexcept {
  return affinity == TypeAffinity::Numeric || affinity == TypeAffinity::Integer ||
         affinity == TypeAffinity::Real;
}

struct CtasAffinityView {
  std::span<const BoundExpression> expressions{};
  std::span<const BoundSourceColumn> source_columns{};
  std::span<const BoundQuery> nested_queries{};
  std::span<const BoundQueryCore> query_cores{};
};

struct UnwrapCtasOptions {
  bool unwrap_likelihood = true;
  bool unwrap_uplus = false;
};

[[nodiscard]] BoundExpressionId UnwrapCtasExpr(const CtasAffinityView& view, BoundExpressionId id,
                                               UnwrapCtasOptions opts = {}) noexcept {
  for (std::size_t hops = 0U; hops < 64U && id.value() < view.expressions.size(); ++hops) {
    const auto& payload = view.expressions[id.value()].payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      id = alias->target;
    } else if (const auto* coll = std::get_if<BoundCollateExpression>(&payload); coll != nullptr) {
      id = coll->operand;
    } else if (const auto* like = std::get_if<BoundLikelihoodExpression>(&payload);
               opts.unwrap_likelihood && like != nullptr) {
      id = like->operand;
    } else if (opts.unwrap_uplus) {
      if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
          unary != nullptr && unary->operation == BoundUnaryOperation::Positive) {
        id = unary->operand;
      } else {
        break;
      }
    } else {
      break;
    }
  }
  return id;
}

[[nodiscard]] std::optional<BoundExpressionId> ScalarSubqueryResultExpr(
    const CtasAffinityView& view, BoundQueryId query_id) noexcept {
  // BoundQueryId 0 is root_query; nested_queries uses 1-based indexing (id.value() - 1U).
  if (query_id.value() == 0U || query_id.value() > view.nested_queries.size()) {
    return std::nullopt;
  }
  const BoundQuery& q = view.nested_queries[query_id.value() - 1U];
  if (q.destination != BoundQueryDestination::Scalar || q.core_count == 0U) {
    return std::nullopt;
  }
  const std::size_t rightmost_idx = q.core_begin + q.core_count - 1U;
  if (rightmost_idx >= view.query_cores.size()) {
    return std::nullopt;
  }
  const BoundQueryCore& last_core = view.query_cores[rightmost_idx];
  if (const auto* vals = std::get_if<BoundValuesCore>(&last_core); vals != nullptr) {
    if (!vals->rows.empty() && !vals->rows.back().empty()) {
      return vals->rows.back().front();
    }
    return std::nullopt;
  }
  const auto cols = BoundCoreResultColumns(last_core);
  if (!cols.empty()) {
    return cols.front().expression;
  }
  return std::nullopt;
}

[[nodiscard]] TypeAffinity ComputeExprAffinity(const CtasAffinityView& view, BoundExpressionId id,
                                               std::size_t depth = 0U) noexcept {
  if (depth > 32U || id.value() >= view.expressions.size()) {
    return TypeAffinity::None;
  }
  id = UnwrapCtasExpr(view, id, {.unwrap_likelihood = true, .unwrap_uplus = false});
  if (id.value() >= view.expressions.size()) {
    return TypeAffinity::None;
  }
  const auto& payload = view.expressions[id.value()].payload;
  if (const auto* col = std::get_if<BoundColumnExpression>(&payload); col != nullptr) {
    if (col->column.value() < view.source_columns.size()) {
      return view.source_columns[col->column.value()].affinity;
    }
    return TypeAffinity::None;
  }
  if (std::holds_alternative<BoundRowIdExpression>(payload)) {
    return TypeAffinity::Integer;
  }
  if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
    return CastTargetToAffinity(cast->target);
  }
  if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
    return aff->affinity;
  }
  if (const auto* sub = std::get_if<BoundSubqueryExpression>(&payload); sub != nullptr) {
    if (const auto expr = ScalarSubqueryResultExpr(view, sub->query); expr.has_value()) {
      return ComputeExprAffinity(view, *expr, depth + 1U);
    }
    return TypeAffinity::None;
  }
  return TypeAffinity::None;
}

// Matches SQLite ExprDataType bitmask: 0x01=Numeric, 0x02=Text, 0x04=Blob, 0x00=NULL.
// Note: SQLite's ExprDataType treats likely/unlikely/likelihood as general TK_FUNCTION (0x07),
// unlike ExprAffinity which unwraps them.
[[nodiscard]] unsigned ComputeExprDataTypeMask(const CtasAffinityView& view, BoundExpressionId id,
                                               std::size_t depth = 0U) noexcept {
  if (depth > 32U || id.value() >= view.expressions.size()) {
    return 0x07U;
  }
  id = UnwrapCtasExpr(view, id, {.unwrap_likelihood = false, .unwrap_uplus = true});
  if (id.value() >= view.expressions.size()) {
    return 0x07U;
  }
  const auto& payload = view.expressions[id.value()].payload;
  if (const auto* lit = std::get_if<BoundLiteralExpression>(&payload); lit != nullptr) {
    switch (lit->value.type()) {
      case SqlValueType::Null:
        return 0x00U;
      case SqlValueType::Text:
        return 0x02U;
      case SqlValueType::Blob:
        return 0x04U;
      case SqlValueType::Integer:
      case SqlValueType::Real:
        return 0x01U;
    }
    return 0x01U;
  }
  if (const auto* tok = std::get_if<BoundLiteralTokenExpression>(&payload); tok != nullptr) {
    switch (tok->kind) {
      case LiteralKind::Null:
        return 0x00U;
      case LiteralKind::String:
        return 0x02U;
      case LiteralKind::Blob:
        return 0x04U;
      default:
        return 0x01U;
    }
  }
  if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload); bin != nullptr) {
    if (bin->operation == BoundBinaryOperation::Concatenate) {
      return 0x06U;
    }
    return 0x01U;
  }
  if (std::holds_alternative<BoundParameterExpression>(payload) ||
      std::holds_alternative<BoundScalarCallExpression>(payload) ||
      std::holds_alternative<BoundLikelihoodExpression>(payload) ||
      std::holds_alternative<BoundAggregateCallExpression>(payload) ||
      std::holds_alternative<BoundWindowCallExpression>(payload) ||
      std::holds_alternative<BoundCoalesceExpression>(payload) ||
      std::holds_alternative<BoundConditionalExpression>(payload) ||
      std::holds_alternative<BoundCurrentTimeExpression>(payload)) {
    return 0x07U;
  }
  if (const auto* sub = std::get_if<BoundSubqueryExpression>(&payload); sub != nullptr) {
    if (!ScalarSubqueryResultExpr(view, sub->query).has_value()) {
      return 0x01U;  // EXISTS subquery produces integer 0/1.
    }
    const TypeAffinity aff = ComputeExprAffinity(view, id, depth + 1U);
    if (IsNumericAffinity(aff)) {
      return 0x05U;
    }
    if (aff == TypeAffinity::Text) {
      return 0x06U;
    }
    return 0x07U;
  }
  if (std::holds_alternative<BoundColumnExpression>(payload) ||
      std::holds_alternative<BoundRowIdExpression>(payload) ||
      std::holds_alternative<BoundCastExpression>(payload) ||
      std::holds_alternative<BoundAffinityExpression>(payload)) {
    const TypeAffinity aff = ComputeExprAffinity(view, id, depth + 1U);
    if (IsNumericAffinity(aff)) {
      return 0x05U;
    }
    if (aff == TypeAffinity::Text) {
      return 0x06U;
    }
    return 0x07U;
  }
  if (const auto* cexpr = std::get_if<BoundCaseExpression>(&payload); cexpr != nullptr) {
    unsigned mask = 0U;
    for (const BoundCaseBranch& br : cexpr->branches) {
      mask |= ComputeExprDataTypeMask(view, br.then, depth + 1U);
    }
    if (cexpr->else_expression.has_value()) {
      mask |= ComputeExprDataTypeMask(view, *cexpr->else_expression, depth + 1U);
    }
    return mask;
  }
  return 0x01U;
}

[[nodiscard]] BoundCreateTableAsSelectColumn ComputeCtasColumnSpec(
    const CtasAffinityView& view, std::span<const BoundQueryCore> root_cores,
    std::size_t col_index) {
  // Flatten compound arms (including every row of multi-row VALUES clauses, which SQLite models
  // as individual compound SELECT branches).
  std::vector<BoundExpressionId> branch_exprs;
  for (const BoundQueryCore& core : root_cores) {
    if (const auto* vals = std::get_if<BoundValuesCore>(&core); vals != nullptr) {
      bool row0_has_affinity = false;
      if (!vals->rows.empty()) {
        for (const BoundExpressionId expr_id : vals->rows.front()) {
          if (ComputeExprAffinity(view, expr_id) != TypeAffinity::None) {
            row0_has_affinity = true;
            break;
          }
        }
      }
      if (row0_has_affinity) {
        for (const auto& row : vals->rows) {
          if (col_index < row.size()) {
            branch_exprs.push_back(row[col_index]);
          }
        }
      } else if (!vals->chunks.empty()) {
        for (const BoundValuesChunk& chunk : vals->chunks) {
          if (chunk.schedule == BoundValuesEvaluationSchedule::ProducerEager) {
            if (chunk.row_begin < vals->rows.size() &&
                col_index < vals->rows[chunk.row_begin].size()) {
              branch_exprs.push_back(vals->rows[chunk.row_begin][col_index]);
            }
          } else {
            for (std::size_t r = chunk.row_begin;
                 r < chunk.row_begin + chunk.row_count && r < vals->rows.size(); ++r) {
              if (col_index < vals->rows[r].size()) {
                branch_exprs.push_back(vals->rows[r][col_index]);
              }
            }
          }
        }
      } else if (vals->schedule == BoundValuesEvaluationSchedule::ProducerEager) {
        if (!vals->rows.empty() && col_index < vals->rows.front().size()) {
          branch_exprs.push_back(vals->rows.front()[col_index]);
        }
      } else {
        for (const auto& row : vals->rows) {
          if (col_index < row.size()) {
            branch_exprs.push_back(row[col_index]);
          }
        }
      }
    } else {
      const auto cols = BoundCoreResultColumns(core);
      if (col_index < cols.size()) {
        branch_exprs.push_back(cols[col_index].expression);
      }
    }
  }
  if (branch_exprs.empty()) {
    return BoundCreateTableAsSelectColumn{.affinity = TypeAffinity::Blob, .flex_numeric = false};
  }
  const BoundExpressionId first_expr = branch_exprs.front();
  TypeAffinity aff = ComputeExprAffinity(view, first_expr);
  unsigned m = 0U;
  std::size_t s2 = 0U;
  while (aff == TypeAffinity::None && s2 + 1U < branch_exprs.size()) {
    m |= ComputeExprDataTypeMask(view, branch_exprs[s2]);
    ++s2;
    aff = ComputeExprAffinity(view, branch_exprs[s2]);
  }
  if (aff == TypeAffinity::None) {
    aff = TypeAffinity::Blob;
  }
  bool flex_num = false;
  if (aff != TypeAffinity::Blob && (s2 + 1U < branch_exprs.size() || s2 > 0U)) {
    for (std::size_t j = s2 + 1U; j < branch_exprs.size(); ++j) {
      m |= ComputeExprDataTypeMask(view, branch_exprs[j]);
    }
    if ((aff == TypeAffinity::Text && (m & 0x01U) != 0U) ||
        (IsNumericAffinity(aff) && (m & 0x02U) != 0U)) {
      aff = TypeAffinity::Blob;
    }
    if (IsNumericAffinity(aff) && first_expr.value() < view.expressions.size() &&
        std::holds_alternative<BoundCastExpression>(view.expressions[first_expr.value()].payload)) {
      aff = TypeAffinity::Numeric;
      flex_num = true;
    }
  }
  return BoundCreateTableAsSelectColumn{.affinity = aff, .flex_numeric = flex_num};
}

[[nodiscard]] std::size_t CtasIdentLength(std::string_view ident) noexcept {
  std::size_t n = 2U;
  for (const char ch : ident) {
    ++n;
    if (ch == '"') {
      ++n;
    }
  }
  return n;
}

[[nodiscard]] bool CtasIdentNeedsQuote(std::string_view ident) {
  if (ident.empty()) {
    return true;
  }
  const auto first_ch = static_cast<unsigned char>(ident.front());
  if (first_ch >= '0' && first_ch <= '9') {
    return true;
  }
  for (const char raw : ident) {
    const auto c = static_cast<unsigned char>(raw);
    const bool ok =
        (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    if (!ok) {
      return true;
    }
  }
  Lexer lexer(Utf8View{ident});
  const Token tok1 = lexer.Next();
  const Token tok2 = lexer.Next();
  return !(tok1.kind == TokenKind::Identifier && tok1.span.begin().value() == 0U &&
           tok1.span.end().value() == ident.size() && tok2.kind == TokenKind::EndOfInput);
}

void AppendCtasIdent(std::string& out, std::string_view ident) {
  const bool quote = CtasIdentNeedsQuote(ident);
  if (quote) {
    out.push_back('"');
  }
  for (const char ch : ident) {
    out.push_back(ch);
    if (ch == '"') {
      out.push_back('"');
    }
  }
  if (quote) {
    out.push_back('"');
  }
}

[[nodiscard]] std::string FormatCtasCreateTableSql(
    std::string_view table_name, std::span<const std::string> col_names,
    std::span<const BoundCreateTableAsSelectColumn> columns) {
  std::size_t approx = CtasIdentLength(table_name);
  for (const std::string& col : col_names) {
    approx += CtasIdentLength(col) + 5U;
  }
  const bool multiline = approx >= 50U;
  std::string_view sep = multiline ? "\n  " : "";
  const std::string_view sep2 = multiline ? ",\n  " : ",";
  const std::string_view tail = multiline ? "\n)" : ")";

  std::string sql = "CREATE TABLE ";
  AppendCtasIdent(sql, table_name);
  sql.push_back('(');
  for (std::size_t i = 0U; i < col_names.size(); ++i) {
    sql.append(sep);
    sep = sep2;
    AppendCtasIdent(sql, col_names[i]);
    if (columns[i].flex_numeric) {
      sql.append(" NUM");
      continue;
    }
    switch (columns[i].affinity) {
      case TypeAffinity::Text:
        sql.append(" TEXT");
        break;
      case TypeAffinity::Numeric:
        sql.append(" NUM");
        break;
      case TypeAffinity::Integer:
        sql.append(" INT");
        break;
      case TypeAffinity::Real:
        sql.append(" REAL");
        break;
      case TypeAffinity::None:
      case TypeAffinity::Blob:
        break;
    }
  }
  sql.append(tail);
  return sql;
}

}  // namespace

BindExpected<BoundDropObject> StatementBinder::RunDropTable() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, drop.name.span, "invalid table name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!explicit_db.has_value()) {
      if (drop.if_exists) {
        return BoundDropObject{
            .catalog = catalog_,
            .required_catalog_version = catalog_->version(),
            .object_name = std::string{parts->back()},
            .kind = BoundDropObjectKind::Table,
            .no_op = true,
        };
      }
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, drop.name.span,
                            "no such table: " + std::string{SpanText(drop.name.span)}));
    }
  }
  const bool explicit_temp = explicit_db == kTempDatabaseIndex;
  const bool explicit_main = explicit_db == kMainDatabaseIndex;
  const std::string_view table_name = parts->back();
  if (IsSchemaTableName(table_name) || (!explicit_main && IsTempSchemaTableName(table_name))) {
    return std::unexpected(BinderError(BindErrorCode::ObjectNameReserved, drop.name.span,
                                       "table " + std::string{table_name} + " may not be dropped"));
  }
  if (explicit_temp && catalog_->FindView(table_name, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::NoSuchTable, drop.name.span,
                          "use DROP VIEW to delete view " + std::string{table_name}));
  }
  if (!explicit_db.has_value() &&
      !catalog_->FindTable(table_name, kTempDatabaseIndex).has_value() &&
      catalog_->FindView(table_name, SchemaScope::Temp).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::NoSuchTable, drop.name.span,
                          "use DROP VIEW to delete view " + std::string{table_name}));
  }
  const std::optional<TableId> existing = explicit_db.has_value()
                                              ? catalog_->FindTable(table_name, *explicit_db)
                                              : catalog_->FindTable(table_name);
  if (!existing.has_value()) {
    if ((!explicit_db.has_value() || explicit_main) &&
        catalog_->FindView(table_name, SchemaScope::Main).has_value()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, drop.name.span,
                            "use DROP VIEW to delete view " + std::string{table_name}));
    }
    if (!explicit_db.has_value() || explicit_main) {
      if (const auto existing_vtab = catalog_->FindVirtualTable(table_name);
          existing_vtab.has_value()) {
        if (!environment_.allow_virtual_tables()) {
          return std::unexpected(
              BinderError(BindErrorCode::UnsupportedFeature, drop.name.span,
                          "unsafe use of virtual table \"" + std::string{table_name} + "\""));
        }
        const CatalogVirtualTable& cvtab = catalog_->virtual_table(*existing_vtab);
        return BoundDropObject{
            .catalog = catalog_,
            .required_catalog_version = catalog_->version(),
            .object_name = cvtab.name,
            .virtual_table_id = existing_vtab,
            .kind = BoundDropObjectKind::Table,
            .is_virtual_table = true,
        };
      }
    }
    if (!drop.if_exists) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchTable, drop.name.span,
                            "no such table: " + std::string{SpanText(drop.name.span)}));
    }
    return BoundDropObject{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .object_name = std::string{table_name},
        .kind = BoundDropObjectKind::Table,
        .no_op = true,
    };
  }
  const CatalogTable& table = catalog_->table(*existing);
  const bool is_stat_table = HasSqliteStatPrefix(table.name);
  const bool is_parameters_table = HasSqliteParametersPrefix(table.name);
  if (HasSqlitePrefix(table.name) && !is_stat_table && !is_parameters_table) {
    return std::unexpected(BinderError(BindErrorCode::ObjectNameReserved, drop.name.span,
                                       "table " + table.name + " may not be dropped"));
  }
  std::vector<RootPageId> roots;
  if (table.root_page.value >= 2U) {
    roots.push_back(table.root_page);
  }
  for (const IndexId idx_id : catalog_->table_indexes(*existing)) {
    const CatalogIndex& idx = catalog_->index(idx_id);
    if (idx.root_page.value >= 2U) {
      roots.push_back(idx.root_page);
    }
  }
  std::ranges::sort(roots, std::greater<>{});
  const auto duplicates = std::ranges::unique(roots);
  roots.erase(duplicates.begin(), duplicates.end());
  return BoundDropObject{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .database_index = table.database_index,
      .schema_name = table.schema_name,
      .object_name = table.name,
      .root_pages_to_drop = std::move(roots),
      .table_id = existing,
      .kind = BoundDropObjectKind::Table,
      .no_op = false,
      .clear_sqlite_sequence = table.autoincrement,
      .is_sqlite_stat_table = is_stat_table,
  };
}

BindExpected<BoundDropObject> StatementBinder::RunDropIndex() {
  const auto& drop = std::get<DropStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(drop.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U) {
    return std::unexpected(
        BinderError(BindErrorCode::UnsupportedFeature, drop.name.span, "invalid index name"));
  }
  std::optional<std::uint16_t> explicit_db;
  if (parts->size() == 2U) {
    explicit_db = catalog_->FindSchemaDatabaseIndex(parts->front());
    if (!explicit_db.has_value()) {
      if (drop.if_exists) {
        return BoundDropObject{
            .catalog = catalog_,
            .required_catalog_version = catalog_->version(),
            .object_name = std::string{parts->back()},
            .kind = BoundDropObjectKind::Index,
            .no_op = true,
        };
      }
      return std::unexpected(
          SchemaLookupError(BindErrorCode::NoSuchIndex, drop.name.span,
                            "no such index: " + std::string{SpanText(drop.name.span)}));
    }
  }
  const std::string_view index_name = parts->back();
  const std::optional<IndexId> existing = explicit_db.has_value()
                                              ? catalog_->FindIndex(index_name, *explicit_db)
                                              : catalog_->FindIndex(index_name);
  if (!existing.has_value()) {
    if (!drop.if_exists) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchIndex, drop.name.span,
                                               "no such index: " + std::string{index_name}));
    }
    return BoundDropObject{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .object_name = std::string{index_name},
        .kind = BoundDropObjectKind::Index,
        .no_op = true,
    };
  }
  const CatalogIndex& idx = catalog_->index(*existing);
  if (idx.origin != IndexOrigin::CreateIndex) {
    return std::unexpected(
        BinderError(BindErrorCode::ObjectNameReserved, drop.name.span,
                    "index associated with UNIQUE or PRIMARY KEY constraint cannot be dropped"));
  }
  std::vector<RootPageId> roots;
  if (idx.root_page.value >= 2U) {
    roots.push_back(idx.root_page);
  }
  return BoundDropObject{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .database_index = idx.database_index,
      .schema_name = idx.schema_name,
      .object_name = idx.name,
      .root_pages_to_drop = std::move(roots),
      .kind = BoundDropObjectKind::Index,
      .no_op = false,
  };
}

BindExpected<BoundCreateVirtualTable> StatementBinder::RunCreateVirtualTable() {
  const auto& vtab = std::get<CreateVirtualTableStatement>(tree_.statement());
  if (auto env = ValidateEnvironment(); !env.has_value()) {
    return std::unexpected(std::move(env.error()));
  }
  BindExpected<DecodedNameParts> parts = NameParts(vtab.name);
  if (!parts.has_value()) {
    return std::unexpected(std::move(parts.error()));
  }
  if (parts->empty() || parts->size() > 2U ||
      (parts->size() == 2U && !NamesEqual(parts->front(), catalog_->schema_name()))) {
    return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, vtab.name.span,
                                       "only the main schema is writable"));
  }
  const std::string_view table_name = parts->back();
  if (HasSqlitePrefix(table_name)) {
    return std::unexpected(
        BinderError(BindErrorCode::ObjectNameReserved, vtab.name.span,
                    "object name reserved for internal use: " + std::string{table_name}));
  }
  auto module_name = Dequote(vtab.module_name);
  if (!module_name.has_value()) {
    return std::unexpected(std::move(module_name.error()));
  }
  if (catalog_->FindIndex(table_name, kMainDatabaseIndex).has_value()) {
    return std::unexpected(
        BinderError(BindErrorCode::TableAlreadyExists, vtab.name.span,
                    "there is already an index named " + std::string{table_name}));
  }
  const bool exists = catalog_->FindTable(table_name, kMainDatabaseIndex).has_value() ||
                      catalog_->FindView(table_name, SchemaScope::Main).has_value() ||
                      catalog_->FindVirtualTable(table_name).has_value();
  if (exists) {
    if (!vtab.if_not_exists) {
      return std::unexpected(BinderError(BindErrorCode::TableAlreadyExists, vtab.name.span,
                                         "table " + std::string{table_name} + " already exists"));
    }
    return BoundCreateVirtualTable{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .if_not_exists = true,
        .no_op = true,
        .table_name = std::string{table_name},
        .module_name = std::move(*module_name),
    };
  }
  std::vector<std::string> args;
  args.reserve(vtab.module_arguments.size());
  for (const SourceSpan arg_span : vtab.module_arguments) {
    if (arg_span.empty()) {
      args.emplace_back();
    } else {
      args.emplace_back(SpanText(arg_span));
    }
  }
  const auto quote_ident = [](std::string_view name) {
    std::string out;
    out.reserve(name.size() + 2U);
    out.push_back('"');
    for (const char ch : name) {
      if (ch == '"') {
        out.push_back('"');
      }
      out.push_back(ch);
    }
    out.push_back('"');
    return out;
  };
  std::string canonical_sql = "CREATE VIRTUAL TABLE ";
  canonical_sql.append(quote_ident(table_name));
  canonical_sql.append(" USING ");
  canonical_sql.append(quote_ident(*module_name));
  if (!args.empty()) {
    canonical_sql.push_back('(');
    for (std::size_t i = 0U; i < args.size(); ++i) {
      if (i > 0U) {
        canonical_sql.append(", ");
      }
      canonical_sql.append(args[i]);
    }
    canonical_sql.push_back(')');
  }
  return BoundCreateVirtualTable{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .if_not_exists = vtab.if_not_exists,
      .no_op = false,
      .table_name = std::string{table_name},
      .module_name = std::move(*module_name),
      .module_arguments = std::move(args),
      .canonical_sql = std::move(canonical_sql),
  };
}

BindExpected<BoundCreateTableAsSelect> StatementBinder::RunCreateTableAsSelect() {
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
  std::vector<std::optional<std::string>> param_names;
  param_names.reserve(impl_->parameters.size());
  for (const BoundParameter& param : impl_->parameters) {
    param_names.push_back(param.name);
  }
  const bool conflict_view = (target_db_index == kMainDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Main).has_value()) ||
                             (target_db_index == kTempDatabaseIndex &&
                              catalog_->FindView(table_name, SchemaScope::Temp).has_value());
  const bool conflict_vtab =
      target_db_index == kMainDatabaseIndex && catalog_->FindVirtualTable(table_name).has_value();
  if (catalog_->FindTable(table_name, target_db_index).has_value() || conflict_view ||
      conflict_vtab) {
    if (!table.if_not_exists) {
      const char* kind_label = conflict_view ? "view" : "table";
      return std::unexpected(SchemaLookupError(
          BindErrorCode::TableAlreadyExists, table.name.span,
          std::string{kind_label} + " " + std::string{table_name} + " already exists"));
    }
    return BoundCreateTableAsSelect{
        .catalog = catalog_,
        .required_catalog_version = catalog_->version(),
        .database_index = target_db_index,
        .schema_name = std::move(target_schema_name),
        .table_name = std::string{table_name},
        .parameter_names = std::move(param_names),
        .no_op = true,
    };
  }
  if (catalog_->FindIndex(table_name, target_db_index).has_value()) {
    return std::unexpected(
        SchemaLookupError(BindErrorCode::TableAlreadyExists, table.name.span,
                          "there is already an index named " + std::string{table_name}));
  }
  if (!table.as_query.has_value() || table.as_query->value >= tree_.select_queries().size()) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, table.span, "CTAS query is missing"));
  }
  const SelectStatement& select = tree_.select_query(*table.as_query);
  if (!ValidateTree(select)) {
    return std::unexpected(BinderError(BindErrorCode::InvalidInput, select.span,
                                       "syntax tree contains an invalid reference"));
  }
  if (auto bound = BindQueryWithSourceTypeInfo(select, true); !bound.has_value()) {
    return std::unexpected(std::move(bound.error()));
  }

  const CtasAffinityView aff_view{
      .expressions = impl_->expressions,
      .source_columns = impl_->source_columns,
      .nested_queries = impl_->nested_queries,
      .query_cores = impl_->query_cores,
  };
  const std::span<const BoundQueryCore> root_cores{
      impl_->query_cores.data() + impl_->root_query.core_begin, impl_->root_query.core_count};
  const std::span<const BoundResultColumn> out_cols{impl_->root_query.output_columns};
  if (out_cols.empty()) {
    return std::unexpected(
        BinderError(BindErrorCode::InvalidInput, select.span, "CTAS query has no result columns"));
  }
  const std::span<const ResultDefinition> first_defs =
      impl_->root_query.core_begin < core_metadata_.size()
          ? std::span<const ResultDefinition>{core_metadata_[impl_->root_query.core_begin]
                                                  .result_definitions}
          : std::span<const ResultDefinition>{};

  std::vector<std::string> col_names;
  col_names.reserve(out_cols.size());
  for (std::size_t i = 0U; i < out_cols.size(); ++i) {
    std::string col_name = out_cols[i].name;
    const bool has_explicit_or_wildcard_name =
        i < first_defs.size() && first_defs[i].has_native_name;
    // Unwrap COLLATE/likely/unlikely/generated-column wrappers when no explicit AS alias was
    // provided (including parenthesized expressions such as `(a COLLATE NOCASE)`).
    if (!has_explicit_or_wildcard_name) {
      const BoundExpressionId expr_id = out_cols[i].expression;
      if (expr_id.value() < impl_->expressions.size()) {
        const BoundExpressionId inner =
            UnwrapCtasExpr(aff_view, expr_id, {.unwrap_likelihood = true, .unwrap_uplus = false});
        if (inner.value() < impl_->expressions.size()) {
          const auto& inner_payload = impl_->expressions[inner.value()].payload;
          if (const auto* col = std::get_if<BoundColumnExpression>(&inner_payload);
              col != nullptr && col->column.value() < impl_->source_columns.size()) {
            col_name = impl_->source_columns[col->column.value()].name;
          } else if (const auto* aff = std::get_if<BoundAffinityExpression>(&inner_payload);
                     aff != nullptr && aff->source_column.has_value() &&
                     aff->source_column->value() < impl_->source_columns.size()) {
            col_name = impl_->source_columns[aff->source_column->value()].name;
          } else if (const auto* rid = std::get_if<BoundRowIdExpression>(&inner_payload);
                     rid != nullptr) {
            std::string rid_name = "rowid";
            if (!root_cores.empty()) {
              if (const auto* sc = std::get_if<BoundSelectCore>(&root_cores.front());
                  sc != nullptr) {
                for (const BoundTableSource& ts : sc->table_sources) {
                  if (ts.id == rid->source && ts.table.has_value()) {
                    const CatalogTable& src_tbl = catalog_->table(*ts.table);
                    if (src_tbl.rowid_alias.has_value() &&
                        src_tbl.rowid_alias->value < src_tbl.columns.size()) {
                      rid_name = src_tbl.columns[src_tbl.rowid_alias->value].name;
                    }
                    break;
                  }
                }
              }
            }
            col_name = std::move(rid_name);
          }
        }
      }
    }
    if ((!has_explicit_or_wildcard_name && col_name.empty()) || NamesEqual(col_name, "true") ||
        NamesEqual(col_name, "false")) {
      col_name = "column" + std::to_string(i + 1U);
    }
    col_names.push_back(std::move(col_name));
  }
  DeduplicateDerivedColumnNames(col_names);

  std::vector<BoundCreateTableAsSelectColumn> col_specs;
  col_specs.reserve(out_cols.size());
  for (std::size_t i = 0U; i < out_cols.size(); ++i) {
    col_specs.push_back(ComputeCtasColumnSpec(aff_view, root_cores, i));
  }
  std::string canonical_sql = FormatCtasCreateTableSql(table_name, col_names, col_specs);

  // Sync parameter_names from final impl_->parameters (in case normalization touched anything).
  param_names.clear();
  param_names.reserve(impl_->parameters.size());
  for (const BoundParameter& param : impl_->parameters) {
    param_names.push_back(param.name);
  }

  std::vector<BoundTableSource>{}.swap(source_scope_.table_sources);
  BoundSelect bound_select(std::move(owned_impl_));

  return BoundCreateTableAsSelect{
      .catalog = catalog_,
      .required_catalog_version = catalog_->version(),
      .database_index = target_db_index,
      .schema_name = std::move(target_schema_name),
      .table_name = std::string{table_name},
      .canonical_sql = std::move(canonical_sql),
      .columns = std::move(col_specs),
      .parameter_names = std::move(param_names),
      .query = std::move(bound_select),
      .no_op = false,
  };
}

}  // namespace modern_sqlite::binder_detail
