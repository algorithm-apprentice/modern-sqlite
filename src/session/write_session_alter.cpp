#include "write_session_alter.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_alter_internal.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

using alter_internal::AlterError;
using alter_internal::FixSchemaDoubleQuotedStrings;
using alter_internal::HasSqliteInternalPrefix;
using alter_internal::ParseAlterSql;
using alter_internal::RenameColumnSpec;
using alter_internal::RenameTableSpec;
using alter_internal::RewriteSqlForRenameColumn;
using alter_internal::RewriteSqlForRenameTable;
using alter_internal::SchemaRow;
using trigger_internal::BuildPreparedUpsertClauses;
using trigger_internal::DequoteIdent;
using trigger_internal::QualifiedTargetSql;
using trigger_internal::QuoteIdent;
using trigger_internal::RunReadOnlyQuery;
using trigger_internal::SliceSpan;

[[nodiscard]] Status CheckInterrupted(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(AlterError(ErrorCode::Interrupted, "interrupted"));
  }
  return {};
}

[[nodiscard]] Result<RecordCodecOptions> RecordOptionsForSchemaFormat(std::uint32_t schema_format) {
  auto normalized = NormalizeSchemaFormat(schema_format);
  if (!normalized.has_value()) {
    return std::unexpected(std::move(normalized.error()));
  }
  RecordCodecOptions options;
  options.schema_format = static_cast<RecordSchemaFormat>(*normalized);
  return options;
}

[[nodiscard]] Result<IndexComparisonInfo> BuildWithoutRowIdComparisonInfo(
    const CatalogIndex& pk_idx, const SessionRegistrationSnapshot* registrations) {
  std::vector<IndexColumnOrder> orders;
  orders.reserve(pk_idx.key_term_count);
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    const Collation& coll =
        ResolveSessionCollation(CollationsOrEmpty(registrations), pk_idx.terms[t].collation_name);
    const bool desc = pk_idx.terms[t].order == SortOrder::Descending;
    orders.emplace_back(coll, desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                        desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
  }
  return IndexComparisonInfo::CopyOf(
      orders, IndexKeyShape{
                  .key_field_count = pk_idx.key_term_count,
                  .all_field_count = std::max(pk_idx.terms.size(), pk_idx.key_term_count + 1U),
              });
}

[[nodiscard]] Result<std::vector<SchemaRow>> ReadAllSchemaRows(
    BtreeDatabase& database, const RecordCodecOptions& record_options) {
  auto cursor = TableBtreeCursor::Open(database, PageNumber{1U});
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  std::vector<SchemaRow> rows;
  while (*positioned) {
    auto rid = cursor->rowid();
    if (!rid.has_value()) {
      return std::unexpected(std::move(rid.error()));
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto decoded = DecodeRecord(payload->view(), record_options);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    if (decoded->size() < 5U) {
      return std::unexpected(AlterError(ErrorCode::Corruption, "malformed sqlite_schema row"));
    }
    SchemaRow row;
    row.rowid = *rid;
    if (const auto tv = (*decoded)[0].text_value(); tv.has_value()) {
      row.type = std::string{tv->bytes()};
    }
    if (const auto nv = (*decoded)[1].text_value(); nv.has_value()) {
      row.name = std::string{nv->bytes()};
    }
    if (const auto tnv = (*decoded)[2].text_value(); tnv.has_value()) {
      row.tbl_name = std::string{tnv->bytes()};
    }
    row.rootpage = (*decoded)[3].integer_value().value_or(0);
    if (const auto sv = (*decoded)[4].text_value(); sv.has_value()) {
      row.sql = std::string{sv->bytes()};
    }
    rows.push_back(std::move(row));
    positioned = cursor->Next();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
  }
  return rows;
}

[[nodiscard]] Status WriteModifiedSchemaRows(TransactionWriter& writer,
                                             std::span<const SchemaRow> rows,
                                             const RecordCodecOptions& record_options) {
  auto table_writer = writer.OpenTableBtree(PageNumber{1U});
  if (!table_writer.has_value()) {
    return std::unexpected(std::move(table_writer.error()));
  }
  for (const SchemaRow& row : rows) {
    if (!row.modified) {
      continue;
    }
    std::vector<SqlValue> fields;
    fields.reserve(5U);
    fields.push_back(SqlValue::Text(row.type));
    fields.push_back(SqlValue::Text(row.name));
    fields.push_back(SqlValue::Text(row.tbl_name));
    fields.push_back(SqlValue::Integer(row.rootpage));
    if (row.sql.has_value()) {
      fields.push_back(SqlValue::Text(*row.sql));
    } else {
      fields.emplace_back();
    }
    auto encoded = EncodeRecord(fields, record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto written = table_writer->Insert(row.rowid, encoded->view(), BtreeInsertMode::Replace);
    if (!written.has_value()) {
      return std::unexpected(std::move(written.error()));
    }
  }
  return {};
}

// ============================================================================
// Post-ALTER Schema Consistency Validation (Tables, Views, Triggers)
// ============================================================================

[[nodiscard]] TriggerRowValues MakeDummyTriggerRowForTable(const CatalogTable& table) {
  TriggerRowValues row;
  row.has_rowid = !table.without_rowid;
  row.rowid_alias = table.rowid_alias.has_value()
                        ? std::optional<std::size_t>{table.rowid_alias->value}
                        : std::nullopt;
  row.column_names.reserve(table.columns.size());
  row.column_affinities.reserve(table.columns.size());
  row.column_collations.reserve(table.columns.size());
  row.values.resize(table.columns.size());
  for (const CatalogColumn& col : table.columns) {
    row.column_names.push_back(col.name);
    row.column_affinities.push_back(col.affinity);
    row.column_collations.push_back(col.collation_name);
  }
  return row;
}

[[nodiscard]] Status BindProbeSql(std::string_view sql, const CatalogSnapshotPtr& reloaded,
                                  const BindOptions& bind_opts, const TriggerBindContext* trig_ctx,
                                  std::string_view err_prefix,
                                  const SessionRegistrationSnapshot* registrations) {
  auto parsed = ParseAlterSql(Utf8View{sql}, err_prefix);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  auto bound = BindStatement(std::move(*parsed), reloaded, BindEnvOrCore(registrations), bind_opts,
                             trig_ctx);
  if (!bound.has_value()) {
    return std::unexpected(
        AlterError(ErrorCode::Generic, std::string{err_prefix} + ": " + bound.error().detail));
  }
  return {};
}

// Validates a trigger body DML statement targeting a view, WITHOUT ROWID table, or UPSERT clause
// where raw BindStatement rejects session-executed features.
[[nodiscard]] Status ValidateTriggerBodyStatement(
    const SyntaxTree& trig_tree, const TriggerBodyStatement& body_stmt,
    const CatalogSnapshotPtr& reloaded, const BindOptions& bind_opts,
    const TriggerBindContext& trig_ctx, std::string_view err_prefix,
    const SessionRegistrationSnapshot* registrations) {
  SourceSpan stmt_span{};
  if (const auto* qid = std::get_if<SelectQueryId>(&body_stmt); qid != nullptr) {
    stmt_span = trig_tree.select_query(*qid).span;
    return BindProbeSql(SliceSpan(trig_tree, stmt_span), reloaded, bind_opts, &trig_ctx, err_prefix,
                        registrations);
  }

  const auto get_target_columns = [&](const QualifiedName& qname, bool& is_view_or_without_rowid)
      -> Result<std::pair<std::string, std::vector<std::string>>> {
    if (qname.parts.empty()) {
      return std::unexpected(
          AlterError(ErrorCode::Generic, std::string{err_prefix} + ": invalid target"));
    }
    auto tname = DequoteIdent(trig_tree, qname.parts.back());
    if (!tname.has_value()) {
      return std::unexpected(std::move(tname.error()));
    }
    if (const auto tid = reloaded->FindTable(*tname); tid.has_value()) {
      const CatalogTable& tbl = reloaded->table(*tid);
      is_view_or_without_rowid = tbl.without_rowid;
      std::vector<std::string> cols;
      cols.reserve(tbl.columns.size());
      for (const CatalogColumn& c : tbl.columns) {
        cols.push_back(c.name);
      }
      return std::pair{tbl.name, std::move(cols)};
    }
    if (const auto vid = reloaded->FindView(*tname); vid.has_value()) {
      is_view_or_without_rowid = true;
      const std::string probe =
          "SELECT * FROM " + QualifiedTargetSql(*reloaded, *tname) + " LIMIT 0";
      auto pv = ParseAlterSql(Utf8View{probe}, err_prefix);
      if (!pv.has_value()) {
        return std::unexpected(std::move(pv.error()));
      }
      auto bv =
          BindStatement(std::move(*pv), reloaded, BindEnvOrCore(registrations), bind_opts, nullptr);
      if (!bv.has_value()) {
        return std::unexpected(
            AlterError(ErrorCode::Generic, std::string{err_prefix} + ": " + bv.error().detail));
      }
      std::vector<std::string> cols;
      for (const BoundResultColumn& rc : std::get<BoundSelect>(*bv).result_columns()) {
        cols.emplace_back(rc.name);
      }
      return std::pair{reloaded->view(*vid).name, std::move(cols)};
    }
    return std::unexpected(
        AlterError(ErrorCode::Generic, std::string{err_prefix} + ": no such table: " + *tname));
  };

  const auto check_col_exists = [&](std::span<const std::string> cols,
                                    SourceSpan col_span) -> Status {
    auto cname = DequoteIdent(trig_tree, col_span);
    if (!cname.has_value()) {
      return std::unexpected(std::move(cname.error()));
    }
    const bool ok = std::ranges::any_of(
        cols, [&](const std::string& c) { return CatalogNamesEqual(c, *cname); });
    if (!ok) {
      return std::unexpected(
          AlterError(ErrorCode::Generic, std::string{err_prefix} + ": no such column: " + *cname));
    }
    return {};
  };

  if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
    bool special_target = false;
    auto target_info = get_target_columns(ins->table, special_target);
    if (!target_info.has_value()) {
      return std::unexpected(std::move(target_info.error()));
    }
    const std::string stmt_sql{SliceSpan(trig_tree, ins->span)};
    if (!special_target && ins->upserts.empty()) {
      return BindProbeSql(stmt_sql, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
    }
    if (!special_target && !ins->upserts.empty()) {
      // Validate base INSERT (without ON CONFLICT) + UPSERT clauses via session validator.
      const std::size_t base_end = ins->upserts.front().span.begin().value();
      const std::string_view base_sql = trig_tree.source().bytes().substr(
          ins->span.begin().value(), base_end - ins->span.begin().value());
      if (auto base_ok =
              BindProbeSql(base_sql, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
          !base_ok.has_value()) {
        return base_ok;
      }
      auto parsed_ins = ParseAlterSql(Utf8View{stmt_sql}, err_prefix);
      if (!parsed_ins.has_value()) {
        return std::unexpected(std::move(parsed_ins.error()));
      }
      const auto tid = reloaded->FindTable(target_info->first);
      if (!tid.has_value()) {
        return std::unexpected(
            AlterError(ErrorCode::Generic, std::string{err_prefix} + ": missing table"));
      }
      const auto& parsed_insert = std::get<InsertStatement>(parsed_ins->statement());
      auto upsert_ok = BuildPreparedUpsertClauses(stmt_sql, *parsed_ins, reloaded, *tid,
                                                  parsed_insert, {}, &trig_ctx);
      if (!upsert_ok.has_value()) {
        return std::unexpected(
            AlterError(ErrorCode::Generic,
                       std::string{err_prefix} + ": " + std::string{upsert_ok.error().message()}));
      }
      return {};
    }
    // View or WITHOUT ROWID INSERT: check column list & bind VALUES / SELECT expressions.
    for (const SourceSpan cs : ins->columns) {
      if (auto ok = check_col_exists(target_info->second, cs); !ok.has_value()) {
        return ok;
      }
    }
    std::string with_prefix;
    if (ins->with_clause.has_value()) {
      with_prefix = std::string{SliceSpan(trig_tree, ins->with_clause->span)} + " ";
    }
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins->source); vals != nullptr) {
      std::string probe = with_prefix + "SELECT ";
      for (std::size_t i = 0U; i < vals->values.size(); ++i) {
        if (i > 0U) {
          probe.append(", ");
        }
        probe.append(SliceSpan(trig_tree, trig_tree.expression(vals->values[i]).span));
      }
      return BindProbeSql(probe, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
    }
    if (const auto* sel = std::get_if<InsertSelectSource>(&ins->source); sel != nullptr) {
      const std::string probe =
          with_prefix + std::string{SliceSpan(trig_tree, trig_tree.select_query(sel->query).span)};
      return BindProbeSql(probe, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
    }
    return {};
  }

  if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
    bool special_target = false;
    auto target_info = get_target_columns(upd->table, special_target);
    if (!target_info.has_value()) {
      return std::unexpected(std::move(target_info.error()));
    }
    if (!special_target && upd->from.empty() &&
        !trigger_internal::UpdateHasMultiColumnSubquery(trig_tree, *upd)) {
      return BindProbeSql(SliceSpan(trig_tree, upd->span), reloaded, bind_opts, &trig_ctx,
                          err_prefix, registrations);
    }
    std::string with_prefix;
    if (upd->with_clause.has_value()) {
      with_prefix = std::string{SliceSpan(trig_tree, upd->with_clause->span)} + " ";
    }
    std::string probe = with_prefix + "SELECT ";
    bool first_expr = true;
    for (const UpdateAssignment& assign : upd->assignments) {
      for (std::size_t ci = 0U; ci < assign.column_count(); ++ci) {
        if (auto ok = check_col_exists(target_info->second, assign.column_span(ci));
            !ok.has_value()) {
          return ok;
        }
      }
      const auto append_e = [&](std::string_view text) {
        if (!first_expr) {
          probe.append(", ");
        }
        first_expr = false;
        probe.append(text);
      };
      if (!assign.tuple_expressions.empty()) {
        for (const ExpressionId eid : assign.tuple_expressions) {
          append_e(SliceSpan(trig_tree, trig_tree.expression(eid).span));
        }
      } else if (assign.is_column_list() && assign.columns.size() > 1U) {
        ExpressionId cur = assign.expression;
        while (const auto* p =
                   std::get_if<ParenthesizedExpression>(&trig_tree.expression(cur).payload)) {
          cur = p->inner;
        }
        if (const auto* sq = std::get_if<SubqueryExpression>(&trig_tree.expression(cur).payload)) {
          append_e("EXISTS (" +
                   std::string{SliceSpan(trig_tree, trig_tree.select_query(sq->query).span)} + ")");
        } else {
          append_e(SliceSpan(trig_tree, trig_tree.expression(assign.expression).span));
        }
      } else {
        append_e(SliceSpan(trig_tree, trig_tree.expression(assign.expression).span));
      }
    }
    std::string target_from = QualifiedTargetSql(*reloaded, target_info->first);
    if (upd->alias.has_value()) {
      target_from.append(" AS ");
      target_from.append(SliceSpan(trig_tree, *upd->alias));
    }
    probe.append(" FROM ");
    if (upd->from.size() > 1U && upd->from_span.has_value()) {
      probe.append(SliceSpan(trig_tree, *upd->from_span));
      probe.append(", ");
      probe.append(target_from);
    } else {
      probe.append(target_from);
      if (!upd->from.empty() && upd->from_span.has_value()) {
        probe.append(", ");
        probe.append(SliceSpan(trig_tree, *upd->from_span));
      }
    }
    if (upd->where.has_value()) {
      probe.append(" WHERE ");
      probe.append(SliceSpan(trig_tree, trig_tree.expression(*upd->where).span));
    }
    return BindProbeSql(probe, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
  }

  if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
    bool special_target = false;
    auto target_info = get_target_columns(del->table, special_target);
    if (!target_info.has_value()) {
      return std::unexpected(std::move(target_info.error()));
    }
    if (!special_target) {
      return BindProbeSql(SliceSpan(trig_tree, del->span), reloaded, bind_opts, &trig_ctx,
                          err_prefix, registrations);
    }
    std::string with_prefix;
    if (del->with_clause.has_value()) {
      with_prefix = std::string{SliceSpan(trig_tree, del->with_clause->span)} + " ";
    }
    std::string probe =
        with_prefix + "SELECT 1 FROM " + QualifiedTargetSql(*reloaded, target_info->first);
    if (del->alias.has_value()) {
      probe.append(" AS ");
      probe.append(SliceSpan(trig_tree, *del->alias));
    }
    if (del->where.has_value()) {
      probe.append(" WHERE ");
      probe.append(SliceSpan(trig_tree, trig_tree.expression(*del->where).span));
    }
    return BindProbeSql(probe, reloaded, bind_opts, &trig_ctx, err_prefix, registrations);
  }

  return {};
}

[[nodiscard]] Status ValidateReloadedSchema(BtreeDatabase& database, std::uint64_t next_generation,
                                            std::string_view context_label, bool disable_dqs,
                                            const SessionRegistrationSnapshot* registrations) {
  auto loaded = LoadCatalog(database, CatalogLoadOptions{.generation = next_generation});
  if (!loaded.has_value()) {
    return std::unexpected(
        AlterError(ErrorCode::Generic, "error in schema " + std::string{context_label} + ": " +
                                           std::string{loaded.error().message()}));
  }
  const CatalogSnapshotPtr& reloaded = *loaded;
  const BindOptions bind_opts{.enable_double_quoted_strings = !disable_dqs};

  // Validate all tables: VIRTUAL columns, STORED generated columns, CHECK constraints, and
  // expression / partial indexes.
  for (std::size_t ti = 0U; ti < reloaded->tables().size(); ++ti) {
    const TableId tid{ti};
    const CatalogTable& tbl = reloaded->table(tid);
    if (HasSqliteInternalPrefix(tbl.name)) {
      continue;
    }
    const std::string tbl_err = "error in table " + tbl.name + " " + std::string{context_label};
    const std::string from_tbl = " FROM " + QualifiedTargetSql(*reloaded, tbl.name) + " LIMIT 0";
    if (auto ok = BindProbeSql("SELECT *" + from_tbl, reloaded, bind_opts, nullptr, tbl_err,
                               registrations);
        !ok.has_value()) {
      return ok;
    }
    for (const CatalogColumn& col : tbl.columns) {
      if (col.is_stored() && col.generated_expression.has_value()) {
        const SyntaxTree& def_tree = reloaded->definition(col.generated_expression->definition);
        const std::string_view expr_sql =
            SliceSpan(def_tree, def_tree.expression(col.generated_expression->expression).span);
        if (auto ok = BindProbeSql("SELECT (" + std::string{expr_sql} + ")" + from_tbl, reloaded,
                                   bind_opts, nullptr, tbl_err, registrations);
            !ok.has_value()) {
          return ok;
        }
      }
    }
    for (const SchemaExpression& ck : tbl.check_constraints) {
      const SyntaxTree& def_tree = reloaded->definition(ck.definition);
      const std::string_view expr_sql =
          SliceSpan(def_tree, def_tree.expression(ck.expression).span);
      if (auto ok = BindProbeSql("SELECT (" + std::string{expr_sql} + ")" + from_tbl, reloaded,
                                 bind_opts, nullptr, tbl_err, registrations);
          !ok.has_value()) {
        return ok;
      }
    }
    for (const IndexId idx_id : reloaded->table_indexes(tid)) {
      const CatalogIndex& idx = reloaded->index(idx_id);
      const std::string idx_err = "error in index " + idx.name + " " + std::string{context_label};
      for (const CatalogIndexTerm& term : idx.terms) {
        if (const auto* expr_ref = std::get_if<SchemaExpression>(&term.target);
            expr_ref != nullptr) {
          const SyntaxTree& def_tree = reloaded->definition(expr_ref->definition);
          const std::string_view expr_sql =
              SliceSpan(def_tree, def_tree.expression(expr_ref->expression).span);
          if (auto ok = BindProbeSql("SELECT (" + std::string{expr_sql} + ")" + from_tbl, reloaded,
                                     bind_opts, nullptr, idx_err, registrations);
              !ok.has_value()) {
            return ok;
          }
        }
      }
      if (idx.partial_predicate.has_value()) {
        const SyntaxTree& def_tree = reloaded->definition(idx.partial_predicate->definition);
        const std::string_view expr_sql =
            SliceSpan(def_tree, def_tree.expression(idx.partial_predicate->expression).span);
        if (auto ok = BindProbeSql("SELECT (" + std::string{expr_sql} + ")" + from_tbl, reloaded,
                                   bind_opts, nullptr, idx_err, registrations);
            !ok.has_value()) {
          return ok;
        }
      }
    }
  }

  // Validate all views bind cleanly.
  for (const CatalogView& view : reloaded->views()) {
    const std::string err_prefix = "error in view " + view.name + " " + std::string{context_label};
    const std::string probe_sql =
        "SELECT * FROM " + QualifiedTargetSql(*reloaded, view.name) + " LIMIT 0";
    if (auto ok = BindProbeSql(probe_sql, reloaded, bind_opts, nullptr, err_prefix, registrations);
        !ok.has_value()) {
      return ok;
    }
  }

  // Validate all triggers (target existence, UPDATE OF columns on BOTH tables and views, WHEN,
  // body).
  for (const CatalogTrigger& trig : reloaded->triggers()) {
    const std::string trig_err = "error in trigger " + trig.name + " " + std::string{context_label};
    const SyntaxTree& trig_tree = reloaded->definition(trig.definition);
    const auto* create_trig = std::get_if<CreateTriggerStatement>(&trig_tree.statement());
    if (create_trig == nullptr) {
      return std::unexpected(AlterError(ErrorCode::Generic, trig_err + ": malformed trigger"));
    }
    TriggerRowValues dummy_row;
    bool target_is_table = false;
    if (const auto tid = reloaded->FindTable(trig.target_name); tid.has_value()) {
      const CatalogTable& target_tbl = reloaded->table(*tid);
      dummy_row = MakeDummyTriggerRowForTable(target_tbl);
      target_is_table = true;
    } else if (const auto vid = reloaded->FindView(trig.target_name); vid.has_value()) {
      const std::string probe_sql =
          "SELECT * FROM " + QualifiedTargetSql(*reloaded, trig.target_name) + " LIMIT 0";
      auto parsed_view = ParseAlterSql(Utf8View{probe_sql}, trig_err);
      if (!parsed_view.has_value()) {
        return std::unexpected(std::move(parsed_view.error()));
      }
      auto bound_view = BindStatement(std::move(*parsed_view), reloaded,
                                      BindEnvOrCore(registrations), bind_opts, nullptr);
      if (!bound_view.has_value()) {
        return std::unexpected(
            AlterError(ErrorCode::Generic, trig_err + ": " + bound_view.error().detail));
      }
      const auto& sel = std::get<BoundSelect>(*bound_view);
      dummy_row.has_rowid = false;
      for (const BoundResultColumn& col : sel.result_columns()) {
        dummy_row.column_names.emplace_back(col.name);
        dummy_row.column_affinities.push_back(TypeAffinity::None);
        dummy_row.column_collations.emplace_back("BINARY");
        dummy_row.values.emplace_back();
      }
    } else {
      return std::unexpected(
          AlterError(ErrorCode::Generic, trig_err + ": no such table: " + trig.target_name));
    }

    // Validate UPDATE OF columns on table triggers (SQLite does not validate UPDATE OF column names
    // on view INSTEAD OF triggers, only NEW.*/OLD.* references in WHEN and body).
    if (target_is_table && create_trig->event == TriggerEvent::Update) {
      for (const SourceSpan col_span : create_trig->update_columns) {
        auto cname = DequoteIdent(trig_tree, col_span);
        const bool exists = cname.has_value() &&
                            std::ranges::any_of(dummy_row.column_names, [&](const std::string& c) {
                              return CatalogNamesEqual(c, *cname);
                            });
        if (!exists) {
          return std::unexpected(
              AlterError(ErrorCode::Generic,
                         trig_err + ": no such column: " + (cname.has_value() ? *cname : "")));
        }
      }
    }

    const bool has_old = create_trig->event != TriggerEvent::Insert;
    const bool has_new = create_trig->event != TriggerEvent::Delete;
    const TriggerBindContext trig_ctx{
        .old_row = has_old ? &dummy_row : nullptr,
        .new_row = has_new ? &dummy_row : nullptr,
    };

    if (create_trig->when.has_value()) {
      const std::string when_sql =
          "SELECT 1 WHERE " +
          std::string{SliceSpan(trig_tree, trig_tree.expression(*create_trig->when).span)};
      if (auto ok = BindProbeSql(when_sql, reloaded, bind_opts, &trig_ctx, trig_err, registrations);
          !ok.has_value()) {
        return ok;
      }
    }

    for (const TriggerBodyStatement& body_stmt : create_trig->body) {
      if (auto ok = ValidateTriggerBodyStatement(trig_tree, body_stmt, reloaded, bind_opts,
                                                 trig_ctx, trig_err, registrations);
          !ok.has_value()) {
        return ok;
      }
    }
  }

  return {};
}

[[nodiscard]] Result<bool> IsTableEmpty(BtreeDatabase& database, const CatalogSnapshot& catalog,
                                        TableId table_id,
                                        const SessionRegistrationSnapshot* registrations) {
  const CatalogTable& table = catalog.table(table_id);
  if (!table.without_rowid) {
    auto cursor = TableBtreeCursor::Open(database, PageNumber{table.root_page.value});
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto first = cursor->First();
    if (!first.has_value()) {
      return std::unexpected(std::move(first.error()));
    }
    return !(*first);
  }
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        AlterError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  auto comp_info = BuildWithoutRowIdComparisonInfo(pk_idx, registrations);
  if (!comp_info.has_value()) {
    return std::unexpected(std::move(comp_info.error()));
  }
  auto cursor =
      IndexBtreeCursor::Open(database, PageNumber{pk_idx.root_page.value}, std::move(*comp_info));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto first = cursor->First();
  if (!first.has_value()) {
    return std::unexpected(std::move(first.error()));
  }
  return !(*first);
}

[[nodiscard]] Status UpdateSqliteSequenceTableName(BtreeDatabase& database,
                                                   TransactionWriter& writer,
                                                   const CatalogSnapshot& catalog,
                                                   const RenameTableSpec& spec,
                                                   const RecordCodecOptions& record_options) {
  const auto tid = catalog.FindTable("sqlite_sequence");
  if (!tid.has_value()) {
    return {};
  }
  const CatalogTable& tbl = catalog.table(*tid);
  if (tbl.without_rowid || tbl.root_page.value == 0U) {
    return {};
  }
  auto cursor = TableBtreeCursor::Open(database, PageNumber{tbl.root_page.value});
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  std::vector<std::pair<std::int64_t, ByteBuffer>> updates;
  while (*positioned) {
    auto rid = cursor->rowid();
    if (!rid.has_value()) {
      return std::unexpected(std::move(rid.error()));
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto decoded = DecodeRecord(payload->view(), record_options);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    if (!decoded->empty()) {
      if (const auto tv = (*decoded)[0].text_value();
          tv.has_value() && tv->bytes() == spec.old_table) {
        (*decoded)[0] = SqlValue::Text(std::string{spec.new_table});
        auto encoded = EncodeRecord(*decoded, record_options);
        if (!encoded.has_value()) {
          return std::unexpected(std::move(encoded.error()));
        }
        updates.emplace_back(*rid, std::move(*encoded));
      }
    }
    positioned = cursor->Next();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
  }
  if (updates.empty()) {
    return {};
  }
  auto table_writer = writer.OpenTableBtree(PageNumber{tbl.root_page.value});
  if (!table_writer.has_value()) {
    return std::unexpected(std::move(table_writer.error()));
  }
  for (const auto& [rid, buf] : updates) {
    if (auto ins = table_writer->Insert(rid, buf.view(), BtreeInsertMode::Replace);
        !ins.has_value()) {
      return std::unexpected(std::move(ins.error()));
    }
  }
  return {};
}

// ============================================================================
// Execute the 4 ALTER TABLE Actions
// ============================================================================

[[nodiscard]] Status ExecuteAlterRenameTable(const BoundAlterTable& alter,
                                             const AlterTableExecutionContext& ctx,
                                             std::uint64_t next_generation,
                                             const RecordCodecOptions& record_options) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }
  auto rows = ReadAllSchemaRows(*ctx.database, record_options);
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  const RenameTableSpec spec{
      .old_table = alter.table_name,
      .new_table = alter.new_table_name,
      .force_quote_new = alter.quote_new_table_name,
  };
  const std::string old_auto_prefix = "sqlite_autoindex_" + alter.table_name + "_";
  const std::string new_auto_prefix = "sqlite_autoindex_" + alter.new_table_name + "_";

  for (SchemaRow& row : *rows) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return ok;
    }
    if (CatalogNamesEqual(row.type, "index") && CatalogNamesEqual(row.tbl_name, alter.table_name) &&
        !row.sql.has_value()) {
      row.tbl_name = alter.new_table_name;
      if (row.name.size() > old_auto_prefix.size() &&
          CatalogNamesEqual(std::string_view{row.name}.substr(0U, old_auto_prefix.size()),
                            old_auto_prefix)) {
        row.name = new_auto_prefix + row.name.substr(old_auto_prefix.size());
      }
      row.modified = true;
      continue;
    }
    if (HasSqliteInternalPrefix(row.name)) {
      continue;
    }
    if (row.sql.has_value()) {
      const bool needs_sql_scan = !CatalogNamesEqual(row.type, "index") ||
                                  CatalogNamesEqual(row.tbl_name, alter.table_name);
      if (needs_sql_scan) {
        auto updated_sql = RewriteSqlForRenameTable(row, spec);
        if (!updated_sql.has_value()) {
          return std::unexpected(std::move(updated_sql.error()));
        }
        if (updated_sql->has_value()) {
          row.sql = std::move(**updated_sql);
          row.modified = true;
        }
      }
    }
    if (CatalogNamesEqual(row.tbl_name, alter.table_name) &&
        (CatalogNamesEqual(row.type, "table") || CatalogNamesEqual(row.type, "index") ||
         CatalogNamesEqual(row.type, "trigger"))) {
      row.tbl_name = alter.new_table_name;
      if (CatalogNamesEqual(row.type, "table")) {
        row.name = alter.new_table_name;
      }
      row.modified = true;
    }
  }

  if (auto written = WriteModifiedSchemaRows(*ctx.writer, *rows, record_options);
      !written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  // Note: SQLite 3.54.0 updates sqlite_sequence on RENAME TO and intentionally leaves sqlite_stat1
  // untouched.
  if (auto seq = UpdateSqliteSequenceTableName(*ctx.database, *ctx.writer, *ctx.current_catalog,
                                               spec, record_options);
      !seq.has_value()) {
    return std::unexpected(std::move(seq.error()));
  }
  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  // SQLite RENAME TO validates schema with DQS allowed (bNoDQS = 0).
  return ValidateReloadedSchema(*ctx.database, next_generation, "after rename", false,
                                ctx.registrations);
}

[[nodiscard]] Status ExecuteAlterRenameColumn(const BoundAlterTable& alter,
                                              const AlterTableExecutionContext& ctx,
                                              std::uint64_t next_generation,
                                              const RecordCodecOptions& record_options) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }
  auto rows = ReadAllSchemaRows(*ctx.database, record_options);
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  if (auto fixed = FixSchemaDoubleQuotedStrings(*rows, ctx.current_catalog, ctx.registrations);
      !fixed.has_value()) {
    return std::unexpected(std::move(fixed.error()));
  }
  const RenameColumnSpec spec{
      .target_table = alter.table_name,
      .old_col = alter.old_column_name,
      .new_col = alter.new_column_name,
      .force_quote_new = alter.quote_new_column_name,
  };

  for (SchemaRow& row : *rows) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return ok;
    }
    if (HasSqliteInternalPrefix(row.name) || !row.sql.has_value()) {
      continue;
    }
    if (CatalogNamesEqual(row.type, "index") &&
        !CatalogNamesEqual(row.tbl_name, alter.table_name)) {
      continue;
    }
    auto updated_sql = RewriteSqlForRenameColumn(row, *ctx.current_catalog, spec);
    if (!updated_sql.has_value()) {
      return std::unexpected(std::move(updated_sql.error()));
    }
    if (updated_sql->has_value()) {
      row.sql = std::move(**updated_sql);
      row.modified = true;
    }
  }

  if (auto written = WriteModifiedSchemaRows(*ctx.writer, *rows, record_options);
      !written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  return ValidateReloadedSchema(*ctx.database, next_generation, "after rename", true,
                                ctx.registrations);
}

[[nodiscard]] Status ExecuteAlterAddColumn(const BoundAlterTable& alter,
                                           const AlterTableExecutionContext& ctx,
                                           std::uint64_t next_generation) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }
  auto is_empty =
      IsTableEmpty(*ctx.database, *ctx.current_catalog, alter.table_id, ctx.registrations);
  if (!is_empty.has_value()) {
    return std::unexpected(std::move(is_empty.error()));
  }
  if (!(*is_empty)) {
    if (alter.add_fk_non_null_default && ctx.foreign_keys) {
      return std::unexpected(AlterError(
          ErrorCode::Generic, "Cannot add a REFERENCES column with non-NULL default value"));
    }
    if (alter.add_requires_empty_table) {
      return std::unexpected(AlterError(ErrorCode::Generic, alter.add_non_empty_error));
    }
  }

  // SQLite upgrades schema_format < 3 to 3 on ADD COLUMN (preserving < 4 for legacy DESC indexes).
  std::uint32_t effective_schema_format = ctx.schema_format;
  if (effective_schema_format < 3U) {
    if (auto upgraded = ctx.writer->EnsureMinimumSchemaFormat(DatabaseSchemaFormat::Three);
        !upgraded.has_value()) {
      return std::unexpected(std::move(upgraded.error()));
    }
    effective_schema_format = 3U;
  }
  auto record_options = RecordOptionsForSchemaFormat(effective_schema_format);
  if (!record_options.has_value()) {
    return std::unexpected(std::move(record_options.error()));
  }

  auto rows = ReadAllSchemaRows(*ctx.database, *record_options);
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  bool found = false;
  for (SchemaRow& row : *rows) {
    if (!CatalogNamesEqual(row.type, "table") || !CatalogNamesEqual(row.name, alter.table_name) ||
        !row.sql.has_value()) {
      continue;
    }
    auto parsed =
        ParseAlterSql(Utf8View{*row.sql}, "cannot parse existing CREATE TABLE definition");
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    const auto* create_tbl = std::get_if<CreateTableStatement>(&parsed->statement());
    if (create_tbl == nullptr || create_tbl->columns.empty()) {
      return std::unexpected(
          AlterError(ErrorCode::Corruption, "existing table definition has no columns"));
    }
    const std::size_t insert_pos = create_tbl->columns.back().span.end().value();
    std::string updated_sql = *row.sql;
    updated_sql.insert(insert_pos, ", " + alter.column_def_sql);
    row.sql = std::move(updated_sql);
    row.modified = true;
    found = true;
    break;
  }
  if (!found) {
    return std::unexpected(AlterError(ErrorCode::Generic, "no such table: " + alter.table_name));
  }

  if (auto written = WriteModifiedSchemaRows(*ctx.writer, *rows, *record_options);
      !written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }

  auto reloaded = LoadCatalog(*ctx.database, CatalogLoadOptions{.generation = next_generation});
  if (!reloaded.has_value()) {
    return std::unexpected(AlterError(ErrorCode::Generic, std::string{reloaded.error().message()}));
  }

  if (!(*is_empty) && alter.add_needs_row_check) {
    const auto new_tid = (*reloaded)->FindTable(alter.table_name);
    if (!new_tid.has_value()) {
      return std::unexpected(AlterError(ErrorCode::Internal, "altered table missing after reload"));
    }
    const CatalogTable& new_tbl = (*reloaded)->table(*new_tid);
    const CatalogColumn& new_col = new_tbl.columns.back();

    // 1. STRICT type check on existing rows (O(1) memory via count(<col>)).
    if (new_tbl.strict && new_col.declared_type.has_value() &&
        !CatalogNamesEqual(*new_col.declared_type, "ANY")) {
      if (new_col.is_virtual()) {
        const std::string check_sql = "SELECT count(" + QuoteIdent(new_col.name) + ") FROM " +
                                      QualifiedTargetSql(**reloaded, new_tbl.name);
        auto res =
            RunReadOnlyQuery(*reloaded, next_generation, *ctx.database, ctx.temporary_storage,
                             ctx.interrupted, check_sql, {}, ctx.registrations);
        if (!res.has_value()) {
          return std::unexpected(std::move(res.error()));
        }
      } else if (new_col.missing_record_value != nullptr &&
                 new_col.missing_record_value->type() != SqlValueType::Null) {
        std::vector<SqlValue> probe(new_tbl.columns.size());
        probe.back() = new_col.missing_record_value->Clone();
        if (const auto strict_ok = trigger_internal::CheckStrictRowTypes(new_tbl, probe);
            !strict_ok.has_value()) {
          return std::unexpected(AlterError(ErrorCode::Constraint, "type mismatch on DEFAULT"));
        }
      }
    }

    // 2. NOT NULL on added VIRTUAL generated column.
    if (new_col.is_virtual() && new_col.effective_not_null_conflict.has_value()) {
      const std::string nn_sql = "SELECT 1 FROM " + QualifiedTargetSql(**reloaded, new_tbl.name) +
                                 " WHERE " + QuoteIdent(new_col.name) + " IS NULL LIMIT 1";
      auto res = RunReadOnlyQuery(*reloaded, next_generation, *ctx.database, ctx.temporary_storage,
                                  ctx.interrupted, nn_sql, {}, ctx.registrations);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      if (!res->rows.empty()) {
        return std::unexpected(
            AlterError(ErrorCode::Constraint,
                       "NOT NULL constraint failed: " + new_tbl.name + "." + new_col.name));
      }
    }

    // 3. CHECK constraints.
    for (const SchemaExpression& check_expr : new_tbl.check_constraints) {
      const SyntaxTree& def_tree = (*reloaded)->definition(check_expr.definition);
      const std::string_view expr_sql =
          SliceSpan(def_tree, def_tree.expression(check_expr.expression).span);
      const std::string ck_sql = "SELECT 1 FROM " + QualifiedTargetSql(**reloaded, new_tbl.name) +
                                 " WHERE NOT (" + std::string{expr_sql} + ") LIMIT 1";
      auto res = RunReadOnlyQuery(*reloaded, next_generation, *ctx.database, ctx.temporary_storage,
                                  ctx.interrupted, ck_sql, {}, ctx.registrations);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      if (!res->rows.empty()) {
        return std::unexpected(AlterError(ErrorCode::Constraint, "CHECK constraint failed"));
      }
    }
  }

  return {};
}

[[nodiscard]] Status RewriteTableRowsForDropColumn(
    const BoundAlterTable& alter, BtreeDatabase& database, TransactionWriter& writer,
    const CatalogSnapshot& old_catalog, const RecordCodecOptions& record_options,
    const std::atomic<bool>* interrupted, const SessionRegistrationSnapshot* registrations) {
  if (alter.drop_is_virtual) {
    return {};
  }
  const CatalogTable& old_tbl = old_catalog.table(alter.table_id);
  if (!old_tbl.without_rowid) {
    if (!alter.drop_storage_index.has_value()) {
      return {};
    }
    auto table_writer = writer.OpenTableBtree(PageNumber{old_tbl.root_page.value});
    if (!table_writer.has_value()) {
      return std::unexpected(std::move(table_writer.error()));
    }
    auto cursor = table_writer->OpenMutationCursor();
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    std::vector<SqlValue> rebuilt;
    rebuilt.reserve(old_tbl.columns.size());
    while (*positioned) {
      if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
        return ok;
      }
      auto pview = cursor->payload();
      if (!pview.has_value()) {
        return std::unexpected(std::move(pview.error()));
      }
      ByteBuffer payload_copy;
      ByteView payload_bytes = pview->local_bytes();
      if (!pview->is_fully_local()) {
        payload_copy = ByteBuffer{pview->size()};
        if (auto read_ok = cursor->ReadPayload(ByteOffset{0U}, payload_copy.mutable_view());
            !read_ok.has_value()) {
          return std::unexpected(std::move(read_ok.error()));
        }
        payload_bytes = payload_copy.view();
      }
      auto decoded = DecodeRecord(payload_bytes, record_options);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      // Rebuild across ALL remaining non-virtual columns, materializing missing_record_value for
      // short records created by earlier ADD COLUMN (so dropping the only stored field never
      // produces a 0-field record).
      rebuilt.clear();
      for (std::size_t c = 0U; c < old_tbl.columns.size(); ++c) {
        if (c == alter.drop_column_index) {
          continue;
        }
        const CatalogColumn& col = old_tbl.columns[c];
        if (col.is_virtual()) {
          continue;
        }
        const bool is_ipk = old_tbl.rowid_alias.has_value() && old_tbl.rowid_alias->value == c;
        if (!is_ipk && col.storage_index.has_value() && *col.storage_index < decoded->size()) {
          rebuilt.push_back((*decoded)[*col.storage_index].Clone());
        } else if (!is_ipk && col.missing_record_value != nullptr) {
          rebuilt.push_back(col.missing_record_value->Clone());
        } else {
          rebuilt.emplace_back();
        }
      }
      auto encoded = EncodeRecord(rebuilt, record_options);
      if (!encoded.has_value()) {
        return std::unexpected(std::move(encoded.error()));
      }
      if (auto replaced = cursor->ReplaceCurrent(encoded->view()); !replaced.has_value()) {
        return std::unexpected(std::move(replaced.error()));
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        return std::unexpected(std::move(positioned.error()));
      }
    }
    return {};
  }

  // WITHOUT ROWID table: rebuild non-PK non-virtual payload fields in PK index B-tree.
  const auto pk_id = old_catalog.primary_key_index(alter.table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        AlterError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = old_catalog.index(*pk_id);
  std::optional<std::size_t> drop_field_idx;
  for (std::size_t t = pk_idx.key_term_count; t < pk_idx.terms.size(); ++t) {
    if (const auto* cid = std::get_if<ColumnId>(&pk_idx.terms[t].target);
        cid != nullptr && cid->value == alter.drop_column_index) {
      drop_field_idx = t;
      break;
    }
  }
  if (!drop_field_idx.has_value()) {
    return {};
  }

  auto cursor_comp_info = BuildWithoutRowIdComparisonInfo(pk_idx, registrations);
  if (!cursor_comp_info.has_value()) {
    return std::unexpected(std::move(cursor_comp_info.error()));
  }
  auto cursor = IndexBtreeCursor::Open(database, PageNumber{pk_idx.root_page.value},
                                       std::move(*cursor_comp_info));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  std::vector<ByteBuffer> updates;
  std::vector<SqlValue> rebuilt;
  rebuilt.reserve(pk_idx.terms.size());
  while (*positioned) {
    if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
      return ok;
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      return std::unexpected(std::move(payload.error()));
    }
    auto decoded = DecodeRecord(payload->view(), record_options);
    if (!decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    rebuilt.clear();
    for (std::size_t t = 0U; t < pk_idx.terms.size(); ++t) {
      if (t == *drop_field_idx) {
        continue;
      }
      if (t < decoded->size()) {
        rebuilt.push_back((*decoded)[t].Clone());
      } else if (const auto* cid = std::get_if<ColumnId>(&pk_idx.terms[t].target);
                 cid != nullptr && cid->value < old_tbl.columns.size() &&
                 old_tbl.columns[cid->value].missing_record_value != nullptr) {
        rebuilt.push_back(old_tbl.columns[cid->value].missing_record_value->Clone());
      } else {
        rebuilt.emplace_back();
      }
    }
    auto encoded = EncodeRecord(rebuilt, record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    updates.push_back(std::move(*encoded));
    positioned = cursor->Next();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
  }
  if (updates.empty()) {
    return {};
  }
  auto comp_info = BuildWithoutRowIdComparisonInfo(pk_idx, registrations);
  if (!comp_info.has_value()) {
    return std::unexpected(std::move(comp_info.error()));
  }
  auto idx_writer =
      writer.OpenIndexBtree(PageNumber{pk_idx.root_page.value}, std::move(*comp_info));
  if (!idx_writer.has_value()) {
    return std::unexpected(std::move(idx_writer.error()));
  }
  for (const ByteBuffer& buf : updates) {
    if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
      return ok;
    }
    if (auto rep = idx_writer->ReplaceEncoded(buf.view()); !rep.has_value()) {
      return std::unexpected(std::move(rep.error()));
    }
  }
  return {};
}

[[nodiscard]] Status ExecuteAlterDropColumn(const BoundAlterTable& alter, BtreeDatabase& database,
                                            TransactionWriter& writer,
                                            const CatalogSnapshotPtr& old_catalog,
                                            std::uint64_t next_generation,
                                            const RecordCodecOptions& record_options,
                                            const std::atomic<bool>* interrupted,
                                            const SessionRegistrationSnapshot* registrations) {
  if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
    return ok;
  }
  auto rows = ReadAllSchemaRows(database, record_options);
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  if (auto fixed = FixSchemaDoubleQuotedStrings(*rows, old_catalog, registrations);
      !fixed.has_value()) {
    return std::unexpected(std::move(fixed.error()));
  }
  bool found = false;
  for (SchemaRow& row : *rows) {
    if (!CatalogNamesEqual(row.type, "table") || !CatalogNamesEqual(row.name, alter.table_name) ||
        !row.sql.has_value()) {
      continue;
    }
    auto parsed =
        ParseAlterSql(Utf8View{*row.sql}, "cannot parse existing CREATE TABLE definition");
    if (!parsed.has_value()) {
      return std::unexpected(std::move(parsed.error()));
    }
    const auto* create_tbl = std::get_if<CreateTableStatement>(&parsed->statement());
    if (create_tbl == nullptr || alter.drop_column_index >= create_tbl->columns.size() ||
        create_tbl->columns.size() <= 1U) {
      return std::unexpected(
          AlterError(ErrorCode::Corruption, "existing table definition column index out of range"));
    }
    std::size_t erase_begin = 0U;
    std::size_t erase_end = 0U;
    if (alter.drop_column_index + 1U < create_tbl->columns.size()) {
      erase_begin = create_tbl->columns[alter.drop_column_index].span.begin().value();
      erase_end = create_tbl->columns[alter.drop_column_index + 1U].span.begin().value();
    } else {
      const std::size_t prev_end =
          create_tbl->columns[alter.drop_column_index - 1U].span.end().value();
      const std::size_t col_begin =
          create_tbl->columns[alter.drop_column_index].span.begin().value();
      const std::string_view between =
          std::string_view{*row.sql}.substr(prev_end, col_begin - prev_end);
      Lexer lexer(Utf8View{between});
      std::optional<std::size_t> comma_offset;
      while (true) {
        const Token tok = lexer.Next();
        if (tok.kind == TokenKind::Comma) {
          comma_offset = prev_end + tok.span.begin().value();
          break;
        }
        if (tok.kind == TokenKind::EndOfInput || tok.kind == TokenKind::Illegal) {
          break;
        }
      }
      if (!comma_offset.has_value()) {
        return std::unexpected(
            AlterError(ErrorCode::Corruption, "missing comma before dropped column"));
      }
      erase_begin = *comma_offset;
      erase_end = create_tbl->columns[alter.drop_column_index].span.end().value();
    }
    std::string updated_sql = *row.sql;
    updated_sql.erase(erase_begin, erase_end - erase_begin);
    row.sql = std::move(updated_sql);
    row.modified = true;
    found = true;
    break;
  }
  if (!found) {
    return std::unexpected(AlterError(ErrorCode::Generic, "no such table: " + alter.table_name));
  }

  if (auto written = WriteModifiedSchemaRows(writer, *rows, record_options); !written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  if (auto cookie = writer.IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  if (auto valid = ValidateReloadedSchema(database, next_generation, "after drop column", true,
                                          registrations);
      !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return RewriteTableRowsForDropColumn(alter, database, writer, *old_catalog, record_options,
                                       interrupted, registrations);
}

}  // namespace

Status ExecuteAlterTable(const BoundAlterTable& alter, const AlterTableExecutionContext& ctx) {
  if (ctx.database == nullptr || ctx.writer == nullptr || ctx.current_catalog == nullptr) {
    return std::unexpected(
        AlterError(ErrorCode::Internal, "ALTER TABLE requires database, writer, and catalog"));
  }
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }
  const std::uint64_t next_generation = ctx.catalog_generation + 1U;
  if (alter.kind == BoundAlterTableKind::AddColumn) {
    return ExecuteAlterAddColumn(alter, ctx, next_generation);
  }
  auto record_options = RecordOptionsForSchemaFormat(ctx.schema_format);
  if (!record_options.has_value()) {
    return std::unexpected(std::move(record_options.error()));
  }
  switch (alter.kind) {
    case BoundAlterTableKind::RenameTable:
      return ExecuteAlterRenameTable(alter, ctx, next_generation, *record_options);
    case BoundAlterTableKind::RenameColumn:
      return ExecuteAlterRenameColumn(alter, ctx, next_generation, *record_options);
    case BoundAlterTableKind::DropColumn:
      return ExecuteAlterDropColumn(alter, *ctx.database, *ctx.writer, ctx.current_catalog,
                                    next_generation, *record_options, ctx.interrupted,
                                    ctx.registrations);
    case BoundAlterTableKind::AddColumn:
      break;
  }
  return std::unexpected(AlterError(ErrorCode::Internal, "unknown ALTER TABLE action"));
}

}  // namespace modern_sqlite::session_detail
