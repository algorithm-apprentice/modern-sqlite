#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../syntax/token_text.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail::trigger_internal {
namespace {

[[nodiscard]] bool IsPureAggregateFunctionName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "count") || CatalogNamesEqual(name, "sum") ||
         CatalogNamesEqual(name, "avg") || CatalogNamesEqual(name, "total") ||
         CatalogNamesEqual(name, "group_concat") || CatalogNamesEqual(name, "string_agg");
}

[[nodiscard]] bool IsMinMaxFunctionName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "min") || CatalogNamesEqual(name, "max");
}

struct NormalizedToken {
  TokenKind kind = TokenKind::EndOfInput;
  std::string text{};

  [[nodiscard]] bool operator==(const NormalizedToken&) const noexcept = default;
};

[[nodiscard]] std::vector<NormalizedToken> LexNormalized(std::string_view sql) {
  std::vector<NormalizedToken> out;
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
    }
    out.push_back(NormalizedToken{.kind = tok.kind, .text = std::move(text)});
  }
  // Strip balanced redundant outer parentheses.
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

[[nodiscard]] Result<bool> ValidateReturningExpressions(const SyntaxTree& tree,
                                                        std::span<const ResultColumn> returning) {
  bool has_subquery = false;
  std::vector<ExpressionId> stack;
  for (const ResultColumn& col : returning) {
    stack.push_back(col.expression);
  }
  while (!stack.empty()) {
    const ExpressionId id = stack.back();
    stack.pop_back();
    const Expression& expr = tree.expression(id);
    Status step_status = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, WildcardExpression>) {
            if (node.qualifier.has_value()) {
              return std::unexpected(
                  TriggerError(ErrorCode::Generic, "RETURNING may not use \"TABLE.*\" wildcards"));
            }
            return {};
          } else if constexpr (std::is_same_v<T, SubqueryExpression>) {
            has_subquery = true;
            return {};  // Aggregates/windows inside scalar subqueries are permitted.
          } else if constexpr (std::is_same_v<T, RaiseExpression>) {
            return std::unexpected(TriggerError(
                ErrorCode::Generic, "RAISE() may only be used within a trigger-program"));
          } else if constexpr (std::is_same_v<T, UnaryExpression> ||
                               std::is_same_v<T, CollateExpression> ||
                               std::is_same_v<T, CastExpression> ||
                               std::is_same_v<T, NullTestExpression>) {
            stack.push_back(node.operand);
            return {};
          } else if constexpr (std::is_same_v<T, BinaryExpression>) {
            stack.push_back(node.left);
            stack.push_back(node.right);
            return {};
          } else if constexpr (std::is_same_v<T, ParenthesizedExpression>) {
            stack.push_back(node.inner);
            return {};
          } else if constexpr (std::is_same_v<T, BetweenExpression>) {
            stack.push_back(node.operand);
            stack.push_back(node.low);
            stack.push_back(node.high);
            return {};
          } else if constexpr (std::is_same_v<T, InExpression>) {
            stack.push_back(node.operand);
            for (const ExpressionId item : node.values) {
              stack.push_back(item);
            }
            return {};
          } else if constexpr (std::is_same_v<T, CaseExpression>) {
            if (node.base.has_value()) {
              stack.push_back(*node.base);
            }
            for (const CaseWhenClause& b : node.branches) {
              stack.push_back(b.when);
              stack.push_back(b.then);
            }
            if (node.else_expression.has_value()) {
              stack.push_back(*node.else_expression);
            }
            return {};
          } else if constexpr (std::is_same_v<T, FunctionCallExpression>) {
            if (node.over.has_value()) {
              return std::unexpected(TriggerError(ErrorCode::Generic,
                                                  "window functions may not be used in RETURNING"));
            }
            if (node.distinct || node.filter.has_value() || !node.order_by.empty()) {
              return std::unexpected(
                  TriggerError(ErrorCode::Generic, "misuse of aggregate function in RETURNING"));
            }
            if (node.name.parts.size() == 1U) {
              auto fname = DequoteIdent(tree, node.name.parts.front());
              if (fname.has_value()) {
                if (IsPureAggregateFunctionName(*fname) ||
                    (IsMinMaxFunctionName(*fname) && node.arguments.size() == 1U)) {
                  return std::unexpected(TriggerError(
                      ErrorCode::Generic, "misuse of aggregate function " + *fname + "()"));
                }
              }
            }
            for (const ExpressionId arg : node.arguments) {
              stack.push_back(arg);
            }
            return {};
          } else {
            return {};
          }
        },
        expr.payload);
    if (!step_status.has_value()) {
      return std::unexpected(std::move(step_status.error()));
    }
  }
  return has_subquery;
}

[[nodiscard]] Status ValidateBoundSelectHasNoAggOrWindow(const BoundSelect& bound_select,
                                                         std::string_view context_label) {
  const BoundQuery& root = bound_select.root_query();
  if (root.window != nullptr) {
    return std::unexpected(TriggerError(
        ErrorCode::Generic, "misuse of window function in " + std::string{context_label}));
  }
  if (root.core_count > 0U && root.core_begin < bound_select.query_cores().size()) {
    const auto* core = std::get_if<BoundSelectCore>(&bound_select.query_cores()[root.core_begin]);
    if (core != nullptr) {
      if (core->aggregate.has_value()) {
        return std::unexpected(TriggerError(
            ErrorCode::Generic, "misuse of aggregate in " + std::string{context_label}));
      }
      for (const BoundTableSource& src : core->table_sources) {
        if (src.subquery.has_value() && bound_select.query(*src.subquery).window != nullptr) {
          return std::unexpected(TriggerError(
              ErrorCode::Generic, "misuse of window function in " + std::string{context_label}));
        }
      }
    }
  }
  return {};
}

[[nodiscard]] Status ValidateUpsertTargetWhere(const SyntaxTree& tree,
                                               const CatalogSnapshotPtr& catalog, TableId table_id,
                                               ExpressionId target_where, bool* schema_check,
                                               const SessionRegistrationSnapshot* registrations) {
  const CatalogTable& table = catalog->table(table_id);
  const std::string_view pred_sql = SliceSpan(tree, tree.expression(target_where).span);
  const std::string probe_sql = "SELECT 1 FROM " + QualifiedTableSql(*catalog, table) + " WHERE (" +
                                std::string{pred_sql} + ")";
  auto parsed = ParseOne(Utf8View{probe_sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        TriggerError(ErrorCode::Generic, "invalid ON CONFLICT target WHERE clause"));
  }
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!bound.has_value()) {
    if (schema_check != nullptr) {
      *schema_check = bound.error().requires_schema_check;
    }
    return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
  }
  const auto& bound_select = std::get<BoundSelect>(*bound);
  if (auto ok = ValidateBoundSelectHasNoAggOrWindow(bound_select, "ON CONFLICT WHERE");
      !ok.has_value()) {
    return ok;
  }
  if (bound_select.query_count() > 1U) {
    return std::unexpected(
        TriggerError(ErrorCode::Generic, "subqueries prohibited in ON CONFLICT target WHERE"));
  }
  return {};
}

[[nodiscard]] Status ValidateDoUpdateClause(
    std::string_view full_sql, const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
    TableId table_id, const InsertStatement& ins, const UpsertClause& clause,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    const TriggerBindContext* outer_trigger_ctx, bool* schema_check,
    const SessionRegistrationSnapshot* registrations = nullptr) {
  const CatalogTable& table = catalog->table(table_id);
  std::string alias_sql;
  if (ins.alias.has_value()) {
    auto alias = DequoteIdent(tree, *ins.alias);
    if (!alias.has_value()) {
      return std::unexpected(std::move(alias.error()));
    }
    alias_sql = " AS " + QuoteIdent(*alias);
  }
  std::string with_sql;
  if (ins.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, ins.with_clause->span);
    with_sql.push_back(' ');
  }
  TriggerRowValues dummy_excl;
  dummy_excl.column_names.reserve(table.columns.size());
  dummy_excl.column_affinities.reserve(table.columns.size());
  dummy_excl.column_collations.reserve(table.columns.size());
  dummy_excl.values.resize(table.columns.size());
  for (const CatalogColumn& col : table.columns) {
    dummy_excl.column_names.push_back(col.name);
    dummy_excl.column_affinities.push_back(col.affinity);
    dummy_excl.column_collations.push_back(col.collation_name);
  }
  if (table.rowid_alias.has_value()) {
    dummy_excl.rowid_alias = table.rowid_alias->value;
  }
  dummy_excl.has_rowid = !table.without_rowid;
  const TriggerBindContext excl_ctx{
      .old_row = outer_trigger_ctx != nullptr ? outer_trigger_ctx->old_row : nullptr,
      .new_row = outer_trigger_ctx != nullptr ? outer_trigger_ctx->new_row : nullptr,
      .excluded_row = &dummy_excl,
      .conflict_override = ConflictAction::Abort,
  };

  std::string probe_sql = with_sql + "SELECT ";
  for (std::size_t i = 0; i < clause.update_assignments.size(); ++i) {
    const UpdateAssignment& a = clause.update_assignments[i];
    auto cname = DequoteIdent(tree, a.column);
    if (!cname.has_value()) {
      return std::unexpected(std::move(cname.error()));
    }
    const auto col_found = catalog->FindColumn(table_id, *cname);
    if (col_found.has_value()) {
      if (table.columns[col_found->value].is_generated()) {
        return std::unexpected(TriggerError(
            ErrorCode::Generic,
            "cannot UPDATE generated column \"" + table.columns[col_found->value].name + "\""));
      }
    } else if (table.without_rowid || !IsRowIdAliasName(*cname)) {
      return std::unexpected(TriggerError(ErrorCode::Generic, "no such column: " + *cname));
    }
    if (i > 0U) {
      probe_sql.append(", ");
    }
    probe_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                  tree.expression(a.expression).span));
  }
  probe_sql.append(" FROM " + QualifiedTableSql(*catalog, table) + alias_sql);
  if (const auto where_id = clause.update_where; where_id.has_value()) {
    probe_sql.append(" WHERE (");
    probe_sql.append(
        RewriteSpanWithIndexedParams(full_sql, param_occurrences, tree.expression(*where_id).span));
    probe_sql.append(")");
  }
  auto parsed = ParseOne(Utf8View{probe_sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(TriggerError(ErrorCode::Generic, "invalid UPSERT DO UPDATE clause"));
  }
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                             BindOptions{}, &excl_ctx);
  if (!bound.has_value()) {
    if (schema_check != nullptr) {
      *schema_check = bound.error().requires_schema_check;
    }
    return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
  }
  return ValidateBoundSelectHasNoAggOrWindow(std::get<BoundSelect>(*bound), "DO UPDATE");
}

struct ResolvedUpsertTarget {
  UpsertTargetKind kind = UpsertTargetKind::CatchAll;
  std::optional<IndexId> index_id{};
};

[[nodiscard]] Result<ResolvedUpsertTarget> ResolveUpsertTarget(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TableId table_id,
    const UpsertClause& clause, bool* schema_check = nullptr,
    const SessionRegistrationSnapshot* registrations = nullptr) {
  if (clause.conflict_target.empty()) {
    return ResolvedUpsertTarget{.kind = UpsertTargetKind::CatchAll, .index_id = std::nullopt};
  }
  if (const auto where_id = clause.target_where; where_id.has_value()) {
    if (auto ok = ValidateUpsertTargetWhere(tree, catalog, table_id, *where_id, schema_check,
                                            registrations);
        !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
  }
  const CatalogTable& table = catalog->table(table_id);

  // Extract normalized column / expression + collation for each conflict target term.
  struct TargetTermInfo {
    std::optional<ColumnId> column{};
    bool is_rowid = false;
    bool has_explicit_collation = false;
    std::string expr_sql{};
    std::string collation{"BINARY"};
  };
  std::vector<TargetTermInfo> terms;
  terms.reserve(clause.conflict_target.size());
  for (const IndexedTerm& term : clause.conflict_target) {
    TargetTermInfo info;
    ExpressionId unwrapped = term.expression;
    std::optional<SourceSpan> explicit_coll = term.collation;
    while (true) {
      const Expression& e = tree.expression(unwrapped);
      if (const auto* p = std::get_if<ParenthesizedExpression>(&e.payload); p != nullptr) {
        unwrapped = p->inner;
      } else if (const auto* c = std::get_if<CollateExpression>(&e.payload); c != nullptr) {
        if (!explicit_coll.has_value()) {
          explicit_coll = c->collation;
        }
        unwrapped = c->operand;
      } else {
        break;
      }
    }
    const Expression& inner = tree.expression(unwrapped);
    if (const auto* ident = std::get_if<IdentifierExpression>(&inner.payload);
        ident != nullptr && ident->name.parts.size() == 1U) {
      auto col_name = DequoteIdent(tree, ident->name.parts.front());
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      if (const auto col_id = catalog->FindColumn(table_id, *col_name); col_id.has_value()) {
        info.column = *col_id;
        info.is_rowid = table.rowid_alias.has_value() && *table.rowid_alias == *col_id;
        info.collation = table.columns[col_id->value].collation_name;
      } else if (!table.without_rowid && IsRowIdAliasName(*col_name)) {
        info.is_rowid = true;
        info.column = table.rowid_alias;
        info.collation = "BINARY";
      } else {
        return std::unexpected(TriggerError(ErrorCode::Generic, "no such column: " + *col_name));
      }
    } else {
      info.expr_sql = std::string{SliceSpan(tree, inner.span)};
    }
    if (explicit_coll.has_value()) {
      auto decoded = DequoteIdent(tree, *explicit_coll);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      info.collation = std::move(*decoded);
      info.has_explicit_collation = true;
    }
    terms.push_back(std::move(info));
  }

  // Case 1: matches table's rowid / INTEGER PRIMARY KEY (no explicit COLLATE allowed per SQLite).
  if (!table.without_rowid && terms.size() == 1U && terms[0].is_rowid &&
      !terms[0].has_explicit_collation) {
    return ResolvedUpsertTarget{.kind = UpsertTargetKind::RowId, .index_id = std::nullopt};
  }

  // Case 2: matches a UNIQUE or PRIMARY KEY index on table.
  for (const IndexId idx_id : catalog->table_indexes(table_id)) {
    const CatalogIndex& idx = catalog->index(idx_id);
    if (!idx.unique || idx.key_term_count != terms.size()) {
      continue;
    }
    if (idx.partial_predicate.has_value()) {
      if (!clause.target_where.has_value()) {
        continue;
      }
      const SyntaxTree& def_tree = catalog->definition(idx.partial_predicate->definition);
      const std::string_view idx_pred =
          SliceSpan(def_tree, def_tree.expression(idx.partial_predicate->expression).span);
      const std::string_view target_pred =
          SliceSpan(tree, tree.expression(*clause.target_where).span);
      if (LexNormalized(idx_pred) != LexNormalized(target_pred)) {
        continue;
      }
    }
    std::vector<bool> used(terms.size(), false);
    bool all_matched = true;
    for (std::size_t ii = 0; ii < idx.key_term_count; ++ii) {
      const CatalogIndexTerm& idx_term = idx.terms[ii];
      bool found = false;
      for (std::size_t jj = 0; jj < terms.size(); ++jj) {
        if (used[jj]) {
          continue;
        }
        if (terms[jj].has_explicit_collation &&
            !CatalogNamesEqual(idx_term.collation_name, terms[jj].collation)) {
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
          const SyntaxTree& def_tree = catalog->definition(expr_ref->definition);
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
              SliceSpan(def_tree, def_tree.expression(idx_unwrapped).span);
          if (!terms[jj].expr_sql.empty() &&
              LexNormalized(idx_expr) == LexNormalized(terms[jj].expr_sql)) {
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
      return ResolvedUpsertTarget{.kind = UpsertTargetKind::Index, .index_id = idx_id};
    }
  }

  return std::unexpected(
      TriggerError(ErrorCode::Generic,
                   "ON CONFLICT clause does not match any PRIMARY KEY or UNIQUE constraint"));
}

[[nodiscard]] std::string BuildReturningSelectListSql(
    std::string_view full_sql, const SyntaxTree& tree, std::span<const ResultColumn> returning,
    std::span<const std::string> target_columns,
    std::span<const TriggeredParameterOccurrence> param_occurrences, bool expand_star) {
  std::string out;
  bool first = true;
  for (const ResultColumn& col : returning) {
    if (expand_star &&
        std::holds_alternative<WildcardExpression>(tree.expression(col.expression).payload)) {
      for (const std::string& cname : target_columns) {
        if (!first) {
          out.append(", ");
        }
        first = false;
        out.append(QuoteIdent(cname));
      }
      continue;
    }
    if (!first) {
      out.append(", ");
    }
    first = false;
    out.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, col.span));
  }
  return out;
}

}  // namespace

Status CheckStrictRowTypes(const CatalogTable& table, std::vector<SqlValue>& vals,
                           bool skip_generated) {
  if (!table.strict) {
    return {};
  }
  for (std::size_t c = 0; c < table.columns.size() && c < vals.size(); ++c) {
    if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
      continue;
    }
    const CatalogColumn& col = table.columns[c];
    if (skip_generated && col.is_generated()) {
      continue;
    }
    if (!col.declared_type.has_value() || vals[c].type() == SqlValueType::Null) {
      continue;
    }
    const std::string_view type_name = *col.declared_type;
    if (CatalogNamesEqual(type_name, "ANY")) {
      continue;
    }
    vals[c] = ApplyAffinity(vals[c].Clone(), col.affinity);
    bool valid = false;
    if (CatalogNamesEqual(type_name, "INT") || CatalogNamesEqual(type_name, "INTEGER")) {
      valid = (vals[c].type() == SqlValueType::Integer);
    } else if (CatalogNamesEqual(type_name, "REAL")) {
      if (vals[c].type() == SqlValueType::Integer) {
        if (const auto iv = vals[c].integer_value(); iv.has_value()) {
          vals[c] = SqlValue::Real(static_cast<double>(*iv));
        }
        valid = true;
      } else {
        valid = (vals[c].type() == SqlValueType::Real);
      }
    } else if (CatalogNamesEqual(type_name, "TEXT")) {
      valid = (vals[c].type() == SqlValueType::Text);
    } else if (CatalogNamesEqual(type_name, "BLOB")) {
      valid = (vals[c].type() == SqlValueType::Blob);
    } else {
      valid = true;
    }
    if (!valid) {
      return std::unexpected(
          TriggerError(ErrorCode::Constraint, "cannot store value in " + std::string{type_name} +
                                                  " column " + table.name + "." + col.name));
    }
  }
  return {};
}

Result<std::vector<ResultColumnMetadata>> ValidateUpsertAndReturningAtPrepare(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, std::optional<TableId> table_id,
    std::optional<ViewId> view_id, std::span<const TriggeredParameterOccurrence> param_occurrences,
    bool* schema_check, const SessionRegistrationSnapshot* registrations) {
  const std::string_view full_sql = tree.source().bytes();
  std::vector<ResultColumnMetadata> returning_cols;

  // Validate UPSERT clauses on INSERT statements.
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    if (!ins->upserts.empty()) {
      if (!table_id.has_value()) {
        return std::unexpected(
            TriggerError(ErrorCode::Generic, "ON CONFLICT clause is not allowed on views"));
      }
      for (const UpsertClause& clause : ins->upserts) {
        auto resolved =
            ResolveUpsertTarget(tree, catalog, *table_id, clause, schema_check, registrations);
        if (!resolved.has_value()) {
          return std::unexpected(std::move(resolved.error()));
        }
        if (clause.is_do_update) {
          auto ok = ValidateDoUpdateClause(full_sql, tree, catalog, *table_id, *ins, clause,
                                           param_occurrences, nullptr, schema_check, registrations);
          if (!ok.has_value()) {
            return std::unexpected(std::move(ok.error()));
          }
        }
      }
    }
  }

  // Validate RETURNING clause and probe output column metadata.
  std::span<const ResultColumn> returning;
  const std::optional<WithClause>* with_clause = nullptr;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    returning = ins->returning;
    with_clause = &ins->with_clause;
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    returning = upd->returning;
    with_clause = &upd->with_clause;
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    returning = del->returning;
    with_clause = &del->with_clause;
  }
  if (!returning.empty()) {
    auto valid_exprs = ValidateReturningExpressions(tree, returning);
    if (!valid_exprs.has_value()) {
      return std::unexpected(std::move(valid_exprs.error()));
    }
    std::string target_sql;
    if (table_id.has_value()) {
      target_sql = QualifiedTableSql(*catalog, catalog->table(*table_id));
    } else if (view_id.has_value()) {
      target_sql = QualifiedViewSql(*catalog, catalog->view(*view_id));
    } else {
      return std::unexpected(TriggerError(ErrorCode::Generic, "no target for RETURNING clause"));
    }
    std::string probe_sql;
    if (with_clause != nullptr && with_clause->has_value()) {
      probe_sql =
          RewriteSpanWithIndexedParams(full_sql, param_occurrences, (*with_clause)->span) + " ";
    }
    probe_sql.append("SELECT ");
    probe_sql.append(
        BuildReturningSelectListSql(full_sql, tree, returning, {}, param_occurrences, false));
    probe_sql.append(" FROM " + target_sql);
    auto parsed = ParseOne(Utf8View{probe_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(TriggerError(ErrorCode::Generic, "invalid RETURNING clause"));
    }
    auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
    }
    const auto& bound_select = std::get<BoundSelect>(*bound);
    if (auto ok = ValidateBoundSelectHasNoAggOrWindow(bound_select, "RETURNING"); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    returning_cols.reserve(bound_select.result_columns().size());
    for (const BoundResultColumn& col : bound_select.result_columns()) {
      returning_cols.push_back(ResultColumnMetadata{
          .name = col.name,
          .declared_type = col.declared_type,
          .affinity = col.affinity,
      });
    }
  }
  return returning_cols;
}

Result<PreparedReturning> BuildPreparedReturning(
    std::string_view full_sql, const SyntaxTree& tree, const std::optional<WithClause>& with_clause,
    std::span<const ResultColumn> returning, std::span<const std::string> target_columns,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters) {
  auto has_subquery = ValidateReturningExpressions(tree, returning);
  if (!has_subquery.has_value()) {
    return std::unexpected(std::move(has_subquery.error()));
  }
  std::string with_sql;
  if (with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, with_clause->span);
    with_sql.push_back(' ');
  }
  return PreparedReturning{
      .with_sql = std::move(with_sql),
      .select_list_sql = BuildReturningSelectListSql(full_sql, tree, returning, target_columns,
                                                     param_occurrences, false),
      .expanded_select_list_sql = BuildReturningSelectListSql(
          full_sql, tree, returning, target_columns, param_occurrences, true),
      .has_subquery = *has_subquery,
      .bound_parameters = CloneValues(bound_parameters),
  };
}

Result<std::vector<PreparedUpsertClause>> BuildPreparedUpsertClauses(
    std::string_view full_sql, const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
    TableId table_id, const InsertStatement& ins,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    const TriggerBindContext* outer_trigger_ctx) {
  std::vector<PreparedUpsertClause> out;
  if (ins.upserts.empty()) {
    return out;
  }
  const CatalogTable& table = catalog->table(table_id);
  std::optional<std::string> rowid_ref;
  if (!table.without_rowid) {
    rowid_ref = RowIdReferenceForTable(table);
    if (!rowid_ref.has_value()) {
      return std::unexpected(
          TriggerError(ErrorCode::Generic,
                       "UPSERT on table shadowing rowid, _rowid_, and oid is not supported"));
    }
  }
  std::string with_sql;
  if (ins.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, ins.with_clause->span);
    with_sql.push_back(' ');
  }
  std::string alias_sql;
  if (ins.alias.has_value()) {
    auto alias = DequoteIdent(tree, *ins.alias);
    if (!alias.has_value()) {
      return std::unexpected(std::move(alias.error()));
    }
    alias_sql = " AS " + QuoteIdent(*alias);
  }
  out.reserve(ins.upserts.size());
  for (const UpsertClause& clause : ins.upserts) {
    auto resolved = ResolveUpsertTarget(tree, catalog, table_id, clause);
    if (!resolved.has_value()) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (clause.is_do_update && outer_trigger_ctx != nullptr) {
      if (auto ok = ValidateDoUpdateClause(full_sql, tree, catalog, table_id, ins, clause,
                                           param_occurrences, outer_trigger_ctx, nullptr);
          !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
    PreparedUpsertClause prepared{
        .target_kind = resolved->kind,
        .target_index = resolved->index_id,
        .is_do_update = clause.is_do_update,
    };
    if (clause.is_do_update) {
      prepared.updated_cols.reserve(clause.update_assignments.size());
      prepared.targets.reserve(clause.update_assignments.size());
      std::string eval_prefix = with_sql + "SELECT ";
      for (std::size_t i = 0; i < clause.update_assignments.size(); ++i) {
        const UpdateAssignment& a = clause.update_assignments[i];
        auto cname = DequoteIdent(tree, a.column);
        if (!cname.has_value()) {
          return std::unexpected(std::move(cname.error()));
        }
        prepared.updated_cols.push_back(*cname);
        if (const auto found = catalog->FindColumn(table_id, *cname); found.has_value()) {
          if (table.columns[found->value].is_generated()) {
            return std::unexpected(TriggerError(
                ErrorCode::Generic,
                "cannot UPDATE generated column \"" + table.columns[found->value].name + "\""));
          }
          prepared.targets.push_back(TableUpdateTarget{
              .column = found->value,
              .is_rowid = table.rowid_alias.has_value() && *table.rowid_alias == *found,
              .expr_span = tree.expression(a.expression).span,
          });
        } else if (!table.without_rowid && IsRowIdAliasName(*cname)) {
          prepared.targets.push_back(TableUpdateTarget{
              .column = table.rowid_alias.has_value()
                            ? std::optional<std::size_t>{table.rowid_alias->value}
                            : std::nullopt,
              .is_rowid = true,
              .expr_span = tree.expression(a.expression).span,
          });
          if (table.rowid_alias.has_value()) {
            prepared.updated_cols.push_back(table.columns[table.rowid_alias->value].name);
          }
        } else {
          return std::unexpected(TriggerError(ErrorCode::Generic, "no such column: " + *cname));
        }
        if (i > 0U) {
          eval_prefix.append(", ");
        }
        eval_prefix.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                        tree.expression(a.expression).span));
      }
      if (table.without_rowid) {
        eval_prefix.append(" FROM " + QualifiedTableSql(*catalog, table) + alias_sql + " WHERE ");
      } else {
        eval_prefix.append(" FROM " + QualifiedTableSql(*catalog, table) + alias_sql + " WHERE " +
                           *rowid_ref + " = ");
      }
      prepared.eval_prefix = std::move(eval_prefix);
      if (const auto where_id = clause.update_where; where_id.has_value()) {
        prepared.update_where_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                                 tree.expression(*where_id).span);
      }
    }
    out.push_back(std::move(prepared));
  }
  return out;
}

TriggerRowValues TriggerExecutor::MakeExcludedTriggerRow(const CatalogTable& table,
                                                         std::span<const SqlValue> values,
                                                         std::int64_t rowid) const {
  std::vector<SqlValue> excl_vals;
  excl_vals.reserve(values.size());
  for (std::size_t c = 0; c < values.size(); ++c) {
    SqlValue v = values[c].Clone();
    if (c < table.columns.size() && table.columns[c].affinity == TypeAffinity::Real &&
        v.type() == SqlValueType::Integer) {
      if (const auto iv = v.integer_value(); iv.has_value()) {
        v = SqlValue::Real(static_cast<double>(*iv));
      }
    }
    excl_vals.push_back(std::move(v));
  }
  return MakeTableTriggerRow(table, std::move(excl_vals), rowid);
}

std::expected<std::optional<UpsertConflictHit>, TriggeredExecutionFailure>
TriggerExecutor::FindFirstUpsertConflict(TableId table_id, const CatalogTable& table,
                                         ConflictAction effective_conflict,
                                         std::span<const PreparedUpsertClause> upserts,
                                         std::vector<SqlValue>& candidate_values,
                                         std::optional<std::int64_t>& candidate_rowid) {
  std::optional<std::string> rowid_ref;
  if (!table.without_rowid) {
    rowid_ref = RowIdReferenceForTable(table);
    if (!rowid_ref.has_value()) {
      return std::unexpected(MakeFailure(
          TriggerError(ErrorCode::Generic,
                       "UPSERT on table shadowing rowid, _rowid_, and oid is not supported")));
    }
  }

  // Step 0: Pre-allocate candidate new rowid when omitted/NULL (matching OP_NewRowid before
  // CHECK, partial-index predicates, and excluded.*).
  const bool explicit_rowid_supplied = !table.without_rowid && candidate_rowid.has_value();
  std::int64_t effective_rowid = table.without_rowid ? -1 : candidate_rowid.value_or(1);
  if (!table.without_rowid && !explicit_rowid_supplied) {
    const std::string max_sql = "SELECT COALESCE(MAX(" + *rowid_ref + "), 0) FROM " +
                                QualifiedTargetSql(*ctx_.catalog, table.name);
    auto max_res = ExecuteSubSelect(max_sql, {}, nullptr);
    if (!max_res.has_value()) {
      return std::unexpected(std::move(max_res.error()));
    }
    std::int64_t max_rid = 0;
    if (!max_res->rows.empty() && !max_res->rows[0].empty()) {
      max_rid = max_res->rows[0][0].integer_value().value_or(0);
    }
    if (table.autoincrement && ctx_.catalog->FindTable("sqlite_sequence").has_value()) {
      std::vector<SqlValue> seq_params;
      seq_params.push_back(SqlValue::Text(table.name));
      auto seq_res =
          ExecuteSubSelect("SELECT COALESCE(MAX(seq), 0) FROM main.sqlite_sequence WHERE name = ?1",
                           seq_params, nullptr);
      if (seq_res.has_value() && !seq_res->rows.empty() && !seq_res->rows[0].empty()) {
        const std::int64_t seq_val = seq_res->rows[0][0].integer_value().value_or(0);
        if (seq_val > max_rid) {
          max_rid = seq_val;
        }
      }
    }
    effective_rowid = max_rid < std::numeric_limits<std::int64_t>::max() ? (max_rid + 1) : max_rid;
    candidate_rowid = effective_rowid;
    if (table.rowid_alias.has_value() && table.rowid_alias->value < candidate_values.size()) {
      candidate_values[table.rowid_alias->value] = SqlValue::Integer(effective_rowid);
    }
  }

  // Step 1: Verify NOT NULL on ordinary columns (honoring both statement-level OR REPLACE and
  // column-level ON CONFLICT REPLACE default substitution, updating candidate_values in place for
  // excluded.*).
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
      continue;
    }
    const CatalogColumn& col = table.columns[c];
    if (col.is_generated() || !col.effective_not_null_conflict.has_value() ||
        candidate_values[c].type() != SqlValueType::Null) {
      continue;
    }
    const ConflictAction nn_action = (effective_conflict != ConflictAction::Default)
                                         ? effective_conflict
                                         : *col.effective_not_null_conflict;
    if (nn_action == ConflictAction::Replace) {
      auto def = EvaluateColumnDefault(col);
      if (!def.has_value()) {
        return std::unexpected(std::move(def.error()));
      }
      if (def->type() == SqlValueType::Null) {
        return std::optional<UpsertConflictHit>{};  // Let fast-path INSERT fail on NOT NULL.
      }
      candidate_values[c] = ApplyAffinity(std::move(*def), col.affinity);
    } else {
      return std::optional<UpsertConflictHit>{};  // Let fast-path INSERT fail on NOT NULL.
    }
  }

  // Step 1b: Recompute generated columns (after omitted rowid allocation and NOT NULL REPLACE
  // defaults) and verify generated NOT NULL constraints before STRICT/CHECK/uniqueness.
  if (table.has_generated_columns) {
    if (const auto strict_ord = CheckStrictRowTypes(table, candidate_values, true);
        !strict_ord.has_value()) {
      return std::optional<UpsertConflictHit>{};
    }
    if (auto gen = ComputeGeneratedColumnsForRow(table, candidate_values, effective_rowid);
        !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (table.columns[c].is_generated() &&
          table.columns[c].effective_not_null_conflict.has_value() &&
          candidate_values[c].type() == SqlValueType::Null) {
        return std::optional<UpsertConflictHit>{};
      }
    }
  }

  // Step 2: Verify STRICT column types (UPSERT never catches datatype violations).
  if (const auto strict_ok = CheckStrictRowTypes(table, candidate_values); !strict_ok.has_value()) {
    return std::optional<UpsertConflictHit>{};  // Let fast-path INSERT fail on STRICT datatype.
  }

  // Step 3: Verify CHECK constraints (UPSERT never catches CHECK violations).
  for (const SchemaExpression& check_expr : table.check_constraints) {
    auto val = EvaluateSchemaExprOnCandidate(table, check_expr, candidate_values, effective_rowid);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    if (EvaluateSqlTruth(*val) == SqlTruthValue::False) {
      return std::optional<UpsertConflictHit>{};  // Let fast-path INSERT fail on CHECK.
    }
  }

  const auto probe_rowid =
      [&]() -> std::expected<std::optional<UpsertConflictHit>, TriggeredExecutionFailure> {
    if (table.without_rowid || !explicit_rowid_supplied) {
      return std::optional<UpsertConflictHit>{};
    }
    const std::string sql = "SELECT " + *rowid_ref + " FROM " +
                            QualifiedTargetSql(*ctx_.catalog, table.name) + " WHERE " + *rowid_ref +
                            " = " + std::to_string(effective_rowid) + " LIMIT 1";
    auto found = ExecuteSubSelect(sql, {}, nullptr);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!found->rows.empty()) {
      return UpsertConflictHit{
          .conflict_key = MakeRowIdKey(effective_rowid),
          .is_rowid_conflict = true,
          .index_id = std::nullopt,
      };
    }
    return std::optional<UpsertConflictHit>{};
  };

  const auto probe_index = [&](IndexId idx_id)
      -> std::expected<std::optional<UpsertConflictHit>, TriggeredExecutionFailure> {
    const CatalogIndex& idx = ctx_.catalog->index(idx_id);
    if (!idx.unique) {
      return std::optional<UpsertConflictHit>{};
    }
    if (table.without_rowid) {
      BtreeDatabase* const db = DatabaseFor(table.database_index);
      if (db == nullptr) {
        return std::unexpected(MakeFailure(
            TriggerError(ErrorCode::Internal, "WITHOUT ROWID database is unavailable")));
      }
      std::optional<TriggeredExecutionFailure> eval_failure;
      const auto eval_expr = [&](const SchemaExpression& expr_ref) -> Result<SqlValue> {
        auto ev = EvaluateSchemaExprOnCandidate(table, expr_ref, candidate_values, -1);
        if (!ev.has_value()) {
          eval_failure.emplace(std::move(ev.error()));
          return std::unexpected(eval_failure->error);
        }
        return std::move(*ev);
      };
      auto hit = FindWithoutRowIdSecondaryConflictPk(
          *db, *ctx_.catalog, table_id, idx_id, candidate_values,
          RecordOptionsFor(table.database_index), ctx_.registrations, eval_expr);
      if (!hit.has_value()) {
        if (eval_failure.has_value()) {
          return std::unexpected(std::move(*eval_failure));
        }
        return std::unexpected(MakeFailure(std::move(hit.error())));
      }
      if (hit->has_value()) {
        return UpsertConflictHit{
            .conflict_key = MakePkRowKey(std::move(**hit)),
            .is_rowid_conflict = false,
            .index_id = idx_id,
        };
      }
      return std::optional<UpsertConflictHit>{};
    }
    std::string partial_sql;
    if (idx.partial_predicate.has_value()) {
      auto matches = EvaluateSchemaExprOnCandidate(table, *idx.partial_predicate, candidate_values,
                                                   effective_rowid);
      if (!matches.has_value()) {
        return std::unexpected(std::move(matches.error()));
      }
      if (EvaluateSqlTruth(*matches) != SqlTruthValue::True) {
        return std::optional<UpsertConflictHit>{};
      }
      const SyntaxTree& def_tree = ctx_.catalog->definition(idx.partial_predicate->definition);
      partial_sql = std::string{
          SliceSpan(def_tree, def_tree.expression(idx.partial_predicate->expression).span)};
    }
    bool any_null = false;
    std::string sql = "SELECT " + *rowid_ref + " FROM " +
                      QualifiedTargetSql(*ctx_.catalog, table.name) + " WHERE ";
    std::vector<SqlValue> params;
    params.reserve(idx.key_term_count);
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      const CatalogIndexTerm& term = idx.terms[t];
      if (t > 0U) {
        sql.append(" AND ");
      }
      if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
        if (candidate_values[col_id->value].type() == SqlValueType::Null) {
          any_null = true;
          break;
        }
        params.push_back(candidate_values[col_id->value].Clone());
        sql.append(QuoteIdent(table.columns[col_id->value].name) + " COLLATE " +
                   QuoteIdent(term.collation_name) + " = ?" + std::to_string(params.size()));
      } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&term.target);
                 expr_ref != nullptr) {
        auto val =
            EvaluateSchemaExprOnCandidate(table, *expr_ref, candidate_values, effective_rowid);
        if (!val.has_value()) {
          return std::unexpected(std::move(val.error()));
        }
        if (val->type() == SqlValueType::Null) {
          any_null = true;
          break;
        }
        const SyntaxTree& def_tree = ctx_.catalog->definition(expr_ref->definition);
        const std::string_view expr_sql =
            SliceSpan(def_tree, def_tree.expression(expr_ref->expression).span);
        params.push_back(std::move(*val));
        sql.append("(" + std::string{expr_sql} + ") COLLATE " + QuoteIdent(term.collation_name) +
                   " = ?" + std::to_string(params.size()));
      } else {
        any_null = true;
        break;
      }
    }
    if (any_null) {
      return std::optional<UpsertConflictHit>{};
    }
    if (!partial_sql.empty()) {
      sql.append(" AND (" + partial_sql + ")");
    }
    sql.append(" LIMIT 1");
    auto found = ExecuteSubSelect(sql, params, nullptr);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    if (!found->rows.empty() && !found->rows[0].empty()) {
      if (const auto rid = found->rows[0][0].integer_value(); rid.has_value()) {
        return UpsertConflictHit{
            .conflict_key = MakeRowIdKey(*rid),
            .is_rowid_conflict = false,
            .index_id = idx_id,
        };
      }
    }
    return std::optional<UpsertConflictHit>{};
  };

  // Step 4: Probe constraints targeted by explicit ON CONFLICT clauses FIRST, in exact statement
  // clause order (matching SQLite upsert conflict checking order).
  bool rowid_checked = false;
  std::vector<IndexId> checked_indexes;
  for (const PreparedUpsertClause& clause : upserts) {
    if (clause.target_kind == UpsertTargetKind::CatchAll) {
      break;
    }
    if (clause.target_kind == UpsertTargetKind::RowId) {
      if (rowid_checked) {
        continue;
      }
      rowid_checked = true;
      auto hit = probe_rowid();
      if (!hit.has_value() || hit->has_value()) {
        return hit;
      }
    } else if (clause.target_kind == UpsertTargetKind::Index && clause.target_index.has_value()) {
      const IndexId target_idx = *clause.target_index;
      bool already = false;
      for (const IndexId seen : checked_indexes) {
        if (seen == target_idx) {
          already = true;
          break;
        }
      }
      if (already) {
        continue;
      }
      checked_indexes.push_back(target_idx);
      auto hit = probe_index(target_idx);
      if (!hit.has_value() || hit->has_value()) {
        return hit;
      }
    }
  }

  // Step 5: Probe any remaining untargeted constraints (IPK, then unique indexes in catalog order).
  if (!rowid_checked) {
    auto hit = probe_rowid();
    if (!hit.has_value() || hit->has_value()) {
      return hit;
    }
  }
  for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
    bool already = false;
    for (const IndexId seen : checked_indexes) {
      if (seen == idx_id) {
        already = true;
        break;
      }
    }
    if (already) {
      continue;
    }
    auto hit = probe_index(idx_id);
    if (!hit.has_value() || hit->has_value()) {
      return hit;
    }
  }
  return std::optional<UpsertConflictHit>{};
}

std::expected<std::vector<SqlValue>, TriggeredExecutionFailure>
TriggerExecutor::EvaluateReturningForTableRow(const CatalogTable& table,
                                              const PreparedReturning& returning,
                                              std::int64_t rowid,
                                              std::span<const SqlValue> row_vals) {
  const TriggerRowValues ret_row = MakeTableTriggerRow(table, CloneValues(row_vals), rowid);
  const TriggerBindContext ret_ctx{
      .old_row = nullptr,
      .new_row = nullptr,
      .excluded_row = nullptr,
      .returning_row = &ret_row,
      .returning_table_name = table.name,
      .conflict_override = ConflictAction::Abort,
  };
  const std::string sql = returning.with_sql + "SELECT " + returning.expanded_select_list_sql;
  auto res = ExecuteSubSelect(sql, returning.bound_parameters, &ret_ctx, true,
                              AuthorizeSelectOptions{.emit_select_action = false});
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  if (!res->rows.empty()) {
    return std::move(res->rows[0]);
  }
  return std::vector<SqlValue>{};
}

std::expected<std::vector<SqlValue>, TriggeredExecutionFailure>
TriggerExecutor::EvaluateReturningForViewRow(std::string_view view_name,
                                             std::span<const std::string> view_cols,
                                             const PreparedReturning& returning,
                                             std::span<const SqlValue> row_vals) {
  const TriggerRowValues ret_row = MakeViewTriggerRow(view_cols, CloneValues(row_vals));
  const TriggerBindContext ret_ctx{
      .old_row = nullptr,
      .new_row = nullptr,
      .excluded_row = nullptr,
      .returning_row = &ret_row,
      .returning_table_name = view_name,
      .conflict_override = ConflictAction::Abort,
  };
  const std::string sql = returning.with_sql + "SELECT " + returning.expanded_select_list_sql;
  auto res = ExecuteSubSelect(sql, returning.bound_parameters, &ret_ctx, true,
                              AuthorizeSelectOptions{.emit_select_action = false});
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  if (!res->rows.empty()) {
    return std::move(res->rows[0]);
  }
  return std::vector<SqlValue>{};
}

}  // namespace modern_sqlite::session_detail::trigger_internal
