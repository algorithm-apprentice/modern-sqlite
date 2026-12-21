#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

BindExpected<BoundSourceId> StatementBinder::AllocateSourceId(SourceSpan span) {
  if (*next_source_id_ == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, span, "bound source ID overflow"));
  }
  return BoundSourceId{(*next_source_id_)++};
}

std::string_view StatementBinder::InternSourceString(std::string_view value) {
  if (value.empty()) {
    return {};
  }
  if (value == "main") {
    return "main";
  }
  if (value == "temp") {
    return "temp";
  }
  if (value == "BINARY") {
    return "BINARY";
  }
  if (value == "NOCASE") {
    return "NOCASE";
  }
  if (value == "RTRIM") {
    return "RTRIM";
  }
  const std::size_t avail =
      impl_->inline_source_strings_.size() - impl_->inline_source_strings_used_;
  if (value.size() <= avail) {
    char* const dst = impl_->inline_source_strings_.data() + impl_->inline_source_strings_used_;
    std::copy_n(value.data(), value.size(), dst);
    impl_->inline_source_strings_used_ += value.size();
    return std::string_view{dst, value.size()};
  }
  impl_->owned_source_strings.emplace_front(value);
  return impl_->owned_source_strings.front();
}

BindExpected<void> StatementBinder::BindSource(const SelectCore& select,
                                               const PreparedSelectCore& prepared) {
  assert(select.from.size() == prepared.sources.size());
  if (select.from.empty()) {
    source_scope_.column_begin = impl_->source_columns.size();
    source_scope_.column_count = 0;
    return {};
  }
  constexpr std::size_t kInlineFromCap = 8U;
  std::array<std::optional<BoundQueryId>, kInlineFromCap> inline_bound_subqueries{};
  std::vector<std::optional<BoundQueryId>> overflow_bound_subqueries;
  std::span<std::optional<BoundQueryId>> bound_subqueries;
  if (select.from.size() <= kInlineFromCap) {
    bound_subqueries = std::span{inline_bound_subqueries}.first(select.from.size());
  } else {
    overflow_bound_subqueries.resize(select.from.size());
    bound_subqueries = overflow_bound_subqueries;
  }
  for (std::size_t index = 0; index < select.from.size(); ++index) {
    const TableSourceDefinition& definition = prepared.sources[index].definition;
    if (definition.kind == BoundSourceKind::Subquery) {
      auto query_id = BindSourceSubquery(definition, select.from[index]);
      if (!query_id.has_value()) {
        return std::unexpected(query_id.error());
      }
      bound_subqueries[index] = *query_id;
    }
  }
  source_scope_.column_begin = impl_->source_columns.size();
  source_scope_.table_sources.reserve(select.from.size());
  source_scope_.states.reserve(select.from.size());
  std::size_t total_source_columns = 0U;
  for (const PreparedTableSource& prep : prepared.sources) {
    const TableSourceDefinition& def = prep.definition;
    if (def.kind == BoundSourceKind::Subquery ||
        def.kind == BoundSourceKind::RecursiveWorkingTable) {
      total_source_columns += def.subquery_columns.size();
    } else if (def.kind == BoundSourceKind::VirtualTable) {
      total_source_columns += def.virtual_columns().size();
    } else if (def.table.has_value()) {
      total_source_columns += catalog_->table(*def.table).columns.size();
    } else {
      total_source_columns += kSchemaColumns.size();
    }
  }
  if (total_source_columns <=
      std::numeric_limits<std::size_t>::max() - source_scope_.column_begin) {
    const std::size_t needed = source_scope_.column_begin + total_source_columns;
    const std::size_t slack =
        !tree_.select_queries().empty() && impl_->source_columns.capacity() == 0U ? 8U : 0U;
    if (needed > impl_->source_columns.capacity()) {
      impl_->source_columns.reserve(
          needed <= std::numeric_limits<std::size_t>::max() - slack ? needed + slack : needed);
    }
  }
  for (std::size_t index = 0; index < select.from.size(); ++index) {
    auto bound = BindTableSource(select.from[index], prepared.sources[index].definition,
                                 bound_subqueries[index]);
    if (!bound.has_value()) {
      return bound;
    }
  }
  for (std::size_t index = 1; index < source_scope_.table_sources.size(); ++index) {
    const SourceJoinKind join = source_scope_.table_sources[index].join;
    if (SourceJoinPreservesLeft(join)) {
      const BoundTableSource& right = source_scope_.table_sources[index];
      for (std::size_t c = 0; c < right.source_column_count; ++c) {
        impl_->source_columns[right.source_column_begin + c].source_nullable = true;
      }
    }
    if (SourceJoinPreservesRight(join)) {
      for (std::size_t prev = 0; prev < index; ++prev) {
        const BoundTableSource& left = source_scope_.table_sources[prev];
        for (std::size_t c = 0; c < left.source_column_count; ++c) {
          impl_->source_columns[left.source_column_begin + c].source_nullable = true;
        }
      }
    }
  }
  source_scope_.column_count = impl_->source_columns.size() - source_scope_.column_begin;
  if (auto* active_rec = ActiveRecursiveTable(); active_rec != nullptr) {
    active_rec->direct_from_allowed = false;
  }
  return {};
}

BoundSourceColumnId StatementBinder::JoinedColumnRepresentative(
    BoundSourceColumnId id) const noexcept {
  return impl_->source_columns[id.value()].merged_into.value_or(id);
}

BindExpected<BoundExpressionId> StatementBinder::BindJoinedValue(BoundSourceColumnId id,
                                                                 SourceSpan span,
                                                                 ExpressionFlagSource flag_source) {
  const auto& value = impl_->source_columns[id.value()].joined_value;
  if (value.has_value()) {
    return AppendExpression(span, BoundAliasReferenceExpression{.target = *value},
                            Properties(*value), flag_source);
  }
  return BindColumn(id, span, flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::AppendJoinedCoalesce(
    std::vector<BoundExpressionId> arguments, SourceSpan span, ExpressionFlagSource flag_source,
    bool has_function_flag) {
  if (arguments.size() < 2U) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "joined coalesce requires multiple contributors"));
  }
  ExpressionProperties properties = Properties(arguments.front());
  properties.has_subquery_flag = std::ranges::any_of(arguments, [this](BoundExpressionId argument) {
    return Properties(argument).has_subquery_flag;
  });
  properties.has_function_flag = has_function_flag;
  return AppendExpression(span, BoundCoalesceExpression{.arguments = std::move(arguments)},
                          properties, flag_source);
}

BindExpected<BoundExpressionId> StatementBinder::AppendJoinedCoalesce(
    BoundExpressionId left, BoundExpressionId right, SourceSpan span,
    ExpressionFlagSource flag_source) {
  BoundExpressionId target = left;
  while (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
             &impl_->expressions[target.value()].payload)) {
    target = alias->target;
  }
  std::vector<BoundExpressionId> arguments;
  if (const auto* coalesce =
          std::get_if<BoundCoalesceExpression>(&impl_->expressions[target.value()].payload);
      coalesce != nullptr) {
    arguments = coalesce->arguments;
  } else {
    arguments.push_back(left);
  }
  arguments.push_back(right);
  return AppendJoinedCoalesce(std::move(arguments), span, flag_source, false);
}

bool StatementBinder::JoinedValueMatches(BoundSourceColumnId column,
                                         BoundExpressionId value) const {
  struct Frame {
    BoundExpressionId expression;
    std::size_t next_argument = 0;
  };
  compiler_detail::ContinuationStack<Frame, 8U> pending;
  Frame current{.expression = value};
  while (true) {
    const auto& payload = impl_->expressions[current.expression.value()].payload;
    if (const auto* leaf = std::get_if<BoundColumnExpression>(&payload); leaf != nullptr) {
      if (JoinedColumnRepresentative(leaf->column) != JoinedColumnRepresentative(column)) {
        return false;
      }
    } else if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
      if (!aff->source_column.has_value() ||
          JoinedColumnRepresentative(*aff->source_column) != JoinedColumnRepresentative(column)) {
        return false;
      }
    } else if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
               alias != nullptr) {
      current.expression = alias->target;
      continue;
    } else if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&payload);
               coalesce != nullptr) {
      if (current.next_argument < coalesce->arguments.size()) {
        const auto child = coalesce->arguments[current.next_argument++];
        if (current.next_argument < coalesce->arguments.size()) {
          pending.Push(Frame{current});
        }
        current = Frame{.expression = child};
        continue;
      }
    } else {
      return false;
    }
    if (pending.empty()) {
      return true;
    }
    current = pending.Pop();
  }
}

std::optional<std::size_t> StatementBinder::FindSourceColumn(const TableSourceDefinition& source,
                                                             std::string_view name) const noexcept {
  if (source.table.has_value()) {
    const auto column = catalog_->FindColumn(*source.table, name);
    return column.has_value() ? std::optional{column->value} : std::nullopt;
  }
  if (source.kind == BoundSourceKind::Subquery ||
      source.kind == BoundSourceKind::RecursiveWorkingTable) {
    const auto visibility = source.subquery_column_visibility();
    for (std::size_t index = 0; index < source.subquery_columns.size(); ++index) {
      if (index < visibility.size() &&
          visibility[index] == ParenthesizedColumnVisibility::QualifiedOnly) {
        continue;
      }
      if (NamesEqual(source.subquery_columns[index], name)) {
        return index;
      }
    }
    return std::nullopt;
  }
  if (source.kind == BoundSourceKind::VirtualTable) {
    const auto vcols = source.virtual_columns();
    for (std::size_t index = 0; index < vcols.size(); ++index) {
      if (NamesEqual(vcols[index].name, name)) {
        return index;
      }
    }
    return std::nullopt;
  }
  assert(source.kind == BoundSourceKind::SchemaTable);
  return FindNamedSourceColumn(name, std::span<const SchemaColumnDefinition>{kSchemaColumns});
}

const CatalogTable* StatementBinder::SourceCatalogTable(
    const TableSourceDefinition& definition) const noexcept {
  if (definition.kind == BoundSourceKind::SchemaTable ||
      definition.kind == BoundSourceKind::Subquery ||
      definition.kind == BoundSourceKind::RecursiveWorkingTable ||
      definition.kind == BoundSourceKind::VirtualTable) {
    assert(!definition.table.has_value());
    return nullptr;
  }
  assert(definition.kind == BoundSourceKind::CatalogTable);
  if (!definition.table.has_value()) {
    return nullptr;
  }
  return &catalog_->table(*definition.table);
}

std::string_view StatementBinder::PreparedColumnName(const PreparedTableSource& source,
                                                     std::size_t column) const noexcept {
  if (source.definition.kind == BoundSourceKind::Subquery ||
      source.definition.kind == BoundSourceKind::RecursiveWorkingTable) {
    return source.definition.subquery_columns[column];
  }
  if (source.definition.kind == BoundSourceKind::VirtualTable) {
    return source.definition.virtual_columns()[column].name;
  }
  const CatalogTable* table = SourceCatalogTable(source.definition);
  return table != nullptr ? table->columns[column].name : kSchemaColumns[column].name;
}

bool StatementBinder::PreparedColumnIsMerged(const PreparedTableSource& source,
                                             std::size_t column) noexcept {
  return std::ranges::any_of(
      source.using_columns,
      [column](const PreparedUsingColumn& using_column) { return using_column.right == column; });
}

bool StatementBinder::PreparedColumnIsHidden(const PreparedTableSource& source,
                                             std::size_t column) noexcept {
  const auto vcols = source.definition.virtual_columns();
  return source.definition.kind == BoundSourceKind::VirtualTable && column < vcols.size() &&
         vcols[column].hidden;
}

ParenthesizedColumnVisibility StatementBinder::PreparedColumnVisibility(
    const PreparedTableSource& source, std::size_t column) noexcept {
  const auto visibility = source.definition.subquery_column_visibility();
  if (column < visibility.size()) {
    return visibility[column];
  }
  return ParenthesizedColumnVisibility::Both;
}

void StatementBinder::PrepareParenthesizedJoinColumns(const SelectCore& core,
                                                      PreparedSelectCore& prepared) const {
  prepared.parenthesized_columns.clear();
  const auto left_column_has_joined_value = [&](std::size_t owner, std::size_t column) noexcept {
    for (std::size_t j = owner + 1U; j < core.from.size(); ++j) {
      if (!SourceJoinPreservesRight(core.from[j].join)) {
        continue;
      }
      for (const PreparedUsingColumn& using_col : prepared.sources[j].using_columns) {
        if (using_col.left.source == owner && using_col.left.column == column) {
          return true;
        }
      }
    }
    return false;
  };
  const auto source_schema_name = [&](const TableSourceDefinition& def) -> std::string {
    if (def.table.has_value()) {
      const CatalogTable& tbl = catalog_->table(*def.table);
      return std::string{
          catalog_->SchemaNameForDatabase(tbl.database_index).value_or(tbl.schema_name)};
    }
    if (def.view.has_value()) {
      return std::string{catalog_->view(*def.view).scope == SchemaScope::Temp
                             ? std::string_view{"temp"}
                             : catalog_->schema_name()};
    }
    if (def.schema_table_db_index.has_value()) {
      return std::string{catalog_->SchemaNameForDatabase(*def.schema_table_db_index)
                             .value_or(catalog_->schema_name())};
    }
    if (def.kind == BoundSourceKind::SchemaTable) {
      return std::string{catalog_->schema_name()};
    }
    if (def.kind == BoundSourceKind::VirtualTable) {
      return "main";
    }
    return {};
  };

  for (std::size_t owner = 0; owner < prepared.sources.size(); ++owner) {
    const PreparedTableSource& src = prepared.sources[owner];
    const TableSourceDefinition& def = src.definition;
    const auto def_qualifiers = def.subquery_column_qualifiers();
    const auto def_schemas = def.subquery_column_schemas();
    const bool owner_is_paren = !def.subquery_column_visibility().empty();
    const std::string default_qual =
        owner_is_paren
            ? std::string{}
            : (def.alias.has_value() ? std::string{*def.alias}
                                     : ((def.kind == BoundSourceKind::SchemaTable ||
                                         def.schema_table_db_index.has_value())
                                            ? (def.schema_table_db_index == kTempDatabaseIndex
                                                   ? std::string{"sqlite_temp_master"}
                                                   : std::string{"sqlite_master"})
                                            : std::string{def.name}));
    const std::string default_schema = owner_is_paren ? std::string{} : source_schema_name(def);
    for (std::size_t col = 0; col < src.source_column_count; ++col) {
      if (PreparedColumnIsHidden(src, col)) {
        continue;
      }
      const ParenthesizedColumnVisibility inner_vis = PreparedColumnVisibility(src, col);
      const std::string inner_qual =
          owner_is_paren ? (col < def_qualifiers.size() ? def_qualifiers[col] : std::string{})
                         : default_qual;
      const std::string inner_schema =
          owner_is_paren ? (col < def_schemas.size() ? def_schemas[col] : std::string{})
                         : default_schema;
      const std::string col_name{PreparedColumnName(src, col)};

      if (inner_vis == ParenthesizedColumnVisibility::QualifiedOnly) {
        prepared.parenthesized_columns.push_back(PreparedParenthesizedColumn{
            .owner = owner,
            .column = col,
            .visibility = ParenthesizedColumnVisibility::QualifiedOnly,
            .name = col_name,
            .qualifier = inner_qual,
            .schema = inner_schema,
        });
        continue;
      }
      if (PreparedColumnIsMerged(src, col)) {
        if (!inner_qual.empty()) {
          prepared.parenthesized_columns.push_back(PreparedParenthesizedColumn{
              .owner = owner,
              .column = col,
              .visibility = ParenthesizedColumnVisibility::QualifiedOnly,
              .name = col_name,
              .qualifier = inner_qual,
              .schema = inner_schema,
          });
        }
        continue;
      }
      if (left_column_has_joined_value(owner, col)) {
        prepared.parenthesized_columns.push_back(PreparedParenthesizedColumn{
            .owner = owner,
            .column = col,
            .visibility = ParenthesizedColumnVisibility::UnqualifiedOnly,
            .name = col_name,
            .qualifier = {},
            .schema = {},
        });
        if (inner_vis != ParenthesizedColumnVisibility::UnqualifiedOnly && !inner_qual.empty()) {
          prepared.parenthesized_columns.push_back(PreparedParenthesizedColumn{
              .owner = owner,
              .column = col,
              .visibility = ParenthesizedColumnVisibility::QualifiedOnly,
              .name = col_name,
              .qualifier = inner_qual,
              .schema = inner_schema,
          });
        }
        continue;
      }
      prepared.parenthesized_columns.push_back(PreparedParenthesizedColumn{
          .owner = owner,
          .column = col,
          .visibility = inner_vis,
          .name = col_name,
          .qualifier = inner_qual,
          .schema = inner_schema,
      });
    }
  }
}

std::optional<PreparedColumnPosition> StatementBinder::FindVisibleLeftColumn(
    std::string_view name, std::span<const PreparedTableSource> sources,
    std::size_t end) const noexcept {
  for (std::size_t index = 0; index < end; ++index) {
    const auto column = FindSourceColumn(sources[index].definition, name);
    if (column.has_value() && !PreparedColumnIsMerged(sources[index], *column) &&
        !PreparedColumnIsHidden(sources[index], *column)) {
      return PreparedColumnPosition{.source = index, .column = *column};
    }
  }
  return std::nullopt;
}

BoundSourceColumnId StatementBinder::BoundPreparedColumn(PreparedColumnPosition position) const {
  const SourceState& source = source_scope_.states[position.source];
  assert(position.column < source.source_column_count);
  const std::size_t index = source.source_column_begin + position.column;
  assert(index <= std::numeric_limits<std::uint32_t>::max());
  return BoundSourceColumnId{static_cast<std::uint32_t>(index)};
}

BindExpected<std::size_t> StatementBinder::BindUsingColumn(std::size_t source_index,
                                                           const PreparedUsingColumn& prepared,
                                                           bool right_core) {
  const SourceSpan span = prepared.span;
  const auto left = BoundPreparedColumn(prepared.left);
  const auto right =
      BoundPreparedColumn(PreparedColumnPosition{.source = source_index, .column = prepared.right});
  auto left_expression =
      right_core ? BindColumn(left, span, ExpressionFlagSource::ExplicitProperties)
                 : BindJoinedValue(left, span, ExpressionFlagSource::ExplicitProperties);
  if (!left_expression.has_value()) {
    return std::unexpected(left_expression.error());
  }
  std::size_t equality_height = 2;
  if (!prepared.additional_left.empty()) {
    std::vector<BoundExpressionId> contributors;
    contributors.reserve(prepared.additional_left.size() + 1U);
    contributors.push_back(*left_expression);
    for (const PreparedColumnPosition position : prepared.additional_left) {
      auto argument =
          BindColumn(BoundPreparedColumn(position), span, ExpressionFlagSource::ExplicitProperties);
      if (!argument.has_value()) {
        return std::unexpected(argument.error());
      }
      contributors.push_back(*argument);
    }
    left_expression = AppendJoinedCoalesce(std::move(contributors), span,
                                           ExpressionFlagSource::ExplicitProperties, true);
    if (!left_expression.has_value()) {
      return std::unexpected(left_expression.error());
    }
    equality_height = 3;
  }
  auto right_expression = BindColumn(right, span, ExpressionFlagSource::ExplicitProperties);
  if (!right_expression.has_value()) {
    return std::unexpected(right_expression.error());
  }
  auto equality = AppendBoundComparison(
      SqlComparison::Equal, *left_expression, *right_expression, span,
      InputConstruction(*left_expression, *right_expression,
                        BoundOnOrigin{static_cast<std::uint8_t>(source_index)}));
  if (!equality.has_value()) {
    return std::unexpected(equality.error());
  }
  auto& condition = source_scope_.table_sources[source_index].on;
  if (condition.has_value()) {
    auto conjunction =
        AppendBoundBinary(BoundBinaryOperation::LogicalAnd, *condition, *equality, span,
                          InputConstruction(*condition, *equality, std::nullopt));
    if (!conjunction.has_value()) {
      return std::unexpected(conjunction.error());
    }
    condition = *conjunction;
  } else {
    condition = *equality;
  }
  impl_->source_columns[right.value()].merged_into = left;
  source_scope_.has_merged_columns = true;
  const std::string_view merged_name = impl_->source_columns[right.value()].name;
  const auto link_paren_qualified_only = [&](std::size_t src_idx) {
    const SourceState& state = source_scope_.states[src_idx];
    const auto visibility = state.column_visibility();
    if (visibility.empty()) {
      return;
    }
    for (std::size_t col_idx = 0; col_idx < state.source_column_count; ++col_idx) {
      if (col_idx >= visibility.size() ||
          visibility[col_idx] != ParenthesizedColumnVisibility::QualifiedOnly) {
        continue;
      }
      const std::size_t abs_idx = state.source_column_begin + col_idx;
      if (NamesEqual(impl_->source_columns[abs_idx].name, merged_name)) {
        impl_->source_columns[abs_idx].merged_into = left;
      }
    }
  };
  link_paren_qualified_only(prepared.left.source);
  link_paren_qualified_only(source_index);
  const SourceJoinKind kind = source_scope_.table_sources[source_index].join;
  if (kind == SourceJoinKind::Full) {
    auto current = BindJoinedValue(left, span, ExpressionFlagSource::ExplicitProperties);
    if (!current.has_value()) {
      return std::unexpected(current.error());
    }
    auto merged = AppendJoinedCoalesce(*current, *right_expression, span,
                                       ExpressionFlagSource::ExplicitProperties);
    if (!merged.has_value()) {
      return std::unexpected(merged.error());
    }
    impl_->source_columns[left.value()].joined_value = *merged;
  } else if (kind == SourceJoinKind::Right) {
    impl_->source_columns[left.value()].joined_value = *right_expression;
  }
  return equality_height;
}

namespace {

[[nodiscard]] inline std::size_t SimpleLeafSyntaxHeight(const SyntaxTree& tree,
                                                        ExpressionId expr_id) noexcept {
  const auto& payload = tree.expression(expr_id).payload;
  if (std::holds_alternative<LiteralExpression>(payload) ||
      std::holds_alternative<VariableExpression>(payload) ||
      std::holds_alternative<WildcardExpression>(payload)) {
    return 1U;
  }
  if (const auto* ident = std::get_if<IdentifierExpression>(&payload); ident != nullptr) {
    return ident->name.parts.size();
  }
  return 0U;
}

[[nodiscard]] inline std::size_t SimpleExprSyntaxHeight(const SyntaxTree& tree,
                                                        ExpressionId expr_id) noexcept {
  if (const std::size_t h = SimpleLeafSyntaxHeight(tree, expr_id); h != 0U) {
    return h;
  }
  if (const auto* call = std::get_if<FunctionCallExpression>(&tree.expression(expr_id).payload);
      call != nullptr && !call->over.has_value() && !call->filter.has_value() &&
      call->order_by.empty()) {
    if (call->arguments.empty()) {
      return 1U;
    }
    if (call->arguments.size() == 1U) {
      if (const std::size_t ah = SimpleLeafSyntaxHeight(tree, call->arguments.front()); ah != 0U) {
        return std::min(ah + 1U, kMaximumExpressionConstructionDepth + 1U);
      }
    }
  }
  return 0U;
}

}  // namespace

std::size_t StatementBinder::ExpressionSyntaxHeight(ExpressionId id) const {
  if (!syntax_normalization_.empty()) {
    return syntax_normalization_[id.value].construction_height;
  }
  while (const auto* paren = std::get_if<ParenthesizedExpression>(&tree_.expression(id).payload)) {
    id = paren->inner;
  }
  if (const std::size_t h = SimpleExprSyntaxHeight(tree_, id); h != 0U) {
    return h;
  }
  if (const auto* bin = std::get_if<BinaryExpression>(&tree_.expression(id).payload);
      bin != nullptr && !bin->escape.has_value()) {
    const std::size_t lh = SimpleExprSyntaxHeight(tree_, bin->left);
    const std::size_t rh = SimpleExprSyntaxHeight(tree_, bin->right);
    if (lh != 0U && rh != 0U) {
      return std::min(std::max(lh, rh) + 1U, kMaximumExpressionConstructionDepth + 1U);
    }
  }
  struct Frame {
    ExpressionId expression;
    std::size_t next_child = 0;
    std::size_t maximum_child = 0;
  };
  compiler_detail::ContinuationStack<Frame, 8U> pending;
  Frame current{.expression = id};
  while (true) {
    while (current.next_child == 0U) {
      const auto* paren =
          std::get_if<ParenthesizedExpression>(&tree_.expression(current.expression).payload);
      if (paren == nullptr) {
        break;
      }
      current.expression = paren->inner;
    }
    std::size_t height = 0;
    if (std::holds_alternative<SubqueryExpression>(tree_.expression(current.expression).payload)) {
      height = ComputeExpressionSyntaxHeight(
          current.expression, [this](ExpressionId child) { return ExpressionSyntaxHeight(child); });
    } else if (const auto child = SyntaxHeightChild(current.expression, current.next_child);
               child.has_value()) {
      ++current.next_child;
      pending.Push(Frame{current});
      current = Frame{.expression = *child};
      continue;
    } else {
      height = ComputeExpressionSyntaxHeight(
          current.expression, [maximum = current.maximum_child](ExpressionId) { return maximum; });
    }
    if (pending.empty()) {
      return height;
    }
    current = pending.Pop();
    current.maximum_child = std::max(current.maximum_child, height);
  }
}

std::optional<ExpressionId> StatementBinder::SyntaxHeightChild(ExpressionId id,
                                                               std::size_t index) const {
  return std::visit(
      [index](const auto& payload) -> std::optional<ExpressionId> {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, ParenthesizedExpression>) {
          return index == 0U ? std::optional{payload.inner} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, UnaryExpression> ||
                             std::is_same_v<Payload, CollateExpression> ||
                             std::is_same_v<Payload, CastExpression> ||
                             std::is_same_v<Payload, NullTestExpression>) {
          return index == 0U ? std::optional{payload.operand} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BetweenExpression>) {
          if (index == 0U) {
            return payload.operand;
          }
          if (index == 1U) {
            return payload.low;
          }
          return index == 2U ? std::optional{payload.high} : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, CaseExpression>) {
          std::size_t slot = index;
          if (payload.base.has_value()) {
            if (slot == 0U) {
              return payload.base;
            }
            --slot;
          }
          const std::size_t branch_index = slot / 2U;
          if (branch_index < payload.branches.size()) {
            return (slot % 2U == 0U) ? std::optional{payload.branches[branch_index].when}
                                     : std::optional{payload.branches[branch_index].then};
          }
          return slot == payload.branches.size() * 2U ? payload.else_expression : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, BinaryExpression>) {
          if (index == 0U) {
            return payload.left;
          }
          if (index == 1U) {
            return payload.right;
          }
          return index == 2U ? payload.escape : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, InExpression>) {
          if (index == 0U) {
            return payload.operand;
          }
          return index - 1U < payload.values.size() ? std::optional{payload.values[index - 1U]}
                                                    : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, RaiseExpression>) {
          return index == 0U ? payload.message : std::nullopt;
        } else if constexpr (std::is_same_v<Payload, FunctionCallExpression>) {
          if (index < payload.arguments.size()) {
            return payload.arguments[index];
          }
          std::size_t attachment = index - payload.arguments.size();
          if (attachment < payload.order_by.size()) {
            return payload.order_by[attachment].expression;
          }
          attachment -= payload.order_by.size();
          if (payload.filter.has_value()) {
            if (attachment == 0U) {
              return payload.filter;
            }
            --attachment;
          }
          if (payload.over.has_value()) {
            const WindowSpecification& over = *payload.over;
            if (attachment < over.partition_by.size()) {
              return over.partition_by[attachment];
            }
            attachment -= over.partition_by.size();
            if (attachment < over.order_by.size()) {
              return over.order_by[attachment].expression;
            }
            attachment -= over.order_by.size();
            if (over.frame.has_value()) {
              if (over.frame->start.offset.has_value()) {
                if (attachment == 0U) {
                  return over.frame->start.offset;
                }
                --attachment;
              }
              if (over.frame->end.offset.has_value()) {
                if (attachment == 0U) {
                  return over.frame->end.offset;
                }
              }
            }
          }
          return std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      tree_.expression(id).payload);
}

std::size_t StatementBinder::CombinedConditionHeight(std::size_t height,
                                                     std::size_t added) noexcept {
  return height == 0U ? added : std::max(height, added) + 1U;
}

BindExpected<void> StatementBinder::PrepareJoinedColumns(const SelectCore& core,
                                                         PreparedSelectCore& prepared,
                                                         std::optional<BindError>& pending_error) {
  if (core.from.size() < 2U) {
    return {};
  }
  auto& height = prepared.condition_height;
  const std::span<const PreparedTableSource> sources{prepared.sources};
  const bool right_core = std::ranges::any_of(
      core.from, [](const TableSource& source) { return SourceJoinPreservesRight(source.join); });
  const auto admit = [&](std::size_t added, SourceSpan span) {
    height = CombinedConditionHeight(height, added);
    if (height > kMaximumExpressionConstructionDepth) {
      static_cast<void>(ResolutionHeightError(span));
      pending_error = TakeFailure();
    }
  };
  const auto finish_using = [&](std::size_t index, std::string_view name,
                                PreparedUsingColumn& column) {
    if (right_core && !pending_error.has_value()) {
      const auto visited =
          VisitUsingContributors(name, column.span, sources, column.left.source + 1U, index,
                                 [&](PreparedColumnPosition position) -> BindExpected<void> {
                                   column.additional_left.push_back(position);
                                   return {};
                                 });
      if (!visited.has_value()) {
        pending_error = TakeFailure();
      }
      if (!column.additional_left.empty()) {
        if (const auto arguments = ValidateFunctionArgumentCount(column.additional_left.size() + 1U,
                                                                 column.span, "coalesce");
            !arguments.has_value()) {
          pending_error = TakeFailure();
        }
      }
    }
    const bool finalized_coalesce = !column.additional_left.empty() && !pending_error.has_value();
    admit(finalized_coalesce ? 3U : 2U, column.span);
  };
  if (core.where.has_value()) {
    admit(ExpressionSyntaxHeight(*core.where), tree_.expression(*core.where).span);
  }
  for (std::size_t index = 1; index < core.from.size(); ++index) {
    const TableSource& source = core.from[index];
    auto& right = prepared.sources[index];
    if (source.natural && (source.on.has_value() || source.using_clause.has_value())) {
      return std::unexpected(BinderError(BindErrorCode::JoinConditionScope, source.span,
                                         "a NATURAL join may not have an ON or USING clause"));
    }
    if (source.on.has_value()) {
      admit(ExpressionSyntaxHeight(*source.on), source.span);
    }
    if (source.using_clause.has_value()) {
      right.using_columns.reserve(source.using_clause->columns.size());
      for (const SourceSpan span : source.using_clause->columns) {
        auto name = Dequote(span);
        if (!name.has_value()) {
          return std::unexpected(name.error());
        }
        const auto left_column = FindVisibleLeftColumn(*name, sources, index);
        const auto right_column = FindSourceColumn(right.definition, *name);
        if (!left_column.has_value() || !right_column.has_value()) {
          return std::unexpected(BinderError(
              BindErrorCode::JoinConditionScope, span,
              "cannot join using column " + *name + " - column not present in both tables"));
        }
        right.using_columns.push_back(
            PreparedUsingColumn{.left = *left_column, .right = *right_column, .span = span});
        finish_using(index, *name, right.using_columns.back());
      }
    } else if (source.natural) {
      for (std::size_t column = 0; column < right.source_column_count; ++column) {
        if (PreparedColumnIsHidden(right, column) ||
            PreparedColumnVisibility(right, column) ==
                ParenthesizedColumnVisibility::QualifiedOnly) {
          continue;
        }
        const auto left = FindVisibleLeftColumn(PreparedColumnName(right, column), sources, index);
        if (left.has_value()) {
          right.using_columns.push_back(
              PreparedUsingColumn{.left = *left, .right = column, .span = source.span});
        }
      }
      if (pending_error.has_value()) {
        return std::unexpected(RecordFailure(std::move(*pending_error)));
      }
      for (auto& column : right.using_columns) {
        finish_using(index, PreparedColumnName(right, column.right), column);
      }
    }
  }
  return {};
}

BindExpected<void> StatementBinder::PrepareSelectCoreSources(
    const SelectCore& core, PreparedSelectCore& prepared, std::optional<BindError>& pending_error) {
  if (!core.from.empty() && core.from.front().on.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::JoinConditionScope,
                                       tree_.expression(*core.from.front().on).span,
                                       "a JOIN clause is required before ON"));
  }
  if (!core.from.empty() && core.from.front().using_clause.has_value()) {
    return std::unexpected(BinderError(BindErrorCode::JoinConditionScope,
                                       core.from.front().using_clause->span,
                                       "a JOIN clause is required before USING"));
  }
  prepared.sources.reserve(core.from.size());
  for (const TableSource& source : core.from) {
    if (source.subquery.has_value() && pending_error.has_value()) {
      return std::unexpected(RecordFailure(std::move(*pending_error)));
    }
    auto definition = ResolveTableSourceDefinition(source);
    if (!definition.has_value()) {
      return std::unexpected(definition.error());
    }
    const CatalogTable* table = SourceCatalogTable(*definition);
    const std::size_t count =
        (definition->kind == BoundSourceKind::Subquery ||
         definition->kind == BoundSourceKind::RecursiveWorkingTable)
            ? definition->subquery_columns.size()
            : (definition->kind == BoundSourceKind::VirtualTable
                   ? definition->virtual_columns().size()
                   : (table != nullptr ? table->columns.size() : kSchemaColumns.size()));
    prepared.sources.push_back(
        PreparedTableSource{.definition = std::move(*definition), .source_column_count = count});
  }
  if (pending_error.has_value()) {
    return std::unexpected(RecordFailure(std::move(*pending_error)));
  }
  if (auto joined = PrepareJoinedColumns(core, prepared, pending_error); !joined.has_value()) {
    return joined;
  }
  if (prepared.is_parenthesized_join) {
    PrepareParenthesizedJoinColumns(core, prepared);
    prepared.column_count = prepared.parenthesized_columns.size();
    if (prepared.column_count > options_.maximum_result_columns) {
      return std::unexpected(BinderError(BindErrorCode::ResultColumnLimitExceeded, core.span,
                                         "too many columns in result set"));
    }
    return {};
  }
  const std::span<const PreparedTableSource> sources{prepared.sources};
  for (std::size_t index = 0; index < core.result_columns.size(); ++index) {
    const auto& expression = tree_.expression(core.result_columns[index].expression);
    const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
    if (wildcard == nullptr) {
      ++prepared.column_count;
      continue;
    }
    PreparedWildcard expansion{.result = index};
    if (wildcard->qualifier.has_value()) {
      auto parts = NameParts(*wildcard->qualifier);
      if (!parts.has_value()) {
        return std::unexpected(parts.error());
      }
      expansion.qualifier = std::move(*parts);
    }
    std::size_t added = 0;
    auto counted = VisitWildcardColumns(
        expansion.qualifier, sources,
        [sources](std::size_t owner, std::size_t column) {
          return PreparedColumnIsMerged(sources[owner], column) ||
                 PreparedColumnIsHidden(sources[owner], column);
        },
        [&added](std::size_t, std::size_t) -> BindExpected<void> {
          ++added;
          return {};
        });
    if (!counted.has_value()) {
      return counted;
    }
    if (added == 0U) {
      if (wildcard->qualifier.has_value() && expansion.qualifier.has_value()) {
        const auto& parts = *expansion.qualifier;
        const std::string name = parts.empty() ? std::string{SpanText(wildcard->qualifier->span)}
                                               : std::string{parts.back()};
        pending_error = MakeBindError(BindErrorCode::NoSuchTable, wildcard->qualifier->span,
                                      "no such table: " + name);
      } else {
        pending_error =
            MakeBindError(BindErrorCode::NoTablesSpecified, expression.span, "no tables specified");
      }
    }
    prepared.column_count += added;
    prepared.wildcards.push_back(std::move(expansion));
  }
  if (prepared.column_count > options_.maximum_result_columns) {
    return std::unexpected(BinderError(BindErrorCode::ResultColumnLimitExceeded, core.span,
                                       "too many columns in result set"));
  }
  return {};
}

BindExpected<void> StatementBinder::BindJoinedColumns(const SelectCore& core,
                                                      const PreparedSelectCore& prepared) {
  if (core.from.size() < 2U) {
    return {};
  }
  bool any_using = false;
  for (std::size_t index = 1; index < core.from.size(); ++index) {
    if (!prepared.sources[index].using_columns.empty()) {
      any_using = true;
      break;
    }
  }
  if (!any_using && ResolutionHeightAllowed(prepared.condition_height)) [[likely]] {
    source_scope_.condition_height = prepared.condition_height;
    return {};
  }
  std::size_t height = 0;
  const bool right_core = std::ranges::any_of(
      core.from, [](const TableSource& source) { return SourceJoinPreservesRight(source.join); });
  const auto admit = [&](std::size_t added, SourceSpan span) -> BindExpected<void> {
    height = CombinedConditionHeight(height, added);
    return ValidateResolutionHeight(height, span);
  };
  if (core.where.has_value()) {
    if (auto admitted =
            admit(ExpressionSyntaxHeight(*core.where), tree_.expression(*core.where).span);
        !admitted.has_value()) {
      return admitted;
    }
  }
  for (std::size_t index = 1; index < core.from.size(); ++index) {
    const TableSource& source = core.from[index];
    if (source.on.has_value()) {
      if (auto admitted = admit(ExpressionSyntaxHeight(*source.on), source.span);
          !admitted.has_value()) {
        return admitted;
      }
    }
    for (const PreparedUsingColumn& column : prepared.sources[index].using_columns) {
      auto joined = BindUsingColumn(index, column, right_core);
      if (!joined.has_value()) {
        return std::unexpected(joined.error());
      }
      if (auto admitted = admit(*joined, column.span); !admitted.has_value()) {
        return admitted;
      }
    }
  }
  assert(height == prepared.condition_height);
  source_scope_.condition_height = height;
  return {};
}

void StatementBinder::DeduplicateDerivedColumnNames(std::vector<std::string>& names) {
  for (std::size_t index = 0; index < names.size(); ++index) {
    const auto collides = [&](std::string_view candidate) {
      for (std::size_t prev = 0; prev < index; ++prev) {
        if (NamesEqual(names[prev], candidate)) {
          return true;
        }
      }
      return false;
    };
    if (!collides(names[index])) {
      continue;
    }
    // Strip any trailing ":<digits>" (or ":") before probing duplicate suffixes.
    std::string_view base_view{names[index]};
    std::size_t base_len = base_view.size();
    while (base_len > 0U && base_view[base_len - 1U] >= '0' && base_view[base_len - 1U] <= '9') {
      --base_len;
    }
    if (base_len > 0U && base_view[base_len - 1U] == ':') {
      base_view = base_view.substr(0U, base_len - 1U);
    }
    const std::string base{base_view};
    for (std::size_t suffix = 1;; ++suffix) {
      std::string candidate = base + ":" + std::to_string(suffix);
      if (!collides(candidate)) {
        names[index] = std::move(candidate);
        break;
      }
    }
  }
}

BindExpected<std::vector<std::string>> StatementBinder::PrepareDerivedTableColumns(
    SelectQueryId subquery_id) const {
  const SelectStatement& query = tree_.select_query(subquery_id);
  const PreparedQuerySources& sub_prepared = query_source_preparations_[subquery_id.value];
  std::vector<std::string> names = impl_->TakeRecycledSubqueryColumns();
  if (const auto* values = std::get_if<ValuesCore>(&query.first); values != nullptr) {
    const std::size_t count = values->rows.front().size();
    names.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      names.push_back("column" + std::to_string(index + 1U));
    }
    return names;
  }
  const auto& select = std::get<SelectCore>(query.first);
  const std::span<const PreparedTableSource> sub_sources{sub_prepared.first.sources};
  names.reserve(sub_prepared.first.column_count);
  std::size_t wildcard_index = 0;
  for (const ResultColumn& result : select.result_columns) {
    const Expression& expression = tree_.expression(result.expression);
    if (std::holds_alternative<WildcardExpression>(expression.payload)) {
      assert(wildcard_index < sub_prepared.first.wildcards.size());
      const PreparedWildcard& expansion = sub_prepared.first.wildcards[wildcard_index++];
      auto visited = VisitWildcardColumns(
          expansion.qualifier, sub_sources,
          [sub_sources](std::size_t owner, std::size_t column) {
            return PreparedColumnIsMerged(sub_sources[owner], column) ||
                   PreparedColumnIsHidden(sub_sources[owner], column);
          },
          [&](std::size_t owner, std::size_t column) -> BindExpected<void> {
            names.emplace_back(PreparedColumnName(sub_sources[owner], column));
            return {};
          });
      if (!visited.has_value()) {
        return std::unexpected(visited.error());
      }
      continue;
    }
    if (result.alias.has_value()) {
      auto alias = Dequote(*result.alias);
      if (!alias.has_value()) {
        return std::unexpected(alias.error());
      }
      names.push_back(std::move(*alias));
      continue;
    }
    ExpressionId unwrapped = result.expression;
    while (true) {
      const Expression& current = tree_.expression(unwrapped);
      if (const auto* parens = std::get_if<ParenthesizedExpression>(&current.payload);
          parens != nullptr) {
        unwrapped = parens->inner;
        continue;
      }
      if (const auto* collate = std::get_if<CollateExpression>(&current.payload);
          collate != nullptr) {
        unwrapped = collate->operand;
        continue;
      }
      break;
    }
    if (const auto* ident = std::get_if<IdentifierExpression>(&tree_.expression(unwrapped).payload);
        ident != nullptr) {
      if (ident->name.parts.size() == 1U) {
        const std::string_view raw = SpanText(ident->name.parts.front());
        if (!IsQuotedToken(raw)) [[likely]] {
          names.emplace_back(raw);
          continue;
        }
      }
      auto parts = NameParts(ident->name);
      if (!parts.has_value()) {
        return std::unexpected(parts.error());
      }
      if (!parts->empty()) {
        names.emplace_back(parts->back());
        continue;
      }
    }
    names.emplace_back(SpanText(expression.span));
  }
  DeduplicateDerivedColumnNames(names);
  return names;
}

TypeAffinity StatementBinder::DerivedColumnAffinityFromCores(
    std::span<const BoundQueryCore> primary_cores, std::size_t column,
    std::span<const BoundQueryId> extra_queries) const noexcept {
  enum class SoftKind : std::uint8_t { Neutral, Numeric, Text };
  const auto is_numeric = [](TypeAffinity a) noexcept {
    return a == TypeAffinity::Integer || a == TypeAffinity::Real || a == TypeAffinity::Numeric;
  };
  const auto unwrap = [&](BoundExpressionId id) noexcept -> BoundExpressionId {
    while (true) {
      const auto& payload = impl_->expressions[id.value()].payload;
      if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
          alias != nullptr) {
        id = alias->target;
        continue;
      }
      if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
        id = collate->operand;
        continue;
      }
      return id;
    }
  };
  const auto classify_soft = [&](BoundExpressionId id) noexcept -> SoftKind {
    id = unwrap(id);
    while (const auto* unary =
               std::get_if<BoundUnaryExpression>(&impl_->expressions[id.value()].payload)) {
      if (unary->operation == BoundUnaryOperation::Positive ||
          unary->operation == BoundUnaryOperation::Negative ||
          unary->operation == BoundUnaryOperation::BitwiseNot) {
        if (unary->operation == BoundUnaryOperation::BitwiseNot) {
          return SoftKind::Numeric;
        }
        id = unwrap(unary->operand);
        continue;
      }
      break;
    }
    const auto& payload = impl_->expressions[id.value()].payload;
    if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&payload); token != nullptr) {
      if (token->kind == LiteralKind::Integer || token->kind == LiteralKind::Real) {
        return SoftKind::Numeric;
      }
      return token->kind == LiteralKind::String ? SoftKind::Text : SoftKind::Neutral;
    }
    if (const auto* literal = std::get_if<BoundLiteralExpression>(&payload); literal != nullptr) {
      switch (literal->value.type()) {
        case SqlValueType::Integer:
        case SqlValueType::Real:
          return SoftKind::Numeric;
        case SqlValueType::Text:
          return SoftKind::Text;
        case SqlValueType::Null:
        case SqlValueType::Blob:
          return SoftKind::Neutral;
      }
    }
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload); binary != nullptr) {
      switch (binary->operation) {
        case BoundBinaryOperation::Add:
        case BoundBinaryOperation::Subtract:
        case BoundBinaryOperation::Multiply:
        case BoundBinaryOperation::Divide:
        case BoundBinaryOperation::Remainder:
        case BoundBinaryOperation::ShiftLeft:
        case BoundBinaryOperation::ShiftRight:
        case BoundBinaryOperation::BitwiseAnd:
        case BoundBinaryOperation::BitwiseOr:
          return SoftKind::Numeric;
        case BoundBinaryOperation::Concatenate:
          return SoftKind::Text;
        case BoundBinaryOperation::LogicalAnd:
        case BoundBinaryOperation::LogicalOr:
          return SoftKind::Neutral;
      }
    }
    return SoftKind::Neutral;
  };

  std::optional<TypeAffinity> established;
  bool from_table_column = false;
  bool seen_soft_numeric = false;
  bool seen_soft_text = false;
  const auto inspect_cores =
      [&](std::span<const BoundQueryCore> span) -> std::optional<TypeAffinity> {
    for (const BoundQueryCore& core : span) {
      const auto results = BoundCoreResultColumns(core);
      if (column >= results.size()) {
        return TypeAffinity::None;
      }
      const BoundExpressionId expr = results[column].expression;
      const TypeAffinity declared = Properties(expr).affinity;
      if (declared != TypeAffinity::None) {
        const BoundExpressionId inner = unwrap(expr);
        const bool is_column =
            std::holds_alternative<BoundColumnExpression>(
                impl_->expressions[inner.value()].payload) ||
            std::holds_alternative<BoundRowIdExpression>(impl_->expressions[inner.value()].payload);
        if (!established.has_value()) {
          established = declared;
          from_table_column = is_column;
        } else if (*established != declared) {
          if (is_numeric(*established) && is_numeric(declared)) {
            if (!from_table_column) {
              established = TypeAffinity::Numeric;
            }
          } else {
            return TypeAffinity::None;
          }
        }
      } else {
        switch (classify_soft(expr)) {
          case SoftKind::Neutral:
            break;
          case SoftKind::Numeric:
            seen_soft_numeric = true;
            break;
          case SoftKind::Text:
            seen_soft_text = true;
            break;
        }
      }
    }
    return std::nullopt;
  };
  if (const auto early = inspect_cores(primary_cores); early.has_value()) {
    return *early;
  }
  for (const BoundQueryId qid : extra_queries) {
    const BoundQuery& extra = Query(qid);
    if (const auto early =
            inspect_cores(std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
                extra.core_begin, extra.core_count));
        early.has_value()) {
      return *early;
    }
  }
  if (!established.has_value()) {
    return TypeAffinity::None;
  }
  if (seen_soft_numeric && !is_numeric(*established)) {
    return TypeAffinity::None;
  }
  if (seen_soft_text && *established != TypeAffinity::Text) {
    return TypeAffinity::None;
  }
  if (seen_soft_numeric && *established == TypeAffinity::Real && !from_table_column) {
    return TypeAffinity::Numeric;
  }
  return *established;
}

TypeAffinity StatementBinder::DerivedColumnAffinity(const BoundQuery& subquery,
                                                    std::size_t column) const noexcept {
  if (subquery.recursive != nullptr) {
    const BoundQuery& base = Query(subquery.recursive->base_query);
    return DerivedColumnAffinityFromCores(
        std::span<const BoundQueryCore>{impl_->query_cores}.subspan(base.core_begin,
                                                                    base.core_count),
        column, subquery.recursive->step_queries);
  }
  return DerivedColumnAffinityFromCores(std::span<const BoundQueryCore>{impl_->query_cores}.subspan(
                                            subquery.core_begin, subquery.core_count),
                                        column);
}

BindExpected<TableSourceDefinition> StatementBinder::ResolveTableSourceDefinition(
    const TableSource& source) {
  std::optional<std::string_view> alias;
  if (source.alias.has_value()) {
    const std::string_view raw_alias = SpanText(*source.alias);
    if (!IsQuotedToken(raw_alias)) [[likely]] {
      alias = InternSyntaxSlice(raw_alias);
    } else {
      BindExpected<std::string> bound_alias = Dequote(*source.alias);
      if (!bound_alias.has_value()) {
        return std::unexpected(bound_alias.error());
      }
      alias = InternSourceString(*bound_alias);
    }
  }

  if (const auto subquery = source.subquery; subquery.has_value()) {
    if (source.is_parenthesized_join) {
      const PreparedQuerySources& sub_prepared = query_source_preparations_[subquery->value];
      const auto& paren_cols = sub_prepared.first.parenthesized_columns;
      std::vector<std::string> columns;
      std::vector<std::string> qualifiers;
      std::vector<std::string> schemas;
      std::vector<ParenthesizedColumnVisibility> visibility;
      columns.reserve(paren_cols.size());
      qualifiers.reserve(paren_cols.size());
      schemas.reserve(paren_cols.size());
      visibility.reserve(paren_cols.size());
      for (const PreparedParenthesizedColumn& col : paren_cols) {
        columns.push_back(col.name);
        qualifiers.push_back(col.qualifier);
        schemas.push_back(col.schema);
        visibility.push_back(col.visibility);
      }
      return TableSourceDefinition{
          .kind = BoundSourceKind::Subquery,
          .table = std::nullopt,
          .subquery = subquery,
          .name = {},
          .alias = alias,
          .subquery_columns = std::move(columns),
          .cold =
              TableSourceColdMetadata{
                  .paren_columns =
                      SourceStateParenthesizedColumns{
                          .qualifiers = std::move(qualifiers),
                          .schemas = std::move(schemas),
                          .visibility = std::move(visibility),
                      },
              },
      };
    }
    auto columns = PrepareDerivedTableColumns(*subquery);
    if (!columns.has_value()) {
      return std::unexpected(columns.error());
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::Subquery,
        .table = std::nullopt,
        .subquery = subquery,
        .name = {},
        .alias = alias,
        .subquery_columns = std::move(*columns),
    };
  }

  std::optional<DecodedNameParts> decoded_parts;
  std::optional<std::uint16_t> explicit_db;
  std::string_view requested_name;
  if (source.name.parts.size() == 1U && !IsQuotedToken(SpanText(source.name.parts.front())))
      [[likely]] {
    requested_name = SpanText(source.name.parts.front());
  } else {
    BindExpected<DecodedNameParts> parts = NameParts(source.name);
    if (!parts.has_value()) {
      return std::unexpected(parts.error());
    }
    if (parts->empty() || parts->size() > 2U) {
      return NoSuchTable(source.name.span);
    }
    decoded_parts.emplace(std::move(*parts));
    if (decoded_parts->size() == 2U) {
      explicit_db = catalog_->FindSchemaDatabaseIndex((*decoded_parts)[0]);
      if (!explicit_db.has_value()) {
        return NoSuchTable(source.name.span);
      }
    }
    requested_name = decoded_parts->back();
  }
  const bool explicit_temp = explicit_db == kTempDatabaseIndex;
  const bool explicit_main = explicit_db == kMainDatabaseIndex;
  const auto reject_unexpected_args = [&]() -> BindExpected<void> {
    if (source.is_table_function) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, source.name.span,
                      "cannot pass arguments to table " + std::string{requested_name}));
    }
    return {};
  };
  const auto make_temp_schema_def = [&]() -> BindExpected<TableSourceDefinition> {
    if (restrict_to_main_schema_) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, source.name.span,
                                         "view cannot reference objects in database temp"));
    }
    if (auto ok = reject_unexpected_args(); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::Subquery,
        .table = std::nullopt,
        .subquery = std::nullopt,
        .cte = std::nullopt,
        .view = std::nullopt,
        .schema_table_db_index = kTempDatabaseIndex,
        .name = "sqlite_temp_schema",
        .alias = alias,
        .subquery_columns = {"type", "name", "tbl_name", "rootpage", "sql"},
    };
  };
  const auto make_view_def = [&](ViewId view_id) -> BindExpected<TableSourceDefinition> {
    if (auto ok = reject_unexpected_args(); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    auto columns = PrepareViewColumns(view_id, source.name.span);
    if (!columns.has_value()) {
      return std::unexpected(columns.error());
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::Subquery,
        .table = std::nullopt,
        .subquery = std::nullopt,
        .cte = std::nullopt,
        .view = view_id,
        .name = catalog_->view(view_id).name,
        .alias = alias,
        .subquery_columns = std::move(*columns),
    };
  };

  if (explicit_temp) {
    if (restrict_to_main_schema_) {
      return std::unexpected(BinderError(BindErrorCode::UnsupportedFeature, source.name.span,
                                         "view cannot reference objects in database temp"));
    }
    if (IsSchemaTableName(requested_name) || IsTempSchemaTableName(requested_name)) {
      return make_temp_schema_def();
    }
    if (const auto temp_table_id = catalog_->FindTable(requested_name, kTempDatabaseIndex);
        temp_table_id.has_value()) {
      if (auto ok = reject_unexpected_args(); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      return TableSourceDefinition{
          .kind = BoundSourceKind::CatalogTable,
          .table = temp_table_id,
          .name = catalog_->table(*temp_table_id).name,
          .alias = alias,
      };
    }
    if (const auto temp_view_id = catalog_->FindView(requested_name, SchemaScope::Temp);
        temp_view_id.has_value()) {
      return make_view_def(*temp_view_id);
    }
    return NoSuchTable(source.name.span);
  }

  if (explicit_db.has_value() && *explicit_db > kTempDatabaseIndex) {
    if (IsSchemaTableName(requested_name)) {
      if (auto ok = reject_unexpected_args(); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      return TableSourceDefinition{
          .kind = BoundSourceKind::Subquery,
          .table = std::nullopt,
          .subquery = std::nullopt,
          .cte = std::nullopt,
          .view = std::nullopt,
          .schema_table_db_index = explicit_db,
          .name = "sqlite_schema",
          .alias = alias,
          .subquery_columns = {"type", "name", "tbl_name", "rootpage", "sql"},
      };
    }
    if (const auto attached_table_id = catalog_->FindTable(requested_name, *explicit_db);
        attached_table_id.has_value()) {
      if (auto ok = reject_unexpected_args(); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      return TableSourceDefinition{
          .kind = BoundSourceKind::CatalogTable,
          .table = attached_table_id,
          .name = catalog_->table(*attached_table_id).name,
          .alias = alias,
      };
    }
    return NoSuchTable(source.name.span);
  }

  if (!explicit_db.has_value()) {
    const RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
    if (active_rec != nullptr && active_rec->direct_from_allowed &&
        NamesEqual(requested_name, CteEntry(active_rec->cte).name)) {
      if (auto ok = reject_unexpected_args(); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      const ActiveCteEntry& rec_cte = CteEntry(active_rec->cte);
      return TableSourceDefinition{
          .kind = BoundSourceKind::RecursiveWorkingTable,
          .table = std::nullopt,
          .subquery = std::nullopt,
          .cte = active_rec->cte,
          .name = InternSourceString(rec_cte.name),
          .alias = alias,
          .subquery_columns = active_rec->column_names,
      };
    }
    if (const auto cte_ref = LookupCte(requested_name); cte_ref.has_value()) {
      if (auto ok = reject_unexpected_args(); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      const ActiveCteEntry& cte = CteEntry(*cte_ref);
      auto columns = PrepareDerivedTableColumns(cte.query);
      if (!columns.has_value()) {
        return std::unexpected(columns.error());
      }
      if (!cte.explicit_columns.empty()) {
        if (cte.explicit_columns.size() != columns->size()) {
          return std::unexpected(BinderError(
              BindErrorCode::ColumnCountMismatch, cte.span,
              "table " + cte.name + " has " + std::to_string(columns->size()) + " values for " +
                  std::to_string(cte.explicit_columns.size()) + " columns"));
        }
        *columns = cte.explicit_columns;
      }
      const BoundSubqueryRewritePolicy rewrite_policy =
          cte.materialization == CteMaterialization::Materialized
              ? BoundSubqueryRewritePolicy::Materialized
              : (cte.materialization == CteMaterialization::NotMaterialized
                     ? BoundSubqueryRewritePolicy::NotMaterialized
                     : BoundSubqueryRewritePolicy::Default);
      return TableSourceDefinition{
          .kind = BoundSourceKind::Subquery,
          .table = std::nullopt,
          .subquery = cte.query,
          .cte = cte_ref,
          .subquery_rewrite_policy = rewrite_policy,
          .cte_group_id = cte.cte_group_id,
          .name = InternSourceString(cte.name),
          .alias = alias,
          .subquery_columns = std::move(*columns),
      };
    }
    if (requested_name.size() >= 18U && (requested_name[0] == 's' || requested_name[0] == 'S') &&
        IsTempSchemaTableName(requested_name)) [[unlikely]] {
      return make_temp_schema_def();
    }
  }
  if (requested_name.size() >= 13U && (requested_name[0] == 's' || requested_name[0] == 'S') &&
      IsSchemaTableName(requested_name)) [[unlikely]] {
    if (auto ok = reject_unexpected_args(); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::SchemaTable,
        .table = std::nullopt,
        .name = "sqlite_schema",
        .alias = alias,
    };
  }

  if (!explicit_main && !restrict_to_main_schema_ && !catalog_->views().empty()) {
    if (const auto temp_view_id = catalog_->FindView(requested_name, SchemaScope::Temp);
        temp_view_id.has_value()) {
      return make_view_def(*temp_view_id);
    }
  }

  const std::optional<TableId> table_id =
      explicit_main
          ? catalog_->FindTable(requested_name, kMainDatabaseIndex)
          : (restrict_to_main_schema_ ? catalog_->FindTable(requested_name, kMainDatabaseIndex)
                                      : catalog_->FindTable(requested_name));
  const auto make_catalog_table_def = [&](TableId tid) -> BindExpected<TableSourceDefinition> {
    if (auto ok = reject_unexpected_args(); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::CatalogTable,
        .table = tid,
        .name = catalog_->table(tid).name,
        .alias = alias,
    };
  };
  if (table_id.has_value() && catalog_->table(*table_id).database_index <= kTempDatabaseIndex) {
    return make_catalog_table_def(*table_id);
  }
  const std::optional<ViewId> view_id = catalog_->FindView(requested_name, SchemaScope::Main);
  if (view_id.has_value()) {
    return make_view_def(*view_id);
  }

  const auto vtab_id = catalog_->FindVirtualTable(requested_name);
  if (!vtab_id.has_value() && table_id.has_value()) {
    return make_catalog_table_def(*table_id);
  }
  if (environment_.virtual_tables() == nullptr && !vtab_id.has_value() &&
      !IsCoreVirtualTableModuleName(requested_name)) {
    return NoSuchTable(source.name.span);
  }
  const VirtualTableRegistry* vtabs = environment_.virtual_tables() != nullptr
                                          ? environment_.virtual_tables()
                                          : &CoreVirtualTableRegistry();

  const auto make_vtab_def = [&](std::optional<VirtualTableId> id, std::string_view vname,
                                 std::string mod_name, bool eponymous,
                                 const VirtualTable& inst) -> BindExpected<TableSourceDefinition> {
    const VirtualTableSchema& vschema = inst.schema();
    if (source.is_table_function) {
      const auto hidden_count = static_cast<std::size_t>(std::ranges::count_if(
          vschema.columns, [](const VirtualTableColumnSpec& c) { return c.hidden; }));
      if (source.function_arguments.size() > hidden_count) {
        return std::unexpected(BinderError(BindErrorCode::WrongFunctionArity, source.name.span,
                                           "too many arguments on " + std::string{vname} + "()"));
      }
    }
    return TableSourceDefinition{
        .kind = BoundSourceKind::VirtualTable,
        .table = std::nullopt,
        .name = InternSourceString(vname),
        .alias = alias,
        .cold =
            TableSourceColdMetadata{
                .virtual_table = id,
                .virtual_eponymous = eponymous,
                .virtual_without_rowid = vschema.without_rowid,
                .virtual_module_name = std::move(mod_name),
                .virtual_columns = vschema.columns,
            },
    };
  };

  if (!environment_.allow_virtual_tables()) {
    if (vtab_id.has_value() || vtabs->FindModule(requested_name) != nullptr) {
      return std::unexpected(
          BinderError(BindErrorCode::UnsupportedFeature, source.name.span,
                      "unsafe use of virtual table \"" + std::string{requested_name} + "\""));
    }
    return NoSuchTable(source.name.span);
  }
  if (vtab_id.has_value()) {
    const CatalogVirtualTable& cvtab = catalog_->virtual_table(*vtab_id);
    const auto inst = vtabs->FindConnectedTable(cvtab.name);
    if (inst == nullptr) {
      return std::unexpected(BinderError(BindErrorCode::NoSuchTable, source.name.span,
                                         "no such module: " + cvtab.module_name));
    }
    return make_vtab_def(vtab_id, cvtab.name, cvtab.module_name, false, *inst);
  }
  if (const auto epon = vtabs->FindEponymousTable(requested_name); epon != nullptr) {
    return make_vtab_def(std::nullopt, requested_name, std::string{requested_name}, true, *epon);
  }
  return NoSuchTable(source.name.span);
}

BindExpected<void> StatementBinder::BindTableSource(const TableSource& source,
                                                    const TableSourceDefinition& definition,
                                                    std::optional<BoundQueryId> bound_subquery) {
  const bool schema_table = definition.kind == BoundSourceKind::SchemaTable;
  const bool subquery_source = definition.kind == BoundSourceKind::Subquery;
  const bool recursive_source = definition.kind == BoundSourceKind::RecursiveWorkingTable;
  const bool vtab_source = definition.kind == BoundSourceKind::VirtualTable;
  const bool virtual_source = subquery_source || recursive_source;
  const CatalogTable* table = SourceCatalogTable(definition);
  auto source_id = AllocateSourceId(source.span);
  if (!source_id.has_value()) {
    return std::unexpected(source_id.error());
  }
  bool not_indexed = false;
  std::optional<IndexId> indexed_by;
  if (source.index_hint.kind == IndexHintKind::NotIndexed) {
    not_indexed = true;
  } else if (source.index_hint.kind == IndexHintKind::IndexedBy &&
             source.index_hint.index_name.has_value()) {
    BindExpected<std::string> requested_index = Dequote(*source.index_hint.index_name);
    if (!requested_index.has_value()) {
      return std::unexpected(requested_index.error());
    }
    if (!definition.table.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchIndex, source.index_hint.span,
                                               "no such index: " + *requested_index));
    }
    for (const IndexId id : catalog_->table_indexes(*definition.table)) {
      if (NamesEqual(catalog_->index(id).name, *requested_index)) {
        indexed_by = id;
        break;
      }
    }
    if (!indexed_by.has_value()) {
      return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchIndex, source.index_hint.span,
                                               "no such index: " + *requested_index));
    }
  }
  const std::size_t column_count =
      virtual_source
          ? definition.subquery_columns.size()
          : (vtab_source ? definition.virtual_columns().size()
                         : (table != nullptr ? table->columns.size() : kSchemaColumns.size()));
  const std::size_t column_begin = impl_->source_columns.size();
  if (column_begin > std::numeric_limits<std::uint32_t>::max() ||
      column_count > std::numeric_limits<std::uint32_t>::max() - column_begin) {
    return std::unexpected(
        BinderError(BindErrorCode::InternalInvariant, source.span, "source column count overflow"));
  }
  const auto column_begin_u32 = static_cast<std::uint32_t>(column_begin);
  const auto column_count_u32 = static_cast<std::uint32_t>(column_count);
  const std::string_view effective_qualifier =
      definition.alias.has_value() ? *definition.alias : definition.name;
  source_scope_.states.push_back(SourceState{
      .id = *source_id,
      .name = definition.name,
      .alias = definition.alias,
      .effective_qualifier = effective_qualifier,
      .table = definition.table,
      .view = definition.view,
      .schema_table = schema_table,
      .subquery = virtual_source,
      .virtual_table = vtab_source,
      .virtual_without_rowid = definition.virtual_without_rowid(),
      .source_column_begin = column_begin,
      .source_column_count = column_count,
      .paren_columns = definition.cold.has_value() ? definition.cold->paren_columns
                                                   : OptionalBox<SourceStateParenthesizedColumns>{},
  });
  NoteSourceStateAdded(source_scope_.states.back());
  OptionalBox<BoundVirtualSourceInfo> virtual_info{};
  if (vtab_source) {
    virtual_info.emplace(BoundVirtualSourceInfo{
        .virtual_table = definition.virtual_table(),
        .table_name = definition.name,
        .module_name = InternSourceString(definition.virtual_module_name()),
        .eponymous = definition.virtual_eponymous(),
        .without_rowid = definition.virtual_without_rowid(),
        .arguments = {},
    });
  }
  source_scope_.table_sources.push_back(BoundTableSource{
      .span = source.span,
      .virtual_info = std::move(virtual_info),
      .id = *source_id,
      .table = definition.table,
      .subquery = bound_subquery,
      .indexed_by = indexed_by,
      .on = std::nullopt,
      .source_column_begin = column_begin_u32,
      .source_column_count = column_count_u32,
      .cte_group_id = definition.cte_group_id,
      .kind = definition.kind,
      .join = source.join,
      .not_indexed = not_indexed,
      .subquery_rewrite_policy = definition.subquery_rewrite_policy,
  });
  impl_->source_columns.reserve(column_begin + column_count);
  if (vtab_source) {
    const std::string_view origin_tbl = InternSourceString(definition.name);
    for (const VirtualTableColumnSpec& col : definition.virtual_columns()) {
      const std::string_view col_name = InternSourceString(col.name);
      std::optional<std::string_view> decl_type;
      if (col.declared_type.has_value()) {
        decl_type = InternSourceString(*col.declared_type);
      }
      const bool is_bin = col.collation_name.empty() || col.collation_name == "BINARY";
      const std::string_view coll_name =
          is_bin ? std::string_view{"BINARY"} : InternSourceString(col.collation_name);
      const BoundSourceColumnId col_id{static_cast<std::uint32_t>(impl_->source_columns.size())};
      impl_->source_columns.push_back(BoundSourceColumn{
          .name = col_name,
          .collation_name = coll_name,
          .source = *source_id,
          .source_column_begin = column_begin_u32,
          .affinity = DetermineTypeAffinity(decl_type),
          .hidden = col.hidden,
          .is_binary_collation = is_bin,
      });
      RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
          .column = col_id,
          .declared_type = decl_type,
          .origin_database = std::string_view{"main"},
          .origin_table = origin_tbl,
          .origin_column = col_name,
      });
    }
  } else if (recursive_source) {
    RecursiveWorkingTableState* active_rec = ActiveRecursiveTable();
    if (active_rec == nullptr || active_rec->column_names.size() != column_count) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, source.span,
                                         "recursive working table metadata is unavailable"));
    }
    ++active_rec->bound_reference_count;
    for (std::size_t index = 0; index < column_count; ++index) {
      const std::string_view column_name = InternSourceString(definition.subquery_columns[index]);
      std::optional<std::string_view> declared_type;
      if (const auto& output_type = active_rec->column_declared_types[index];
          output_type.has_value()) {
        declared_type = InternSourceString(*output_type);
      }
      const bool is_bin = active_rec->column_collations[index] == "BINARY";
      const std::string_view collation_name =
          is_bin ? std::string_view{"BINARY"}
                 : InternSourceString(active_rec->column_collations[index]);
      const BoundSourceColumnId col_id{static_cast<std::uint32_t>(impl_->source_columns.size())};
      impl_->source_columns.push_back(BoundSourceColumn{
          .name = column_name,
          .collation_name = collation_name,
          .source = *source_id,
          .source_column_begin = column_begin_u32,
          .affinity = active_rec->column_affinities[index],
          .is_binary_collation = is_bin,
      });
      if (declared_type.has_value()) {
        RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
            .column = col_id,
            .declared_type = declared_type,
        });
      }
    }
  } else if (subquery_source) {
    if (!bound_subquery.has_value()) {
      return std::unexpected(BinderError(BindErrorCode::InternalInvariant, source.span,
                                         "derived table source has no bound query"));
    }
    const BoundQuery& subquery = Query(*bound_subquery);
    if (subquery.output_columns.size() != column_count) {
      return std::unexpected(
          BinderError(BindErrorCode::InternalInvariant, source.span,
                      "derived table column count disagrees with prepared metadata"));
    }
    const BoundQuery& leftmost_owner =
        subquery.recursive != nullptr ? Query(subquery.recursive->base_query) : subquery;
    const std::span<const BoundResultColumn> leftmost =
        BoundCoreResultColumns(impl_->query_cores[leftmost_owner.core_begin]);
    for (std::size_t index = 0; index < column_count; ++index) {
      const std::string_view column_name = InternSourceString(definition.subquery_columns[index]);
      const OptionalStringView declared_type = subquery.output_columns[index].declared_type;
      std::string_view collation_name = "BINARY";
      bool is_bin = true;
      if (index < leftmost.size()) {
        if (const auto collation = Properties(leftmost[index].expression).collation;
            collation.has_value()) {
          const std::string& coll = impl_->collations[collation->value()].name;
          if (coll != "BINARY") {
            collation_name = InternSourceString(coll);
            is_bin = false;
          }
        }
      }
      OptionalStringView origin_db;
      OptionalStringView origin_tbl;
      OptionalStringView origin_col;
      if (definition.schema_table_db_index.has_value()) {
        const std::string_view schema_db =
            catalog_->SchemaNameForDatabase(*definition.schema_table_db_index)
                .value_or(catalog_->schema_name());
        origin_db = InternSourceString(schema_db);
        origin_tbl = (*definition.schema_table_db_index == kTempDatabaseIndex)
                         ? std::string_view{"sqlite_temp_master"}
                         : std::string_view{"sqlite_master"};
        origin_col = column_name;
      } else if (subquery.recursive == nullptr) {
        origin_db = subquery.output_columns[index].database_name;
        origin_tbl = subquery.output_columns[index].table_name;
        origin_col = subquery.output_columns[index].origin_name;
      }
      const auto sub_visibility = definition.subquery_column_visibility();
      const bool hidden = index < sub_visibility.size() &&
                          sub_visibility[index] == ParenthesizedColumnVisibility::QualifiedOnly;
      const BoundSourceColumnId col_id{static_cast<std::uint32_t>(impl_->source_columns.size())};
      impl_->source_columns.push_back(BoundSourceColumn{
          .name = column_name,
          .collation_name = collation_name,
          .source = *source_id,
          .source_column_begin = column_begin_u32,
          .affinity = DerivedColumnAffinity(subquery, index),
          .hidden = hidden,
          .is_binary_collation = is_bin,
      });
      if (declared_type.has_value() || origin_db.has_value() || origin_tbl.has_value() ||
          origin_col.has_value()) {
        RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
            .column = col_id,
            .declared_type = declared_type,
            .origin_database = origin_db,
            .origin_table = origin_tbl,
            .origin_column = origin_col,
        });
      }
    }
  } else if (table == nullptr) {
    const std::string_view schema_db =
        definition.schema_table_db_index.has_value()
            ? catalog_->SchemaNameForDatabase(*definition.schema_table_db_index)
                  .value_or(catalog_->schema_name())
            : catalog_->schema_name();
    const std::string_view interned_schema_db = InternSourceString(schema_db);
    for (const SchemaColumnDefinition& column : kSchemaColumns) {
      const BoundSourceColumnId col_id{static_cast<std::uint32_t>(impl_->source_columns.size())};
      impl_->source_columns.push_back(BoundSourceColumn{
          .name = column.name,
          .collation_name = "BINARY",
          .source = *source_id,
          .source_column_begin = column_begin_u32,
          .affinity = column.affinity,
          .is_binary_collation = true,
      });
      RecordNonCatalogColumnMeta(NonCatalogColumnMeta{
          .column = col_id,
          .declared_type = column.declared_type,
          .origin_database = interned_schema_db,
          .origin_table = std::string_view{"sqlite_master"},
          .origin_column = column.name,
      });
    }
  } else {
    const std::span<const CatalogColumnHotView> hot_cols =
        catalog_->table_column_hot_views(*definition.table);
    const CatalogColumnHotView* const cols_ptr = hot_cols.data();
    const std::size_t col_n = hot_cols.size();
    const BoundSourceId sid = *source_id;
    const CompactOptionalCatalogId<TableId> cat_table{definition.table};
    for (std::size_t index = 0; index < col_n; ++index) {
      const CatalogColumnHotView& column = cols_ptr[index];
      impl_->source_columns.emplace_back_unchecked(BoundSourceColumn{
          .name = column.name,
          .collation_name = column.collation_name,
          .source = sid,
          .source_column_begin = column_begin_u32,
          .catalog_table = cat_table,
          .catalog_column = ColumnId{index},
          .affinity = column.affinity,
          .rowid_alias = column.rowid_alias,
          .is_virtual_column = column.is_virtual,
          .is_binary_collation = column.binary_collation,
          .has_catalog_origin = true,
      });
    }
  }
  return {};
}

BindFailure StatementBinder::SchemaLookupError(BindErrorCode code, SourceSpan span,
                                               std::string detail) const {
  schema_check_requested_ = true;
  return BinderError(code, span, std::move(detail));
}

BindExpected<TableSourceDefinition> StatementBinder::NoSuchTable(SourceSpan span) const {
  return std::unexpected(SchemaLookupError(BindErrorCode::NoSuchTable, span,
                                           "no such table: " + std::string{SpanText(span)}));
}

BindExpected<void> StatementBinder::BindParenthesizedJoinResults(
    const SelectCore& select, const PreparedSelectCore& prepared) {
  if (ordinary_names_ != nullptr && ordinary_names_->error.has_value()) {
    ordinary_names_->aborted = true;
    return std::unexpected(RecordFailure(*ordinary_names_->error));
  }
  for (const PreparedParenthesizedColumn& entry : prepared.parenthesized_columns) {
    const BoundSourceColumnId col_id =
        BoundPreparedColumn(PreparedColumnPosition{.source = entry.owner, .column = entry.column});
    if (entry.visibility == ParenthesizedColumnVisibility::QualifiedOnly) {
      auto bound = BindColumn(col_id, select.span, ExpressionFlagSource::ExplicitProperties);
      if (!bound.has_value()) {
        return std::unexpected(bound.error());
      }
      BoundResultColumn output{
          .expression = *bound,
          .affinity = Properties(*bound).affinity,
      };
      PopulateImplicitResultMetadata(*bound, select.span, output, InternSourceString(entry.name));
      impl_->result_columns.push_back(output);
      impl_->result_definitions.push_back(
          ResultDefinition{.value_checked = true, .has_native_name = true});
      continue;
    }
    if (auto expanded =
            BindWildcardColumn(entry.owner, col_id, select.span, std::nullopt, select.from);
        !expanded.has_value()) {
      return expanded;
    }
  }
  return {};
}

BindExpected<void> StatementBinder::BindResults(const SelectCore& select,
                                                const PreparedSelectCore& prepared) {
  if (prepared.is_parenthesized_join) {
    return BindParenthesizedJoinResults(select, prepared);
  }
  if (prepared.column_count <= impl_->result_columns.max_size() - impl_->result_columns.size()) {
    impl_->result_columns.reserve(impl_->result_columns.size() + prepared.column_count);
    impl_->result_definitions.reserve(impl_->result_definitions.size() + prepared.column_count);
  }
  std::size_t wildcard_index = 0;
  for (std::size_t index = 0; index < select.result_columns.size(); ++index) {
    const ResultColumn& result = select.result_columns[index];
    const Expression& expression = tree_.expression(result.expression);
    if (const auto* wildcard = std::get_if<WildcardExpression>(&expression.payload);
        wildcard != nullptr) {
      assert(wildcard_index < prepared.wildcards.size());
      const PreparedWildcard& expansion = prepared.wildcards[wildcard_index++];
      assert(expansion.result == index);
      if (ordinary_names_ != nullptr && ordinary_names_->error.has_value()) {
        ordinary_names_->aborted = true;
        return std::unexpected(RecordFailure(*ordinary_names_->error));
      }
      BindExpected<void> expanded =
          ExpandWildcard(expansion.qualifier, expression.span, select.from);
      if (!expanded.has_value()) {
        return std::unexpected(expanded.error());
      }
      continue;
    }

    const std::size_t first_query = impl_->nested_queries.size();
    const std::size_t previous_type_info = ActiveValuesTypeInfoRange().last;
    const bool requires_value = ActiveQuery().destination != BoundQueryDestination::Exists;
    BindExpected<BoundExpressionId> bound =
        BindExpression(result.expression, BindScope{
                                              .source_columns = true,
                                              .result_aliases = false,
                                              .aggregates = AggregatePermission::Allowed,
                                              .windows = WindowPermission::Allowed,
                                              .requires_value = requires_value,
                                          });
    if (!bound.has_value()) {
      return std::unexpected(bound.error());
    }
    std::optional<std::string_view> explicit_alias;
    if (result.alias.has_value()) {
      const std::string_view raw_alias = SpanText(*result.alias);
      if (!IsQuotedToken(raw_alias)) [[likely]] {
        explicit_alias = InternSyntaxSlice(raw_alias);
      } else {
        BindExpected<std::string> alias = Dequote(*result.alias);
        if (!alias.has_value()) {
          return std::unexpected(alias.error());
        }
        explicit_alias = InternSourceString(*alias);
      }
    }
    BoundResultColumn& output = impl_->result_columns.emplace_back(*bound);
    output.affinity = Properties(*bound).affinity;
    PopulateImplicitResultMetadata(*bound, expression.span, output, explicit_alias);

    impl_->result_definitions.push_back(ResultDefinition{
        .syntax = result.expression,
        .has_subqueries = impl_->nested_queries.size() != first_query,
        .value_checked = requires_value && !binding_only_,
        .has_native_name = result.alias.has_value(),
        .values_type_info = ValuesTypeInfoSince(previous_type_info),
    });
  }
  return {};
}

void StatementBinder::NoteSourceStateAdded(const SourceState& added) noexcept {
  if (!added.column_qualifiers().empty()) {
    source_scope_.has_paren_columns = true;
  }
  if (added.upsert_excluded || added.schema_table || added.virtual_table ||
      added.effective_qualifier.empty()) {
    source_scope_.has_special_sources = true;
  }
  if (!source_scope_.has_duplicate_qualifiers && !added.effective_qualifier.empty()) {
    const std::size_t count = source_scope_.states.size();
    for (std::size_t index = 0U; index + 1U < count; ++index) {
      if (NamesEqual(source_scope_.states[index].effective_qualifier, added.effective_qualifier)) {
        source_scope_.has_duplicate_qualifiers = true;
        break;
      }
    }
  }
}

void StatementBinder::RecordNonCatalogColumnMeta(NonCatalogColumnMeta meta) {
  auto& entries = impl_->non_catalog_column_meta;
  assert(entries.empty() || entries.back().column < meta.column);
  entries.push_back(meta);
}

ResolvedSourceColumnMetadata StatementBinder::ResolveSourceColumnMetadata(
    BoundSourceColumnId id) const noexcept {
  const BoundSourceColumn& source = impl_->source_columns[id.value()];
  if (source.catalog_table.has_value() && source.catalog_column.has_value() &&
      catalog_ != nullptr) {
    const CatalogTable& table = catalog_->table(*source.catalog_table);
    const CatalogColumnHotView& column =
        catalog_->table_column_hot_views(*source.catalog_table)[(*source.catalog_column).value];
    ResolvedSourceColumnMetadata meta{
        .declared_type = column.has_declared_type() ? OptionalStringView{column.declared_type()}
                                                    : OptionalStringView{},
    };
    if (source.has_catalog_origin) {
      meta.origin_database = table.effective_database_name;
      meta.origin_table = std::string_view{table.name};
      meta.origin_column = column.name;
    }
    return meta;
  }
  const auto& entries = impl_->non_catalog_column_meta;
  if (!entries.empty()) {
    const auto it = std::ranges::lower_bound(entries, id, {}, &NonCatalogColumnMeta::column);
    if (it != entries.end() && it->column == id) {
      return ResolvedSourceColumnMetadata{
          .declared_type = it->declared_type,
          .origin_database = it->origin_database,
          .origin_table = it->origin_table,
          .origin_column = it->origin_column,
      };
    }
  }
  return {};
}

void StatementBinder::PopulateImplicitResultMetadata(
    BoundExpressionId expression, SourceSpan span, BoundResultColumn& result,
    std::optional<std::string_view> synthetic_name) {
  while (const auto* alias = std::get_if<BoundAliasReferenceExpression>(
             &impl_->expressions[expression.value()].payload)) {
    expression = alias->target;
  }
  const BoundExpression& bound = impl_->expressions[expression.value()];
  if (const auto* column = std::get_if<BoundColumnExpression>(&bound.payload); column != nullptr) {
    const BoundSourceColumn& source = impl_->source_columns[column->column.value()];
    if (source.has_catalog_origin && source.catalog_table.has_value() &&
        source.catalog_column.has_value() && catalog_ != nullptr) [[likely]] {
      const CatalogTable& table = catalog_->table(*source.catalog_table);
      const CatalogColumnHotView& cat_col =
          catalog_->table_column_hot_views(*source.catalog_table)[(*source.catalog_column).value];
      result.declared_type = cat_col.has_declared_type()
                                 ? OptionalStringView{cat_col.declared_type()}
                                 : OptionalStringView{};
      result.name = synthetic_name.value_or(source.name);
      result.database_name = table.effective_database_name;
      result.table_name = std::string_view{table.name};
      result.origin_name = source.name;
      return;
    }
    const ResolvedSourceColumnMetadata meta = ResolveSourceColumnMetadata(column->column);
    result.declared_type = meta.declared_type;
    result.name = synthetic_name.value_or(source.name);
    result.database_name = meta.origin_database;
    result.table_name = meta.origin_table;
    result.origin_name = meta.origin_column;
    return;
  }
  result.declared_type = ExpressionDeclaredType(expression);
  if (const auto* rowid = std::get_if<BoundRowIdExpression>(&bound.payload); rowid != nullptr) {
    const auto owner = std::ranges::find(source_scope_.states, rowid->source, &SourceState::id);
    if (owner != source_scope_.states.end()) {
      if (const std::optional<TableId>& table_id = owner->table; table_id.has_value()) {
        const CatalogTable& table = catalog_->table(*table_id);
        const std::string_view db_name =
            catalog_->SchemaNameForDatabase(table.database_index).value_or(table.schema_name);
        result.database_name = db_name;
        result.table_name = std::string_view{table.name};
        if (table.rowid_alias.has_value() &&
            table.rowid_alias->value < owner->source_column_count) {
          const BoundSourceColumn& source =
              impl_->source_columns[owner->source_column_begin + table.rowid_alias->value];
          result.name = synthetic_name.value_or(source.name);
          result.origin_name = source.name;
          return;
        }
        result.origin_name = std::string_view{"rowid"};
      } else if (owner->virtual_table) {
        result.database_name = std::string_view{"main"};
        result.table_name = InternSourceString(owner->name);
        result.origin_name = std::string_view{"rowid"};
      } else if (owner->schema_table) {
        result.database_name = catalog_->schema_name();
        result.table_name = std::string_view{"sqlite_master"};
        result.origin_name = std::string_view{"rowid"};
      }
    }
    result.name = synthetic_name.value_or(std::string_view{"rowid"});
    return;
  }
  if (const auto* aff = std::get_if<BoundAffinityExpression>(&bound.payload); aff != nullptr) {
    if (catalog_ != nullptr && aff->catalog_table.value < catalog_->tables().size()) {
      const CatalogTable& table = catalog_->table(aff->catalog_table);
      if (aff->catalog_column.value < table.columns.size()) {
        const CatalogColumn& col = table.columns[aff->catalog_column.value];
        const std::string_view db_name =
            catalog_->SchemaNameForDatabase(table.database_index).value_or(table.schema_name);
        result.database_name = db_name;
        result.table_name = std::string_view{table.name};
        result.origin_name = std::string_view{col.name};
        result.name = synthetic_name.value_or(col.name);
        return;
      }
    }
  }
  if (const auto* subquery = std::get_if<BoundSubqueryExpression>(&bound.payload);
      subquery != nullptr && Query(subquery->query).destination == BoundQueryDestination::Scalar) {
    const BoundQuery& scalar_query = Query(subquery->query);
    if (!scalar_query.output_columns.empty()) {
      const BoundResultColumn& scalar_col = scalar_query.output_columns.front();
      result.database_name = scalar_col.database_name;
      result.table_name = scalar_col.table_name;
      result.origin_name = scalar_col.origin_name;
    }
    result.name = synthetic_name.has_value() ? *synthetic_name : InternSyntaxSlice(SpanText(span));
    return;
  }
  result.name = synthetic_name.has_value() ? *synthetic_name : InternSyntaxSlice(SpanText(span));
}

bool StatementBinder::WildcardUsesJoinedScope(std::span<const TableSource> from, std::size_t owner,
                                              std::string_view name) const noexcept {
  bool right_boundary = false;
  bool using_name = false;
  for (std::size_t index = owner + 1U; index < from.size(); ++index) {
    right_boundary = right_boundary || SourceJoinPreservesRight(from[index].join);
    if (!using_name) {
      const auto column =
          FindSourceColumn(source_scope_.states[index], name, impl_->source_columns);
      using_name =
          column.has_value() && impl_->source_columns[column->value()].merged_into.has_value();
    }
    if (right_boundary && using_name) {
      return true;
    }
  }
  return false;
}

BindExpected<void> StatementBinder::BindWildcardColumn(
    std::size_t owner_index, BoundSourceColumnId column_id, SourceSpan span,
    const std::optional<DecodedNameParts>& wildcard_qualifier, std::span<const TableSource> from) {
  const bool qualified = wildcard_qualifier.has_value();
  const SourceState& owner = source_scope_.states[owner_index];
  const BoundSourceColumn& column = impl_->source_columns[column_id.value()];
  const SourceState* value_owner = &owner;
  const BoundSourceColumn* value_column = &column;
  bool synthetic_value = false;
  if (!qualified && column.joined_value.has_value()) {
    const auto* value = std::get_if<BoundColumnExpression>(
        &impl_->expressions[column.joined_value->value()].payload);
    if (value == nullptr) {
      synthetic_value = true;
    } else {
      value_column = &impl_->source_columns[value->column.value()];
      const auto found =
          std::ranges::find(source_scope_.states, value_column->source, &SourceState::id);
      if (found == source_scope_.states.end()) {
        return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                           "joined wildcard value has no source owner"));
      }
      value_owner = &*found;
    }
  }
  const bool matched_inner_paren_qualifier =
      qualified && value_owner->subquery && !value_owner->column_visibility().empty() &&
      HasInnerParenWildcardMatch(*value_owner, *wildcard_qualifier);
  std::string_view source_name = value_owner->schema_table ? std::string_view{"sqlite_master"}
                                                           : std::string_view{value_owner->name};
  const std::optional<std::string_view>& alias = value_owner->alias;
  if (alias.has_value()) {
    source_name = *alias;
  }
  BindExpected<std::optional<BoundExpressionId>> resolved = std::optional<BoundExpressionId>{};
  const auto unique_subquery_alias = [&]() {
    if (source_name.empty()) {
      return true;
    }
    std::size_t hits = 0U;
    for (const SourceState& s : source_scope_.states) {
      const std::string_view sname =
          s.alias.has_value()
              ? std::string_view{*s.alias}
              : (s.schema_table ? std::string_view{"sqlite_master"} : std::string_view{s.name});
      if (NamesEqual(sname, source_name)) {
        ++hits;
      }
    }
    return hits == 1U;
  };
  if (synthetic_value ||
      (value_owner->subquery && !matched_inner_paren_qualifier &&
       (source_name.empty() ||
        (value_owner->column_qualifiers().empty() && unique_subquery_alias())) &&
       !(qualified && WildcardUsesJoinedScope(from, owner_index, column.name)))) {
    auto value = !qualified
                     ? BindJoinedValue(column_id, span, ExpressionFlagSource::ExplicitProperties)
                     : BindColumn(column_id, span, ExpressionFlagSource::ExplicitProperties);
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    resolved = std::optional{*value};
  } else {
    const std::optional<SourceQualification> qualification =
        matched_inner_paren_qualifier
            ? std::optional{SourceQualification{
                  .schema = wildcard_qualifier->size() == 2U
                                ? std::optional<std::string_view>{wildcard_qualifier->front()}
                                : std::nullopt,
                  .name = wildcard_qualifier->back(),
                  .subquery_only = false}}
            : (qualified && WildcardUsesJoinedScope(from, owner_index, column.name)
                   ? std::nullopt
                   : (value_owner->subquery
                          ? std::optional{SourceQualification{
                                .schema =
                                    value_owner->view.has_value()
                                        ? std::optional<
                                              std::string_view>{catalog_->view(*value_owner->view)
                                                                            .scope ==
                                                                        SchemaScope::Temp
                                                                    ? std::string_view{"temp"}
                                                                    : catalog_->schema_name()}
                                        : std::optional<std::string_view>{std::string_view{"*"}},
                                .name = source_name,
                                .subquery_only = true}}
                          : std::optional{SourceQualification{
                                .schema =
                                    value_owner->table.has_value()
                                        ? std::string_view{catalog_->table(*value_owner->table)
                                                               .schema_name}
                                        : catalog_->schema_name(),
                                .name = source_name}}));
    resolved = ResolveSourceName(value_column->name, span, qualification, source_scope_.states,
                                 source_scope_.table_sources);
  }
  if (!resolved.has_value()) {
    return std::unexpected(resolved.error());
  }
  if (!resolved->has_value()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "expanded wildcard column did not resolve"));
  }
  const BoundExpressionId expression = **resolved;
  if (!JoinedValueMatches(column_id, expression)) {
    if (value_owner->subquery && !value_owner->column_qualifiers().empty()) {
      return std::unexpected(
          SchemaLookupError(BindErrorCode::AmbiguousColumn, span,
                            "ambiguous column name: " + std::string{column.name}));
    }
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "expanded wildcard column has a different owner"));
  }
  BoundResultColumn result{
      .expression = expression,
      .affinity = Properties(expression).affinity,
  };
  PopulateImplicitResultMetadata(expression, span, result, column.name);
  impl_->result_columns.push_back(result);
  impl_->result_definitions.push_back(
      ResultDefinition{.value_checked = true, .has_native_name = true});
  return {};
}

BindExpected<void> StatementBinder::ExpandWildcard(const std::optional<DecodedNameParts>& qualifier,
                                                   SourceSpan span,
                                                   std::span<const TableSource> from) {
  if (from.size() != source_scope_.states.size()) {
    return std::unexpected(BinderError(BindErrorCode::InternalInvariant, span,
                                       "wildcard source metadata is inconsistent"));
  }
  const std::span<const SourceState> sources{source_scope_.states};
  const std::span<const BoundSourceColumn> columns{impl_->source_columns};
  return VisitWildcardColumns(
      qualifier, sources,
      [sources, columns](std::size_t owner, std::size_t column) {
        const BoundSourceColumn& col = columns[sources[owner].source_column_begin + column];
        return col.merged_into.has_value() || col.hidden;
      },
      [&](std::size_t owner_index, std::size_t column_index) {
        return BindWildcardColumn(owner_index,
                                  BoundPreparedColumn(PreparedColumnPosition{
                                      .source = owner_index, .column = column_index}),
                                  span, qualifier, from);
      });
}

bool StatementBinder::WildcardQualifierMatches(std::string_view name,
                                               std::optional<std::string_view> alias,
                                               bool schema_table, bool subquery,
                                               std::string_view schema_name,
                                               const DecodedNameParts& parts) const noexcept {
  if (parts.empty() || parts.size() > 2U) {
    return false;
  }
  if (subquery) {
    const std::string_view effective = alias.has_value() ? std::string_view{*alias} : name;
    return parts.size() == 1U && !effective.empty() && NamesEqual(parts.back(), effective);
  }
  if (parts.size() == 2U && !NamesEqual(parts.front(), schema_name)) {
    return false;
  }
  const std::string_view qualifier = parts.back();
  if (alias.has_value()) {
    return NamesEqual(qualifier, *alias);
  }
  if (schema_table) {
    return NamesEqual(qualifier, "sqlite_master");
  }
  return NamesEqual(qualifier, name);
}

bool StatementBinder::WildcardQualifierMatches(const SourceState& source,
                                               const DecodedNameParts& parts) const noexcept {
  const std::string_view schema_name =
      source.table.has_value() ? std::string_view{catalog_->table(*source.table).schema_name}
                               : catalog_->schema_name();
  return WildcardQualifierMatches(source.name, source.alias, source.schema_table, source.subquery,
                                  schema_name, parts);
}

bool StatementBinder::WildcardQualifierMatches(const PreparedTableSource& source,
                                               const DecodedNameParts& parts) const noexcept {
  const auto& definition = source.definition;
  const std::string_view schema_name =
      definition.table.has_value()
          ? std::string_view{catalog_->table(*definition.table).schema_name}
          : catalog_->schema_name();
  return WildcardQualifierMatches(definition.name, definition.alias,
                                  definition.kind == BoundSourceKind::SchemaTable,
                                  definition.kind == BoundSourceKind::Subquery ||
                                      definition.kind == BoundSourceKind::RecursiveWorkingTable,
                                  schema_name, parts);
}

}  // namespace modern_sqlite::binder_detail
