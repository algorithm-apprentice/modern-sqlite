#include <algorithm>
#include <functional>

#include "modern_sqlite/syntax/lexer.hpp"
#include "statement_binder_internal.hpp"

namespace modern_sqlite::binder_detail {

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
