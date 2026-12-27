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
    executed_nested_dml_ = true;
    const TriggerId trig_id = f.matched[f.trig_index];
    const CatalogTrigger& trigger = ctx_.catalog->trigger(trig_id);
    const SyntaxTree& trigger_tree = ctx_.catalog->definition(trigger.definition);
    const auto* create_trig = std::get_if<CreateTriggerStatement>(&trigger_tree.statement());
    if (create_trig == nullptr) {
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Internal, "invalid catalog trigger definition")));
    }
    const TriggerBindContext body_ctx{
        .old_row = f.old_row.has_value() ? &*f.old_row : nullptr,
        .new_row = f.new_row.has_value() ? &*f.new_row : nullptr,
        .conflict_override = f.outer_conflict,
    };
    if (!f.trig_active) {
      if (depth_ >= kMaxTriggerDepth) {
        return std::unexpected(
            MakeFailure(Error::Create(ErrorCode::Generic, "too many levels of trigger recursion")));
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
      const std::size_t before_depth = frames_.size();
      auto pushed = PushDmlFrame(
          DmlFrameSource{
              .full_sql = trigger_tree.source().bytes(),
              .stmt_sql = stmt_sql,
              .tree = &trigger_tree,
              .body_stmt_override = &body_stmt,
          },
          {}, {}, &body_ctx, false, trigger.name.c_str());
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
            MakeFailure(Error::Create(ErrorCode::TypeMismatch, "datatype mismatch")));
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
        TableHasMatchingTriggers(*ctx_.catalog, table.name, TriggerTiming::Before,
                                 TriggerEvent::Insert, {}, *scope);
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
            const std::string alias_sql = f.table_alias.has_value()
                                              ? (" AS " + QuoteSqlIdentifier(*f.table_alias))
                                              : std::string{};
            const TriggerBindContext where_ctx{
                .old_row = f.outer_old_row.has_value() ? &*f.outer_old_row : nullptr,
                .new_row = f.outer_new_row.has_value() ? &*f.outer_new_row : nullptr,
                .excluded_row = &excluded_row,
                .conflict_override = ConflictAction::Abort,
            };
            std::vector<SqlValue> where_params = CloneValues(f.bound_parameters);
            const std::size_t base_where_param_count = where_params.size();
            std::string where_sql = f.with_sql + "SELECT CASE WHEN (" +
                                    matched_clause->update_where_sql + ") THEN 1 ELSE 0 END FROM " +
                                    QualifiedTableSql(*ctx_.catalog, table) + alias_sql + " WHERE ";
            if (table.without_rowid) {
              const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
              if (!pk_id.has_value()) {
                return std::unexpected(MakeFailure(Error::Create(
                    ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
              }
              const std::string qual =
                  f.table_alias.has_value() ? QuoteSqlIdentifier(*f.table_alias) : std::string{};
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
                    Error::Create(ErrorCode::Internal, "missing rowid reference for UPSERT")));
              }
              if (where_params.size() < 32'766U) {
                where_params.push_back(SqlValue::Integer(hit.conflict_key.rowid));
                where_sql.append(*rowid_ref + " = ?" + std::to_string(where_params.size()));
              } else {
                where_sql.append(*rowid_ref + " = " + std::to_string(hit.conflict_key.rowid));
              }
            }
            const std::size_t added_where_params = where_params.size() - base_where_param_count;
            auto eval = ExecuteSubSelect(
                where_sql, where_params, &where_ctx, true,
                AuthorizeSelectOptions{
                    .emit_select_action = false,
                    .skip_table_only_read_check = true,
                    .skip_root_where_expr = true,
                    .trigger_or_view =
                        f.trigger_or_view.has_value() ? f.trigger_or_view->c_str() : nullptr,
                },
                true, added_where_params);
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
            const std::string upsert_alias = f.table_alias.has_value()
                                                 ? (" AS " + QuoteSqlIdentifier(*f.table_alias))
                                                 : std::string{};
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
          MakeFailure(Error::Create(ErrorCode::Constraint, "UNIQUE constraint failed")));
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
    const bool has_after_ins =
        scope.has_value() &&
        TableHasMatchingTriggers(*ctx_.catalog, table.name, TriggerTiming::After,
                                 TriggerEvent::Insert, {}, *scope);
    const bool need_after_vals = ctx_.foreign_keys || f.returning.has_value() || has_after_ins;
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
      if (!need_after_vals) {
        f.phase = TableInsertFrame::Phase::AfterAfter;
        last_outcome_ = TriggerOutcome::Continue;
        return {};
      }
      const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
      if (!pk_id.has_value()) {
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
      if (has_after_ins) {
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
      ins_sql.append(QuoteSqlIdentifier(table.columns[c].name));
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
    if (!need_after_vals) {
      f.phase = TableInsertFrame::Phase::AfterAfter;
      last_outcome_ = TriggerOutcome::Continue;
      return {};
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
    if (has_after_ins) {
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
          MakeFailure(Error::Create(ErrorCode::Internal, "missing rowid reference for UPDATE")));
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
          const std::size_t base_eval_param_count = eval_params.size();
          std::string eval_sql = f.eval_prefix;
          if (table.without_rowid) {
            const auto pk_id = ctx_.catalog->primary_key_index(f.table_id);
            if (!pk_id.has_value()) {
              return std::unexpected(MakeFailure(Error::Create(
                  ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
            }
            const std::string qual =
                f.alias_name.empty() ? std::string{} : QuoteSqlIdentifier(f.alias_name);
            auto pk_where = BuildWithoutRowIdPkWhereClause(table, ctx_.catalog->index(*pk_id), qual,
                                                           eval_params, f.old_key.pk_values);
            if (!pk_where.has_value()) {
              return std::unexpected(MakeFailure(std::move(pk_where.error())));
            }
            eval_sql.append(*pk_where);
          } else if (eval_params.size() < 32'766U) {
            eval_params.push_back(SqlValue::Integer(f.old_key.rowid));
            eval_sql.push_back('?');
            eval_sql.append(std::to_string(eval_params.size()));
          } else {
            eval_sql.append(std::to_string(f.old_key.rowid));
          }
          const std::size_t added_eval_params = eval_params.size() - base_eval_param_count;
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
                                            },
                                            true, added_eval_params);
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
              return std::unexpected(MakeFailure(Error::Create(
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
                  MakeFailure(Error::Create(ErrorCode::Authorization, "not authorized")));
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
                MakeFailure(Error::Create(ErrorCode::TypeMismatch, "datatype mismatch")));
          }
          const auto rid = LosslessRowIdValue(rhs);
          if (!rid.has_value()) {
            return std::unexpected(
                MakeFailure(Error::Create(ErrorCode::TypeMismatch, "datatype mismatch")));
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
          TableHasMatchingTriggers(*ctx_.catalog, table.name, TriggerTiming::Before,
                                   TriggerEvent::Update, f.updated_cols, *scope);
      const bool has_after_upd =
          scope.has_value() &&
          TableHasMatchingTriggers(*ctx_.catalog, table.name, TriggerTiming::After,
                                   TriggerEvent::Update, f.updated_cols, *scope);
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

      f.ran_before_triggers = has_before_upd;
      f.deleted_conflicts = false;
      f.old_row.reset();
      if (has_before_upd || has_after_upd) {
        f.cached_old_vals = CloneValues(old_row_vals);
        f.old_row = MakeTableTriggerRow(table, std::move(old_row_vals), f.old_key.rowid);
      } else {
        f.cached_old_vals = std::move(old_row_vals);
      }
      f.phase = TableUpdateFrame::Phase::AfterBefore;
      if (has_before_upd) {
        TriggerRowValues before_new =
            MakeTableTriggerRow(table, CloneValues(f.new_vals), f.new_key.rowid);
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
    if (f.ran_before_triggers) {
      auto still_there = ReadTableRowByKey(f.table_id, table, f.old_key);
      if (!still_there.has_value()) {
        return std::unexpected(std::move(still_there.error()));
      }
      if (!still_there->has_value()) {
        ++f.row_index;
        f.phase = TableUpdateFrame::Phase::NextRow;
        return {};
      }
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
    f.deleted_conflicts = !f.conflict_keys.empty();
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
          MakeFailure(Error::Create(ErrorCode::Constraint, "UNIQUE constraint failed")));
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
    std::vector<SqlValue> pre_update_old_vals;
    if (f.ran_before_triggers || f.deleted_conflicts) {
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
      pre_update_old_vals = std::move(**cur_old);
    } else {
      pre_update_old_vals = std::move(f.cached_old_vals);
    }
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
      upd_params.reserve(table.columns.size() + 2U);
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
        upd_sql.append(QuoteSqlIdentifier(table.columns[c].name) + " = ?" +
                       std::to_string(upd_params.size()));
      }
      if (!table.rowid_alias.has_value() && f.explicit_new_rowid_val.has_value()) {
        if (!first_assign) {
          upd_sql.append(", ");
        }
        upd_params.push_back(f.explicit_new_rowid_val->Clone());
        upd_sql.append(rowid_ref + " = ?" + std::to_string(upd_params.size()));
      }
      if (upd_params.size() < 32'766U) {
        upd_params.push_back(SqlValue::Integer(f.old_key.rowid));
        upd_sql.append(" WHERE " + rowid_ref + " = ?" + std::to_string(upd_params.size()));
      } else {
        upd_sql.append(" WHERE " + rowid_ref + " = " + std::to_string(f.old_key.rowid));
      }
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
    const bool has_after_upd =
        scope.has_value() &&
        TableHasMatchingTriggers(*ctx_.catalog, table.name, TriggerTiming::After,
                                 TriggerEvent::Update, f.updated_cols, *scope);
    if (!ctx_.foreign_keys && !f.returning.has_value() && !has_after_upd) {
      f.phase = TableUpdateFrame::Phase::AfterAfter;
      last_outcome_ = TriggerOutcome::Continue;
      return {};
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
    if (f.old_row.has_value() && f.after_new_row.has_value() && scope.has_value()) {
      PushFireTriggers(table.name, TriggerTiming::After, TriggerEvent::Update,
                       CloneTriggerRow(*f.old_row), std::move(f.after_new_row),
                       f.effective_conflict, f.updated_cols, *scope);
    } else {
      last_outcome_ = TriggerOutcome::Continue;
    }
    f.after_new_row.reset();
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
