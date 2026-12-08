#include "write_session_triggers.hpp"

#include <algorithm>
#include <array>
#include <charconv>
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

#include "../syntax/token_text.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "session_sql_runner.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail {
namespace trigger_internal {

[[nodiscard]] Error TriggerError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] std::string QuoteIdent(std::string_view name) {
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
}

[[nodiscard]] std::string QualifiedTargetSql(const CatalogSnapshot& catalog,
                                             std::string_view name) {
  return QuoteIdent(catalog.schema_name()) + "." + QuoteIdent(name);
}

[[nodiscard]] std::string QualifiedTableSql(const CatalogSnapshot& catalog,
                                            const CatalogTable& table) {
  if (table.database_index != kMainDatabaseIndex && !table.schema_name.empty()) {
    return QuoteIdent(table.schema_name) + "." + QuoteIdent(table.name);
  }
  return QualifiedTargetSql(catalog, table.name);
}

[[nodiscard]] RowKey CloneRowKey(const RowKey& src) {
  return RowKey{
      .rowid = src.rowid,
      .pk_values = CloneValues(src.pk_values),
      .is_without_rowid = src.is_without_rowid,
  };
}

[[nodiscard]] std::string_view SliceSpan(const SyntaxTree& tree, SourceSpan span) noexcept {
  const std::string_view src = tree.source().bytes();
  if (span.begin().value() > src.size() || span.end().value() > src.size() ||
      span.end().value() < span.begin().value() || span.length().value() == 0U) {
    return {};
  }
  return {src.data() + span.begin().value(), span.length().value()};
}

[[nodiscard]] Result<std::string> DequoteIdent(const SyntaxTree& tree, SourceSpan span) {
  const std::string_view text = SliceSpan(tree, span);
  auto decoded = internal::DequoteSqlToken(text);
  if (!decoded.has_value()) {
    return std::unexpected(TriggerError(ErrorCode::Generic, "invalid SQL identifier"));
  }
  return std::move(*decoded);
}

[[nodiscard]] bool IsRowIdAliasName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "rowid") || CatalogNamesEqual(name, "_rowid_") ||
         CatalogNamesEqual(name, "oid");
}

[[nodiscard]] std::string_view ConflictPrefix(ConflictAction action) noexcept {
  switch (action) {
    case ConflictAction::Default:
      return {};
    case ConflictAction::Rollback:
      return "OR ROLLBACK ";
    case ConflictAction::Abort:
      return "OR ABORT ";
    case ConflictAction::Fail:
      return "OR FAIL ";
    case ConflictAction::Ignore:
      return "OR IGNORE ";
    case ConflictAction::Replace:
      return "OR REPLACE ";
  }
  return {};
}

// Returns std::nullopt if all three implicit rowid names are shadowed by real columns.
[[nodiscard]] std::optional<std::string> RowIdReferenceForTable(const CatalogTable& table) {
  if (table.rowid_alias.has_value()) {
    return QuoteIdent(table.columns[table.rowid_alias->value].name);
  }
  for (const std::string_view candidate : {"_rowid_", "rowid", "oid"}) {
    bool collides = false;
    for (const CatalogColumn& col : table.columns) {
      if (CatalogNamesEqual(col.name, candidate)) {
        collides = true;
        break;
      }
    }
    if (!collides) {
      return std::string{candidate};
    }
  }
  return std::nullopt;
}

[[nodiscard]] bool TableHasReplaceConstraint(const CatalogSnapshot& catalog, TableId table_id,
                                             const CatalogTable& table) noexcept {
  if (table.rowid_primary_key_conflict == ConflictAction::Replace) {
    return true;
  }
  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    if (idx.unique && idx.conflict_action == ConflictAction::Replace) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool TableHasVirtualColumnIndex(const CatalogSnapshot& catalog, TableId table_id,
                                              const CatalogTable& table) noexcept {
  if (!table.has_virtual_columns) {
    return false;
  }
  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      if (const auto* col_id = std::get_if<ColumnId>(&idx.terms[t].target);
          col_id != nullptr && col_id->value < table.columns.size() &&
          table.columns[col_id->value].is_virtual()) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool TableHasAnyTriggerFor(const CatalogSnapshot& catalog,
                                         std::string_view target_name, TriggerEvent event,
                                         bool check_instead_of,
                                         std::span<const std::string> updated_columns,
                                         SchemaScope target_scope) {
  for (const CatalogTrigger& trigger : catalog.triggers()) {
    if (trigger.target_scope != target_scope ||
        !CatalogNamesEqual(trigger.target_name, target_name) || trigger.event != event) {
      continue;
    }
    const bool timing_match = check_instead_of ? (trigger.timing == TriggerTiming::InsteadOf)
                                               : (trigger.timing != TriggerTiming::InsteadOf);
    if (!timing_match) {
      continue;
    }
    if (event == TriggerEvent::Update && !trigger.update_columns.empty() &&
        !updated_columns.empty()) {
      bool any_col = false;
      for (const std::string& trig_col : trigger.update_columns) {
        for (const std::string& upd_col : updated_columns) {
          if (CatalogNamesEqual(trig_col, upd_col)) {
            any_col = true;
            break;
          }
        }
        if (any_col) {
          break;
        }
      }
      if (!any_col) {
        continue;
      }
    }
    return true;
  }
  return false;
}

[[nodiscard]] std::vector<TriggerId> CollectMatchingTriggersLifo(
    const CatalogSnapshot& catalog, std::string_view target_name, TriggerTiming timing,
    TriggerEvent event, std::span<const std::string> updated_columns, SchemaScope target_scope) {
  std::vector<TriggerId> matched;
  const auto triggers = catalog.triggers();
  const auto trigger_matches = [&](const CatalogTrigger& trigger) -> bool {
    if (trigger.target_scope != target_scope ||
        !CatalogNamesEqual(trigger.target_name, target_name) || trigger.timing != timing ||
        trigger.event != event) {
      return false;
    }
    if (event == TriggerEvent::Update && !trigger.update_columns.empty()) {
      bool any_col = false;
      for (const std::string& trig_col : trigger.update_columns) {
        for (const std::string& upd_col : updated_columns) {
          if (CatalogNamesEqual(trig_col, upd_col)) {
            any_col = true;
            break;
          }
        }
        if (any_col) {
          break;
        }
      }
      if (!any_col) {
        return false;
      }
    }
    return true;
  };
  // SQLite fires TEMP triggers first (FIFO creation order), followed by MAIN triggers (LIFO).
  for (std::size_t i = 0; i < triggers.size(); ++i) {
    if (triggers[i].scope == SchemaScope::Temp && trigger_matches(triggers[i])) {
      matched.push_back(TriggerId{i});
    }
  }
  for (std::size_t idx = triggers.size(); idx > 0U; --idx) {
    const std::size_t i = idx - 1U;
    if (triggers[i].scope == SchemaScope::Main && trigger_matches(triggers[i])) {
      matched.push_back(TriggerId{i});
    }
  }
  return matched;
}

[[nodiscard]] std::string RewriteSpanWithIndexedParams(
    std::string_view full_sql, std::span<const TriggeredParameterOccurrence> occurrences,
    SourceSpan slice) {
  const std::size_t begin = slice.begin().value();
  const std::size_t end = slice.end().value();
  if (begin > full_sql.size() || end > full_sql.size() || end < begin) {
    return {};
  }
  std::string out;
  out.reserve(end - begin + 16U);
  std::size_t cursor = begin;
  for (const TriggeredParameterOccurrence& occ : occurrences) {
    const std::size_t ob = occ.span.begin().value();
    const std::size_t oe = occ.span.end().value();
    if (ob < begin || oe > end) {
      continue;
    }
    if (ob > cursor) {
      out.append(full_sql.substr(cursor, ob - cursor));
    }
    out.push_back('?');
    out.append(std::to_string(occ.index));
    cursor = oe;
  }
  if (cursor < end) {
    out.append(full_sql.substr(cursor, end - cursor));
  }
  return out;
}

[[nodiscard]] std::optional<std::int64_t> LosslessRowIdValue(const SqlValue& value) {
  if (value.type() == SqlValueType::Integer) {
    return value.integer_value();
  }
  if (const auto rv = value.real_value(); rv.has_value()) {
    const double d = *rv;
    if (d >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
        d < 9223372036854775808.0) {
      const auto i = static_cast<std::int64_t>(d);
      if (static_cast<double>(i) == d) {
        return i;
      }
    }
  }
  if (value.type() == SqlValueType::Text) {
    const SqlValue coerced = ApplyAffinity(value.Clone(), TypeAffinity::Integer);
    if (coerced.type() == SqlValueType::Integer) {
      return coerced.integer_value();
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::vector<SqlValue> CloneValues(std::span<const SqlValue> values) {
  std::vector<SqlValue> copy;
  copy.reserve(values.size());
  for (const SqlValue& v : values) {
    copy.push_back(v.Clone());
  }
  return copy;
}

[[nodiscard]] TriggerRowValues CloneTriggerRow(const TriggerRowValues& src) {
  return TriggerRowValues{
      .column_names = src.column_names,
      .column_affinities = src.column_affinities,
      .column_collations = src.column_collations,
      .rowid_alias = src.rowid_alias,
      .has_rowid = src.has_rowid,
      .values = CloneValues(src.values),
      .rowid = src.rowid,
  };
}

std::expected<TriggeredExecutionOutcome, TriggeredExecutionFailure> TriggerExecutor::RunTopLevel(
    const TriggeredMutation& mutation, std::span<const SqlValue> bound_parameters) {
  auto parsed = ParseOne(Utf8View{mutation.sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Internal, "unable to reparse triggered statement")));
  }
  auto pushed = PushDmlFrame(mutation.sql, std::move(*parsed->tree), mutation.parameter_occurrences,
                             bound_parameters, nullptr, true);
  if (!pushed.has_value()) {
    return std::unexpected(std::move(pushed.error()));
  }
  auto drained = RunFrameLoop();
  if (!drained.has_value()) {
    auto fail = std::move(drained.error());
    if (fail.action == VmFailureAction::Fail) {
      if (ctx_.foreign_keys && immediate_fk_violations_ != 0) {
        return std::unexpected(
            MakeFailure(TriggerError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"),
                        VmFailureAction::Abort));
      }
      fail.delta_deferred_fk = delta_deferred_fk_;
      fail.delta_deferred_imm_fk = delta_deferred_imm_fk_;
    }
    return std::unexpected(std::move(fail));
  }
  if (ctx_.foreign_keys && immediate_fk_violations_ != 0) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"),
                    VmFailureAction::Abort));
  }
  return TriggeredExecutionOutcome{
      .top_level_changes = top_level_changes_,
      .last_insert_rowid = top_level_last_insert_rowid_,
      .delta_deferred_fk = delta_deferred_fk_,
      .delta_deferred_imm_fk = delta_deferred_imm_fk_,
      .returning_rows = std::move(returning_rows_),
  };
}

TriggeredExecutionFailure TriggerExecutor::MakeFailure(
    Error err, VmFailureAction action, std::optional<std::uint64_t> override_changes,
    std::optional<std::int64_t> override_lid) const {
  return TriggeredExecutionFailure{
      .error = std::move(err),
      .action = action,
      .partial_changes = override_changes.value_or(top_level_changes_),
      .last_insert_rowid = override_lid.has_value() ? override_lid : top_level_last_insert_rowid_,
  };
}

TriggerRowValues TriggerExecutor::MakeTableTriggerRow(const CatalogTable& table,
                                                      std::vector<SqlValue> values,
                                                      std::int64_t rowid) const {
  TriggerRowValues row;
  row.column_names.reserve(table.columns.size());
  row.column_affinities.reserve(table.columns.size());
  row.column_collations.reserve(table.columns.size());
  for (const CatalogColumn& col : table.columns) {
    row.column_names.push_back(col.name);
    row.column_affinities.push_back(col.affinity);
    row.column_collations.push_back(col.collation_name);
  }
  if (table.rowid_alias.has_value()) {
    row.rowid_alias = table.rowid_alias->value;
  }
  row.has_rowid = !table.without_rowid;
  row.values = std::move(values);
  row.rowid = rowid;
  return row;
}

TriggerRowValues TriggerExecutor::MakeViewTriggerRow(std::span<const std::string> col_names,
                                                     std::vector<SqlValue> values) const {
  TriggerRowValues row;
  row.column_names.reserve(col_names.size());
  row.column_affinities.reserve(col_names.size());
  row.column_collations.reserve(col_names.size());
  for (const std::string& col : col_names) {
    row.column_names.push_back(col);
    row.column_affinities.push_back(TypeAffinity::None);
    row.column_collations.emplace_back("BINARY");
  }
  row.has_rowid = false;
  row.values = std::move(values);
  row.rowid = -1;
  return row;
}

std::expected<SubQueryResult, TriggeredExecutionFailure> TriggerExecutor::ExecuteSubSelect(
    std::string_view sql, std::span<const SqlValue> params,
    const TriggerBindContext* trigger_bind_ctx, bool check_authorizer,
    const AuthorizeSelectOptions& auth_opts, bool allow_reverse) {
  const InternalSqlContext sql_ctx{
      .catalog = ctx_.catalog,
      .catalog_generation = ctx_.catalog_generation,
      .database = ctx_.database,
      .writer = ctx_.writer,
      .temporary_storage = ctx_.temporary_storage,
      .interrupted = ctx_.interrupted,
      .registrations = ctx_.registrations,
      .extra_databases = ctx_.extra_databases,
      .trigger_bind_context = trigger_bind_ctx,
      .limits = ctx_.limits,
      .authorizer = ctx_.authorizer,
      .auth_options = auth_opts,
      .vm_limits = ctx_.vm_limits,
      .check_limits = check_authorizer,
      .check_authorizer = check_authorizer,
      .allow_empty_sql = false,
      .reverse_unordered_selects = allow_reverse && ctx_.reverse_unordered_selects,
  };
  auto res = RunInternalQuery(sql_ctx, sql, params);
  if (!res.has_value()) {
    return std::unexpected(MakeFailure(std::move(res.error().error), res.error().action));
  }
  return SubQueryResult{
      .rows = std::move(res->rows),
      .column_names = std::move(res->column_names),
  };
}

std::expected<SubDmlResult, TriggeredExecutionFailure> TriggerExecutor::ExecuteFastPathDml(
    SyntaxTree tree, std::span<const SqlValue> params, const TriggerBindContext* trigger_bind_ctx,
    bool is_top_level, bool check_authorizer, const char* trigger_or_view) {
  const InternalSqlContext sql_ctx{
      .catalog = ctx_.catalog,
      .catalog_generation = ctx_.catalog_generation,
      .database = ctx_.database,
      .writer = ctx_.writer,
      .temporary_storage = ctx_.temporary_storage,
      .interrupted = ctx_.interrupted,
      .registrations = ctx_.registrations,
      .extra_databases = ctx_.extra_databases,
      .trigger_bind_context = trigger_bind_ctx,
      .limits = ctx_.limits,
      .authorizer = ctx_.authorizer,
      .update_hook = suppress_direct_update_hook_ ? nullptr : ctx_.update_hook,
      .auth_options = AuthorizeSelectOptions{.trigger_or_view = trigger_or_view},
      .vm_limits = ctx_.vm_limits,
      .check_limits = check_authorizer,
      .check_authorizer = check_authorizer,
      .allow_empty_sql = false,
      .reverse_unordered_selects = ctx_.reverse_unordered_selects,
  };
  auto res = RunInternalDml(sql_ctx, std::move(tree), params);
  if (!res.has_value()) {
    return std::unexpected(
        MakeFailure(std::move(res.error().error), res.error().action,
                    is_top_level ? std::optional{top_level_changes_ + res.error().partial_changes}
                                 : std::nullopt,
                    is_top_level ? res.error().last_insert_rowid : std::nullopt));
  }
  return SubDmlResult{
      .changes = res->changes,
      .last_insert_rowid = res->last_insert_rowid,
  };
}

std::expected<SubDmlResult, TriggeredExecutionFailure> TriggerExecutor::ExecuteFastPathSql(
    std::string_view sql, std::span<const SqlValue> params,
    const TriggerBindContext* trigger_bind_ctx, bool is_top_level, bool check_authorizer,
    const char* trigger_or_view) {
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Internal, "internal trigger DML failed to parse")));
  }
  return ExecuteFastPathDml(std::move(*parsed->tree), params, trigger_bind_ctx, is_top_level,
                            check_authorizer, trigger_or_view);
}

std::expected<std::vector<SqlValue>, TriggeredExecutionFailure> TriggerExecutor::DecodeTablePayload(
    const CatalogTable& table, std::int64_t rowid, ByteView payload) {
  auto decoded = DecodeRecord(payload);
  if (!decoded.has_value()) {
    return std::unexpected(MakeFailure(std::move(decoded.error())));
  }
  std::vector<SqlValue> vals;
  vals.reserve(table.columns.size());
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    const CatalogColumn& col = table.columns[c];
    if (table.rowid_alias.has_value() && table.rowid_alias->value == c) {
      vals.push_back(SqlValue::Integer(rowid));
    } else if (!col.is_virtual() && col.storage_index.has_value() &&
               *col.storage_index < decoded->size()) {
      SqlValue val = (*decoded)[*col.storage_index].Clone();
      if (col.affinity == TypeAffinity::Real && val.type() == SqlValueType::Integer) {
        if (const auto iv = val.integer_value(); iv.has_value()) {
          val = SqlValue::Real(static_cast<double>(*iv));
        }
      }
      vals.push_back(std::move(val));
    } else if (!col.is_virtual() && col.missing_record_value != nullptr) {
      vals.push_back(col.missing_record_value->Clone());
    } else {
      vals.emplace_back();
    }
  }
  if (table.has_virtual_columns) {
    if (auto gen = ComputeGeneratedColumnsForRow(table, vals, rowid); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
  }
  return vals;
}

BtreeDatabase* TriggerExecutor::DatabaseFor(std::uint16_t database_index) const noexcept {
  if (database_index == kMainDatabaseIndex) {
    return ctx_.database;
  }
  for (const VmAttachedDatabase& extra : ctx_.extra_databases) {
    if (extra.database_index == database_index) {
      return extra.database;
    }
  }
  return nullptr;
}

TransactionWriter* TriggerExecutor::WriterFor(std::uint16_t database_index) const noexcept {
  if (database_index == kMainDatabaseIndex) {
    return ctx_.writer;
  }
  for (const VmAttachedDatabase& extra : ctx_.extra_databases) {
    if (extra.database_index == database_index) {
      return extra.writer;
    }
  }
  return nullptr;
}

RecordCodecOptions TriggerExecutor::RecordOptionsFor(std::uint16_t database_index) const noexcept {
  std::uint32_t fmt = ctx_.schema_format;
  if (database_index != kMainDatabaseIndex) {
    for (const VmAttachedDatabase& extra : ctx_.extra_databases) {
      if (extra.database_index == database_index && extra.pager != nullptr &&
          extra.pager->header() != nullptr) {
        fmt = extra.pager->header()->schema_format();
        break;
      }
    }
  }
  RecordCodecOptions opts{};
  if (fmt >= 1U && fmt <= 4U) {
    opts.schema_format = static_cast<RecordSchemaFormat>(fmt);
  }
  return opts;
}

std::expected<std::optional<std::vector<SqlValue>>, TriggeredExecutionFailure>
TriggerExecutor::ReadTableRowByRowId(const CatalogTable& table, std::int64_t rowid) {
  if (const auto rowid_ref = RowIdReferenceForTable(table); rowid_ref.has_value()) {
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < table.columns.size(); ++i) {
      if (i > 0U) {
        sql.append(", ");
      }
      sql.append(QuoteIdent(table.columns[i].name));
    }
    sql.append(" FROM " + QualifiedTargetSql(*ctx_.catalog, table.name) + " WHERE " + *rowid_ref +
               " = " + std::to_string(rowid));
    auto res = ExecuteSubSelect(sql, {}, nullptr);
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    if (res->rows.empty()) {
      return std::nullopt;
    }
    return std::move(res->rows[0]);
  }
  // Fallback when all three implicit rowid aliases are shadowed by user columns.
  auto cursor = TableBtreeCursor::Open(*ctx_.database, PageNumber{table.root_page.value});
  if (!cursor.has_value()) {
    return std::unexpected(MakeFailure(std::move(cursor.error())));
  }
  auto seeked = cursor->Seek(rowid, BtreeSeekMode::Equal);
  if (!seeked.has_value()) {
    return std::unexpected(MakeFailure(std::move(seeked.error())));
  }
  if (!*seeked) {
    return std::nullopt;
  }
  auto payload = cursor->CopyPayload();
  if (!payload.has_value()) {
    return std::unexpected(MakeFailure(std::move(payload.error())));
  }
  auto vals = DecodeTablePayload(table, rowid, payload->view());
  if (!vals.has_value()) {
    return std::unexpected(std::move(vals.error()));
  }
  return std::optional<std::vector<SqlValue>>{std::move(*vals)};
}

std::expected<std::uint64_t, TriggeredExecutionFailure> TriggerExecutor::DeleteRowByRowIdDirect(
    TableId table_id, const CatalogTable& table, std::int64_t rowid, bool suppress_update_hook) {
  if (const auto rowid_ref = RowIdReferenceForTable(table); rowid_ref.has_value()) {
    const std::string del_sql = "DELETE FROM " + QuoteIdent(table.name) + " WHERE " + *rowid_ref +
                                " = " + std::to_string(rowid);
    struct HookSuppressionGuard final {
      bool& flag;
      bool prev;
      HookSuppressionGuard(bool& target, bool value) noexcept : flag(target), prev(target) {
        flag = value;
      }
      HookSuppressionGuard(const HookSuppressionGuard&) = delete;
      HookSuppressionGuard& operator=(const HookSuppressionGuard&) = delete;
      ~HookSuppressionGuard() { flag = prev; }
    };
    const HookSuppressionGuard hook_guard{suppress_direct_update_hook_, suppress_update_hook};
    auto deleted = ExecuteFastPathSql(del_sql, {}, nullptr, false, false);
    if (!deleted.has_value()) {
      return std::unexpected(std::move(deleted.error()));
    }
    return deleted->changes;
  }
  // Direct B-tree deletion when all three implicit rowid names are shadowed by user columns.
  if (!ctx_.catalog->table_indexes(table_id).empty()) {
    return std::unexpected(MakeFailure(TriggerError(
        ErrorCode::Generic,
        "indexed table shadowing rowid, _rowid_, and oid is not supported in triggers")));
  }
  TransactionWriter* const target_writer = WriterFor(table.database_index);
  if (target_writer == nullptr) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::ReadOnly, "attempt to write a readonly database")));
  }
  auto writer = target_writer->OpenTableBtree(PageNumber{table.root_page.value});
  if (!writer.has_value()) {
    return std::unexpected(MakeFailure(std::move(writer.error())));
  }
  auto removed = writer->Delete(rowid);
  if (!removed.has_value()) {
    return std::unexpected(MakeFailure(std::move(removed.error())));
  }
  if (!suppress_update_hook && *removed && ctx_.update_hook != nullptr &&
      ctx_.update_hook->callback != nullptr &&
      !(table.name.size() >= 7U && CatalogNamesEqual(table.name.substr(0U, 7U), "sqlite_"))) {
    const auto db_opt = ctx_.catalog->SchemaNameForDatabase(table.database_index);
    const std::string db_name =
        db_opt.has_value() ? std::string{*db_opt}
                           : (table.database_index == kTempDatabaseIndex ? std::string{"temp"}
                                                                         : std::string{"main"});
    ctx_.update_hook->callback(ctx_.update_hook->user_data, 9, db_name.c_str(), table.name.c_str(),
                               rowid);
  }
  return *removed ? 1U : 0U;
}

std::expected<std::optional<std::vector<SqlValue>>, TriggeredExecutionFailure>
TriggerExecutor::ReadTableRowByKey(TableId table_id, const CatalogTable& table, const RowKey& key) {
  if (!table.without_rowid) {
    return ReadTableRowByRowId(table, key.rowid);
  }
  BtreeDatabase* const db = DatabaseFor(table.database_index);
  if (db == nullptr) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Internal, "WITHOUT ROWID database is unavailable")));
  }
  auto row = ReadWithoutRowIdRowByPk(*db, *ctx_.catalog, table_id, key.pk_values,
                                     RecordOptionsFor(table.database_index), ctx_.registrations);
  if (!row.has_value()) {
    return std::unexpected(MakeFailure(std::move(row.error())));
  }
  if (!row->has_value()) {
    return std::optional<std::vector<SqlValue>>{};
  }
  if (table.has_virtual_columns) {
    if (auto gen = ComputeGeneratedColumnsForRow(table, **row, -1); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
  }
  return std::move(*row);
}

std::expected<std::uint64_t, TriggeredExecutionFailure> TriggerExecutor::DeleteRowByKeyDirect(
    TableId table_id, const CatalogTable& table, const RowKey& key, bool suppress_update_hook) {
  if (!table.without_rowid) {
    return DeleteRowByRowIdDirect(table_id, table, key.rowid, suppress_update_hook);
  }
  BtreeDatabase* const db = DatabaseFor(table.database_index);
  TransactionWriter* const writer = WriterFor(table.database_index);
  if (db == nullptr || writer == nullptr) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Internal, "WITHOUT ROWID transaction writer is unavailable")));
  }
  const RecordCodecOptions rec_opts = RecordOptionsFor(table.database_index);
  auto existing = ReadWithoutRowIdRowByPk(*db, *ctx_.catalog, table_id, key.pk_values, rec_opts,
                                          ctx_.registrations);
  if (!existing.has_value()) {
    return std::unexpected(MakeFailure(std::move(existing.error())));
  }
  if (!existing->has_value()) {
    return 0U;
  }
  std::vector<SqlValue> old_row = std::move(**existing);
  if (table.has_virtual_columns) {
    if (auto gen = ComputeGeneratedColumnsForRow(table, old_row, -1); !gen.has_value()) {
      return std::unexpected(std::move(gen.error()));
    }
  }
  std::optional<TriggeredExecutionFailure> eval_failure;
  const auto eval_old = [&](const SchemaExpression& expr_ref) -> Result<SqlValue> {
    auto ev = EvaluateSchemaExprOnCandidate(table, expr_ref, old_row, -1);
    if (!ev.has_value()) {
      eval_failure.emplace(std::move(ev.error()));
      return std::unexpected(eval_failure->error);
    }
    return std::move(*ev);
  };
  const WithoutRowIdRowDelete row_delete{
      .pk_values = key.pk_values,
      .old_row_vals = old_row,
  };
  auto deleted = DeleteWithoutRowIdRowFromBtrees(*writer, *ctx_.catalog, table_id, row_delete,
                                                 rec_opts, ctx_.registrations, eval_old);
  if (!deleted.has_value()) {
    if (eval_failure.has_value()) {
      return std::unexpected(std::move(*eval_failure));
    }
    return std::unexpected(MakeFailure(std::move(deleted.error())));
  }
  return *deleted;
}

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
        TriggerError(ErrorCode::Internal, "WITHOUT ROWID transaction writer is unavailable")));
  }
  const auto pk_id = ctx_.catalog->primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
        MakeFailure(TriggerError(ErrorCode::Constraint,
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
          MakeFailure(TriggerError(ErrorCode::Constraint,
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
          MakeFailure(TriggerError(ErrorCode::Constraint, "CHECK constraint failed"),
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
            TriggerError(ErrorCode::Constraint, FormatUniqueConstraintError(table, idx)),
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
        TriggerError(ErrorCode::Internal, "WITHOUT ROWID transaction writer is unavailable")));
  }
  const auto pk_id = ctx_.catalog->primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(MakeFailure(
        TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
        MakeFailure(TriggerError(ErrorCode::Constraint,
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
          MakeFailure(TriggerError(ErrorCode::Constraint,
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
          MakeFailure(TriggerError(ErrorCode::Constraint, "CHECK constraint failed"),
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
            TriggerError(ErrorCode::Constraint, FormatUniqueConstraintError(table, idx)),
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
          MakeFailure(TriggerError(ErrorCode::Internal, "generated column expression missing")));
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
            MakeFailure(TriggerError(ErrorCode::Internal, "generated column expression missing")));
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
              TriggerError(ErrorCode::Generic,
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
          MakeFailure(TriggerError(ErrorCode::Internal, "WITHOUT ROWID database is unavailable")));
    }
    const auto pk_id = ctx_.catalog->primary_key_index(table_id);
    if (!pk_id.has_value()) {
      return std::unexpected(MakeFailure(
          TriggerError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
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
  const bool need_replace_delete_triggers =
      ctx_.recursive_triggers &&
      TableHasAnyTriggerFor(*ctx_.catalog, table.name, TriggerEvent::Delete, false);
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
    if (const auto rref = RowIdReferenceForTable(table); rref.has_value()) {
      const std::string max_sql = "SELECT COALESCE(MAX(" + *rref + "), 0) FROM " +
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
          TriggerError(ErrorCode::Generic,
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
                                                   candidate_rowid.value_or(-1));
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
    std::string probe_sql = "SELECT " + rowid_ref + " FROM " +
                            QualifiedTargetSql(*ctx_.catalog, table.name) + " WHERE ";
    for (std::size_t t = 0; t < idx.key_term_count; ++t) {
      SqlValue key_val;
      std::string lhs_sql;
      if (const auto* col_id = std::get_if<ColumnId>(&idx.terms[t].target); col_id != nullptr) {
        if (col_id->value >= candidate_values.size()) {
          return hits;
        }
        key_val = candidate_values[col_id->value].Clone();
        lhs_sql = QuoteIdent(table.columns[col_id->value].name);
      } else if (const auto* expr_ref = std::get_if<SchemaExpression>(&idx.terms[t].target);
                 expr_ref != nullptr) {
        auto evaluated = EvaluateSchemaExprOnCandidate(table, *expr_ref, candidate_values,
                                                       candidate_rowid.value_or(-1));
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
      probe_sql.append(lhs_sql + " COLLATE " + QuoteIdent(idx.terms[t].collation_name) + " = ?" +
                       std::to_string(key_params.size()));
    }
    if (!partial_sql.empty()) {
      probe_sql.append(" AND (" + partial_sql + ")");
    }
    if (excluded_rowid.has_value()) {
      probe_sql.append(" AND " + rowid_ref + " != " + std::to_string(*excluded_rowid));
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

std::expected<ResolvedDmlTarget, TriggeredExecutionFailure> TriggerExecutor::ResolveTargetName(
    const SyntaxTree& tree, const QualifiedName& qname, bool inside_trigger) const {
  if (qname.parts.empty() || qname.parts.size() > 2U) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Generic, "invalid target table name")));
  }
  std::optional<SchemaScope> schema_scope;
  std::optional<std::uint16_t> db_index;
  if (qname.parts.size() == 2U) {
    if (inside_trigger) {
      return std::unexpected(MakeFailure(TriggerError(
          ErrorCode::Generic,
          "qualified table names are not allowed on INSERT, UPDATE, and DELETE statements "
          "within triggers")));
    }
    auto schema = DequoteIdent(tree, qname.parts.front());
    if (!schema.has_value()) {
      return std::unexpected(MakeFailure(std::move(schema.error())));
    }
    if (CatalogNamesEqual(*schema, "temp")) {
      schema_scope = SchemaScope::Temp;
      db_index = kTempDatabaseIndex;
    } else if (CatalogNamesEqual(*schema, ctx_.catalog->schema_name())) {
      schema_scope = SchemaScope::Main;
      db_index = kMainDatabaseIndex;
    } else if (const auto resolved_db = ctx_.catalog->FindSchemaDatabaseIndex(*schema);
               resolved_db.has_value()) {
      db_index = resolved_db;
    } else {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Generic, "no such table: " + *schema)));
    }
  }
  auto name = DequoteIdent(tree, qname.parts.back());
  if (!name.has_value()) {
    return std::unexpected(MakeFailure(std::move(name.error())));
  }
  return ResolvedDmlTarget{
      .schema = schema_scope,
      .database_index = db_index,
      .name = std::move(*name),
  };
}

}  // namespace trigger_internal

namespace {

using trigger_internal::DequoteIdent;
using trigger_internal::IsRowIdAliasName;
using trigger_internal::QualifiedTargetSql;
using trigger_internal::QualifiedViewSql;
using trigger_internal::QuoteIdent;
using trigger_internal::RewriteSpanWithIndexedParams;
using trigger_internal::SliceSpan;
using trigger_internal::TableHasAnyTriggerFor;
using trigger_internal::TableHasForeignKeyInvolvement;
using trigger_internal::TableHasReplaceConstraint;
using trigger_internal::TableHasVirtualColumnIndex;
using trigger_internal::TriggerError;
using trigger_internal::ValidateUpsertAndReturningAtPrepare;

[[nodiscard]] Result<
    std::pair<std::vector<std::optional<std::string>>, std::vector<TriggeredParameterOccurrence>>>
CollectParameters(const SyntaxTree& tree) {
  std::vector<std::optional<std::string>> names;
  std::vector<TriggeredParameterOccurrence> occurrences;
  std::vector<const Expression*> var_exprs;
  for (const Expression& expr : tree.expressions()) {
    if (std::holds_alternative<VariableExpression>(expr.payload)) {
      var_exprs.push_back(&expr);
    }
  }
  std::ranges::sort(var_exprs, [](const Expression* a, const Expression* b) {
    return a->span.begin().value() < b->span.begin().value();
  });
  std::size_t next_index = 1U;
  for (const Expression* expr : var_exprs) {
    const std::string_view token = SliceSpan(tree, expr->span);
    std::size_t assigned = 0U;
    if (token == "?") {
      assigned = next_index++;
      if (assigned > names.size()) {
        names.resize(assigned);
      }
    } else if (!token.empty() && token.front() == '?') {
      std::size_t parsed = 0U;
      const auto [ptr, ec] =
          std::from_chars(token.data() + 1U, token.data() + token.size(), parsed);
      if (ec != std::errc{} || ptr != token.data() + token.size() || parsed == 0U ||
          parsed > 32'766U) {
        return std::unexpected(TriggerError(ErrorCode::Generic, "invalid parameter number"));
      }
      assigned = parsed;
      if (assigned > names.size()) {
        names.resize(assigned);
      }
      if (!names[assigned - 1U].has_value()) {
        names[assigned - 1U] = std::string{token};
      }
      next_index = std::max(next_index, assigned + 1U);
    } else {
      bool found = false;
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (const auto& existing = names[i]; existing.has_value() && *existing == token) {
          assigned = i + 1U;
          found = true;
          break;
        }
      }
      if (!found) {
        assigned = next_index++;
        if (assigned > names.size()) {
          names.resize(assigned);
        }
        names[assigned - 1U] = std::string{token};
      }
    }
    occurrences.push_back(TriggeredParameterOccurrence{.span = expr->span, .index = assigned});
  }
  return std::pair{std::move(names), std::move(occurrences)};
}

[[nodiscard]] Status ValidateViewDmlAtPrepare(const SyntaxTree& tree,
                                              const CatalogSnapshotPtr& catalog, ViewId view_id,
                                              bool* schema_check,
                                              const SessionRegistrationSnapshot* registrations) {
  const CatalogView& view = catalog->view(view_id);
  const std::string probe_sql = "SELECT * FROM " + QualifiedViewSql(*catalog, view) + " WHERE 0";
  auto probe_parsed = ParseOne(Utf8View{probe_sql});
  if (!probe_parsed.has_value() || !probe_parsed->tree.has_value()) {
    return std::unexpected(TriggerError(ErrorCode::Internal, "unable to parse view probe"));
  }
  auto probe_bound =
      BindStatement(std::move(*probe_parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!probe_bound.has_value()) {
    if (schema_check != nullptr) {
      *schema_check = probe_bound.error().requires_schema_check;
    }
    return std::unexpected(
        TriggerError(probe_bound.error().base_error_code(), probe_bound.error().detail));
  }
  const auto& bound_select = std::get<BoundSelect>(*probe_bound);
  std::vector<std::string> view_cols;
  view_cols.reserve(bound_select.result_columns().size());
  for (const BoundResultColumn& col : bound_select.result_columns()) {
    view_cols.push_back(col.name);
  }
  const auto has_view_col = [&](std::string_view name) {
    return std::ranges::any_of(view_cols,
                               [name](const std::string& c) { return CatalogNamesEqual(c, name); });
  };
  auto params = CollectParameters(tree);
  if (!params.has_value()) {
    return std::unexpected(std::move(params.error()));
  }
  const std::string_view full_sql = tree.source().bytes();
  const auto bind_check_select = [&](std::string_view check_sql) -> Result<std::size_t> {
    auto parsed = ParseOne(Utf8View{check_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(TriggerError(ErrorCode::Generic, "invalid view DML expression"));
    }
    auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
    }
    return std::get<BoundSelect>(*bound).result_columns().size();
  };

  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    if (std::holds_alternative<InsertDefaultValuesSource>(ins->source)) {
      if (!ins->columns.empty()) {
        return std::unexpected(
            TriggerError(ErrorCode::Generic,
                         "0 values for " + std::to_string(ins->columns.size()) + " columns"));
      }
      return {};
    }
    for (const SourceSpan col_span : ins->columns) {
      auto col_name = DequoteIdent(tree, col_span);
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      if (!has_view_col(*col_name)) {
        return std::unexpected(TriggerError(
            ErrorCode::Generic, "table " + view.name + " has no column named " + *col_name));
      }
    }
    const std::size_t target_count = ins->columns.empty() ? view_cols.size() : ins->columns.size();
    std::string check_sql;
    if (ins->with_clause.has_value()) {
      check_sql.append(
          RewriteSpanWithIndexedParams(full_sql, params->second, ins->with_clause->span));
      check_sql.push_back(' ');
    }
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins->source); vals != nullptr) {
      check_sql.append("SELECT ");
      for (std::size_t i = 0; i < vals->values.size(); ++i) {
        if (i > 0U) {
          check_sql.append(", ");
        }
        check_sql.append(RewriteSpanWithIndexedParams(full_sql, params->second,
                                                      tree.expression(vals->values[i]).span));
      }
    } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins->source); sel != nullptr) {
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, params->second, sel->span));
    }
    auto src_cols = bind_check_select(check_sql);
    if (!src_cols.has_value()) {
      return std::unexpected(std::move(src_cols.error()));
    }
    if (*src_cols != target_count) {
      return std::unexpected(TriggerError(
          ErrorCode::Generic,
          std::to_string(*src_cols) + " values for " + std::to_string(target_count) + " columns"));
    }
    return {};
  }
  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    for (const UpdateAssignment& a : upd->assignments) {
      auto col_name = DequoteIdent(tree, a.column);
      if (!col_name.has_value()) {
        return std::unexpected(std::move(col_name.error()));
      }
      if (!has_view_col(*col_name)) {
        return std::unexpected(TriggerError(ErrorCode::Generic, "no such column: " + *col_name));
      }
    }
    std::string check_sql;
    if (upd->with_clause.has_value()) {
      check_sql.append(
          RewriteSpanWithIndexedParams(full_sql, params->second, upd->with_clause->span));
      check_sql.push_back(' ');
    }
    check_sql.append("SELECT ");
    for (std::size_t i = 0; i < upd->assignments.size(); ++i) {
      if (i > 0U) {
        check_sql.append(", ");
      }
      check_sql.append(RewriteSpanWithIndexedParams(
          full_sql, params->second, tree.expression(upd->assignments[i].expression).span));
    }
    check_sql.append(" FROM " + QualifiedViewSql(*catalog, view));
    if (upd->where.has_value()) {
      check_sql.append(" WHERE ");
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, params->second,
                                                    tree.expression(*upd->where).span));
    }
    auto ok = bind_check_select(check_sql);
    if (!ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    return {};
  }
  if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    if (del->where.has_value()) {
      std::string check_sql;
      if (del->with_clause.has_value()) {
        check_sql.append(
            RewriteSpanWithIndexedParams(full_sql, params->second, del->with_clause->span));
        check_sql.push_back(' ');
      }
      check_sql.append("SELECT 1 FROM " + QualifiedViewSql(*catalog, view) + " WHERE ");
      check_sql.append(RewriteSpanWithIndexedParams(full_sql, params->second,
                                                    tree.expression(*del->where).span));
      auto ok = bind_check_select(check_sql);
      if (!ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
    }
    return {};
  }
  return {};
}

}  // namespace

Result<std::unique_ptr<TriggeredMutation>> MaybePrepareTriggeredMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TriggerPrepareOptions options,
    bool* schema_check) {
  const bool foreign_keys = options.foreign_keys;
  bool has_upsert_or_returning = false;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    has_upsert_or_returning =
        !ins->upserts.empty() || !ins->returning.empty() || ins->alias.has_value();
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    has_upsert_or_returning = !upd->returning.empty();
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    has_upsert_or_returning = !del->returning.empty();
  }
  if (catalog == nullptr) {
    return std::unique_ptr<TriggeredMutation>{};
  }
  const bool any_virtual_table = std::ranges::any_of(
      catalog->tables(), [](const CatalogTable& tbl) { return tbl.has_virtual_columns; });
  const bool any_without_rowid_table = std::ranges::any_of(
      catalog->tables(), [](const CatalogTable& tbl) { return tbl.without_rowid; });
  if (catalog->triggers().empty() && !foreign_keys && !has_upsert_or_returning &&
      !any_virtual_table && !any_without_rowid_table) {
    return std::unique_ptr<TriggeredMutation>{};
  }
  std::optional<ViewId> matched_view;
  std::optional<TableId> matched_table;
  const auto check_target = [&](const QualifiedName& qname, TriggerEvent event,
                                ConflictAction conflict,
                                std::span<const std::string> updated_cols) -> Result<bool> {
    if (qname.parts.empty() || qname.parts.size() > 2U) {
      return false;
    }
    std::optional<std::uint16_t> explicit_db;
    if (qname.parts.size() == 2U) {
      auto schema = DequoteIdent(tree, qname.parts.front());
      if (!schema.has_value()) {
        return false;
      }
      if (CatalogNamesEqual(*schema, "temp")) {
        explicit_db = kTempDatabaseIndex;
      } else if (CatalogNamesEqual(*schema, catalog->schema_name())) {
        explicit_db = kMainDatabaseIndex;
      } else if (const auto resolved_db = catalog->FindSchemaDatabaseIndex(*schema);
                 resolved_db.has_value()) {
        explicit_db = resolved_db;
      } else {
        return false;
      }
    }
    auto target_name = DequoteIdent(tree, qname.parts.back());
    if (!target_name.has_value()) {
      return std::unexpected(std::move(target_name.error()));
    }
    if (!explicit_db.has_value() || *explicit_db == kTempDatabaseIndex) {
      if (const auto temp_view_id = catalog->FindView(*target_name, SchemaScope::Temp);
          temp_view_id.has_value()) {
        if (TableHasAnyTriggerFor(*catalog, catalog->view(*temp_view_id).name, event, true,
                                  updated_cols, SchemaScope::Temp)) {
          matched_view = *temp_view_id;
          return true;
        }
        return false;
      }
    }
    if (!explicit_db.has_value() || *explicit_db == kMainDatabaseIndex) {
      if (const auto view_id = catalog->FindView(*target_name, SchemaScope::Main);
          view_id.has_value()) {
        if (TableHasAnyTriggerFor(*catalog, catalog->view(*view_id).name, event, true, updated_cols,
                                  SchemaScope::Main)) {
          matched_view = *view_id;
          return true;
        }
        return false;
      }
    }
    const std::optional<TableId> table_id = explicit_db.has_value()
                                                ? catalog->FindTable(*target_name, *explicit_db)
                                                : catalog->FindTable(*target_name);
    if (table_id.has_value()) {
      matched_table = *table_id;
      const CatalogTable& table = catalog->table(*table_id);
      if (table.without_rowid) {
        return true;
      }
      if (table.database_index != kMainDatabaseIndex) {
        return false;
      }
      if (has_upsert_or_returning) {
        return true;
      }
      if (foreign_keys && TableHasForeignKeyInvolvement(*catalog, table)) {
        return true;
      }
      if (TableHasAnyTriggerFor(*catalog, table.name, event, false, updated_cols)) {
        return true;
      }
      if ((event == TriggerEvent::Insert || event == TriggerEvent::Update) &&
          (conflict == ConflictAction::Replace ||
           TableHasReplaceConstraint(*catalog, *table_id, table)) &&
          (TableHasAnyTriggerFor(*catalog, table.name, TriggerEvent::Delete, false) ||
           TableHasVirtualColumnIndex(*catalog, *table_id, table))) {
        return true;
      }
    }
    return false;
  };

  bool matched = false;
  bool publishes_last_insert_rowid = false;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    auto res = check_target(ins->table, TriggerEvent::Insert, ins->conflict, {});
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    matched = *res;
    publishes_last_insert_rowid =
        matched && !matched_view.has_value() &&
        !(matched_table.has_value() && catalog->table(*matched_table).without_rowid);
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    std::vector<std::string> cols;
    cols.reserve(upd->assignments.size());
    for (const UpdateAssignment& a : upd->assignments) {
      auto col = DequoteIdent(tree, a.column);
      if (!col.has_value()) {
        return std::unexpected(std::move(col.error()));
      }
      cols.push_back(std::move(*col));
    }
    if (auto tname = DequoteIdent(tree, upd->table.parts.back()); tname.has_value()) {
      if (const auto tid = catalog->FindTable(*tname); tid.has_value()) {
        const CatalogTable& tbl = catalog->table(*tid);
        if (tbl.rowid_alias.has_value()) {
          const std::size_t orig_n = cols.size();
          for (std::size_t i = 0; i < orig_n; ++i) {
            if (!catalog->FindColumn(*tid, cols[i]).has_value() && IsRowIdAliasName(cols[i])) {
              cols.push_back(tbl.columns[tbl.rowid_alias->value].name);
              break;
            }
          }
        }
      }
    }
    auto res = check_target(upd->table, TriggerEvent::Update, upd->conflict, cols);
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    matched = *res;
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    auto res = check_target(del->table, TriggerEvent::Delete, ConflictAction::Default, {});
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    matched = *res;
  }

  if (!matched) {
    return std::unique_ptr<TriggeredMutation>{};
  }
  auto params = CollectParameters(tree);
  if (!params.has_value()) {
    return std::unexpected(std::move(params.error()));
  }
  if (matched_view.has_value()) {
    auto valid =
        ValidateViewDmlAtPrepare(tree, catalog, *matched_view, schema_check, options.registrations);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  } else {
    // Strip AS alias / ON CONFLICT / RETURNING clauses to validate base DML cleanly via binder.
    std::string base_sql;
    const std::string_view full = tree.source().bytes();
    if (!has_upsert_or_returning) {
      base_sql.assign(full);
    } else if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
      const SourceSpan src_span = std::visit([](const auto& s) { return s.span; }, ins->source);
      if (ins->alias.has_value()) {
        base_sql.append(full.substr(0U, ins->table.span.end().value()));
        base_sql.push_back(' ');
        base_sql.append(full.substr(ins->alias->end().value(),
                                    src_span.end().value() - ins->alias->end().value()));
      } else {
        base_sql.assign(full.substr(0U, src_span.end().value()));
      }
    } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
      const std::size_t base_end = upd->where.has_value()
                                       ? tree.expression(*upd->where).span.end().value()
                                       : upd->assignments.back().span.end().value();
      base_sql.assign(full.substr(0U, base_end));
    } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
      const std::size_t base_end = del->where.has_value()
                                       ? tree.expression(*del->where).span.end().value()
                                       : del->table.span.end().value();
      base_sql.assign(full.substr(0U, base_end));
    }
    auto reparsed = ParseOne(Utf8View{base_sql});
    if (!reparsed.has_value() || !reparsed->tree.has_value()) {
      return std::unexpected(TriggerError(ErrorCode::Internal, "unable to validate triggered SQL"));
    }
    auto bound =
        BindStatement(std::move(*reparsed->tree), catalog, BindEnvOrCore(options.registrations));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
    }
  }
  std::vector<ResultColumnMetadata> returning_columns;
  if (has_upsert_or_returning) {
    auto validated =
        ValidateUpsertAndReturningAtPrepare(tree, catalog, matched_table, matched_view,
                                            params->second, schema_check, options.registrations);
    if (!validated.has_value()) {
      return std::unexpected(std::move(validated.error()));
    }
    returning_columns = std::move(*validated);
  }
  auto result = std::make_unique<TriggeredMutation>();
  result->catalog = catalog;
  result->required_catalog_version = catalog->version();
  if (matched_table.has_value()) {
    result->target_database_index = catalog->table(*matched_table).database_index;
  }
  result->sql = std::string{tree.source().bytes()};
  result->parameter_names = std::move(params->first);
  result->parameter_occurrences = std::move(params->second);
  result->returning_columns = std::move(returning_columns);
  result->targets_view = matched_view.has_value();
  result->publishes_changes = true;
  result->publishes_last_insert_rowid = publishes_last_insert_rowid;
  return result;
}

std::expected<TriggeredExecutionOutcome, TriggeredExecutionFailure> ExecuteTriggeredMutation(
    const TriggeredExecutionContext& context, const TriggeredMutation& mutation,
    std::span<const SqlValue> bound_parameters) {
  trigger_internal::TriggerExecutor executor{context};
  return executor.RunTopLevel(mutation, bound_parameters);
}

}  // namespace modern_sqlite::session_detail
