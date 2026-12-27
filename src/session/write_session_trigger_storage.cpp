#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail::trigger_internal {

namespace {

[[nodiscard]] VmFailureAction FailureActionForConflict(ConflictAction action) noexcept {
  switch (action) {
    case ConflictAction::Rollback:
      return VmFailureAction::Rollback;
    case ConflictAction::Fail:
      return VmFailureAction::Fail;
    default:
      return VmFailureAction::Abort;
  }
}

[[nodiscard]] std::string FormatUniqueConstraintError(const CatalogTable& table,
                                                      const CatalogIndex& idx) {
  std::string msg = "UNIQUE constraint failed: ";
  bool first = true;
  for (std::size_t t = 0U; t < idx.key_term_count; ++t) {
    if (const auto* col_id = std::get_if<ColumnId>(&idx.terms[t].target);
        col_id != nullptr && col_id->value < table.columns.size()) {
      if (!first) {
        msg.append(", ");
      }
      first = false;
      msg.append(table.name);
      msg.push_back('.');
      msg.append(table.columns[col_id->value].name);
    }
  }
  if (first) {
    msg = "UNIQUE constraint failed: index '" + idx.name + "'";
  }
  return msg;
}

}  // namespace

std::expected<std::uint64_t, TriggeredExecutionFailure> TriggerExecutor::InsertWithoutRowIdRow(
    TableId table_id, const CatalogTable& table, ConflictAction effective_conflict,
    std::vector<SqlValue>& vals, bool is_top_level) {
  BtreeDatabase* const db = DatabaseFor(table.database_index);
  TransactionWriter* const writer = WriterFor(table.database_index);
  if (db == nullptr || writer == nullptr) {
    return std::unexpected(MakeFailure(
        Error::Create(ErrorCode::Internal, "WITHOUT ROWID transaction writer is unavailable")));
  }
  const auto pk_id = ctx_.catalog->primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(MakeFailure(
        Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
  }
  const RecordCodecOptions rec_opts = RecordOptionsFor(table.database_index);

  // 1. Ordinary NOT NULL constraints (including implicit NOT NULL on WITHOUT ROWID PK columns).
  for (std::size_t c = 0U; c < table.columns.size(); ++c) {
    const CatalogColumn& col = table.columns[c];
    if (col.is_generated() || !col.effective_not_null_conflict.has_value() ||
        vals[c].type() != SqlValueType::Null) {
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
      if (def->type() != SqlValueType::Null) {
        vals[c] = ApplyAffinity(std::move(*def), col.affinity);
        continue;
      }
    } else if (nn_action == ConflictAction::Ignore) {
      return 0U;
    }
    return std::unexpected(
        MakeFailure(Error::Create(ErrorCode::Constraint,
                                  "NOT NULL constraint failed: " + table.name + "." + col.name),
                    FailureActionForConflict(nn_action),
                    is_top_level ? std::optional{top_level_changes_} : std::nullopt));
  }

  // 2. STRICT types on ordinary columns, generated columns, generated NOT NULL & STRICT.
  if (table.strict) {
    if (const auto st = CheckStrictRowTypes(table, vals, true); !st.has_value()) {
      return std::unexpected(MakeFailure(st.error(), VmFailureAction::Abort));
    }
  }
  if (table.has_generated_columns) {
    if (auto gen = ComputeGeneratedColumnsForRow(table, vals, -1); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    for (std::size_t c = 0U; c < table.columns.size(); ++c) {
      const CatalogColumn& col = table.columns[c];
      if (!col.is_generated() || !col.effective_not_null_conflict.has_value() ||
          vals[c].type() != SqlValueType::Null) {
        continue;
      }
      const ConflictAction nn_action = (effective_conflict != ConflictAction::Default)
                                           ? effective_conflict
                                           : *col.effective_not_null_conflict;
      if (nn_action == ConflictAction::Ignore) {
        return 0U;
      }
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Constraint,
                                    "NOT NULL constraint failed: " + table.name + "." + col.name),
                      FailureActionForConflict(nn_action),
                      is_top_level ? std::optional{top_level_changes_} : std::nullopt));
    }
  }
  if (table.strict) {
    if (const auto st = CheckStrictRowTypes(table, vals); !st.has_value()) {
      return std::unexpected(MakeFailure(st.error(), VmFailureAction::Abort));
    }
  }

  // 3. CHECK constraints.
  for (const SchemaExpression& check : table.check_constraints) {
    auto val = EvaluateSchemaExprOnCandidate(table, check, vals, -1);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    if (EvaluateSqlTruth(*val) == SqlTruthValue::False) {
      if (effective_conflict == ConflictAction::Ignore) {
        return 0U;
      }
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Constraint, "CHECK constraint failed"),
                      FailureActionForConflict(effective_conflict),
                      is_top_level ? std::optional{top_level_changes_} : std::nullopt));
    }
  }

  // 4. Uniqueness checks: Phase A (non-REPLACE) strictly before Phase B (REPLACE).
  std::optional<TriggeredExecutionFailure> eval_failure;
  const auto eval_expr = [&](const SchemaExpression& expr_ref) -> Result<SqlValue> {
    auto ev = EvaluateSchemaExprOnCandidate(table, expr_ref, vals, -1);
    if (!ev.has_value()) {
      eval_failure.emplace(std::move(ev.error()));
      return std::unexpected(eval_failure->error);
    }
    return std::move(*ev);
  };
  for (int pass = 0; pass < 2; ++pass) {
    const bool check_replace = (pass == 1);
    for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
      const CatalogIndex& idx = ctx_.catalog->index(idx_id);
      if (!idx.unique) {
        continue;
      }
      const ConflictAction idx_action = (effective_conflict != ConflictAction::Default)
                                            ? effective_conflict
                                            : idx.conflict_action.value_or(ConflictAction::Abort);
      if ((idx_action == ConflictAction::Replace) != check_replace) {
        continue;
      }
      auto hit = FindWithoutRowIdSecondaryConflictPk(*db, *ctx_.catalog, table_id, idx_id, vals,
                                                     rec_opts, ctx_.registrations, eval_expr);
      if (!hit.has_value()) {
        if (eval_failure.has_value()) {
          return std::unexpected(std::move(*eval_failure));
        }
        return std::unexpected(MakeFailure(std::move(hit.error())));
      }
      if (hit->has_value()) {
        if (idx_action == ConflictAction::Ignore) {
          return 0U;
        }
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Constraint, FormatUniqueConstraintError(table, idx)),
            FailureActionForConflict(idx_action),
            is_top_level ? std::optional{top_level_changes_} : std::nullopt));
      }
    }
  }

  // 5. Write PK and secondary index B-trees.
  auto inserted = InsertWithoutRowIdRowToBtrees(*writer, *ctx_.catalog, table_id, vals, rec_opts,
                                                ctx_.registrations, eval_expr);
  if (!inserted.has_value()) {
    if (eval_failure.has_value()) {
      return std::unexpected(std::move(*eval_failure));
    }
    return std::unexpected(MakeFailure(std::move(inserted.error())));
  }
  return 1U;
}

std::expected<std::uint64_t, TriggeredExecutionFailure> TriggerExecutor::UpdateWithoutRowIdRow(
    TableId table_id, const CatalogTable& table, ConflictAction effective_conflict,
    const RowKey& old_key, const std::vector<SqlValue>& old_vals, std::vector<SqlValue>& new_vals,
    RowKey& out_new_key, bool is_top_level) {
  BtreeDatabase* const db = DatabaseFor(table.database_index);
  TransactionWriter* const writer = WriterFor(table.database_index);
  if (db == nullptr || writer == nullptr) {
    return std::unexpected(MakeFailure(
        Error::Create(ErrorCode::Internal, "WITHOUT ROWID transaction writer is unavailable")));
  }
  const auto pk_id = ctx_.catalog->primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(MakeFailure(
        Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
  }
  const CatalogIndex& pk_idx = ctx_.catalog->index(*pk_id);
  const RecordCodecOptions rec_opts = RecordOptionsFor(table.database_index);

  // 1. Ordinary NOT NULL constraints.
  for (std::size_t c = 0U; c < table.columns.size(); ++c) {
    const CatalogColumn& col = table.columns[c];
    if (col.is_generated() || !col.effective_not_null_conflict.has_value() ||
        new_vals[c].type() != SqlValueType::Null) {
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
      if (def->type() != SqlValueType::Null) {
        new_vals[c] = ApplyAffinity(std::move(*def), col.affinity);
        continue;
      }
    } else if (nn_action == ConflictAction::Ignore) {
      return 0U;
    }
    return std::unexpected(
        MakeFailure(Error::Create(ErrorCode::Constraint,
                                  "NOT NULL constraint failed: " + table.name + "." + col.name),
                    FailureActionForConflict(nn_action),
                    is_top_level ? std::optional{top_level_changes_} : std::nullopt));
  }

  // 2. STRICT types & generated columns.
  if (table.strict) {
    if (const auto st = CheckStrictRowTypes(table, new_vals, true); !st.has_value()) {
      return std::unexpected(MakeFailure(st.error(), VmFailureAction::Abort));
    }
  }
  if (table.has_generated_columns) {
    if (auto gen = ComputeGeneratedColumnsForRow(table, new_vals, -1); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    for (std::size_t c = 0U; c < table.columns.size(); ++c) {
      const CatalogColumn& col = table.columns[c];
      if (!col.is_generated() || !col.effective_not_null_conflict.has_value() ||
          new_vals[c].type() != SqlValueType::Null) {
        continue;
      }
      const ConflictAction nn_action = (effective_conflict != ConflictAction::Default)
                                           ? effective_conflict
                                           : *col.effective_not_null_conflict;
      if (nn_action == ConflictAction::Ignore) {
        return 0U;
      }
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Constraint,
                                    "NOT NULL constraint failed: " + table.name + "." + col.name),
                      FailureActionForConflict(nn_action),
                      is_top_level ? std::optional{top_level_changes_} : std::nullopt));
    }
  }
  if (table.strict) {
    if (const auto st = CheckStrictRowTypes(table, new_vals); !st.has_value()) {
      return std::unexpected(MakeFailure(st.error(), VmFailureAction::Abort));
    }
  }

  // 3. CHECK constraints.
  for (const SchemaExpression& check : table.check_constraints) {
    auto val = EvaluateSchemaExprOnCandidate(table, check, new_vals, -1);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    if (EvaluateSqlTruth(*val) == SqlTruthValue::False) {
      if (effective_conflict == ConflictAction::Ignore) {
        return 0U;
      }
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Constraint, "CHECK constraint failed"),
                      FailureActionForConflict(effective_conflict),
                      is_top_level ? std::optional{top_level_changes_} : std::nullopt));
    }
  }

  // 4. Uniqueness checks: Phase A (non-REPLACE) strictly before Phase B (REPLACE).
  std::optional<TriggeredExecutionFailure> eval_failure;
  const auto eval_old = [&](const SchemaExpression& expr_ref) -> Result<SqlValue> {
    auto ev = EvaluateSchemaExprOnCandidate(table, expr_ref, old_vals, -1);
    if (!ev.has_value()) {
      eval_failure.emplace(std::move(ev.error()));
      return std::unexpected(eval_failure->error);
    }
    return std::move(*ev);
  };
  const auto eval_new = [&](const SchemaExpression& expr_ref) -> Result<SqlValue> {
    auto ev = EvaluateSchemaExprOnCandidate(table, expr_ref, new_vals, -1);
    if (!ev.has_value()) {
      eval_failure.emplace(std::move(ev.error()));
      return std::unexpected(eval_failure->error);
    }
    return std::move(*ev);
  };
  for (int pass = 0; pass < 2; ++pass) {
    const bool check_replace = (pass == 1);
    for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
      const CatalogIndex& idx = ctx_.catalog->index(idx_id);
      if (!idx.unique) {
        continue;
      }
      const ConflictAction idx_action = (effective_conflict != ConflictAction::Default)
                                            ? effective_conflict
                                            : idx.conflict_action.value_or(ConflictAction::Abort);
      if ((idx_action == ConflictAction::Replace) != check_replace) {
        continue;
      }
      auto hit = FindWithoutRowIdSecondaryConflictPk(*db, *ctx_.catalog, table_id, idx_id, new_vals,
                                                     rec_opts, ctx_.registrations, eval_new);
      if (!hit.has_value()) {
        if (eval_failure.has_value()) {
          return std::unexpected(std::move(*eval_failure));
        }
        return std::unexpected(MakeFailure(std::move(hit.error())));
      }
      if (!hit->has_value()) {
        continue;
      }
      auto same_as_old =
          WithoutRowIdPkKeysEqual(pk_idx, **hit, old_key.pk_values, ctx_.registrations);
      if (!same_as_old.has_value()) {
        return std::unexpected(MakeFailure(std::move(same_as_old.error())));
      }
      if (!*same_as_old) {
        if (idx_action == ConflictAction::Ignore) {
          return 0U;
        }
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Constraint, FormatUniqueConstraintError(table, idx)),
            FailureActionForConflict(idx_action),
            is_top_level ? std::optional{top_level_changes_} : std::nullopt));
      }
    }
  }

  auto new_pk = ExtractWithoutRowIdPkValues(pk_idx, new_vals);
  if (!new_pk.has_value()) {
    return std::unexpected(MakeFailure(std::move(new_pk.error())));
  }
  const WithoutRowIdRowUpdate row_update{
      .old_pk_values = old_key.pk_values,
      .old_row_vals = old_vals,
      .new_pk_values = *new_pk,
      .new_row_vals = new_vals,
  };
  auto updated = UpdateWithoutRowIdRowInBtrees(*writer, *ctx_.catalog, table_id, row_update,
                                               rec_opts, ctx_.registrations, eval_old, eval_new);
  if (!updated.has_value()) {
    if (eval_failure.has_value()) {
      return std::unexpected(std::move(*eval_failure));
    }
    return std::unexpected(MakeFailure(std::move(updated.error())));
  }
  out_new_key = MakePkRowKey(std::move(*new_pk));
  return 1U;
}

std::expected<SqlValue, TriggeredExecutionFailure> TriggerExecutor::EvaluateColumnDefault(
    const CatalogColumn& col) {
  // Constant defaults (including bareword DEFAULT foo) already have affinity-applied values.
  if (col.missing_record_value != nullptr) {
    return col.missing_record_value->Clone();
  }
  if (col.default_expression.has_value()) {
    const SyntaxTree& def_tree = ctx_.catalog->definition(col.default_expression->definition);
    const SourceSpan span = def_tree.expression(col.default_expression->expression).span;
    std::string sql = "SELECT ";
    sql.append(SliceSpan(def_tree, span));
    auto evaluated = ExecuteSubSelect(sql, {}, nullptr);
    if (!evaluated.has_value()) {
      return std::unexpected(std::move(evaluated.error()));
    }
    if (!evaluated->rows.empty() && !evaluated->rows[0].empty()) {
      return ApplyAffinity(evaluated->rows[0][0].Clone(), col.affinity);
    }
  }
  return SqlValue{};
}

// Evaluate a schema expression (CHECK, partial WHERE, expression index term) against candidate
// row values by constructing a single-row CTE / subquery aliasing each table column name.
std::expected<SqlValue, TriggeredExecutionFailure> TriggerExecutor::EvaluateSchemaExprOnCandidate(
    const CatalogTable& table, const SchemaExpression& expr_ref,
    std::span<const SqlValue> candidate_values, std::int64_t candidate_rowid) {
  const SyntaxTree& def_tree = ctx_.catalog->definition(expr_ref.definition);
  const std::string_view expr_sql =
      SliceSpan(def_tree, def_tree.expression(expr_ref.expression).span);
  const TriggerRowValues cand_row =
      MakeTableTriggerRow(table, CloneValues(candidate_values), candidate_rowid);
  const TriggerBindContext cand_ctx{
      .old_row = nullptr,
      .new_row = nullptr,
      .excluded_row = nullptr,
      .returning_row = &cand_row,
      .returning_table_name = table.name,
      .conflict_override = ConflictAction::Abort,
  };
  const std::string sql = "SELECT (" + std::string{expr_sql} + ")";
  auto res = ExecuteSubSelect(sql, {}, &cand_ctx);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  if (res->rows.empty() || res->rows[0].empty()) {
    return SqlValue{};
  }
  return res->rows[0][0].Clone();
}

namespace {
[[nodiscard]] std::vector<bool> CollectGeneratedDeps(const CatalogSnapshot& catalog,
                                                     const CatalogTable& table,
                                                     const SchemaExpression& expr_ref) {
  std::vector<bool> deps(table.columns.size(), false);
  const SyntaxTree& tree = catalog.definition(expr_ref.definition);
  std::vector<ExpressionId> stack{expr_ref.expression};
  while (!stack.empty()) {
    const ExpressionId id = stack.back();
    stack.pop_back();
    const Expression& expr = tree.expression(id);
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentifierExpression>) {
            if (node.name.parts.size() == 1U) {
              if (auto cname = DequoteIdent(tree, node.name.parts.front()); cname.has_value()) {
                for (std::size_t c = 0; c < table.columns.size(); ++c) {
                  if (CatalogNamesEqual(table.columns[c].name, *cname)) {
                    deps[c] = true;
                    break;
                  }
                }
              }
            }
          } else if constexpr (std::is_same_v<T, LiteralExpression>) {
            if (node.kind == LiteralKind::String) {
              const std::string_view raw = SliceSpan(tree, node.token);
              if (!raw.empty() && raw.front() == '"') {
                if (auto cname = DequoteIdent(tree, node.token); cname.has_value()) {
                  for (std::size_t c = 0; c < table.columns.size(); ++c) {
                    if (CatalogNamesEqual(table.columns[c].name, *cname)) {
                      deps[c] = true;
                      break;
                    }
                  }
                }
              }
            }
          } else if constexpr (std::is_same_v<T, UnaryExpression> ||
                               std::is_same_v<T, CollateExpression> ||
                               std::is_same_v<T, CastExpression> ||
                               std::is_same_v<T, NullTestExpression>) {
            stack.push_back(node.operand);
          } else if constexpr (std::is_same_v<T, ParenthesizedExpression>) {
            stack.push_back(node.inner);
          } else if constexpr (std::is_same_v<T, BinaryExpression>) {
            stack.push_back(node.left);
            stack.push_back(node.right);
            if (node.escape.has_value()) {
              stack.push_back(*node.escape);
            }
          } else if constexpr (std::is_same_v<T, BetweenExpression>) {
            stack.push_back(node.operand);
            stack.push_back(node.low);
            stack.push_back(node.high);
          } else if constexpr (std::is_same_v<T, InExpression>) {
            stack.push_back(node.operand);
            for (const ExpressionId item : node.values) {
              stack.push_back(item);
            }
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
          } else if constexpr (std::is_same_v<T, FunctionCallExpression>) {
            for (const ExpressionId arg : node.arguments) {
              stack.push_back(arg);
            }
          }
        },
        expr.payload);
  }
  return deps;
}
}  // namespace

void AppendDirtyGeneratedColumns(const CatalogSnapshot& catalog, const CatalogTable& table,
                                 std::vector<std::string>& updated_cols) {
  if (!table.has_generated_columns || updated_cols.empty()) {
    return;
  }
  std::vector<bool> dirty(table.columns.size(), false);
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    for (const std::string& name : updated_cols) {
      if (CatalogNamesEqual(table.columns[c].name, name)) {
        dirty[c] = true;
        break;
      }
    }
  }
  bool progress = true;
  while (progress) {
    progress = false;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      const CatalogColumn& col = table.columns[c];
      if (dirty[c] || !col.is_generated() || !col.generated_expression.has_value()) {
        continue;
      }
      const std::vector<bool> deps =
          CollectGeneratedDeps(catalog, table, *col.generated_expression);
      for (std::size_t d = 0; d < deps.size(); ++d) {
        if (deps[d] && dirty[d]) {
          dirty[c] = true;
          updated_cols.push_back(col.name);
          progress = true;
          break;
        }
      }
    }
  }
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::ComputeGeneratedColumnsForRow(
    const CatalogTable& table, std::vector<SqlValue>& vals, std::int64_t rowid) {
  if (!table.has_generated_columns) {
    return {};
  }
  struct GenInfo {
    std::size_t col_idx = 0;
    std::vector<bool> deps{};
    bool done = false;
  };
  std::vector<GenInfo> gens;
  std::vector<bool> available(table.columns.size(), true);
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    const CatalogColumn& col = table.columns[c];
    if (!col.is_generated()) {
      continue;
    }
    if (!col.generated_expression.has_value()) {
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Internal, "generated column expression missing")));
    }
    available[c] = false;
    gens.push_back(GenInfo{
        .col_idx = c,
        .deps = CollectGeneratedDeps(*ctx_.catalog, table, *col.generated_expression),
        .done = false,
    });
  }
  std::size_t remaining = gens.size();
  while (remaining > 0U) {
    bool progressed = false;
    for (GenInfo& g : gens) {
      if (g.done) {
        continue;
      }
      bool ready = true;
      for (std::size_t d = 0; d < g.deps.size(); ++d) {
        if (g.deps[d] && !available[d]) {
          ready = false;
          break;
        }
      }
      if (!ready) {
        continue;
      }
      const CatalogColumn& col = table.columns[g.col_idx];
      if (!col.generated_expression.has_value()) {
        return std::unexpected(
            MakeFailure(Error::Create(ErrorCode::Internal, "generated column expression missing")));
      }
      auto computed = EvaluateSchemaExprOnCandidate(table, *col.generated_expression, vals, rowid);
      if (!computed.has_value()) {
        return std::unexpected(std::move(computed.error()));
      }
      SqlValue coerced = ApplyAffinity(std::move(*computed), col.affinity);
      if (col.affinity == TypeAffinity::Real && coerced.type() == SqlValueType::Integer) {
        if (const auto iv = coerced.integer_value(); iv.has_value()) {
          coerced = SqlValue::Real(static_cast<double>(*iv));
        }
      }
      if (g.col_idx < vals.size()) {
        vals[g.col_idx] = std::move(coerced);
      }
      g.done = true;
      available[g.col_idx] = true;
      --remaining;
      progressed = true;
    }
    if (!progressed) {
      for (const GenInfo& g : gens) {
        if (!g.done) {
          return std::unexpected(MakeFailure(
              Error::Create(ErrorCode::Generic,
                            "generated column loop on \"" + table.columns[g.col_idx].name + "\"")));
        }
      }
    }
  }
  return {};
}

// Computes conflicting row keys that ON CONFLICT REPLACE will delete, ONLY after verifying
// NOT NULL, CHECK, and Phase A non-REPLACE uniqueness constraints will pass.
std::expected<std::vector<RowKey>, TriggeredExecutionFailure>
TriggerExecutor::ComputeReplaceConflictKeys(TableId table_id, const CatalogTable& table,
                                            ConflictAction effective_conflict,
                                            std::span<const SqlValue> raw_candidate_values,
                                            std::optional<std::int64_t> candidate_rowid,
                                            const RowKey* excluded_key) {
  std::vector<RowKey> conflict_keys;
  if (table.without_rowid) {
    if (effective_conflict != ConflictAction::Replace &&
        !TableHasReplaceConstraint(*ctx_.catalog, table_id, table)) {
      return conflict_keys;
    }
    BtreeDatabase* const db = DatabaseFor(table.database_index);
    if (db == nullptr) {
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Internal, "WITHOUT ROWID database is unavailable")));
    }
    const auto pk_id = ctx_.catalog->primary_key_index(table_id);
    if (!pk_id.has_value()) {
      return std::unexpected(MakeFailure(
          Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
    }
    const CatalogIndex& pk_idx = ctx_.catalog->index(*pk_id);
    const RecordCodecOptions rec_opts = RecordOptionsFor(table.database_index);

    std::vector<SqlValue> candidate_values = CloneValues(raw_candidate_values);
    // Step 1: Verify NOT NULL on ordinary columns (with ON CONFLICT REPLACE defaults).
    for (std::size_t c = 0U; c < table.columns.size(); ++c) {
      const CatalogColumn& col = table.columns[c];
      if (col.is_generated() || !col.effective_not_null_conflict.has_value() ||
          candidate_values[c].type() != SqlValueType::Null) {
        continue;
      }
      const ConflictAction nn_action = effective_conflict != ConflictAction::Default
                                           ? effective_conflict
                                           : *col.effective_not_null_conflict;
      if (nn_action == ConflictAction::Replace &&
          (col.missing_record_value != nullptr || col.default_expression.has_value())) {
        auto def = EvaluateColumnDefault(col);
        if (!def.has_value()) {
          return std::unexpected(std::move(def.error()));
        }
        candidate_values[c] = ApplyAffinity(std::move(*def), col.affinity);
      }
      if (candidate_values[c].type() == SqlValueType::Null) {
        return conflict_keys;
      }
    }
    if (table.has_generated_columns) {
      if (const auto strict_ord = CheckStrictRowTypes(table, candidate_values, true);
          !strict_ord.has_value()) {
        return conflict_keys;
      }
      if (auto gen = ComputeGeneratedColumnsForRow(table, candidate_values, -1); !gen.has_value()) {
        return std::unexpected(std::move(gen.error()));
      }
      for (std::size_t c = 0U; c < table.columns.size(); ++c) {
        if (table.columns[c].is_generated() &&
            table.columns[c].effective_not_null_conflict.has_value() &&
            candidate_values[c].type() == SqlValueType::Null) {
          return conflict_keys;
        }
      }
    }
    if (const auto strict_ok = CheckStrictRowTypes(table, candidate_values);
        !strict_ok.has_value()) {
      return conflict_keys;
    }
    for (const SchemaExpression& check : table.check_constraints) {
      auto val = EvaluateSchemaExprOnCandidate(table, check, candidate_values, -1);
      if (!val.has_value()) {
        return std::unexpected(std::move(val.error()));
      }
      if (EvaluateSqlTruth(*val) == SqlTruthValue::False) {
        return conflict_keys;
      }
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

    // Phase A: Check all non-REPLACE unique indexes first.
    for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
      const CatalogIndex& idx = ctx_.catalog->index(idx_id);
      if (!idx.unique) {
        continue;
      }
      const ConflictAction idx_action = effective_conflict != ConflictAction::Default
                                            ? effective_conflict
                                            : idx.conflict_action.value_or(ConflictAction::Abort);
      if (idx_action == ConflictAction::Replace) {
        continue;
      }
      auto hit = FindWithoutRowIdSecondaryConflictPk(*db, *ctx_.catalog, table_id, idx_id,
                                                     candidate_values, rec_opts, ctx_.registrations,
                                                     eval_expr);
      if (!hit.has_value()) {
        if (eval_failure.has_value()) {
          return std::unexpected(std::move(*eval_failure));
        }
        return std::unexpected(MakeFailure(std::move(hit.error())));
      }
      if (hit->has_value()) {
        bool same_as_excl = false;
        if (excluded_key != nullptr) {
          auto eq =
              WithoutRowIdPkKeysEqual(pk_idx, **hit, excluded_key->pk_values, ctx_.registrations);
          if (!eq.has_value()) {
            return std::unexpected(MakeFailure(std::move(eq.error())));
          }
          same_as_excl = *eq;
        }
        if (!same_as_excl) {
          return conflict_keys;
        }
      }
    }

    // Phase B: Collect conflicting PKs for REPLACE unique indexes.
    for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
      const CatalogIndex& idx = ctx_.catalog->index(idx_id);
      if (!idx.unique) {
        continue;
      }
      const ConflictAction idx_action = effective_conflict != ConflictAction::Default
                                            ? effective_conflict
                                            : idx.conflict_action.value_or(ConflictAction::Abort);
      if (idx_action != ConflictAction::Replace) {
        continue;
      }
      auto hit = FindWithoutRowIdSecondaryConflictPk(*db, *ctx_.catalog, table_id, idx_id,
                                                     candidate_values, rec_opts, ctx_.registrations,
                                                     eval_expr);
      if (!hit.has_value()) {
        if (eval_failure.has_value()) {
          return std::unexpected(std::move(*eval_failure));
        }
        return std::unexpected(MakeFailure(std::move(hit.error())));
      }
      if (!hit->has_value()) {
        continue;
      }
      auto& hit_pk = **hit;
      if (excluded_key != nullptr) {
        auto eq =
            WithoutRowIdPkKeysEqual(pk_idx, hit_pk, excluded_key->pk_values, ctx_.registrations);
        if (!eq.has_value()) {
          return std::unexpected(MakeFailure(std::move(eq.error())));
        }
        if (*eq) {
          continue;
        }
      }
      bool dup = false;
      for (const RowKey& existing : conflict_keys) {
        auto eq = WithoutRowIdPkKeysEqual(pk_idx, existing.pk_values, hit_pk, ctx_.registrations);
        if (!eq.has_value()) {
          return std::unexpected(MakeFailure(std::move(eq.error())));
        }
        if (*eq) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        conflict_keys.push_back(MakePkRowKey(std::move(hit_pk)));
      }
    }
    return conflict_keys;
  }

  const std::optional<std::int64_t> excluded_rowid =
      excluded_key != nullptr ? std::optional<std::int64_t>{excluded_key->rowid} : std::nullopt;
  const std::optional<SchemaScope> trigger_scope = TableTriggerScope(table);
  const bool need_replace_delete_triggers =
      ctx_.recursive_triggers && trigger_scope.has_value() &&
      TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Delete, false, {},
                            *trigger_scope);
  const bool need_replace_fks =
      ctx_.foreign_keys && TableHasForeignKeyInvolvement(*ctx_.catalog, table);
  const bool need_replace_virtual_index =
      TableHasVirtualColumnIndex(*ctx_.catalog, table_id, table);
  if (!need_replace_delete_triggers && !need_replace_fks && !need_replace_virtual_index) {
    return conflict_keys;
  }

  // Step 0: Pre-allocate candidate rowid if omitted/NULL so generated columns referencing IPK
  // evaluate with the true candidate rowid.
  std::vector<SqlValue> candidate_values = CloneValues(raw_candidate_values);
  std::int64_t effective_rowid = candidate_rowid.value_or(1);
  if (!candidate_rowid.has_value() && table.has_generated_columns) {
    if (BtreeDatabase* const db = DatabaseFor(table.database_index); db != nullptr) {
      auto cursor = TableBtreeCursor::Open(*db, PageNumber{table.root_page.value});
      if (!cursor.has_value()) {
        return std::unexpected(MakeFailure(std::move(cursor.error())));
      }
      auto has_last = cursor->Last();
      if (!has_last.has_value()) {
        return std::unexpected(MakeFailure(std::move(has_last.error())));
      }
      std::int64_t max_rid = 0;
      if (*has_last) {
        auto last_rid = cursor->rowid();
        if (!last_rid.has_value()) {
          return std::unexpected(MakeFailure(std::move(last_rid.error())));
        }
        max_rid = *last_rid;
      }
      if (table.autoincrement && ctx_.catalog->FindTable("sqlite_sequence").has_value()) {
        std::vector<SqlValue> seq_params;
        seq_params.push_back(SqlValue::Text(table.name));
        auto seq_res = ExecuteSubSelect(
            "SELECT COALESCE(MAX(seq), 0) FROM main.sqlite_sequence WHERE name = ?1", seq_params,
            nullptr);
        if (seq_res.has_value() && !seq_res->rows.empty() && !seq_res->rows[0].empty()) {
          const std::int64_t seq_val = seq_res->rows[0][0].integer_value().value_or(0);
          if (seq_val > max_rid) {
            max_rid = seq_val;
          }
        }
      }
      effective_rowid =
          max_rid < std::numeric_limits<std::int64_t>::max() ? (max_rid + 1) : max_rid;
      if (table.rowid_alias.has_value() && table.rowid_alias->value < candidate_values.size()) {
        candidate_values[table.rowid_alias->value] = SqlValue::Integer(effective_rowid);
      }
    }
  }
  // Step 1: Verify NOT NULL on ordinary columns (with ON CONFLICT REPLACE defaults).
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
      continue;
    }
    const CatalogColumn& col = table.columns[c];
    if (col.is_generated() || !col.effective_not_null_conflict.has_value()) {
      continue;
    }
    if (candidate_values[c].type() != SqlValueType::Null) {
      continue;
    }
    const ConflictAction nn_action = effective_conflict != ConflictAction::Default
                                         ? effective_conflict
                                         : *col.effective_not_null_conflict;
    if (nn_action == ConflictAction::Replace &&
        (col.missing_record_value != nullptr || col.default_expression.has_value())) {
      auto def = EvaluateColumnDefault(col);
      if (!def.has_value()) {
        return std::unexpected(std::move(def.error()));
      }
      candidate_values[c] = std::move(*def);
    }
    if (candidate_values[c].type() == SqlValueType::Null) {
      // NOT NULL will fail or IGNORE; do NOT delete any conflicting rows prematurely.
      return conflict_keys;
    }
  }

  // Step 1b: Recompute generated columns and verify generated NOT NULL + STRICT types.
  if (table.has_generated_columns) {
    if (const auto strict_ord = CheckStrictRowTypes(table, candidate_values, true);
        !strict_ord.has_value()) {
      return conflict_keys;
    }
    if (auto gen = ComputeGeneratedColumnsForRow(table, candidate_values, effective_rowid);
        !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (table.columns[c].is_generated() &&
          table.columns[c].effective_not_null_conflict.has_value() &&
          candidate_values[c].type() == SqlValueType::Null) {
        return conflict_keys;
      }
    }
  }
  if (const auto strict_ok = CheckStrictRowTypes(table, candidate_values); !strict_ok.has_value()) {
    return conflict_keys;
  }

  // Step 2: Check CHECK constraints; if any fails, let fast-path handle without premature delete.
  for (const SchemaExpression& check : table.check_constraints) {
    auto val = EvaluateSchemaExprOnCandidate(table, check, candidate_values, effective_rowid);
    if (!val.has_value()) {
      return std::unexpected(std::move(val.error()));
    }
    if (EvaluateSqlTruth(*val) == SqlTruthValue::False) {
      return conflict_keys;
    }
  }

  const auto rowid_ref_opt = RowIdReferenceForTable(table);
  if (!rowid_ref_opt.has_value()) {
    if (effective_conflict == ConflictAction::Replace ||
        TableHasReplaceConstraint(*ctx_.catalog, table_id, table)) {
      return std::unexpected(MakeFailure(
          Error::Create(ErrorCode::Generic,
                        "ON CONFLICT REPLACE on table shadowing rowid, _rowid_, and oid is not "
                        "supported with triggers or foreign keys")));
    }
    return conflict_keys;
  }
  const std::string& rowid_ref = *rowid_ref_opt;

  // Helper to find conflicting rowids for one unique index (handling partial & expression
  // indexes).
  const auto find_index_conflicts = [&](const CatalogIndex& idx)
      -> std::expected<std::vector<std::int64_t>, TriggeredExecutionFailure> {
    std::vector<std::int64_t> hits;
    std::string partial_sql;
    if (idx.partial_predicate.has_value()) {
      auto matches = EvaluateSchemaExprOnCandidate(table, *idx.partial_predicate, candidate_values,
                                                   effective_rowid);
      if (!matches.has_value()) {
        return std::unexpected(std::move(matches.error()));
      }
      if (EvaluateSqlTruth(*matches) != SqlTruthValue::True) {
        return hits;  // Candidate row does not satisfy partial index predicate.
      }
      const SyntaxTree& pred_tree = ctx_.catalog->definition(idx.partial_predicate->definition);
      partial_sql = std::string{
          SliceSpan(pred_tree, pred_tree.expression(idx.partial_predicate->expression).span)};
    }
    std::vector<SqlValue> key_params;
    std::string probe_sql =
        "SELECT " + rowid_ref + " FROM " + QualifiedTableSql(*ctx_.catalog, table) + " WHERE ";
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      SqlValue key_val;
      std::string lhs_sql;
      if (const auto* col_id = std::get_if<ColumnId>(&idx.terms[t].target); col_id != nullptr) {
        if (col_id->value >= candidate_values.size()) {
          return hits;
        }
        key_val = candidate_values[col_id->value].Clone();
        lhs_sql = QuoteSqlIdentifier(table.columns[col_id->value].name);
      } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&idx.terms[t].target);
                 expr_ref != nullptr) {
        auto evaluated =
            EvaluateSchemaExprOnCandidate(table, *expr_ref, candidate_values, effective_rowid);
        if (!evaluated.has_value()) {
          return std::unexpected(std::move(evaluated.error()));
        }
        key_val = std::move(*evaluated);
        const SyntaxTree& expr_tree = ctx_.catalog->definition(expr_ref->definition);
        lhs_sql =
            "(" +
            std::string{SliceSpan(expr_tree, expr_tree.expression(expr_ref->expression).span)} +
            ")";
      } else {
        return hits;
      }
      if (key_val.type() == SqlValueType::Null) {
        return hits;  // NULLs never conflict in SQLite UNIQUE indexes.
      }
      if (t > 0U) {
        probe_sql.append(" AND ");
      }
      key_params.push_back(std::move(key_val));
      probe_sql.append(lhs_sql + " COLLATE " + QuoteSqlIdentifier(idx.terms[t].collation_name) +
                       " = ?" + std::to_string(key_params.size()));
    }
    if (!partial_sql.empty()) {
      probe_sql.append(" AND (" + partial_sql + ")");
    }
    if (excluded_rowid.has_value()) {
      if (key_params.size() < 32'766U) {
        key_params.push_back(SqlValue::Integer(*excluded_rowid));
        probe_sql.append(" AND " + rowid_ref + " != ?" + std::to_string(key_params.size()));
      } else {
        probe_sql.append(" AND " + rowid_ref + " != " + std::to_string(*excluded_rowid));
      }
    }
    auto found = ExecuteSubSelect(probe_sql, key_params, nullptr);
    if (!found.has_value()) {
      return std::unexpected(std::move(found.error()));
    }
    for (const auto& r : found->rows) {
      if (!r.empty()) {
        if (const auto rid = r[0].integer_value(); rid.has_value()) {
          hits.push_back(*rid);
        }
      }
    }
    return hits;
  };

  // Step 3 (Phase A): Check ALL non-REPLACE uniqueness constraints first!
  // If ANY Phase A conflict exists, return empty so fast-path handles ABORT/IGNORE/FAIL/ROLLBACK
  // without prematurely deleting any Phase B row.
  const ConflictAction rowid_action =
      effective_conflict != ConflictAction::Default
          ? effective_conflict
          : (table.rowid_primary_key_conflict != ConflictAction::Default
                 ? table.rowid_primary_key_conflict
                 : ConflictAction::Abort);
  if (rowid_action != ConflictAction::Replace && candidate_rowid.has_value() &&
      (!excluded_rowid.has_value() || *candidate_rowid != *excluded_rowid)) {
    auto exists = ReadTableRowByRowId(table, *candidate_rowid);
    if (!exists.has_value()) {
      return std::unexpected(std::move(exists.error()));
    }
    if (exists->has_value()) {
      return conflict_keys;  // Phase A rowid conflict -> abort/ignore before any REPLACE
                             // delete.
    }
  }
  for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
    const CatalogIndex& idx = ctx_.catalog->index(idx_id);
    if (!idx.unique) {
      continue;
    }
    const ConflictAction idx_action = effective_conflict != ConflictAction::Default
                                          ? effective_conflict
                                          : idx.conflict_action.value_or(ConflictAction::Abort);
    if (idx_action == ConflictAction::Replace) {
      continue;
    }
    auto hits = find_index_conflicts(idx);
    if (!hits.has_value()) {
      return std::unexpected(std::move(hits.error()));
    }
    if (!hits->empty()) {
      return conflict_keys;  // Phase A unique conflict -> abort/ignore before any REPLACE
                             // delete.
    }
  }

  // Step 4 (Phase B): Collect all conflicting rowids for REPLACE constraints.
  const auto add_conflict = [&](std::int64_t rid) {
    if (excluded_rowid.has_value() && rid == *excluded_rowid) {
      return;
    }
    const bool already = std::ranges::any_of(
        conflict_keys, [rid](const RowKey& existing) { return existing.rowid == rid; });
    if (!already) {
      conflict_keys.push_back(MakeRowIdKey(rid));
    }
  };
  if (rowid_action == ConflictAction::Replace && candidate_rowid.has_value()) {
    auto exists = ReadTableRowByRowId(table, *candidate_rowid);
    if (!exists.has_value()) {
      return std::unexpected(std::move(exists.error()));
    }
    if (exists->has_value()) {
      add_conflict(*candidate_rowid);
    }
  }
  for (const IndexId idx_id : ctx_.catalog->table_indexes(table_id)) {
    const CatalogIndex& idx = ctx_.catalog->index(idx_id);
    if (!idx.unique) {
      continue;
    }
    const ConflictAction idx_action = effective_conflict != ConflictAction::Default
                                          ? effective_conflict
                                          : idx.conflict_action.value_or(ConflictAction::Abort);
    if (idx_action != ConflictAction::Replace) {
      continue;
    }
    auto hits = find_index_conflicts(idx);
    if (!hits.has_value()) {
      return std::unexpected(std::move(hits.error()));
    }
    for (const std::int64_t rid : *hits) {
      add_conflict(rid);
    }
  }
  return conflict_keys;
}

std::expected<MaterializedInsertSource, TriggeredExecutionFailure>
TriggerExecutor::MaterializeInsertSourceRows(
    std::string_view full_sql, const SyntaxTree& tree, const InsertStatement& ins,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx) {
  if (std::holds_alternative<InsertDefaultValuesSource>(ins.source)) {
    MaterializedInsertSource out;
    out.rows.emplace_back();
    out.column_count = 0U;
    return out;
  }
  std::string select_sql;
  if (ins.with_clause.has_value()) {
    select_sql.append(
        RewriteSpanWithIndexedParams(full_sql, param_occurrences, ins.with_clause->span));
    select_sql.push_back(' ');
  }
  if (const auto* vals = std::get_if<InsertValuesSource>(&ins.source); vals != nullptr) {
    select_sql.append("SELECT ");
    for (std::size_t i = 0; i < vals->values.size(); ++i) {
      if (i > 0U) {
        select_sql.append(", ");
      }
      const SourceSpan expr_span = tree.expression(vals->values[i]).span;
      select_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, expr_span));
    }
  } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins.source); sel != nullptr) {
    select_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, sel->span));
  }
  const bool emit_select = std::holds_alternative<InsertSelectSource>(ins.source);
  auto res = ExecuteSubSelect(select_sql, bound_parameters, trigger_bind_ctx, true,
                              AuthorizeSelectOptions{.emit_select_action = emit_select});
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return MaterializedInsertSource{
      .rows = std::move(res->rows),
      .column_count = res->column_names.size(),
  };
}

std::expected<std::vector<std::string>, TriggeredExecutionFailure>
TriggerExecutor::ProbeViewColumns(const CatalogView& view) {
  auto res = ExecuteSubSelect("SELECT * FROM " + QualifiedViewSql(*ctx_.catalog, view) + " WHERE 0",
                              {}, nullptr);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return std::move(res->column_names);
}

}  // namespace modern_sqlite::session_detail::trigger_internal
