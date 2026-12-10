#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_vtab.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail::trigger_internal {

std::string FormatIndexHintSql(const SyntaxTree& tree, const IndexHint& hint) {
  if (hint.kind == IndexHintKind::NotIndexed) {
    return " NOT INDEXED";
  }
  if (hint.kind == IndexHintKind::IndexedBy && hint.index_name.has_value()) {
    return " INDEXED BY " + std::string{SliceSpan(tree, *hint.index_name)};
  }
  return {};
}

namespace {

[[nodiscard]] std::optional<SchemaScope> TableTriggerScope(const CatalogTable& table) noexcept {
  if (table.database_index == kMainDatabaseIndex) {
    return SchemaScope::Main;
  }
  if (table.database_index == kTempDatabaseIndex) {
    return SchemaScope::Temp;
  }
  return std::nullopt;
}

}  // namespace

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PushDmlFrame(
    std::string_view sql, SyntaxTree tree,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level, const char* trigger_or_view, bool allow_qualified_target) {
  const bool inside_trigger = trigger_bind_ctx != nullptr && !allow_qualified_target;
  const auto auth_non_fast_path = [&]() -> std::expected<bool, TriggeredExecutionFailure> {
    if (is_top_level || ctx_.authorizer == nullptr || ctx_.authorizer->callback == nullptr ||
        ctx_.catalog == nullptr) {
      return true;
    }
    auto auth =
        AuthorizeSyntaxDmlStatement(*ctx_.authorizer, tree, ctx_.catalog, ctx_.registrations,
                                    ctx_.limits, false, trigger_or_view);
    if (!auth.has_value()) {
      return std::unexpected(MakeFailure(std::move(auth.error())));
    }
    return *auth != AuthorizationOutcome::IgnoreStatement;
  };
  const auto find_target_view = [&](const ResolvedDmlTarget& target) -> std::optional<ViewId> {
    if (target.schema.has_value()) {
      return ctx_.catalog->FindView(target.name, *target.schema);
    }
    return ctx_.catalog->FindView(target.name);
  };
  const auto find_target_table = [&](const ResolvedDmlTarget& target) -> std::optional<TableId> {
    if (target.database_index.has_value()) {
      return ctx_.catalog->FindTable(target.name, *target.database_index);
    }
    return ctx_.catalog->FindTable(target.name);
  };
  const auto try_execute_vtab_dml =
      [&](ConflictAction effective_conflict) -> std::expected<bool, TriggeredExecutionFailure> {
    const VirtualTableMutationContext vtab_ctx{
        .database = ctx_.database,
        .writer = ctx_.writer,
        .schema_format = ctx_.schema_format,
        .catalog = ctx_.catalog,
        .catalog_generation = ctx_.catalog_generation,
        .temporary_storage = ctx_.temporary_storage,
        .interrupted = ctx_.interrupted,
        .registrations = ctx_.registrations,
        .extra_databases = ctx_.extra_databases,
        .tx_state = ctx_.vtab_tx_state,
        .authorizer = ctx_.authorizer,
        .limits = ctx_.limits,
        .vm_limits = ctx_.vm_limits,
        .reverse_unordered_selects = ctx_.reverse_unordered_selects,
        .trigger_bind_context = trigger_bind_ctx,
        .trigger_or_view = trigger_or_view,
        .conflict_override = effective_conflict,
    };
    auto res = TryExecuteTriggeredVirtualTableDml(tree, bound_parameters, vtab_ctx, !is_top_level);
    if (!res.has_value()) {
      return std::unexpected(MakeFailure(std::move(res.error().error), res.error().action));
    }
    if (!res->has_value()) {
      return false;
    }
    if (is_top_level) {
      top_level_changes_ += (*res)->changes;
      if ((*res)->last_insert_rowid.has_value()) {
        top_level_last_insert_rowid_ = (*res)->last_insert_rowid;
      }
    }
    return true;
  };
  const auto prefer_main_vtab_over_table = [&](const ResolvedDmlTarget& target,
                                               std::optional<TableId> table_id) noexcept {
    if (table_id.has_value() &&
        ctx_.catalog->table(*table_id).database_index <= kTempDatabaseIndex) {
      return false;
    }
    if (target.database_index.has_value() && *target.database_index != kMainDatabaseIndex) {
      return false;
    }
    return ctx_.catalog->FindVirtualTable(target.name).has_value();
  };
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    auto target = ResolveTargetName(tree, ins->table, inside_trigger);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    const ConflictAction effective_conflict =
        (ins->conflict == ConflictAction::Default && trigger_bind_ctx != nullptr)
            ? trigger_bind_ctx->conflict_override
            : ins->conflict;
    if (const auto view_id = find_target_view(*target); view_id.has_value()) {
      const CatalogView& view = ctx_.catalog->view(*view_id);
      if (!TableHasAnyTriggerFor(*ctx_.catalog, view.name, TriggerEvent::Insert, true, {},
                                 view.scope)) {
        return std::unexpected(MakeFailure(TriggerError(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewInsertFrame(sql, tree, *ins, *view_id, effective_conflict,
                                    param_occurrences, bound_parameters, trigger_bind_ctx);
    }
    const auto table_id = find_target_table(*target);
    if (prefer_main_vtab_over_table(*target, table_id)) {
      auto vtab_ran = try_execute_vtab_dml(effective_conflict);
      if (!vtab_ran.has_value()) {
        return std::unexpected(std::move(vtab_ran.error()));
      }
      if (*vtab_ran) {
        return {};
      }
    }
    if (table_id.has_value()) {
      const CatalogTable& table = ctx_.catalog->table(*table_id);
      const bool has_upsert_or_ret =
          !ins->upserts.empty() || !ins->returning.empty() || ins->alias.has_value();
      if (table.without_rowid || has_upsert_or_ret || table.database_index == kMainDatabaseIndex) {
        const std::optional<SchemaScope> scope = TableTriggerScope(table);
        const bool has_fk =
            ctx_.foreign_keys && TableHasForeignKeyInvolvement(*ctx_.catalog, table);
        const bool has_ins =
            scope.has_value() && TableHasAnyTriggerFor(*ctx_.catalog, table.name,
                                                       TriggerEvent::Insert, false, {}, *scope);
        const bool has_rep_del =
            (effective_conflict == ConflictAction::Replace ||
             TableHasReplaceConstraint(*ctx_.catalog, *table_id, table)) &&
            ((ctx_.recursive_triggers && scope.has_value() &&
              TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Delete, false, {},
                                    *scope)) ||
             TableHasVirtualColumnIndex(*ctx_.catalog, *table_id, table));
        if (table.without_rowid || has_upsert_or_ret || has_fk || has_ins || has_rep_del) {
          auto allowed = auth_non_fast_path();
          if (!allowed.has_value()) {
            return std::unexpected(std::move(allowed.error()));
          }
          if (!*allowed) {
            return {};
          }
          return PrepareTableInsertFrame(sql, tree, *ins, *table_id, effective_conflict,
                                         param_occurrences, bound_parameters, trigger_bind_ctx,
                                         is_top_level, trigger_or_view);
        }
      }
    }
    auto fast = ExecuteFastPathDml(std::move(tree), bound_parameters, trigger_bind_ctx,
                                   is_top_level, !is_top_level, trigger_or_view);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (is_top_level) {
      top_level_changes_ += fast->changes;
      if (fast->last_insert_rowid.has_value()) {
        top_level_last_insert_rowid_ = fast->last_insert_rowid;
      }
    }
    return {};
  }
  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    auto target = ResolveTargetName(tree, upd->table, inside_trigger);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    const ConflictAction effective_conflict =
        (upd->conflict == ConflictAction::Default && trigger_bind_ctx != nullptr)
            ? trigger_bind_ctx->conflict_override
            : upd->conflict;
    std::vector<std::string> updated_cols;
    updated_cols.reserve(upd->assignments.size());
    for (const UpdateAssignment& a : upd->assignments) {
      for (std::size_t ci = 0U; ci < a.column_count(); ++ci) {
        auto col = DequoteIdent(tree, a.column_span(ci));
        if (!col.has_value()) {
          return std::unexpected(MakeFailure(std::move(col.error())));
        }
        updated_cols.push_back(std::move(*col));
      }
    }
    if (const auto view_id = find_target_view(*target); view_id.has_value()) {
      const CatalogView& view = ctx_.catalog->view(*view_id);
      if (!TableHasAnyTriggerFor(*ctx_.catalog, view.name, TriggerEvent::Update, true, updated_cols,
                                 view.scope)) {
        return std::unexpected(MakeFailure(TriggerError(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewUpdateFrame(sql, tree, *upd, *view_id, effective_conflict, updated_cols,
                                    param_occurrences, bound_parameters, trigger_bind_ctx);
    }
    const auto table_id = find_target_table(*target);
    if (prefer_main_vtab_over_table(*target, table_id)) {
      auto vtab_ran = try_execute_vtab_dml(effective_conflict);
      if (!vtab_ran.has_value()) {
        return std::unexpected(std::move(vtab_ran.error()));
      }
      if (*vtab_ran) {
        return {};
      }
    }
    if (table_id.has_value()) {
      const CatalogTable& table = ctx_.catalog->table(*table_id);
      const bool has_complex_upd = !upd->from.empty() || UpdateHasMultiColumnSubquery(tree, *upd);
      const bool has_ret = !upd->returning.empty();
      if (table.without_rowid || has_complex_upd || has_ret ||
          table.database_index == kMainDatabaseIndex) {
        const std::optional<SchemaScope> scope = TableTriggerScope(table);
        if (table.rowid_alias.has_value()) {
          const std::size_t orig_n = updated_cols.size();
          for (std::size_t i = 0; i < orig_n; ++i) {
            if (!ctx_.catalog->FindColumn(*table_id, updated_cols[i]).has_value() &&
                IsRowIdAliasName(updated_cols[i])) {
              updated_cols.push_back(table.columns[table.rowid_alias->value].name);
              break;
            }
          }
        }
        const bool has_fk =
            ctx_.foreign_keys && TableHasForeignKeyInvolvement(*ctx_.catalog, table);
        const bool has_upd = scope.has_value() &&
                             TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Update,
                                                   false, updated_cols, *scope);
        const bool has_rep_del =
            (effective_conflict == ConflictAction::Replace ||
             TableHasReplaceConstraint(*ctx_.catalog, *table_id, table)) &&
            ((ctx_.recursive_triggers && scope.has_value() &&
              TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Delete, false, {},
                                    *scope)) ||
             TableHasVirtualColumnIndex(*ctx_.catalog, *table_id, table));
        if (table.without_rowid || has_complex_upd || has_ret || has_fk || has_upd || has_rep_del) {
          auto allowed = auth_non_fast_path();
          if (!allowed.has_value()) {
            return std::unexpected(std::move(allowed.error()));
          }
          if (!*allowed) {
            return {};
          }
          return PrepareTableUpdateFrame(sql, tree, *upd, *table_id, effective_conflict,
                                         updated_cols, param_occurrences, bound_parameters,
                                         trigger_bind_ctx, is_top_level, trigger_or_view);
        }
      }
    }
    auto fast = ExecuteFastPathDml(std::move(tree), bound_parameters, trigger_bind_ctx,
                                   is_top_level, !is_top_level, trigger_or_view);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (is_top_level) {
      top_level_changes_ += fast->changes;
    }
    return {};
  }
  if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    auto target = ResolveTargetName(tree, del->table, inside_trigger);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    if (const auto view_id = find_target_view(*target); view_id.has_value()) {
      const CatalogView& view = ctx_.catalog->view(*view_id);
      if (!TableHasAnyTriggerFor(*ctx_.catalog, view.name, TriggerEvent::Delete, true, {},
                                 view.scope)) {
        return std::unexpected(MakeFailure(TriggerError(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewDeleteFrame(sql, tree, *del, *view_id, param_occurrences, bound_parameters,
                                    trigger_bind_ctx);
    }
    const auto table_id = find_target_table(*target);
    if (prefer_main_vtab_over_table(*target, table_id)) {
      const ConflictAction effective_conflict = trigger_bind_ctx != nullptr
                                                    ? trigger_bind_ctx->conflict_override
                                                    : ConflictAction::Default;
      auto vtab_ran = try_execute_vtab_dml(effective_conflict);
      if (!vtab_ran.has_value()) {
        return std::unexpected(std::move(vtab_ran.error()));
      }
      if (*vtab_ran) {
        return {};
      }
    }
    if (table_id.has_value()) {
      const CatalogTable& table = ctx_.catalog->table(*table_id);
      const bool has_ret = !del->returning.empty();
      if (table.without_rowid || has_ret || table.database_index == kMainDatabaseIndex) {
        const std::optional<SchemaScope> scope = TableTriggerScope(table);
        const bool has_fk =
            ctx_.foreign_keys && TableHasForeignKeyInvolvement(*ctx_.catalog, table);
        if (table.without_rowid || has_ret || has_fk ||
            (scope.has_value() && TableHasAnyTriggerFor(*ctx_.catalog, table.name,
                                                        TriggerEvent::Delete, false, {}, *scope))) {
          auto allowed = auth_non_fast_path();
          if (!allowed.has_value()) {
            return std::unexpected(std::move(allowed.error()));
          }
          if (!*allowed) {
            return {};
          }
          return PrepareTableDeleteFrame(sql, tree, *del, *table_id, param_occurrences,
                                         bound_parameters, trigger_bind_ctx, is_top_level);
        }
      }
    }
    auto fast = ExecuteFastPathDml(std::move(tree), bound_parameters, trigger_bind_ctx,
                                   is_top_level, !is_top_level, trigger_or_view);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (is_top_level) {
      top_level_changes_ += fast->changes;
    }
    return {};
  }
  return std::unexpected(
      MakeFailure(TriggerError(ErrorCode::Internal, "unsupported statement in trigger engine")));
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareTableInsertFrame(
    std::string_view full_sql, const SyntaxTree& tree, const InsertStatement& ins, TableId table_id,
    ConflictAction effective_conflict,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level, const char* trigger_or_view) {
  const CatalogTable& table = ctx_.catalog->table(table_id);
  const bool is_default_values = std::holds_alternative<InsertDefaultValuesSource>(ins.source);
  if (is_default_values && !ins.columns.empty()) {
    return std::unexpected(MakeFailure(TriggerError(
        ErrorCode::Generic, "0 values for " + std::to_string(ins.columns.size()) + " columns")));
  }
  std::vector<TableInsertTargetSlot> slots;
  if (!is_default_values) {
    if (ins.columns.empty()) {
      slots.reserve(table.columns.size());
      for (std::size_t i = 0; i < table.columns.size(); ++i) {
        if (table.columns[i].is_generated()) {
          continue;
        }
        slots.push_back(TableInsertTargetSlot{
            .column = i,
            .is_rowid = table.rowid_alias.has_value() && table.rowid_alias->value == i,
        });
      }
    } else {
      slots.reserve(ins.columns.size());
      for (const SourceSpan col_span : ins.columns) {
        auto col_name = DequoteIdent(tree, col_span);
        if (!col_name.has_value()) {
          return std::unexpected(MakeFailure(std::move(col_name.error())));
        }
        if (const auto found = ctx_.catalog->FindColumn(table_id, *col_name); found.has_value()) {
          if (table.columns[found->value].is_generated()) {
            return std::unexpected(MakeFailure(
                TriggerError(ErrorCode::Generic, "cannot INSERT into generated column \"" +
                                                     table.columns[found->value].name + "\"")));
          }
          slots.push_back(TableInsertTargetSlot{
              .column = found->value,
              .is_rowid = table.rowid_alias.has_value() && *table.rowid_alias == *found,
          });
        } else if (!table.without_rowid && IsRowIdAliasName(*col_name)) {
          slots.push_back(TableInsertTargetSlot{
              .column = table.rowid_alias.has_value()
                            ? std::optional<std::size_t>{table.rowid_alias->value}
                            : std::nullopt,
              .is_rowid = true,
          });
        } else {
          return std::unexpected(
              MakeFailure(TriggerError(ErrorCode::Generic, "no such column: " + *col_name)));
        }
      }
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
      if (slots[i].is_rowid) {
        for (std::size_t p = 0; p < i; ++p) {
          if (slots[p].is_rowid) {
            slots[p].effective = false;
          }
        }
      } else {
        for (std::size_t p = 0; p < i; ++p) {
          if (!slots[p].is_rowid && slots[p].column == slots[i].column) {
            slots[i].effective = false;
            break;
          }
        }
      }
    }
  }
  const bool single_row_top_level =
      is_top_level &&
      (std::holds_alternative<InsertValuesSource>(ins.source) ||
       std::holds_alternative<InsertDefaultValuesSource>(ins.source)) &&
      ins.upserts.empty() && effective_conflict != ConflictAction::Replace &&
      !TableHasReplaceConstraint(*ctx_.catalog, table_id, table) &&
      !TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Insert, false);
  if (ctx_.foreign_keys) {
    auto fk_valid =
        ValidateForeignKeysForDml(table_id, TriggerEvent::Insert, {}, single_row_top_level);
    if (!fk_valid.has_value()) {
      return std::unexpected(std::move(fk_valid.error()));
    }
  }
  auto prepared_upserts = BuildPreparedUpsertClauses(full_sql, tree, ctx_.catalog, table_id, ins,
                                                     param_occurrences, trigger_bind_ctx);
  if (!prepared_upserts.has_value()) {
    return std::unexpected(MakeFailure(std::move(prepared_upserts.error())));
  }
  std::optional<PreparedReturning> prepared_ret;
  if (is_top_level && !ins.returning.empty()) {
    std::vector<std::string> col_names;
    col_names.reserve(table.columns.size());
    for (const CatalogColumn& c : table.columns) {
      col_names.push_back(c.name);
    }
    auto ret = BuildPreparedReturning(full_sql, tree, ins.with_clause, ins.returning, col_names,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    prepared_ret = std::move(*ret);
  }
  std::optional<std::string> table_alias;
  if (ins.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *ins.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    table_alias = std::move(*decoded);
  }
  std::string with_sql;
  if (ins.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, ins.with_clause->span);
    with_sql.push_back(' ');
  }
  auto source = MaterializeInsertSourceRows(full_sql, tree, ins, param_occurrences,
                                            bound_parameters, trigger_bind_ctx);
  if (!source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }
  if (!is_default_values && source->column_count != slots.size()) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Generic, std::to_string(source->column_count) + " values for " +
                                             std::to_string(slots.size()) + " columns")));
  }
  TableInsertFrame frame{
      .table_id = table_id,
      .effective_conflict = effective_conflict,
      .is_top_level = is_top_level,
      .single_row_top_level = single_row_top_level,
      .table_alias = std::move(table_alias),
      .with_sql = std::move(with_sql),
      .upserts = std::move(*prepared_upserts),
      .returning = std::move(prepared_ret),
      .bound_parameters = CloneValues(bound_parameters),
      .slots = std::move(slots),
      .source_rows = std::move(source->rows),
  };
  if (trigger_or_view != nullptr) {
    frame.trigger_or_view = std::string{trigger_or_view};
  }
  if (trigger_bind_ctx != nullptr) {
    frame.has_outer_trigger_ctx = true;
    frame.outer_conflict_override = trigger_bind_ctx->conflict_override;
    if (trigger_bind_ctx->old_row != nullptr) {
      frame.outer_old_row = CloneTriggerRow(*trigger_bind_ctx->old_row);
    }
    if (trigger_bind_ctx->new_row != nullptr) {
      frame.outer_new_row = CloneTriggerRow(*trigger_bind_ctx->new_row);
    }
  }
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareTableUpdateFrame(
    std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd, TableId table_id,
    ConflictAction effective_conflict, std::span<const std::string> updated_cols,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level, const char* trigger_or_view) {
  const CatalogTable& table = ctx_.catalog->table(table_id);
  std::optional<std::string> rowid_ref_opt;
  if (!table.without_rowid) {
    rowid_ref_opt = RowIdReferenceForTable(table);
    if (!rowid_ref_opt.has_value()) {
      return std::unexpected(MakeFailure(TriggerError(
          ErrorCode::Generic,
          "UPDATE on table shadowing rowid, _rowid_, and oid is not supported in triggers")));
    }
  }

  std::string with_sql;
  if (upd.with_clause.has_value()) {
    with_sql = RewriteSpanWithIndexedParams(full_sql, param_occurrences, upd.with_clause->span);
    with_sql.push_back(' ');
  }
  auto expanded = ExpandTableUpdateAssignments(full_sql, tree, *ctx_.catalog, table_id,
                                               upd.assignments, with_sql, param_occurrences);
  if (!expanded.has_value()) {
    return std::unexpected(MakeFailure(std::move(expanded.error())));
  }
  std::vector<TableUpdateTarget> targets = std::move(expanded->targets);
  std::vector<SubqueryTupleGroup> subquery_tuples = std::move(expanded->subquery_tuples);
  const std::size_t scalar_count = expanded->scalar_eval_count;

  std::string alias_name;
  std::string alias_sql;
  if (upd.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *upd.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    alias_name = std::move(*decoded);
    alias_sql = " AS " + QuoteIdent(alias_name);
  }
  const auto db_sname = ctx_.catalog->SchemaNameForDatabase(table.database_index);
  const std::string_view target_schema =
      db_sname.has_value() ? *db_sname : std::string_view{"main"};
  const std::string target_qual = alias_name.empty() ? table.name : alias_name;
  const std::string qual_dot = QuoteIdent(target_schema) + "." + QuoteIdent(target_qual) + ".";
  const std::string qualified_target = QualifiedTableSql(*ctx_.catalog, table);
  const std::string target_from =
      qualified_target + alias_sql + FormatIndexHintSql(tree, upd.index_hint);
  const FormattedUpdateFrom join_from =
      FormatUpdateJoinFromClause(full_sql, tree, upd, target_from, param_occurrences);
  const bool has_from = !upd.from.empty();

  std::size_t pk_col_count = 1U;
  const CatalogIndex* wr_pk_idx = nullptr;
  std::string pk_select_sql;
  if (table.without_rowid) {
    const auto pk_id = ctx_.catalog->primary_key_index(table_id);
    if (!pk_id.has_value()) {
      return std::unexpected(MakeFailure(
          TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
    }
    wr_pk_idx = &ctx_.catalog->index(*pk_id);
    pk_col_count = wr_pk_idx->key_term_count;
    for (std::size_t t = 0U; t < wr_pk_idx->key_term_count; ++t) {
      if (t > 0U) {
        pk_select_sql.append(", ");
      }
      const auto* col_id = std::get_if<ColumnId>(&wr_pk_idx->terms[t].target);
      if (col_id == nullptr || col_id->value >= table.columns.size()) {
        return std::unexpected(MakeFailure(
            TriggerError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range")));
      }
      pk_select_sql.append(qual_dot + QuoteIdent(table.columns[col_id->value].name));
    }
  } else {
    pk_select_sql = qual_dot + *rowid_ref_opt;
  }

  std::string scalar_select_sql;
  if (scalar_count > 0U) {
    bool first = true;
    for (const TableUpdateTarget& t : targets) {
      if (t.from_subquery_tuple) {
        continue;
      }
      if (!first) {
        scalar_select_sql.append(", ");
      }
      first = false;
      scalar_select_sql.append(
          RewriteSpanWithIndexedParams(full_sql, param_occurrences, t.expr_span));
    }
  }

  std::vector<RowKey> matched_keys;
  std::vector<std::vector<SqlValue>> precomputed_rhs_rows;
  std::vector<IgnoredOuterColumn> non_from_ignored_cols;
  std::string eval_prefix;

  if (has_from) {
    const bool need_from_rows = !subquery_tuples.empty();
    ProbedUpdateFromCapture probed_from;
    if (need_from_rows) {
      const std::string schema_probe = with_sql + "SELECT 1 FROM " + join_from.from_sql;
      auto probed = ProbeUpdateFromColumnSchema(schema_probe, join_from.target_is_last,
                                                ctx_.catalog, pk_col_count + scalar_count,
                                                ctx_.registrations, trigger_bind_ctx);
      if (!probed.has_value()) {
        return std::unexpected(MakeFailure(std::move(probed.error())));
      }
      probed_from = std::move(*probed);
      if (auto ok = ValidateSubqueryTupleGroups(ctx_.catalog, table, target_qual, subquery_tuples,
                                                probed_from.schemas, nullptr, ctx_.registrations,
                                                trigger_bind_ctx);
          !ok.has_value()) {
        return std::unexpected(MakeFailure(std::move(ok.error())));
      }
    }
    std::string find_sql = with_sql + "SELECT " + pk_select_sql;
    if (scalar_count > 0U) {
      find_sql.append(", " + scalar_select_sql);
    }
    if (need_from_rows) {
      if (probed_from.use_wildcard) {
        find_sql.append(", *");
      }
      find_sql.append(probed_from.extra_capture_sql);
    }
    find_sql.append(" FROM " + join_from.from_sql);
    if (upd.where.has_value()) {
      find_sql.append(" WHERE ");
      find_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                   tree.expression(*upd.where).span));
    }
    auto matched_rows = ExecuteSubSelect(
        find_sql, bound_parameters, trigger_bind_ctx, true,
        AuthorizeSelectOptions{
            .emit_select_action = false,
            .skip_leading_projection_exprs = pk_col_count,
            .skip_projection_exprs_from = need_from_rows ? (pk_col_count + scalar_count)
                                                         : std::numeric_limits<std::size_t>::max(),
            .skip_table_only_read_check = true,
            .skip_last_root_source_table_only_read = join_from.target_is_last,
            .trigger_or_view = trigger_or_view,
        },
        /*allow_reverse=*/false);
    if (!matched_rows.has_value()) {
      return std::unexpected(std::move(matched_rows.error()));
    }
    std::vector<std::vector<SqlValue>> scalar_rhs_rows;
    std::vector<std::vector<CapturedFromRow>> from_rows_per_slot;
    std::unordered_map<std::int64_t, std::size_t> rowid_slots;
    for (auto& r : matched_rows->rows) {
      if (r.size() < pk_col_count + scalar_count) {
        continue;
      }
      RowKey key;
      std::optional<std::size_t> existing_slot;
      if (table.without_rowid) {
        std::vector<SqlValue> pk_vals;
        pk_vals.reserve(pk_col_count);
        for (std::size_t p = 0U; p < pk_col_count; ++p) {
          pk_vals.push_back(r[p].Clone());
        }
        key = MakePkRowKey(std::move(pk_vals));
        for (std::size_t slot = 0U; slot < matched_keys.size(); ++slot) {
          auto eq = WithoutRowIdPkKeysEqual(*wr_pk_idx, matched_keys[slot].pk_values, key.pk_values,
                                            ctx_.registrations);
          if (!eq.has_value()) {
            return std::unexpected(MakeFailure(std::move(eq.error())));
          }
          if (*eq) {
            existing_slot = slot;
            break;
          }
        }
      } else {
        const auto rid = r[0].integer_value();
        if (!rid.has_value()) {
          continue;
        }
        key = MakeRowIdKey(*rid);
        if (const auto it = rowid_slots.find(*rid); it != rowid_slots.end()) {
          existing_slot = it->second;
        }
      }
      std::vector<SqlValue> rhs_row;
      rhs_row.reserve(scalar_count);
      for (std::size_t s = 0U; s < scalar_count; ++s) {
        rhs_row.push_back(r[pk_col_count + s].Clone());
      }
      std::vector<CapturedFromRow> from_entry;
      if (need_from_rows) {
        from_entry = BuildFromTriggerRows(probed_from.schemas, r);
      }
      if (existing_slot.has_value()) {
        scalar_rhs_rows[*existing_slot] = std::move(rhs_row);
        if (need_from_rows) {
          from_rows_per_slot[*existing_slot] = std::move(from_entry);
        }
      } else {
        const std::size_t new_slot = matched_keys.size();
        if (!table.without_rowid) {
          rowid_slots.emplace(key.rowid, new_slot);
        }
        matched_keys.push_back(std::move(key));
        scalar_rhs_rows.push_back(std::move(rhs_row));
        if (need_from_rows) {
          from_rows_per_slot.push_back(std::move(from_entry));
        }
      }
    }
    std::vector<IgnoredOuterColumn> ignored_subq_cols;
    if (need_from_rows && !matched_keys.empty()) {
      auto ignored = CollectIgnoredOuterSubqueryColumns(ctx_.authorizer, ctx_.catalog, with_sql,
                                                        join_from, subquery_tuples, trigger_or_view,
                                                        ctx_.registrations, trigger_bind_ctx);
      if (!ignored.has_value()) {
        return std::unexpected(MakeFailure(std::move(ignored.error())));
      }
      ignored_subq_cols = std::move(*ignored);
    }
    precomputed_rhs_rows.reserve(matched_keys.size());
    for (std::size_t slot = 0U; slot < matched_keys.size(); ++slot) {
      std::vector<SqlValue> rhs_all(targets.size());
      for (std::size_t i = 0U; i < targets.size(); ++i) {
        if (!targets[i].from_subquery_tuple &&
            targets[i].eval_slot < scalar_rhs_rows[slot].size()) {
          rhs_all[i] = scalar_rhs_rows[slot][targets[i].eval_slot].Clone();
        }
      }
      if (need_from_rows) {
        auto pre_row = ReadTableRowByKey(table_id, table, matched_keys[slot]);
        if (!pre_row.has_value()) {
          return std::unexpected(std::move(pre_row.error()));
        }
        std::vector<SqlValue> target_vals = pre_row->has_value()
                                                ? std::move(**pre_row)
                                                : std::vector<SqlValue>(table.columns.size());
        TriggerRowValues target_row =
            MakeTableTriggerRow(table, std::move(target_vals), matched_keys[slot].rowid);
        ApplyIgnoredColumnsMask(target_row, target_schema, table.name, ignored_subq_cols);
        auto& from_entries = from_rows_per_slot[slot];
        std::vector<TriggerNamedRow> extra_outer;
        extra_outer.reserve(from_entries.size());
        for (CapturedFromRow& fr : from_entries) {
          ApplyIgnoredColumnsMask(fr.row, fr.schema_name, fr.base_table_name, ignored_subq_cols);
          extra_outer.push_back(TriggerNamedRow{
              .schema_name = fr.schema_name,
              .qualifier = fr.qualifier,
              .row = &fr.row,
          });
        }
        const TriggerBindContext sub_ctx{
            .old_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->old_row : nullptr,
            .new_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->new_row : nullptr,
            .excluded_row = trigger_bind_ctx != nullptr ? trigger_bind_ctx->excluded_row : nullptr,
            .returning_row = &target_row,
            .returning_schema_name = target_schema,
            .returning_table_name = target_qual,
            .extra_outer_rows = extra_outer,
            .conflict_override = trigger_bind_ctx != nullptr ? trigger_bind_ctx->conflict_override
                                                             : ConflictAction::Abort,
        };
        for (const SubqueryTupleGroup& grp : subquery_tuples) {
          auto sub = ExecuteSubSelect(grp.subquery_sql, bound_parameters, &sub_ctx, true,
                                      AuthorizeSelectOptions{
                                          .emit_select_action = false,
                                          .trigger_or_view = trigger_or_view,
                                      });
          if (!sub.has_value()) {
            return std::unexpected(std::move(sub.error()));
          }
          if (sub->column_names.size() != grp.target_count) {
            return std::unexpected(MakeFailure(TriggerError(
                ErrorCode::Generic, std::to_string(grp.target_count) + " columns assigned " +
                                        std::to_string(sub->column_names.size()) + " values")));
          }
          for (std::size_t k = 0U; k < grp.target_count; ++k) {
            if (!sub->rows.empty() && k < sub->rows[0].size()) {
              rhs_all[grp.target_begin + k] = sub->rows[0][k].Clone();
            } else {
              rhs_all[grp.target_begin + k] = SqlValue{};
            }
          }
        }
      }
      precomputed_rhs_rows.push_back(std::move(rhs_all));
    }
    subquery_tuples.clear();
  } else {
    if (!subquery_tuples.empty()) {
      if (auto ok = ValidateSubqueryTupleGroups(ctx_.catalog, table, target_qual, subquery_tuples,
                                                {}, nullptr, ctx_.registrations, trigger_bind_ctx);
          !ok.has_value()) {
        return std::unexpected(MakeFailure(std::move(ok.error())));
      }
    }
    std::string find_sql = with_sql + "SELECT " + pk_select_sql + " FROM " + qualified_target +
                           alias_sql + FormatIndexHintSql(tree, upd.index_hint);
    if (upd.where.has_value()) {
      find_sql.append(" WHERE ");
      find_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                   tree.expression(*upd.where).span));
    }
    auto matched_rows = ExecuteSubSelect(find_sql, bound_parameters, trigger_bind_ctx,
                                         upd.where.has_value() || upd.with_clause.has_value(),
                                         AuthorizeSelectOptions{
                                             .emit_select_action = false,
                                             .skip_leading_projection_exprs = pk_col_count,
                                             .skip_table_only_read_check = true,
                                         },
                                         /*allow_reverse=*/false);
    if (!matched_rows.has_value()) {
      return std::unexpected(std::move(matched_rows.error()));
    }
    matched_keys.reserve(matched_rows->rows.size());
    if (table.without_rowid) {
      for (auto& r : matched_rows->rows) {
        if (r.size() == pk_col_count) {
          matched_keys.push_back(MakePkRowKey(std::move(r)));
        }
      }
    } else {
      for (const auto& r : matched_rows->rows) {
        if (!r.empty()) {
          if (const auto rid = r[0].integer_value(); rid.has_value()) {
            matched_keys.push_back(MakeRowIdKey(*rid));
          }
        }
      }
    }
    if (!matched_keys.empty() && !subquery_tuples.empty()) {
      auto ignored = CollectIgnoredOuterSubqueryColumns(ctx_.authorizer, ctx_.catalog, with_sql,
                                                        join_from, subquery_tuples, trigger_or_view,
                                                        ctx_.registrations, trigger_bind_ctx);
      if (!ignored.has_value()) {
        return std::unexpected(MakeFailure(std::move(ignored.error())));
      }
      non_from_ignored_cols = std::move(*ignored);
    }
    if (!matched_keys.empty()) {
      for (SubqueryTupleGroup& grp : subquery_tuples) {
        if (!grp.is_uncorrelated) {
          continue;
        }
        auto sub = ExecuteSubSelect(grp.subquery_sql, bound_parameters, trigger_bind_ctx, true,
                                    AuthorizeSelectOptions{
                                        .emit_select_action = false,
                                        .trigger_or_view = trigger_or_view,
                                    });
        if (!sub.has_value()) {
          return std::unexpected(std::move(sub.error()));
        }
        if (sub->column_names.size() != grp.target_count) {
          return std::unexpected(MakeFailure(TriggerError(
              ErrorCode::Generic, std::to_string(grp.target_count) + " columns assigned " +
                                      std::to_string(sub->column_names.size()) + " values")));
        }
        std::vector<SqlValue> vals;
        vals.reserve(grp.target_count);
        for (std::size_t k = 0U; k < grp.target_count; ++k) {
          if (!sub->rows.empty() && k < sub->rows[0].size()) {
            vals.push_back(sub->rows[0][k].Clone());
          } else {
            vals.emplace_back();
          }
        }
        grp.cached_values = std::move(vals);
      }
    }
    if (scalar_count > 0U) {
      eval_prefix = with_sql + "SELECT " + scalar_select_sql + " FROM " + qualified_target +
                    alias_sql + " WHERE ";
      if (!table.without_rowid) {
        eval_prefix.append(qual_dot + *rowid_ref_opt + " = ");
      }
    }
  }

  TableUpdateFrame frame{
      .table_id = table_id,
      .effective_conflict = effective_conflict,
      .is_top_level = is_top_level,
      .updated_cols = std::vector<std::string>{updated_cols.begin(), updated_cols.end()},
      .targets = std::move(targets),
      .subquery_tuples = std::move(subquery_tuples),
      .matched_keys = std::move(matched_keys),
      .has_precomputed_rhs = has_from,
      .precomputed_rhs_rows = std::move(precomputed_rhs_rows),
      .eval_prefix = std::move(eval_prefix),
      .alias_name = std::move(alias_name),
      .ignored_outer_cols = std::move(non_from_ignored_cols),
      .bound_parameters = CloneValues(bound_parameters),
      .trigger_or_view =
          trigger_or_view != nullptr ? std::optional<std::string>{trigger_or_view} : std::nullopt,
  };
  if (trigger_bind_ctx != nullptr) {
    frame.has_outer_trigger_ctx = true;
    frame.outer_conflict_override = trigger_bind_ctx->conflict_override;
    if (trigger_bind_ctx->old_row != nullptr) {
      frame.outer_old_row = CloneTriggerRow(*trigger_bind_ctx->old_row);
    }
    if (trigger_bind_ctx->new_row != nullptr) {
      frame.outer_new_row = CloneTriggerRow(*trigger_bind_ctx->new_row);
    }
  }
  if (ctx_.foreign_keys) {
    std::vector<std::string> fk_cols(updated_cols.begin(), updated_cols.end());
    AppendDirtyGeneratedColumns(*ctx_.catalog, table, fk_cols);
    auto fk_valid = ValidateForeignKeysForDml(table_id, TriggerEvent::Update, fk_cols, false);
    if (!fk_valid.has_value()) {
      return std::unexpected(std::move(fk_valid.error()));
    }
  }
  if (is_top_level && !upd.returning.empty()) {
    std::vector<std::string> col_names;
    col_names.reserve(table.columns.size());
    for (const CatalogColumn& c : table.columns) {
      col_names.push_back(c.name);
    }
    auto ret = BuildPreparedReturning(full_sql, tree, upd.with_clause, upd.returning, col_names,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    frame.returning = std::move(*ret);
  }
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareTableDeleteFrame(
    std::string_view full_sql, const SyntaxTree& tree, const DeleteStatement& del, TableId table_id,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level) {
  const CatalogTable& table = ctx_.catalog->table(table_id);
  if (ctx_.foreign_keys) {
    auto fk_valid = ValidateForeignKeysForDml(table_id, TriggerEvent::Delete, {}, false);
    if (!fk_valid.has_value()) {
      return std::unexpected(std::move(fk_valid.error()));
    }
  }
  std::string alias_sql;
  std::string qual_dot = QuoteIdent(table.name) + ".";
  if (del.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *del.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    qual_dot = QuoteIdent(*decoded) + ".";
    alias_sql = " AS " + QuoteIdent(*decoded);
  }
  std::vector<RowKey> matched_keys;
  if (table.without_rowid) {
    const auto pk_id = ctx_.catalog->primary_key_index(table_id);
    if (!pk_id.has_value()) {
      return std::unexpected(MakeFailure(
          TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
    }
    const CatalogIndex& pk_idx = ctx_.catalog->index(*pk_id);
    std::string find_sql;
    if (del.with_clause.has_value()) {
      find_sql.append(
          RewriteSpanWithIndexedParams(full_sql, param_occurrences, del.with_clause->span));
      find_sql.push_back(' ');
    }
    find_sql.append("SELECT ");
    for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
      if (t > 0U) {
        find_sql.append(", ");
      }
      const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
      if (col_id == nullptr || col_id->value >= table.columns.size()) {
        return std::unexpected(MakeFailure(
            TriggerError(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range")));
      }
      find_sql.append(qual_dot + QuoteIdent(table.columns[col_id->value].name));
    }
    find_sql.append(" FROM " + QualifiedTableSql(*ctx_.catalog, table) + alias_sql +
                    FormatIndexHintSql(tree, del.index_hint));
    if (del.where.has_value()) {
      find_sql.append(" WHERE ");
      find_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                   tree.expression(*del.where).span));
    }
    auto matched_rows = ExecuteSubSelect(find_sql, bound_parameters, trigger_bind_ctx,
                                         del.where.has_value() || del.with_clause.has_value(),
                                         AuthorizeSelectOptions{
                                             .emit_select_action = false,
                                             .skip_leading_projection_exprs = pk_idx.key_term_count,
                                             .skip_table_only_read_check = true,
                                         },
                                         /*allow_reverse=*/false);
    if (!matched_rows.has_value()) {
      return std::unexpected(std::move(matched_rows.error()));
    }
    matched_keys.reserve(matched_rows->rows.size());
    for (auto& r : matched_rows->rows) {
      if (r.size() == pk_idx.key_term_count) {
        matched_keys.push_back(MakePkRowKey(std::move(r)));
      }
    }
  } else if (const auto rowid_ref = RowIdReferenceForTable(table); rowid_ref.has_value()) {
    std::string find_sql;
    if (del.with_clause.has_value()) {
      find_sql.append(
          RewriteSpanWithIndexedParams(full_sql, param_occurrences, del.with_clause->span));
      find_sql.push_back(' ');
    }
    find_sql.append("SELECT " + qual_dot + *rowid_ref + " FROM " +
                    QualifiedTableSql(*ctx_.catalog, table) + alias_sql +
                    FormatIndexHintSql(tree, del.index_hint));
    if (del.where.has_value()) {
      find_sql.append(" WHERE ");
      find_sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                   tree.expression(*del.where).span));
    }
    auto matched_rows = ExecuteSubSelect(find_sql, bound_parameters, trigger_bind_ctx,
                                         del.where.has_value() || del.with_clause.has_value(),
                                         AuthorizeSelectOptions{
                                             .emit_select_action = false,
                                             .skip_leading_projection_exprs = 1U,
                                             .skip_table_only_read_check = true,
                                         },
                                         /*allow_reverse=*/false);
    if (!matched_rows.has_value()) {
      return std::unexpected(std::move(matched_rows.error()));
    }
    matched_keys.reserve(matched_rows->rows.size());
    for (const auto& r : matched_rows->rows) {
      if (!r.empty()) {
        if (const auto rid = r[0].integer_value(); rid.has_value()) {
          matched_keys.push_back(MakeRowIdKey(*rid));
        }
      }
    }
  } else {
    // Fallback when rowid, _rowid_, and oid are all user columns.
    auto cursor = TableBtreeCursor::Open(*ctx_.database, PageNumber{table.root_page.value});
    if (!cursor.has_value()) {
      return std::unexpected(MakeFailure(std::move(cursor.error())));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      return std::unexpected(MakeFailure(std::move(positioned.error())));
    }
    while (*positioned) {
      auto rid = cursor->rowid();
      if (!rid.has_value()) {
        return std::unexpected(MakeFailure(std::move(rid.error())));
      }
      bool include = true;
      if (del.where.has_value()) {
        auto payload = cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(MakeFailure(std::move(payload.error())));
        }
        auto vals = DecodeTablePayload(table, *rid, payload->view());
        if (!vals.has_value()) {
          return std::unexpected(std::move(vals.error()));
        }
        std::string wsql;
        if (del.with_clause.has_value()) {
          wsql.append(
              RewriteSpanWithIndexedParams(full_sql, param_occurrences, del.with_clause->span));
          wsql.push_back(' ');
        }
        wsql.append("SELECT CASE WHEN (");
        wsql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                                 tree.expression(*del.where).span));
        wsql.append(") THEN 1 ELSE 0 END FROM (SELECT ");
        std::vector<SqlValue> wparams = CloneValues(bound_parameters);
        for (std::size_t c = 0; c < table.columns.size(); ++c) {
          if (c > 0U) {
            wsql.append(", ");
          }
          wparams.push_back((*vals)[c].Clone());
          wsql.append("?" + std::to_string(wparams.size()) + " AS " +
                      QuoteIdent(table.columns[c].name));
        }
        wsql.push_back(')');
        auto wres = ExecuteSubSelect(wsql, wparams, trigger_bind_ctx, true,
                                     AuthorizeSelectOptions{.emit_select_action = false,
                                                            .skip_table_only_read_check = true});
        if (!wres.has_value()) {
          return std::unexpected(std::move(wres.error()));
        }
        include = !wres->rows.empty() && !wres->rows[0].empty() &&
                  wres->rows[0][0].integer_value().value_or(0) != 0;
      }
      if (include) {
        matched_keys.push_back(MakeRowIdKey(*rid));
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        return std::unexpected(MakeFailure(std::move(positioned.error())));
      }
    }
  }
  std::optional<PreparedReturning> prepared_ret;
  if (is_top_level && !del.returning.empty()) {
    std::vector<std::string> col_names;
    col_names.reserve(table.columns.size());
    for (const CatalogColumn& c : table.columns) {
      col_names.push_back(c.name);
    }
    auto ret = BuildPreparedReturning(full_sql, tree, del.with_clause, del.returning, col_names,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    prepared_ret = std::move(*ret);
  }
  frames_.push_back(std::make_unique<ExecFrame>(TableDeleteFrame{
      .table_id = table_id,
      .is_top_level = is_top_level,
      .returning = std::move(prepared_ret),
      .matched_keys = std::move(matched_keys),
  }));
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareViewInsertFrame(
    std::string_view full_sql, const SyntaxTree& tree, const InsertStatement& ins, ViewId view_id,
    ConflictAction effective_conflict,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx) {
  if (!ins.upserts.empty()) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Generic, "ON CONFLICT clause is not allowed on views")));
  }
  const CatalogView& view = ctx_.catalog->view(view_id);
  auto view_cols = ProbeViewColumns(view);
  if (!view_cols.has_value()) {
    return std::unexpected(std::move(view_cols.error()));
  }
  const bool is_default_values = std::holds_alternative<InsertDefaultValuesSource>(ins.source);
  if (is_default_values && !ins.columns.empty()) {
    return std::unexpected(MakeFailure(TriggerError(
        ErrorCode::Generic, "0 values for " + std::to_string(ins.columns.size()) + " columns")));
  }
  std::vector<std::size_t> slot_indices;
  if (!is_default_values) {
    if (ins.columns.empty()) {
      for (std::size_t i = 0; i < view_cols->size(); ++i) {
        slot_indices.push_back(i);
      }
    } else {
      for (const SourceSpan col_span : ins.columns) {
        auto name = DequoteIdent(tree, col_span);
        if (!name.has_value()) {
          return std::unexpected(MakeFailure(std::move(name.error())));
        }
        std::optional<std::size_t> matched;
        for (std::size_t i = 0; i < view_cols->size(); ++i) {
          if (CatalogNamesEqual((*view_cols)[i], *name)) {
            matched = i;
            break;
          }
        }
        if (!matched.has_value()) {
          return std::unexpected(
              MakeFailure(TriggerError(ErrorCode::Generic, "no such column: " + *name)));
        }
        slot_indices.push_back(*matched);
      }
    }
  }
  auto source = MaterializeInsertSourceRows(full_sql, tree, ins, param_occurrences,
                                            bound_parameters, trigger_bind_ctx);
  if (!source.has_value()) {
    return std::unexpected(std::move(source.error()));
  }
  if (!is_default_values && source->column_count != slot_indices.size()) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Generic, std::to_string(source->column_count) + " values for " +
                                             std::to_string(slot_indices.size()) + " columns")));
  }
  std::optional<PreparedReturning> prepared_ret;
  if (trigger_bind_ctx == nullptr && !ins.returning.empty()) {
    auto ret = BuildPreparedReturning(full_sql, tree, ins.with_clause, ins.returning, *view_cols,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    prepared_ret = std::move(*ret);
  }
  ViewDmlFrame frame{
      .view_name = view.name,
      .view_scope = view.scope,
      .event = TriggerEvent::Insert,
      .effective_conflict = effective_conflict,
      .view_columns = *view_cols,
      .returning = std::move(prepared_ret),
  };
  frame.old_rows.reserve(source->rows.size());
  frame.new_rows.reserve(source->rows.size());
  for (const auto& src : source->rows) {
    std::vector<SqlValue> new_vals(view_cols->size());
    std::vector<bool> assigned(view_cols->size(), false);
    for (std::size_t i = 0; i < slot_indices.size(); ++i) {
      if (!assigned[slot_indices[i]]) {  // First wins for duplicate explicit columns.
        new_vals[slot_indices[i]] = src[i].Clone();
        assigned[slot_indices[i]] = true;
      }
    }
    frame.old_rows.emplace_back(std::nullopt);
    frame.new_rows.emplace_back(MakeViewTriggerRow(*view_cols, std::move(new_vals)));
  }
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
  return {};
}

void TriggerExecutor::PushFireTriggers(std::string_view target_name, TriggerTiming timing,
                                       TriggerEvent event, std::optional<TriggerRowValues> old_row,
                                       std::optional<TriggerRowValues> new_row,
                                       ConflictAction outer_conflict,
                                       std::span<const std::string> updated_columns,
                                       SchemaScope target_scope) {
  std::vector<TriggerId> matched = CollectMatchingTriggersLifo(
      *ctx_.catalog, target_name, timing, event, updated_columns, target_scope);
  if (matched.empty()) {
    last_outcome_ = TriggerOutcome::Continue;
    return;
  }
  frames_.push_back(std::make_unique<ExecFrame>(FireTriggersFrame{
      .matched = std::move(matched),
      .old_row = std::move(old_row),
      .new_row = std::move(new_row),
      .outer_conflict = outer_conflict,
  }));
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::RunFrameLoop() {
  while (!frames_.empty()) {
    ExecFrame& top = *frames_.back();
    std::expected<void, TriggeredExecutionFailure> step_res;
    if (auto* ft = std::get_if<FireTriggersFrame>(&top); ft != nullptr) {
      step_res = StepFireTriggers(*ft);
    } else if (auto* dr = std::get_if<DeleteRowIdFrame>(&top); dr != nullptr) {
      step_res = StepDeleteRowId(*dr);
    } else if (auto* ti = std::get_if<TableInsertFrame>(&top); ti != nullptr) {
      step_res = StepTableInsert(*ti);
    } else if (auto* tu = std::get_if<TableUpdateFrame>(&top); tu != nullptr) {
      step_res = StepTableUpdate(*tu);
    } else if (auto* td = std::get_if<TableDeleteFrame>(&top); td != nullptr) {
      step_res = StepTableDelete(*td);
    } else if (auto* vd = std::get_if<ViewDmlFrame>(&top); vd != nullptr) {
      step_res = StepViewDml(*vd);
    } else if (auto* fa = std::get_if<FkActionsFrame>(&top); fa != nullptr) {
      step_res = StepFkActions(*fa);
    }
    if (!step_res.has_value()) {
      if (step_res.error().action == VmFailureAction::Ignore) {
        // Unwind frames until the nearest active FireTriggersFrame absorbs RAISE(IGNORE).
        bool absorbed = false;
        while (!frames_.empty()) {
          auto* ft = std::get_if<FireTriggersFrame>(frames_.back().get());
          if (ft != nullptr && ft->trig_active) {
            active_triggers_.pop_back();
            --depth_;
            ft->trig_active = false;
            last_outcome_ = TriggerOutcome::IgnoreRow;
            frames_.pop_back();
            absorbed = true;
            break;
          }
          if (const auto* fa = std::get_if<FkActionsFrame>(frames_.back().get());
              fa != nullptr && fa->depth_entered) {
            --depth_;
          }
          frames_.pop_back();
        }
        if (absorbed) {
          continue;
        }
      }
      return std::unexpected(std::move(step_res.error()));
    }
  }
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepFireTriggers(
    FireTriggersFrame& f) {
  // Handle RAISE(IGNORE) bubbled up from a child body DML statement.
  if (f.trig_active && pending_ignore_in_body_) {
    pending_ignore_in_body_ = false;
    active_triggers_.pop_back();
    --depth_;
    f.trig_active = false;
    last_outcome_ = TriggerOutcome::IgnoreRow;
    frames_.pop_back();
    return {};
  }
  while (f.trig_index < f.matched.size()) {
    const TriggerId trig_id = f.matched[f.trig_index];
    const CatalogTrigger& trigger = ctx_.catalog->trigger(trig_id);
    const SyntaxTree& trigger_tree = ctx_.catalog->definition(trigger.definition);
    const auto* create_trig = std::get_if<CreateTriggerStatement>(&trigger_tree.statement());
    if (create_trig == nullptr) {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Internal, "invalid catalog trigger definition")));
    }
    const TriggerBindContext body_ctx{
        .old_row = f.old_row.has_value() ? &*f.old_row : nullptr,
        .new_row = f.new_row.has_value() ? &*f.new_row : nullptr,
        .conflict_override = f.outer_conflict,
    };
    if (!f.trig_active) {
      if (depth_ >= kMaxTriggerDepth) {
        return std::unexpected(
            MakeFailure(TriggerError(ErrorCode::Generic, "too many levels of trigger recursion")));
      }
      if (!ctx_.recursive_triggers &&
          std::ranges::find(active_triggers_, trig_id) != active_triggers_.end()) {
        ++f.trig_index;
        continue;
      }
      if (create_trig->when.has_value()) {
        const SourceSpan when_span = trigger_tree.expression(*create_trig->when).span;
        std::string when_sql = "SELECT CASE WHEN (";
        when_sql.append(SliceSpan(trigger_tree, when_span));
        when_sql.append(") THEN 1 ELSE 0 END");
        auto evaluated =
            ExecuteSubSelect(when_sql, {}, &body_ctx, true,
                             AuthorizeSelectOptions{.emit_select_action = false,
                                                    .trigger_or_view = trigger.name.c_str()});
        if (!evaluated.has_value()) {
          if (evaluated.error().action == VmFailureAction::Ignore) {
            last_outcome_ = TriggerOutcome::IgnoreRow;
            frames_.pop_back();
            return {};
          }
          return std::unexpected(std::move(evaluated.error()));
        }
        if (evaluated->rows.empty() || evaluated->rows[0].empty() ||
            evaluated->rows[0][0].integer_value().value_or(0) == 0) {
          ++f.trig_index;
          continue;
        }
      }
      active_triggers_.push_back(trig_id);
      ++depth_;
      f.trig_active = true;
      f.stmt_index = 0U;
    }

    while (f.stmt_index < create_trig->body.size()) {
      const TriggerBodyStatement& body_stmt = create_trig->body[f.stmt_index++];
      const SourceSpan stmt_span = std::visit(
          [&](const auto& item) -> SourceSpan {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, SelectQueryId>) {
              return trigger_tree.select_query(item).span;
            } else {
              return item.span;
            }
          },
          body_stmt);
      const std::string_view stmt_sql = SliceSpan(trigger_tree, stmt_span);
      if (std::holds_alternative<SelectQueryId>(body_stmt)) {
        auto sub =
            ExecuteSubSelect(stmt_sql, {}, &body_ctx, true,
                             AuthorizeSelectOptions{.emit_select_action = true,
                                                    .trigger_or_view = trigger.name.c_str()});
        if (!sub.has_value()) {
          if (sub.error().action == VmFailureAction::Ignore) {
            active_triggers_.pop_back();
            --depth_;
            f.trig_active = false;
            last_outcome_ = TriggerOutcome::IgnoreRow;
            frames_.pop_back();
            return {};
          }
          return std::unexpected(std::move(sub.error()));
        }
        continue;
      }
      auto parsed_body = ParseOne(Utf8View{stmt_sql});
      if (!parsed_body.has_value() || !parsed_body->tree.has_value()) {
        return std::unexpected(MakeFailure(
            TriggerError(ErrorCode::Internal, "unable to parse trigger body statement")));
      }
      const std::size_t before_depth = frames_.size();
      auto pushed = PushDmlFrame(stmt_sql, std::move(*parsed_body->tree), {}, {}, &body_ctx, false,
                                 trigger.name.c_str());
      if (!pushed.has_value()) {
        if (pushed.error().action == VmFailureAction::Ignore) {
          active_triggers_.pop_back();
          --depth_;
          f.trig_active = false;
          last_outcome_ = TriggerOutcome::IgnoreRow;
          frames_.pop_back();
          return {};
        }
        return std::unexpected(std::move(pushed.error()));
      }
      if (frames_.size() > before_depth) {
        // Yield to execute the newly pushed child DML frame on the heap stack.
        return {};
      }
    }

    active_triggers_.pop_back();
    --depth_;
    f.trig_active = false;
    ++f.trig_index;
  }
  last_outcome_ = TriggerOutcome::Continue;
  frames_.pop_back();
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepDeleteRowId(
    DeleteRowIdFrame& f) {
  const CatalogTable& table = ctx_.catalog->table(f.table_id);
  const std::optional<SchemaScope> scope = TableTriggerScope(table);
  if (f.phase == DeleteRowIdFrame::Phase::Start) {
    auto old_vals = ReadTableRowByKey(f.table_id, table, f.key);
    if (!old_vals.has_value()) {
      return std::unexpected(std::move(old_vals.error()));
    }
    if (!old_vals->has_value()) {
      last_outcome_ = TriggerOutcome::Continue;
      frames_.pop_back();
      return {};
    }
    f.old_row = MakeTableTriggerRow(table, std::move(**old_vals), f.key.rowid);
    f.phase = DeleteRowIdFrame::Phase::AfterBefore;
    if (f.fire_delete_triggers && scope.has_value()) {
      PushFireTriggers(table.name, TriggerTiming::Before, TriggerEvent::Delete,
                       CloneTriggerRow(*f.old_row), std::nullopt, f.outer_conflict, {}, *scope);
      return {};
    }
    last_outcome_ = TriggerOutcome::Continue;
  }
  if (f.phase == DeleteRowIdFrame::Phase::AfterBefore) {
    if (last_outcome_ == TriggerOutcome::IgnoreRow) {
      frames_.pop_back();
      return {};
    }
    auto still_there = ReadTableRowByKey(f.table_id, table, f.key);
    if (!still_there.has_value()) {
      return std::unexpected(std::move(still_there.error()));
    }
    if (!still_there->has_value()) {
      last_outcome_ = TriggerOutcome::Continue;
      frames_.pop_back();
      return {};
    }
    if (ctx_.foreign_keys) {
      auto fk_ok =
          CheckForeignKeysForRow(f.table_id, table, &**still_there, &f.key, nullptr, nullptr, {});
      if (!fk_ok.has_value()) {
        return std::unexpected(std::move(fk_ok.error()));
      }
    }
    TriggerRowValues actual_old_row =
        MakeTableTriggerRow(table, std::move(**still_there), f.key.rowid);
    auto deleted = DeleteRowByKeyDirect(f.table_id, table, f.key, f.suppress_update_hook);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    if (f.is_top_level) {
      top_level_changes_ += *deleted;
    }
    f.phase = DeleteRowIdFrame::Phase::AfterFkActions;
    if (ctx_.foreign_keys) {
      PushFkActions(f.table_id, TriggerEvent::Delete, std::move(actual_old_row), std::nullopt, {});
      return {};
    }
  }
  if (f.phase == DeleteRowIdFrame::Phase::AfterFkActions) {
    if (f.returning.has_value() && f.old_row.has_value()) {
      auto ret_row =
          EvaluateReturningForTableRow(table, *f.returning, f.key.rowid, f.old_row->values);
      if (!ret_row.has_value()) {
        return std::unexpected(std::move(ret_row.error()));
      }
      returning_rows_.push_back(std::move(*ret_row));
    }
    f.phase = DeleteRowIdFrame::Phase::AfterAfter;
    if (f.fire_delete_triggers && f.old_row.has_value() && scope.has_value()) {
      PushFireTriggers(table.name, TriggerTiming::After, TriggerEvent::Delete,
                       CloneTriggerRow(*f.old_row), std::nullopt, f.outer_conflict, {}, *scope);
      return {};
    }
  }
  last_outcome_ = TriggerOutcome::Continue;
  frames_.pop_back();
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepTableInsert(
    TableInsertFrame& f) {
  const CatalogTable& table = ctx_.catalog->table(f.table_id);
  if (f.phase == TableInsertFrame::Phase::AfterAfter) {
    ++f.row_index;
    f.phase = TableInsertFrame::Phase::NextRow;
  }
  if (f.phase == TableInsertFrame::Phase::NextRow) {
    if (f.row_index >= f.source_rows.size()) {
      last_outcome_ = TriggerOutcome::Continue;
      frames_.pop_back();
      return {};
    }
    const std::vector<SqlValue>& src_row = f.source_rows[f.row_index];
    f.new_vals.clear();
    f.new_vals.resize(table.columns.size());
    std::vector<bool> supplied(table.columns.size(), false);
    f.explicit_rowid_val.reset();
    f.explicit_rowid_int.reset();
    for (std::size_t i = 0; i < f.slots.size(); ++i) {
      if (!f.slots[i].effective) {
        continue;
      }
      const std::optional<std::size_t> col_idx = f.slots[i].column;
      if (f.slots[i].is_rowid) {
        f.explicit_rowid_val = src_row[i].Clone();
        if (col_idx.has_value()) {
          f.new_vals[*col_idx] = src_row[i].Clone();
          supplied[*col_idx] = true;
        }
      } else if (col_idx.has_value()) {
        f.new_vals[*col_idx] = ApplyAffinity(src_row[i].Clone(), table.columns[*col_idx].affinity);
        supplied[*col_idx] = true;
      }
    }
    // Validate non-NULL explicit rowid BEFORE firing BEFORE INSERT triggers (SQLite parity).
    if (f.explicit_rowid_val.has_value() && f.explicit_rowid_val->type() != SqlValueType::Null) {
      f.explicit_rowid_int = LosslessRowIdValue(*f.explicit_rowid_val);
      if (!f.explicit_rowid_int.has_value()) {
        return std::unexpected(
            MakeFailure(TriggerError(ErrorCode::TypeMismatch, "datatype mismatch")));
      }
      if (table.rowid_alias.has_value() && table.rowid_alias->value < f.new_vals.size()) {
        f.new_vals[table.rowid_alias->value] = SqlValue::Integer(*f.explicit_rowid_int);
      }
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (supplied[c] || table.columns[c].is_generated()) {
        continue;
      }
      if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
        f.new_vals[c] = SqlValue{};
        continue;
      }
      auto def = EvaluateColumnDefault(table.columns[c]);
      if (!def.has_value()) {
        return std::unexpected(std::move(def.error()));
      }
      f.new_vals[c] = std::move(*def);
    }
    const std::optional<SchemaScope> scope = TableTriggerScope(table);
    const bool has_before_ins =
        scope.has_value() &&
        !CollectMatchingTriggersLifo(*ctx_.catalog, table.name, TriggerTiming::Before,
                                     TriggerEvent::Insert, {}, *scope)
             .empty();
    if (has_before_ins) {
      const std::int64_t before_rowid = f.explicit_rowid_int.value_or(-1);
      std::vector<SqlValue> before_vals;
      before_vals.reserve(f.new_vals.size());
      for (std::size_t c = 0; c < f.new_vals.size(); ++c) {
        if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
          before_vals.push_back(SqlValue::Integer(before_rowid));
        } else {
          before_vals.push_back(f.new_vals[c].Clone());
        }
      }
      // Enforce STRICT types on ordinary columns, compute generated columns using before_rowid
      // (-1 when IPK is omitted, matching SQLite generated-column evaluation before BEFORE INSERT
      // triggers), then enforce STRICT types on generated columns.
      if (table.strict) {
        if (const auto strict_ord = CheckStrictRowTypes(table, before_vals, true);
            !strict_ord.has_value()) {
          return std::unexpected(MakeFailure(strict_ord.error(), VmFailureAction::Abort));
        }
      }
      if (table.has_generated_columns) {
        if (auto gen = ComputeGeneratedColumnsForRow(table, before_vals, before_rowid);
            !gen.has_value()) {
          return std::unexpected(std::move(gen.error()));
        }
      }
      if (table.strict) {
        if (const auto strict_ok = CheckStrictRowTypes(table, before_vals);
            !strict_ok.has_value()) {
          return std::unexpected(MakeFailure(strict_ok.error(), VmFailureAction::Abort));
        }
      }
      f.phase = TableInsertFrame::Phase::AfterBefore;
      if (scope.has_value()) {
        PushFireTriggers(table.name, TriggerTiming::Before, TriggerEvent::Insert, std::nullopt,
                         MakeTableTriggerRow(table, std::move(before_vals), before_rowid),
                         f.effective_conflict, {}, *scope);
      }
      return {};
    }
    f.phase = TableInsertFrame::Phase::AfterBefore;
    last_outcome_ = TriggerOutcome::Continue;
  }

  if (f.phase == TableInsertFrame::Phase::AfterBefore) {
    if (last_outcome_ == TriggerOutcome::IgnoreRow) {
      ++f.row_index;
      f.phase = TableInsertFrame::Phase::NextRow;
      return {};
    }
    if (!f.upserts.empty()) {
      std::vector<SqlValue> candidate_vals = CloneValues(f.new_vals);
      std::optional<std::int64_t> candidate_rid = f.explicit_rowid_int;
      auto conflict_hit = FindFirstUpsertConflict(f.table_id, table, f.effective_conflict,
                                                  f.upserts, candidate_vals, candidate_rid);
      if (!conflict_hit.has_value()) {
        return std::unexpected(std::move(conflict_hit.error()));
      }
      if (conflict_hit->has_value()) {
        const UpsertConflictHit& hit = **conflict_hit;
        const PreparedUpsertClause* matched_clause = nullptr;
        for (const PreparedUpsertClause& clause : f.upserts) {
          if (clause.target_kind == UpsertTargetKind::CatchAll ||
              (clause.target_kind == UpsertTargetKind::RowId && hit.is_rowid_conflict) ||
              (clause.target_kind == UpsertTargetKind::Index && !hit.is_rowid_conflict &&
               clause.target_index == hit.index_id)) {
            matched_clause = &clause;
            break;
          }
        }
        if (matched_clause != nullptr) {
          if (!matched_clause->is_do_update) {
            ++f.row_index;
            f.phase = TableInsertFrame::Phase::NextRow;
            return {};
          }
          const TriggerRowValues excluded_row =
              MakeExcludedTriggerRow(table, candidate_vals, candidate_rid.value_or(-1));
          if (!matched_clause->update_where_sql.empty()) {
            const std::string alias_sql =
                f.table_alias.has_value() ? (" AS " + QuoteIdent(*f.table_alias)) : std::string{};
            const TriggerBindContext where_ctx{
                .old_row = f.outer_old_row.has_value() ? &*f.outer_old_row : nullptr,
                .new_row = f.outer_new_row.has_value() ? &*f.outer_new_row : nullptr,
                .excluded_row = &excluded_row,
                .conflict_override = ConflictAction::Abort,
            };
            std::vector<SqlValue> where_params = CloneValues(f.bound_parameters);
            std::string where_sql = f.with_sql + "SELECT CASE WHEN (" +
                                    matched_clause->update_where_sql + ") THEN 1 ELSE 0 END FROM " +
                                    QualifiedTableSql(*ctx_.catalog, table) + alias_sql + " WHERE ";
            if (table.without_rowid) {
              const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
              if (!pk_id.has_value()) {
                return std::unexpected(MakeFailure(TriggerError(
                    ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
              }
              const std::string qual =
                  f.table_alias.has_value() ? QuoteIdent(*f.table_alias) : std::string{};
              auto pk_where =
                  BuildWithoutRowIdPkWhereClause(table, ctx_.catalog->index(*pk_id), qual,
                                                 where_params, hit.conflict_key.pk_values);
              if (!pk_where.has_value()) {
                return std::unexpected(MakeFailure(std::move(pk_where.error())));
              }
              where_sql.append(*pk_where);
            } else {
              const auto rowid_ref = RowIdReferenceForTable(table);
              if (!rowid_ref.has_value()) {
                return std::unexpected(MakeFailure(
                    TriggerError(ErrorCode::Internal, "missing rowid reference for UPSERT")));
              }
              where_sql.append(*rowid_ref + " = " + std::to_string(hit.conflict_key.rowid));
            }
            auto eval = ExecuteSubSelect(
                where_sql, where_params, &where_ctx, true,
                AuthorizeSelectOptions{
                    .emit_select_action = false,
                    .skip_table_only_read_check = true,
                    .skip_root_where_expr = true,
                    .trigger_or_view =
                        f.trigger_or_view.has_value() ? f.trigger_or_view->c_str() : nullptr,
                });
            if (!eval.has_value()) {
              return std::unexpected(std::move(eval.error()));
            }
            if (eval->rows.empty() || eval->rows[0].empty() ||
                eval->rows[0][0].integer_value().value_or(0) == 0) {
              ++f.row_index;
              f.phase = TableInsertFrame::Phase::NextRow;
              return {};
            }
          }
          if (ctx_.foreign_keys) {
            std::vector<std::string> fk_cols = matched_clause->updated_cols;
            AppendDirtyGeneratedColumns(*ctx_.catalog, table, fk_cols);
            auto fk_valid =
                ValidateForeignKeysForDml(f.table_id, TriggerEvent::Update, fk_cols, false);
            if (!fk_valid.has_value()) {
              return std::unexpected(std::move(fk_valid.error()));
            }
          }
          std::vector<RowKey> matched_update_keys;
          matched_update_keys.push_back(CloneRowKey(hit.conflict_key));
          std::vector<SubqueryTupleGroup> cloned_subq;
          cloned_subq.reserve(matched_clause->subquery_tuples.size());
          for (const SubqueryTupleGroup& grp : matched_clause->subquery_tuples) {
            cloned_subq.push_back(SubqueryTupleGroup{
                .target_begin = grp.target_begin,
                .target_count = grp.target_count,
                .subquery_sql = grp.subquery_sql,
                .raw_subquery_sql = grp.raw_subquery_sql,
                .is_uncorrelated = grp.is_uncorrelated,
            });
          }
          std::vector<IgnoredOuterColumn> upsert_ignored_cols;
          if (!cloned_subq.empty()) {
            const std::string upsert_alias =
                f.table_alias.has_value() ? (" AS " + QuoteIdent(*f.table_alias)) : std::string{};
            const FormattedUpdateFrom upsert_from{
                .from_sql = QualifiedTableSql(*ctx_.catalog, table) + upsert_alias,
                .target_is_last = false,
            };
            const TriggerBindContext excl_ctx{
                .old_row = f.outer_old_row.has_value() ? &*f.outer_old_row : nullptr,
                .new_row = f.outer_new_row.has_value() ? &*f.outer_new_row : nullptr,
                .excluded_row = &excluded_row,
                .conflict_override = ConflictAction::Abort,
            };
            auto ignored = CollectIgnoredOuterSubqueryColumns(
                ctx_.authorizer, ctx_.catalog, f.with_sql, upsert_from, cloned_subq,
                f.trigger_or_view.has_value() ? f.trigger_or_view->c_str() : nullptr,
                ctx_.registrations, &excl_ctx);
            if (!ignored.has_value()) {
              return std::unexpected(MakeFailure(std::move(ignored.error())));
            }
            upsert_ignored_cols = std::move(*ignored);
          }
          TableUpdateFrame upd_frame{
              .table_id = f.table_id,
              .effective_conflict = ConflictAction::Abort,
              .is_top_level = f.is_top_level,
              .updated_cols = matched_clause->updated_cols,
              .targets = matched_clause->targets,
              .subquery_tuples = std::move(cloned_subq),
              .matched_keys = std::move(matched_update_keys),
              .eval_prefix = matched_clause->eval_prefix,
              .alias_name = f.table_alias.value_or(std::string{}),
              .ignored_outer_cols = std::move(upsert_ignored_cols),
              .bound_parameters = CloneValues(f.bound_parameters),
              .returning =
                  f.returning.has_value()
                      ? std::optional<PreparedReturning>{PreparedReturning{
                            .with_sql = f.returning->with_sql,
                            .select_list_sql = f.returning->select_list_sql,
                            .expanded_select_list_sql = f.returning->expanded_select_list_sql,
                            .has_subquery = f.returning->has_subquery,
                            .bound_parameters = CloneValues(f.returning->bound_parameters),
                        }}
                      : std::nullopt,
              .outer_old_row =
                  f.outer_old_row.has_value()
                      ? std::optional<TriggerRowValues>{CloneTriggerRow(*f.outer_old_row)}
                      : std::nullopt,
              .outer_new_row =
                  f.outer_new_row.has_value()
                      ? std::optional<TriggerRowValues>{CloneTriggerRow(*f.outer_new_row)}
                      : std::nullopt,
              .outer_excluded_row = CloneTriggerRow(excluded_row),
              .outer_conflict_override = ConflictAction::Abort,
              .has_outer_trigger_ctx = true,
              .trigger_or_view = f.trigger_or_view,
          };
          f.phase = TableInsertFrame::Phase::AfterAfter;
          frames_.push_back(std::make_unique<ExecFrame>(std::move(upd_frame)));
          return {};
        }
      }
    }
    auto conflicts = ComputeReplaceConflictKeys(f.table_id, table, f.effective_conflict, f.new_vals,
                                                f.explicit_rowid_int, nullptr);
    if (!conflicts.has_value()) {
      return std::unexpected(std::move(conflicts.error()));
    }
    f.conflict_keys = std::move(*conflicts);
    f.conflict_index = 0U;
    f.phase = TableInsertFrame::Phase::ReplacingConflicts;
    if (!f.conflict_keys.empty()) {
      frames_.push_back(std::make_unique<ExecFrame>(DeleteRowIdFrame{
          .table_id = f.table_id,
          .key = CloneRowKey(f.conflict_keys[f.conflict_index++]),
          .outer_conflict = f.effective_conflict,
          .is_top_level = false,
          .fire_delete_triggers = ctx_.recursive_triggers,
          .suppress_update_hook = true,
      }));
      return {};
    }
  }

  if (f.phase == TableInsertFrame::Phase::ReplacingConflicts) {
    if (!f.conflict_keys.empty() && last_outcome_ == TriggerOutcome::IgnoreRow) {
      // BEFORE DELETE raised IGNORE on a conflicting row: row was NOT deleted, so conflict
      // remains.
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Constraint, "UNIQUE constraint failed")));
    }
    if (f.conflict_index < f.conflict_keys.size()) {
      frames_.push_back(std::make_unique<ExecFrame>(DeleteRowIdFrame{
          .table_id = f.table_id,
          .key = CloneRowKey(f.conflict_keys[f.conflict_index++]),
          .outer_conflict = f.effective_conflict,
          .is_top_level = false,
          .fire_delete_triggers = ctx_.recursive_triggers,
          .suppress_update_hook = true,
      }));
      return {};
    }
    const std::optional<SchemaScope> scope = TableTriggerScope(table);
    if (table.without_rowid) {
      auto inserted = InsertWithoutRowIdRow(f.table_id, table, f.effective_conflict, f.new_vals,
                                            f.is_top_level);
      if (!inserted.has_value()) {
        return std::unexpected(std::move(inserted.error()));
      }
      if (*inserted == 0U) {
        ++f.row_index;
        f.phase = TableInsertFrame::Phase::NextRow;
        return {};
      }
      if (f.is_top_level) {
        top_level_changes_ += *inserted;
      }
      const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
      if (!pk_id.has_value()) {
        return std::unexpected(MakeFailure(
            TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
      }
      auto pk_vals = ExtractWithoutRowIdPkValues(ctx_.catalog->index(*pk_id), f.new_vals);
      if (!pk_vals.has_value()) {
        return std::unexpected(MakeFailure(std::move(pk_vals.error())));
      }
      const RowKey inserted_key = MakePkRowKey(std::move(*pk_vals));
      auto stored = ReadTableRowByKey(f.table_id, table, inserted_key);
      if (!stored.has_value()) {
        return std::unexpected(std::move(stored.error()));
      }
      std::vector<SqlValue> after_vals =
          stored->has_value() ? std::move(**stored) : CloneValues(f.new_vals);
      if (ctx_.foreign_keys) {
        auto fk_ok = CheckForeignKeysForRow(f.table_id, table, nullptr, nullptr, &after_vals,
                                            &inserted_key, {}, f.single_row_top_level);
        if (!fk_ok.has_value()) {
          return std::unexpected(std::move(fk_ok.error()));
        }
      }
      if (f.returning.has_value()) {
        auto ret_row = EvaluateReturningForTableRow(table, *f.returning, -1, after_vals);
        if (!ret_row.has_value()) {
          return std::unexpected(std::move(ret_row.error()));
        }
        returning_rows_.push_back(std::move(*ret_row));
      }
      f.phase = TableInsertFrame::Phase::AfterAfter;
      if (scope.has_value()) {
        PushFireTriggers(table.name, TriggerTiming::After, TriggerEvent::Insert, std::nullopt,
                         MakeTableTriggerRow(table, std::move(after_vals), -1),
                         f.effective_conflict, {}, *scope);
      } else {
        last_outcome_ = TriggerOutcome::Continue;
      }
      return {};
    }
    // Execute the single-row INSERT via fast-path bytecode.
    std::string ins_sql = "INSERT ";
    ins_sql.append(ConflictPrefix(f.effective_conflict));
    ins_sql.append("INTO " + QualifiedTableSql(*ctx_.catalog, table) + " (");
    std::vector<SqlValue> ins_params;
    ins_params.reserve(table.columns.size() + 1U);
    bool first_ins_col = true;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (table.columns[c].is_generated()) {
        continue;
      }
      if (!first_ins_col) {
        ins_sql.append(", ");
      }
      first_ins_col = false;
      ins_sql.append(QuoteIdent(table.columns[c].name));
      ins_params.push_back(f.new_vals[c].Clone());
    }
    if (!table.rowid_alias.has_value() && f.explicit_rowid_val.has_value()) {
      if (const auto rref = RowIdReferenceForTable(table); rref.has_value()) {
        ins_sql.append(", " + *rref);
        ins_params.push_back(f.explicit_rowid_val->Clone());
      }
    }
    ins_sql.append(") VALUES (");
    for (std::size_t i = 0; i < ins_params.size(); ++i) {
      if (i > 0U) {
        ins_sql.append(", ");
      }
      ins_sql.push_back('?');
      ins_sql.append(std::to_string(i + 1U));
    }
    ins_sql.push_back(')');
    auto inserted = ExecuteFastPathSql(ins_sql, ins_params, nullptr, f.is_top_level, false);
    if (!inserted.has_value()) {
      return std::unexpected(std::move(inserted.error()));
    }
    if (inserted->changes == 0U || !inserted->last_insert_rowid.has_value()) {
      ++f.row_index;
      f.phase = TableInsertFrame::Phase::NextRow;
      return {};
    }
    if (f.is_top_level) {
      top_level_changes_ += inserted->changes;
      top_level_last_insert_rowid_ = inserted->last_insert_rowid;
    }
    const std::int64_t assigned_rowid = *inserted->last_insert_rowid;
    const RowKey assigned_key = MakeRowIdKey(assigned_rowid);
    auto stored = ReadTableRowByRowId(table, assigned_rowid);
    if (!stored.has_value()) {
      return std::unexpected(std::move(stored.error()));
    }
    std::vector<SqlValue> after_vals =
        stored->has_value() ? std::move(**stored) : CloneValues(f.new_vals);
    if (ctx_.foreign_keys) {
      auto fk_ok = CheckForeignKeysForRow(f.table_id, table, nullptr, nullptr, &after_vals,
                                          &assigned_key, {}, f.single_row_top_level);
      if (!fk_ok.has_value()) {
        return std::unexpected(std::move(fk_ok.error()));
      }
    }
    if (f.returning.has_value()) {
      auto ret_row = EvaluateReturningForTableRow(table, *f.returning, assigned_rowid, after_vals);
      if (!ret_row.has_value()) {
        return std::unexpected(std::move(ret_row.error()));
      }
      returning_rows_.push_back(std::move(*ret_row));
    }
    f.phase = TableInsertFrame::Phase::AfterAfter;
    if (scope.has_value()) {
      PushFireTriggers(table.name, TriggerTiming::After, TriggerEvent::Insert, std::nullopt,
                       MakeTableTriggerRow(table, std::move(after_vals), assigned_rowid),
                       f.effective_conflict, {}, *scope);
    } else {
      last_outcome_ = TriggerOutcome::Continue;
    }
    return {};
  }
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepTableUpdate(
    TableUpdateFrame& f) {
  const CatalogTable& table = ctx_.catalog->table(f.table_id);
  const std::optional<SchemaScope> scope = TableTriggerScope(table);
  std::optional<std::string> rowid_ref_opt;
  if (!table.without_rowid) {
    rowid_ref_opt = RowIdReferenceForTable(table);
    if (!rowid_ref_opt.has_value()) {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Internal, "missing rowid reference for UPDATE")));
    }
  }
  if (f.phase == TableUpdateFrame::Phase::AfterAfter) {
    ++f.row_index;
    f.phase = TableUpdateFrame::Phase::NextRow;
  }
  if (f.phase == TableUpdateFrame::Phase::NextRow) {
    while (f.row_index < f.matched_keys.size()) {
      f.old_key = CloneRowKey(f.matched_keys[f.row_index]);
      auto old_vals = ReadTableRowByKey(f.table_id, table, f.old_key);
      if (!old_vals.has_value()) {
        return std::unexpected(std::move(old_vals.error()));
      }
      if (!old_vals->has_value()) {
        ++f.row_index;
        continue;
      }
      std::vector<SqlValue> old_row_vals = std::move(**old_vals);
      const char* trig_name = f.trigger_or_view.has_value() ? f.trigger_or_view->c_str() : nullptr;
      std::vector<SqlValue> rhs_values(f.targets.size());
      if (f.has_precomputed_rhs) {
        if (f.row_index < f.precomputed_rhs_rows.size()) {
          rhs_values = CloneValues(f.precomputed_rhs_rows[f.row_index]);
        }
      } else {
        std::vector<SqlValue> scalar_rhs;
        if (!f.eval_prefix.empty()) {
          std::vector<SqlValue> eval_params = CloneValues(f.bound_parameters);
          std::string eval_sql = f.eval_prefix;
          if (table.without_rowid) {
            const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
            if (!pk_id.has_value()) {
              return std::unexpected(MakeFailure(TriggerError(
                  ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
            }
            const std::string qual =
                f.alias_name.empty() ? std::string{} : QuoteIdent(f.alias_name);
            auto pk_where = BuildWithoutRowIdPkWhereClause(table, ctx_.catalog->index(*pk_id), qual,
                                                           eval_params, f.old_key.pk_values);
            if (!pk_where.has_value()) {
              return std::unexpected(MakeFailure(std::move(pk_where.error())));
            }
            eval_sql.append(*pk_where);
          } else {
            eval_sql.append(std::to_string(f.old_key.rowid));
          }
          std::optional<TriggerBindContext> outer_ctx;
          if (f.has_outer_trigger_ctx) {
            outer_ctx.emplace(TriggerBindContext{
                .old_row = f.outer_old_row.has_value() ? &*f.outer_old_row : nullptr,
                .new_row = f.outer_new_row.has_value() ? &*f.outer_new_row : nullptr,
                .excluded_row = f.outer_excluded_row.has_value() ? &*f.outer_excluded_row : nullptr,
                .conflict_override = f.outer_conflict_override,
            });
          }
          auto evaluated = ExecuteSubSelect(eval_sql, eval_params,
                                            outer_ctx.has_value() ? &*outer_ctx : nullptr, true,
                                            AuthorizeSelectOptions{
                                                .emit_select_action = false,
                                                .skip_table_only_read_check = true,
                                                .skip_root_where_expr = true,
                                                .trigger_or_view = trig_name,
                                            });
          if (!evaluated.has_value()) {
            return std::unexpected(std::move(evaluated.error()));
          }
          if (evaluated->rows.empty()) {
            ++f.row_index;
            continue;
          }
          scalar_rhs = std::move(evaluated->rows[0]);
        }
        for (std::size_t i = 0U; i < f.targets.size(); ++i) {
          if (!f.targets[i].from_subquery_tuple && f.targets[i].eval_slot < scalar_rhs.size()) {
            rhs_values[i] = scalar_rhs[f.targets[i].eval_slot].Clone();
          }
        }
        if (!f.subquery_tuples.empty()) {
          const auto target_db_sname = ctx_.catalog->SchemaNameForDatabase(table.database_index);
          const std::string_view target_schema =
              target_db_sname.has_value() ? *target_db_sname : std::string_view{"main"};
          TriggerRowValues target_row =
              MakeTableTriggerRow(table, CloneValues(old_row_vals), f.old_key.rowid);
          ApplyIgnoredColumnsMask(target_row, target_schema, table.name, f.ignored_outer_cols);
          const TriggerBindContext sub_ctx{
              .old_row = f.has_outer_trigger_ctx && f.outer_old_row.has_value() ? &*f.outer_old_row
                                                                                : nullptr,
              .new_row = f.has_outer_trigger_ctx && f.outer_new_row.has_value() ? &*f.outer_new_row
                                                                                : nullptr,
              .excluded_row = f.has_outer_trigger_ctx && f.outer_excluded_row.has_value()
                                  ? &*f.outer_excluded_row
                                  : nullptr,
              .returning_row = &target_row,
              .returning_schema_name = target_schema,
              .returning_table_name = f.alias_name.empty() ? std::string_view{table.name}
                                                           : std::string_view{f.alias_name},
              .conflict_override =
                  f.has_outer_trigger_ctx ? f.outer_conflict_override : ConflictAction::Abort,
          };
          for (const SubqueryTupleGroup& grp : f.subquery_tuples) {
            if (grp.cached_values.has_value()) {
              for (std::size_t k = 0U; k < grp.target_count && k < grp.cached_values->size(); ++k) {
                rhs_values[grp.target_begin + k] = (*grp.cached_values)[k].Clone();
              }
              continue;
            }
            auto sub = ExecuteSubSelect(grp.subquery_sql, f.bound_parameters, &sub_ctx, true,
                                        AuthorizeSelectOptions{
                                            .emit_select_action = false,
                                            .trigger_or_view = trig_name,
                                        });
            if (!sub.has_value()) {
              return std::unexpected(std::move(sub.error()));
            }
            if (sub->column_names.size() != grp.target_count) {
              return std::unexpected(MakeFailure(TriggerError(
                  ErrorCode::Generic, std::to_string(grp.target_count) + " columns assigned " +
                                          std::to_string(sub->column_names.size()) + " values")));
            }
            for (std::size_t k = 0U; k < grp.target_count; ++k) {
              if (!sub->rows.empty() && k < sub->rows[0].size()) {
                rhs_values[grp.target_begin + k] = sub->rows[0][k].Clone();
              } else {
                rhs_values[grp.target_begin + k] = SqlValue{};
              }
            }
          }
        }
      }

      f.new_vals = CloneValues(old_row_vals);
      f.new_key = CloneRowKey(f.old_key);
      f.explicit_new_rowid_val.reset();
      bool any_effective_target = false;
      const auto db_name_opt = ctx_.catalog->SchemaNameForDatabase(table.database_index);
      const std::string db_name =
          db_name_opt.has_value() ? std::string{*db_name_opt} : std::string{"main"};
      for (std::size_t i = 0; i < f.targets.size(); ++i) {
        const std::optional<std::size_t> col_idx = f.targets[i].column;
        if (!f.targets[i].auth_checked) {
          f.targets[i].auth_checked = true;
          if (ctx_.authorizer != nullptr && ctx_.authorizer->callback != nullptr) {
            constexpr int kAuthUpdate = 23;
            constexpr int kAuthIgnore = 2;
            const std::string col_name =
                col_idx.has_value() ? table.columns[*col_idx].name : std::string{"rowid"};
            const int rc = ctx_.authorizer->callback(ctx_.authorizer->user_data, kAuthUpdate,
                                                     table.name.c_str(), col_name.c_str(),
                                                     db_name.c_str(), trig_name);
            if (rc == kAuthIgnore) {
              f.targets[i].ignored = true;
            } else if (rc != 0) {
              return std::unexpected(
                  MakeFailure(TriggerError(ErrorCode::Authorization, "not authorized")));
            }
          }
        }
        if (f.targets[i].ignored) {
          continue;
        }
        any_effective_target = true;
        const SqlValue& rhs = rhs_values[i];
        if (f.targets[i].is_rowid) {
          f.explicit_new_rowid_val = rhs.Clone();
          if (rhs.type() == SqlValueType::Null) {
            return std::unexpected(
                MakeFailure(TriggerError(ErrorCode::TypeMismatch, "datatype mismatch")));
          }
          const auto rid = LosslessRowIdValue(rhs);
          if (!rid.has_value()) {
            return std::unexpected(
                MakeFailure(TriggerError(ErrorCode::TypeMismatch, "datatype mismatch")));
          }
          f.new_key.rowid = *rid;
          if (col_idx.has_value()) {
            f.new_vals[*col_idx] = SqlValue::Integer(f.new_key.rowid);
          }
        } else if (col_idx.has_value()) {
          f.new_vals[*col_idx] = ApplyAffinity(rhs.Clone(), table.columns[*col_idx].affinity);
        }
      }
      if (!any_effective_target && !f.targets.empty()) {
        ++f.row_index;
        continue;
      }
      // Enforce STRICT types and compute generated columns before BEFORE UPDATE triggers when
      // any BEFORE UPDATE trigger exists.
      const bool has_before_upd =
          scope.has_value() &&
          !CollectMatchingTriggersLifo(*ctx_.catalog, table.name, TriggerTiming::Before,
                                       TriggerEvent::Update, f.updated_cols, *scope)
               .empty();
      if (has_before_upd) {
        if (table.strict) {
          if (const auto strict_ord = CheckStrictRowTypes(table, f.new_vals, true);
              !strict_ord.has_value()) {
            return std::unexpected(MakeFailure(strict_ord.error(), VmFailureAction::Abort));
          }
        }
        if (table.has_generated_columns) {
          if (auto gen = ComputeGeneratedColumnsForRow(table, f.new_vals, f.new_key.rowid);
              !gen.has_value()) {
            return std::unexpected(std::move(gen.error()));
          }
        }
        if (table.strict) {
          if (const auto strict_ok = CheckStrictRowTypes(table, f.new_vals);
              !strict_ok.has_value()) {
            return std::unexpected(MakeFailure(strict_ok.error(), VmFailureAction::Abort));
          }
        }
      }

      f.old_row = MakeTableTriggerRow(table, std::move(old_row_vals), f.old_key.rowid);
      TriggerRowValues before_new =
          MakeTableTriggerRow(table, CloneValues(f.new_vals), f.new_key.rowid);
      f.phase = TableUpdateFrame::Phase::AfterBefore;
      if (scope.has_value()) {
        PushFireTriggers(table.name, TriggerTiming::Before, TriggerEvent::Update,
                         CloneTriggerRow(*f.old_row), std::move(before_new), f.effective_conflict,
                         f.updated_cols, *scope);
      } else {
        last_outcome_ = TriggerOutcome::Continue;
      }
      return {};
    }
    last_outcome_ = TriggerOutcome::Continue;
    frames_.pop_back();
    return {};
  }

  if (f.phase == TableUpdateFrame::Phase::AfterBefore) {
    if (last_outcome_ == TriggerOutcome::IgnoreRow) {
      ++f.row_index;
      f.phase = TableUpdateFrame::Phase::NextRow;
      return {};
    }
    auto still_there = ReadTableRowByKey(f.table_id, table, f.old_key);
    if (!still_there.has_value()) {
      return std::unexpected(std::move(still_there.error()));
    }
    if (!still_there->has_value()) {
      ++f.row_index;
      f.phase = TableUpdateFrame::Phase::NextRow;
      return {};
    }
    const std::optional<std::int64_t> cand_rowid =
        table.without_rowid ? std::nullopt : std::optional<std::int64_t>{f.new_key.rowid};
    auto conflicts = ComputeReplaceConflictKeys(f.table_id, table, f.effective_conflict, f.new_vals,
                                                cand_rowid, &f.old_key);
    if (!conflicts.has_value()) {
      return std::unexpected(std::move(conflicts.error()));
    }
    f.conflict_keys = std::move(*conflicts);
    f.conflict_index = 0U;
    f.phase = TableUpdateFrame::Phase::ReplacingConflicts;
    if (!f.conflict_keys.empty()) {
      frames_.push_back(std::make_unique<ExecFrame>(DeleteRowIdFrame{
          .table_id = f.table_id,
          .key = CloneRowKey(f.conflict_keys[f.conflict_index++]),
          .outer_conflict = f.effective_conflict,
          .is_top_level = false,
          .fire_delete_triggers = ctx_.recursive_triggers,
          .suppress_update_hook = true,
      }));
      return {};
    }
  }

  if (f.phase == TableUpdateFrame::Phase::ReplacingConflicts) {
    if (!f.conflict_keys.empty() && last_outcome_ == TriggerOutcome::IgnoreRow) {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Constraint, "UNIQUE constraint failed")));
    }
    if (f.conflict_index < f.conflict_keys.size()) {
      frames_.push_back(std::make_unique<ExecFrame>(DeleteRowIdFrame{
          .table_id = f.table_id,
          .key = CloneRowKey(f.conflict_keys[f.conflict_index++]),
          .outer_conflict = f.effective_conflict,
          .is_top_level = false,
          .fire_delete_triggers = ctx_.recursive_triggers,
          .suppress_update_hook = true,
      }));
      return {};
    }
    // Re-read the current row after BEFORE UPDATE triggers and any OR REPLACE conflict deletions.
    auto cur_old = ReadTableRowByKey(f.table_id, table, f.old_key);
    if (!cur_old.has_value()) {
      return std::unexpected(std::move(cur_old.error()));
    }
    if (!cur_old->has_value()) {
      ++f.row_index;
      f.phase = TableUpdateFrame::Phase::NextRow;
      return {};
    }
    std::vector<SqlValue> pre_update_old_vals = std::move(**cur_old);
    // Preserve any non-targeted columns modified by BEFORE UPDATE triggers (do not overwrite
    // them with stale pre-trigger snapshot values).
    std::vector<bool> targeted(table.columns.size(), false);
    for (const TableUpdateTarget& t : f.targets) {
      if (!t.ignored && t.column.has_value() && *t.column < targeted.size()) {
        targeted[*t.column] = true;
      }
    }
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
      if (!targeted[c] && c < pre_update_old_vals.size()) {
        f.new_vals[c] = pre_update_old_vals[c].Clone();
      }
    }
    const std::int64_t saved_imm = immediate_fk_violations_;
    const std::int64_t saved_def = delta_deferred_fk_;
    const std::int64_t saved_def_imm = delta_deferred_imm_fk_;
    std::vector<std::string> fk_updated_cols;
    if (ctx_.foreign_keys) {
      fk_updated_cols = f.updated_cols;
      AppendDirtyGeneratedColumns(*ctx_.catalog, table, fk_updated_cols);
      auto fk_old_ok = CheckForeignKeysForRow(f.table_id, table, &pre_update_old_vals, &f.old_key,
                                              nullptr, nullptr, fk_updated_cols);
      if (!fk_old_ok.has_value()) {
        return std::unexpected(std::move(fk_old_ok.error()));
      }
    }
    std::uint64_t updated_changes = 0U;
    if (table.without_rowid) {
      auto updated =
          UpdateWithoutRowIdRow(f.table_id, table, f.effective_conflict, f.old_key,
                                pre_update_old_vals, f.new_vals, f.new_key, f.is_top_level);
      if (!updated.has_value()) {
        immediate_fk_violations_ = saved_imm;
        delta_deferred_fk_ = saved_def;
        delta_deferred_imm_fk_ = saved_def_imm;
        return std::unexpected(std::move(updated.error()));
      }
      updated_changes = *updated;
    } else {
      const std::string& rowid_ref = *rowid_ref_opt;
      std::string upd_sql = "UPDATE ";
      upd_sql.append(ConflictPrefix(f.effective_conflict));
      upd_sql.append(QualifiedTableSql(*ctx_.catalog, table) + " SET ");
      std::vector<SqlValue> upd_params;
      upd_params.reserve(table.columns.size() + 1U);
      bool first_assign = true;
      for (std::size_t c = 0; c < table.columns.size(); ++c) {
        if (!targeted[c]) {
          continue;
        }
        if (!first_assign) {
          upd_sql.append(", ");
        }
        first_assign = false;
        upd_params.push_back(f.new_vals[c].Clone());
        upd_sql.append(QuoteIdent(table.columns[c].name) + " = ?" +
                       std::to_string(upd_params.size()));
      }
      if (!table.rowid_alias.has_value() && f.explicit_new_rowid_val.has_value()) {
        if (!first_assign) {
          upd_sql.append(", ");
        }
        upd_params.push_back(f.explicit_new_rowid_val->Clone());
        upd_sql.append(rowid_ref + " = ?" + std::to_string(upd_params.size()));
      }
      upd_sql.append(" WHERE " + rowid_ref + " = " + std::to_string(f.old_key.rowid));
      auto updated = ExecuteFastPathSql(upd_sql, upd_params, nullptr, f.is_top_level, false);
      if (!updated.has_value()) {
        immediate_fk_violations_ = saved_imm;
        delta_deferred_fk_ = saved_def;
        delta_deferred_imm_fk_ = saved_def_imm;
        return std::unexpected(std::move(updated.error()));
      }
      updated_changes = updated->changes;
    }
    if (updated_changes == 0U) {
      immediate_fk_violations_ = saved_imm;
      delta_deferred_fk_ = saved_def;
      delta_deferred_imm_fk_ = saved_def_imm;
      ++f.row_index;
      f.phase = TableUpdateFrame::Phase::NextRow;
      return {};
    }
    if (f.is_top_level) {
      top_level_changes_ += updated_changes;
    }
    auto stored = ReadTableRowByKey(f.table_id, table, f.new_key);
    if (!stored.has_value()) {
      return std::unexpected(std::move(stored.error()));
    }
    std::vector<SqlValue> after_vals =
        stored->has_value() ? std::move(**stored) : CloneValues(f.new_vals);
    if (ctx_.foreign_keys) {
      auto fk_new_ok = CheckForeignKeysForRow(f.table_id, table, nullptr, nullptr, &after_vals,
                                              &f.new_key, fk_updated_cols);
      if (!fk_new_ok.has_value()) {
        return std::unexpected(std::move(fk_new_ok.error()));
      }
    }
    f.after_new_row = MakeTableTriggerRow(table, std::move(after_vals), f.new_key.rowid);
    f.phase = TableUpdateFrame::Phase::AfterFkActions;
    if (ctx_.foreign_keys) {
      TriggerRowValues action_old =
          MakeTableTriggerRow(table, std::move(pre_update_old_vals), f.old_key.rowid);
      PushFkActions(f.table_id, TriggerEvent::Update, std::move(action_old),
                    CloneTriggerRow(*f.after_new_row), fk_updated_cols);
      return {};
    }
  }
  if (f.phase == TableUpdateFrame::Phase::AfterFkActions) {
    if (f.returning.has_value() && f.after_new_row.has_value()) {
      auto ret_row = EvaluateReturningForTableRow(table, *f.returning, f.new_key.rowid,
                                                  f.after_new_row->values);
      if (!ret_row.has_value()) {
        return std::unexpected(std::move(ret_row.error()));
      }
      returning_rows_.push_back(std::move(*ret_row));
    }
    f.phase = TableUpdateFrame::Phase::AfterAfter;
    if (f.old_row.has_value() && f.after_new_row.has_value()) {
      if (scope.has_value()) {
        PushFireTriggers(table.name, TriggerTiming::After, TriggerEvent::Update,
                         CloneTriggerRow(*f.old_row), std::move(f.after_new_row),
                         f.effective_conflict, f.updated_cols, *scope);
      } else {
        last_outcome_ = TriggerOutcome::Continue;
      }
      f.after_new_row.reset();
    }
    return {};
  }
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepTableDelete(
    TableDeleteFrame& f) {
  if (f.row_index >= f.matched_keys.size()) {
    last_outcome_ = TriggerOutcome::Continue;
    frames_.pop_back();
    return {};
  }
  RowKey key = CloneRowKey(f.matched_keys[f.row_index++]);
  std::optional<PreparedReturning> row_ret;
  if (f.returning.has_value()) {
    row_ret = PreparedReturning{
        .with_sql = f.returning->with_sql,
        .select_list_sql = f.returning->select_list_sql,
        .expanded_select_list_sql = f.returning->expanded_select_list_sql,
        .has_subquery = f.returning->has_subquery,
        .bound_parameters = CloneValues(f.returning->bound_parameters),
    };
  }
  frames_.push_back(std::make_unique<ExecFrame>(DeleteRowIdFrame{
      .table_id = f.table_id,
      .key = std::move(key),
      .outer_conflict = ConflictAction::Default,
      .is_top_level = f.is_top_level,
      .fire_delete_triggers = !(f.is_top_level && ctx_.suppress_top_level_triggers),
      .returning = std::move(row_ret),
  }));
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepViewDml(ViewDmlFrame& f) {
  if (f.waiting_after_instead_of) {
    f.waiting_after_instead_of = false;
    if (last_outcome_ != TriggerOutcome::IgnoreRow && f.returning.has_value() && f.row_index > 0U) {
      const std::size_t prev_idx = f.row_index - 1U;
      const auto& row_opt =
          (f.event == TriggerEvent::Delete) ? f.old_rows[prev_idx] : f.new_rows[prev_idx];
      if (row_opt.has_value()) {
        auto ret_row =
            EvaluateReturningForViewRow(f.view_name, f.view_columns, *f.returning, row_opt->values);
        if (!ret_row.has_value()) {
          return std::unexpected(std::move(ret_row.error()));
        }
        returning_rows_.push_back(std::move(*ret_row));
      }
    }
  }
  if (f.row_index >= f.old_rows.size()) {
    last_outcome_ = TriggerOutcome::Continue;
    frames_.pop_back();
    return {};
  }
  const std::size_t idx = f.row_index++;
  std::optional<TriggerRowValues> old_copy;
  if (const auto& old_opt = f.old_rows[idx]; old_opt.has_value()) {
    old_copy = CloneTriggerRow(*old_opt);
  }
  std::optional<TriggerRowValues> new_copy;
  if (const auto& new_opt = f.new_rows[idx]; new_opt.has_value()) {
    new_copy = CloneTriggerRow(*new_opt);
  }
  f.waiting_after_instead_of = true;
  PushFireTriggers(f.view_name, TriggerTiming::InsteadOf, f.event, std::move(old_copy),
                   std::move(new_copy), f.effective_conflict, f.updated_cols, f.view_scope);
  return {};
}

}  // namespace modern_sqlite::session_detail::trigger_internal
