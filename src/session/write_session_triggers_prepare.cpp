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

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PushDmlFrame(
    const DmlFrameSource& source, std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level, const char* trigger_or_view, bool allow_qualified_target) {
  const std::string_view full_sql = source.full_sql;
  const std::string_view stmt_sql = source.stmt_sql;
  const SyntaxTree& tree = *source.tree;
  const TriggerBodyStatement* const body_stmt_override = source.body_stmt_override;
  if (!is_top_level) {
    executed_nested_dml_ = true;
  }
  const bool inside_trigger = trigger_bind_ctx != nullptr && !allow_qualified_target;
  std::optional<SyntaxTree> lazy_stmt_tree;
  const auto ensure_standalone_tree =
      [&]() -> std::expected<const SyntaxTree*, TriggeredExecutionFailure> {
    if (body_stmt_override == nullptr) {
      return &tree;
    }
    if (!lazy_stmt_tree.has_value()) {
      auto parsed = ParseOne(Utf8View{stmt_sql});
      if (!parsed.has_value() || !parsed->tree.has_value()) {
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Internal, "unable to parse trigger body statement")));
      }
      lazy_stmt_tree.emplace(std::move(*parsed->tree));
    }
    return &*lazy_stmt_tree;
  };
  const auto auth_non_fast_path = [&]() -> std::expected<bool, TriggeredExecutionFailure> {
    if (is_top_level || ctx_.authorizer == nullptr || ctx_.authorizer->callback == nullptr ||
        ctx_.catalog == nullptr) {
      return true;
    }
    auto stmt_tree = ensure_standalone_tree();
    if (!stmt_tree.has_value()) {
      return std::unexpected(std::move(stmt_tree.error()));
    }
    auto auth =
        AuthorizeSyntaxDmlStatement(*ctx_.authorizer, **stmt_tree, ctx_.catalog, ctx_.registrations,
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
    auto stmt_tree = ensure_standalone_tree();
    if (!stmt_tree.has_value()) {
      return std::unexpected(std::move(stmt_tree.error()));
    }
    const VirtualTableMutationContext vtab_ctx{
        .database = ctx_.database,
        .writer = ctx_.writer,
        .schema_format = ctx_.schema_format,
        .catalog = ctx_.catalog,
        .catalog_generation = ctx_.catalog_generation,
        .temporary_storage = ctx_.temporary_storage,
        .interrupted = ctx_.interrupted,
        .registrations = ctx_.registrations,
        .registrations_owner = ctx_.registrations_owner,
        .internal_sql_cache = ctx_.internal_sql_cache,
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
    auto res =
        TryExecuteTriggeredVirtualTableDml(**stmt_tree, bound_parameters, vtab_ctx, !is_top_level);
    if (!res.has_value()) {
      return std::unexpected(MakeFailure(std::move(res.error().error), res.error().action));
    }
    if (!res->has_value()) {
      return false;
    }
    executed_nested_dml_ = true;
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
  const auto* ins = body_stmt_override != nullptr ? std::get_if<InsertStatement>(body_stmt_override)
                                                  : std::get_if<InsertStatement>(&tree.statement());
  if (ins != nullptr) {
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
        return std::unexpected(MakeFailure(Error::Create(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewInsertFrame(full_sql, tree, *ins, *view_id, effective_conflict,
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
      if (table.without_rowid || has_upsert_or_ret || table.database_index == kMainDatabaseIndex ||
          table.database_index == kTempDatabaseIndex || ctx_.foreign_keys) {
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
          return PrepareTableInsertFrame(full_sql, tree, *ins, *table_id, effective_conflict,
                                         param_occurrences, bound_parameters, trigger_bind_ctx,
                                         is_top_level, trigger_or_view);
        }
      }
    }
    auto fast = ExecuteFastPathSql(stmt_sql, bound_parameters, trigger_bind_ctx, is_top_level,
                                   !is_top_level, trigger_or_view);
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
  const auto* upd = body_stmt_override != nullptr ? std::get_if<UpdateStatement>(body_stmt_override)
                                                  : std::get_if<UpdateStatement>(&tree.statement());
  if (upd != nullptr) {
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
        return std::unexpected(MakeFailure(Error::Create(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewUpdateFrame(full_sql, tree, *upd, *view_id, effective_conflict,
                                    updated_cols, param_occurrences, bound_parameters,
                                    trigger_bind_ctx);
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
          table.database_index == kMainDatabaseIndex ||
          table.database_index == kTempDatabaseIndex || ctx_.foreign_keys) {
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
          return PrepareTableUpdateFrame(full_sql, tree, *upd, *table_id, effective_conflict,
                                         updated_cols, param_occurrences, bound_parameters,
                                         trigger_bind_ctx, is_top_level, trigger_or_view);
        }
      }
    }
    auto fast = ExecuteFastPathSql(stmt_sql, bound_parameters, trigger_bind_ctx, is_top_level,
                                   !is_top_level, trigger_or_view);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (is_top_level) {
      top_level_changes_ += fast->changes;
    }
    return {};
  }
  const auto* del = body_stmt_override != nullptr ? std::get_if<DeleteStatement>(body_stmt_override)
                                                  : std::get_if<DeleteStatement>(&tree.statement());
  if (del != nullptr) {
    auto target = ResolveTargetName(tree, del->table, inside_trigger);
    if (!target.has_value()) {
      return std::unexpected(std::move(target.error()));
    }
    if (const auto view_id = find_target_view(*target); view_id.has_value()) {
      const CatalogView& view = ctx_.catalog->view(*view_id);
      if (!TableHasAnyTriggerFor(*ctx_.catalog, view.name, TriggerEvent::Delete, true, {},
                                 view.scope)) {
        return std::unexpected(MakeFailure(Error::Create(
            ErrorCode::Generic, "cannot modify " + view.name + " because it is a view")));
      }
      auto allowed = auth_non_fast_path();
      if (!allowed.has_value()) {
        return std::unexpected(std::move(allowed.error()));
      }
      if (!*allowed) {
        return {};
      }
      return PrepareViewDeleteFrame(full_sql, tree, *del, *view_id, param_occurrences,
                                    bound_parameters, trigger_bind_ctx);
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
      if (table.without_rowid || has_ret || table.database_index == kMainDatabaseIndex ||
          table.database_index == kTempDatabaseIndex || ctx_.foreign_keys) {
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
          return PrepareTableDeleteFrame(full_sql, tree, *del, *table_id, param_occurrences,
                                         bound_parameters, trigger_bind_ctx, is_top_level);
        }
      }
    }
    auto fast = ExecuteFastPathSql(stmt_sql, bound_parameters, trigger_bind_ctx, is_top_level,
                                   !is_top_level, trigger_or_view);
    if (!fast.has_value()) {
      return std::unexpected(std::move(fast.error()));
    }
    if (is_top_level) {
      top_level_changes_ += fast->changes;
    }
    return {};
  }
  return std::unexpected(
      MakeFailure(Error::Create(ErrorCode::Internal, "unsupported statement in trigger engine")));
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
    return std::unexpected(MakeFailure(Error::Create(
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
                Error::Create(ErrorCode::Generic, "cannot INSERT into generated column \"" +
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
              MakeFailure(Error::Create(ErrorCode::Generic, "no such column: " + *col_name)));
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
        Error::Create(ErrorCode::Generic, std::to_string(source->column_count) + " values for " +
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
      return std::unexpected(MakeFailure(Error::Create(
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
    alias_sql = " AS " + QuoteSqlIdentifier(alias_name);
  }
  const auto db_sname = ctx_.catalog->SchemaNameForDatabase(table.database_index);
  const std::string_view target_schema =
      db_sname.has_value() ? *db_sname : std::string_view{"main"};
  const std::string target_qual = alias_name.empty() ? table.name : alias_name;
  const std::string qual_dot =
      QuoteSqlIdentifier(target_schema) + "." + QuoteSqlIdentifier(target_qual) + ".";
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
          Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
            Error::Create(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range")));
      }
      pk_select_sql.append(qual_dot + QuoteSqlIdentifier(table.columns[col_id->value].name));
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
            return std::unexpected(MakeFailure(Error::Create(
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
          return std::unexpected(MakeFailure(Error::Create(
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
  std::string qual_dot = QuoteSqlIdentifier(table.name) + ".";
  if (del.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *del.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    qual_dot = QuoteSqlIdentifier(*decoded) + ".";
    alias_sql = " AS " + QuoteSqlIdentifier(*decoded);
  }
  std::vector<RowKey> matched_keys;
  if (table.without_rowid) {
    const auto pk_id = ctx_.catalog->primary_key_index(table_id);
    if (!pk_id.has_value()) {
      return std::unexpected(MakeFailure(
          Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
            Error::Create(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range")));
      }
      find_sql.append(qual_dot + QuoteSqlIdentifier(table.columns[col_id->value].name));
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
                      QuoteSqlIdentifier(table.columns[c].name));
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
        Error::Create(ErrorCode::Generic, "ON CONFLICT clause is not allowed on views")));
  }
  const CatalogView& view = ctx_.catalog->view(view_id);
  auto view_cols = ProbeViewColumns(view);
  if (!view_cols.has_value()) {
    return std::unexpected(std::move(view_cols.error()));
  }
  const bool is_default_values = std::holds_alternative<InsertDefaultValuesSource>(ins.source);
  if (is_default_values && !ins.columns.empty()) {
    return std::unexpected(MakeFailure(Error::Create(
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
              MakeFailure(Error::Create(ErrorCode::Generic, "no such column: " + *name)));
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
        Error::Create(ErrorCode::Generic, std::to_string(source->column_count) + " values for " +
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

}  // namespace modern_sqlite::session_detail::trigger_internal
