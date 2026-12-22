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

namespace {

[[nodiscard]] bool TriggerMatchesTimingEvent(const CatalogTrigger& trigger,
                                             std::string_view target_name, TriggerTiming timing,
                                             TriggerEvent event,
                                             std::span<const std::string> updated_columns,
                                             SchemaScope target_scope) noexcept {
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
}

}  // namespace

[[nodiscard]] bool TableHasMatchingTriggers(const CatalogSnapshot& catalog,
                                            std::string_view target_name, TriggerTiming timing,
                                            TriggerEvent event,
                                            std::span<const std::string> updated_columns,
                                            SchemaScope target_scope) noexcept {
  for (const CatalogTrigger& trigger : catalog.triggers()) {
    if (TriggerMatchesTimingEvent(trigger, target_name, timing, event, updated_columns,
                                  target_scope)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::vector<TriggerId> CollectMatchingTriggersLifo(
    const CatalogSnapshot& catalog, std::string_view target_name, TriggerTiming timing,
    TriggerEvent event, std::span<const std::string> updated_columns, SchemaScope target_scope) {
  std::vector<TriggerId> matched;
  const auto triggers = catalog.triggers();
  // SQLite fires TEMP triggers first (FIFO creation order), followed by MAIN triggers (LIFO).
  for (std::size_t i = 0; i < triggers.size(); ++i) {
    if (triggers[i].scope == SchemaScope::Temp &&
        TriggerMatchesTimingEvent(triggers[i], target_name, timing, event, updated_columns,
                                  target_scope)) {
      matched.push_back(TriggerId{i});
    }
  }
  for (std::size_t idx = triggers.size(); idx > 0U; --idx) {
    const std::size_t i = idx - 1U;
    if (triggers[i].scope == SchemaScope::Main &&
        TriggerMatchesTimingEvent(triggers[i], target_name, timing, event, updated_columns,
                                  target_scope)) {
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
  const SyntaxTree* active_tree =
      mutation.parsed_tree.has_value() ? &*mutation.parsed_tree : nullptr;
  std::optional<SyntaxTree> fallback_tree;
  if (active_tree == nullptr) {
    auto parsed = ParseOne(Utf8View{mutation.sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::Internal, "unable to reparse triggered statement")));
    }
    fallback_tree.emplace(std::move(*parsed->tree));
    active_tree = &*fallback_tree;
  }
  auto pushed = PushDmlFrame(
      DmlFrameSource{
          .full_sql = mutation.sql,
          .stmt_sql = mutation.sql,
          .tree = active_tree,
          .body_stmt_override = nullptr,
      },
      mutation.parameter_occurrences, bound_parameters, nullptr, true);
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
      .executed_nested_dml = executed_nested_dml_,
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
    const AuthorizeSelectOptions& auth_opts, bool allow_reverse,
    std::size_t synthetic_parameter_count) {
  const InternalSqlContext sql_ctx{
      .catalog = ctx_.catalog,
      .catalog_generation = ctx_.catalog_generation,
      .database = ctx_.database,
      .writer = ctx_.writer,
      .temporary_storage = ctx_.temporary_storage,
      .interrupted = ctx_.interrupted,
      .registrations = ctx_.registrations,
      .registrations_owner = ctx_.registrations_owner,
      .internal_sql_cache = ctx_.internal_sql_cache,
      .extra_databases = ctx_.extra_databases,
      .trigger_bind_context = trigger_bind_ctx,
      .limits = ctx_.limits,
      .authorizer = ctx_.authorizer,
      .auth_options = auth_opts,
      .vm_limits = ctx_.vm_limits,
      .synthetic_parameter_count = synthetic_parameter_count,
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
      .registrations_owner = ctx_.registrations_owner,
      .internal_sql_cache = ctx_.internal_sql_cache,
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
  const InternalSqlContext sql_ctx{
      .catalog = ctx_.catalog,
      .catalog_generation = ctx_.catalog_generation,
      .database = ctx_.database,
      .writer = ctx_.writer,
      .temporary_storage = ctx_.temporary_storage,
      .interrupted = ctx_.interrupted,
      .registrations = ctx_.registrations,
      .registrations_owner = ctx_.registrations_owner,
      .internal_sql_cache = ctx_.internal_sql_cache,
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
  auto res = RunInternalDmlSql(sql_ctx, sql, params);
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

std::expected<std::vector<SqlValue>, TriggeredExecutionFailure> TriggerExecutor::DecodeTablePayload(
    const CatalogTable& table, std::int64_t rowid, ByteView payload) {
  auto decoded = DecodeRecord(payload, RecordOptionsFor(table.database_index));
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
      SqlValue val = col.missing_record_value->Clone();
      if (col.affinity == TypeAffinity::Real && val.type() == SqlValueType::Integer) {
        if (const auto iv = val.integer_value(); iv.has_value()) {
          val = SqlValue::Real(static_cast<double>(*iv));
        }
      }
      vals.push_back(std::move(val));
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
  BtreeDatabase* const db = DatabaseFor(table.database_index);
  if (db == nullptr) {
    return std::unexpected(
        MakeFailure(TriggerError(ErrorCode::Internal, "table database is unavailable")));
  }
  auto cursor = TableBtreeCursor::Open(*db, PageNumber{table.root_page.value});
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
    const std::string del_sql =
        "DELETE FROM " + QualifiedTableSql(*ctx_.catalog, table) + " WHERE " + *rowid_ref + " = ?1";
    const std::array<SqlValue, 1U> del_params{SqlValue::Integer(rowid)};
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
    auto deleted = ExecuteFastPathSql(del_sql, del_params, nullptr, false, false);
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

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::PrepareViewDeleteFrame(
    std::string_view full_sql, const SyntaxTree& tree, const DeleteStatement& del, ViewId view_id,
    std::span<const TriggeredParameterOccurrence> param_occurrences,
    std::span<const SqlValue> bound_parameters, const TriggerBindContext* trigger_bind_ctx) {
  const CatalogView& view = ctx_.catalog->view(view_id);
  auto view_cols = ProbeViewColumns(view);
  if (!view_cols.has_value()) {
    return std::unexpected(std::move(view_cols.error()));
  }
  std::string sql;
  if (del.with_clause.has_value()) {
    sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences, del.with_clause->span));
    sql.push_back(' ');
  }
  std::string alias_sql;
  std::string qual_dot = QuoteIdent(view.name) + ".";
  if (del.alias.has_value()) {
    auto decoded = DequoteIdent(tree, *del.alias);
    if (!decoded.has_value()) {
      return std::unexpected(MakeFailure(std::move(decoded.error())));
    }
    qual_dot = QuoteIdent(*decoded) + ".";
    alias_sql = " AS " + QuoteIdent(*decoded);
  }
  sql.append("SELECT ");
  for (std::size_t i = 0; i < view_cols->size(); ++i) {
    if (i > 0U) {
      sql.append(", ");
    }
    sql.append(qual_dot + QuoteIdent((*view_cols)[i]));
  }
  sql.append(" FROM " + QualifiedViewSql(*ctx_.catalog, view) + alias_sql);
  if (del.where.has_value()) {
    sql.append(" WHERE ");
    sql.append(RewriteSpanWithIndexedParams(full_sql, param_occurrences,
                                            tree.expression(*del.where).span));
  }
  auto rows = ExecuteSubSelect(sql, bound_parameters, trigger_bind_ctx, true,
                               AuthorizeSelectOptions{.emit_select_action = false});
  if (!rows.has_value()) {
    return std::unexpected(std::move(rows.error()));
  }
  std::optional<PreparedReturning> prepared_ret;
  if (trigger_bind_ctx == nullptr && !del.returning.empty()) {
    auto ret = BuildPreparedReturning(full_sql, tree, del.with_clause, del.returning, *view_cols,
                                      param_occurrences, bound_parameters);
    if (!ret.has_value()) {
      return std::unexpected(MakeFailure(std::move(ret.error())));
    }
    prepared_ret = std::move(*ret);
  }
  ViewDmlFrame frame{
      .view_name = view.name,
      .view_scope = view.scope,
      .event = TriggerEvent::Delete,
      .effective_conflict = ConflictAction::Default,
      .view_columns = *view_cols,
      .returning = std::move(prepared_ret),
  };
  frame.old_rows.reserve(rows->rows.size());
  frame.new_rows.reserve(rows->rows.size());
  for (const auto& r : rows->rows) {
    frame.old_rows.emplace_back(MakeViewTriggerRow(*view_cols, CloneValues(r)));
    frame.new_rows.emplace_back(std::nullopt);
  }
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
  return {};
}

std::optional<SourceSpan> UnwrappedSubquerySpan(const SyntaxTree& tree,
                                                ExpressionId expr_id) noexcept {
  ExpressionId current = expr_id;
  while (const auto* paren =
             std::get_if<ParenthesizedExpression>(&tree.expression(current).payload)) {
    current = paren->inner;
  }
  if (const auto* sub = std::get_if<SubqueryExpression>(&tree.expression(current).payload);
      sub != nullptr) {
    return tree.select_query(sub->query).span;
  }
  return std::nullopt;
}

bool UpdateHasMultiColumnSubquery(const SyntaxTree& tree, const UpdateStatement& upd) noexcept {
  for (const UpdateAssignment& a : upd.assignments) {
    if (a.is_column_list() && a.columns.size() > 1U && a.tuple_expressions.empty() &&
        UnwrappedSubquerySpan(tree, a.expression).has_value()) {
      return true;
    }
  }
  return false;
}

FormattedUpdateFrom FormatUpdateJoinFromClause(
    std::string_view full_sql, const SyntaxTree& tree, const UpdateStatement& upd,
    std::string_view target_from_sql,
    std::span<const TriggeredParameterOccurrence> param_occurrences) {
  static_cast<void>(tree);
  if (upd.from.empty() || !upd.from_span.has_value()) {
    return FormattedUpdateFrom{.from_sql = std::string{target_from_sql}, .target_is_last = false};
  }
  const std::string from_sql =
      RewriteSpanWithIndexedParams(full_sql, param_occurrences, *upd.from_span);
  if (upd.from.size() > 1U) {
    return FormattedUpdateFrom{
        .from_sql = from_sql + ", " + std::string{target_from_sql},
        .target_is_last = true,
    };
  }
  return FormattedUpdateFrom{
      .from_sql = std::string{target_from_sql} + ", " + from_sql,
      .target_is_last = false,
  };
}

std::string FormatSubqueryWithPrefix(
    std::string_view with_prefix_sql, const SyntaxTree& tree, ExpressionId expr_id,
    std::string_view full_sql, std::span<const TriggeredParameterOccurrence> param_occurrences) {
  ExpressionId cur = expr_id;
  while (const auto* paren = std::get_if<ParenthesizedExpression>(&tree.expression(cur).payload)) {
    cur = paren->inner;
  }
  const auto* sub = std::get_if<SubqueryExpression>(&tree.expression(cur).payload);
  if (sub == nullptr) {
    return RewriteSpanWithIndexedParams(full_sql, param_occurrences, tree.expression(cur).span);
  }
  const SelectStatement& query = tree.select_query(sub->query);
  std::string inner = RewriteSpanWithIndexedParams(full_sql, param_occurrences, query.span);
  if (with_prefix_sql.empty()) {
    return inner;
  }
  if (query.with_clause.has_value()) {
    return std::string{with_prefix_sql} + "SELECT * FROM (" + inner + ")";
  }
  return std::string{with_prefix_sql} + inner;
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

[[nodiscard]] bool ExpressionContainsSubquery(const SyntaxTree& tree, ExpressionId root) {
  std::vector<ExpressionId> pending{root};
  while (!pending.empty()) {
    const ExpressionId current = pending.back();
    pending.pop_back();
    const Expression& expr = tree.expression(current);
    if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
      return true;
    }
    ForEachDirectExpressionChild(expr, [&](ExpressionId child) { pending.push_back(child); });
  }
  return false;
}

[[nodiscard]] bool UpsertHasSubquery(const SyntaxTree& tree, const InsertStatement& ins) {
  for (const UpsertClause& clause : ins.upserts) {
    if (!clause.is_do_update) {
      continue;
    }
    for (const UpdateAssignment& assign : clause.update_assignments) {
      if (!assign.tuple_expressions.empty()) {
        for (const ExpressionId eid : assign.tuple_expressions) {
          if (ExpressionContainsSubquery(tree, eid)) {
            return true;
          }
        }
      } else {
        if (ExpressionContainsSubquery(tree, assign.expression)) {
          return true;
        }
      }
    }
    if (const auto update_where = clause.update_where;
        update_where.has_value() && ExpressionContainsSubquery(tree, *update_where)) {
      return true;
    }
  }
  return false;
}

}  // namespace

Result<std::unique_ptr<TriggeredMutation>> MaybePrepareTriggeredMutation(
    const SyntaxTree& tree, const CatalogSnapshotPtr& catalog, TriggerPrepareOptions options,
    bool* schema_check) {
  const bool foreign_keys = options.foreign_keys;
  bool has_upsert_or_returning = false;
  bool forces_triggered_path = false;
  bool has_upsert_do_update = false;
  bool has_complex_update = false;
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    has_upsert_or_returning =
        !ins->upserts.empty() || !ins->returning.empty() || ins->alias.has_value();
    has_upsert_do_update = std::ranges::any_of(
        ins->upserts, [](const UpsertClause& clause) noexcept { return clause.is_do_update; });
    forces_triggered_path = !ins->returning.empty() || UpsertHasSubquery(tree, *ins);
  } else if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    has_upsert_or_returning = !upd->returning.empty();
    forces_triggered_path = !upd->returning.empty();
    has_complex_update =
        !upd->from.empty() || trigger_internal::UpdateHasMultiColumnSubquery(tree, *upd);
  } else if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    has_upsert_or_returning = !del->returning.empty();
    forces_triggered_path = !del->returning.empty();
  } else {
    return std::unique_ptr<TriggeredMutation>{};
  }
  if (catalog == nullptr) {
    return std::unique_ptr<TriggeredMutation>{};
  }
  const bool any_virtual_table = std::ranges::any_of(
      catalog->tables(), [](const CatalogTable& tbl) { return tbl.has_virtual_columns; });
  const bool any_without_rowid_table = std::ranges::any_of(
      catalog->tables(), [](const CatalogTable& tbl) { return tbl.without_rowid; });
  if (catalog->triggers().empty() && !foreign_keys && !forces_triggered_path &&
      !has_complex_update && !any_virtual_table && !any_without_rowid_table) {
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
      if (table.without_rowid || has_complex_update || forces_triggered_path) {
        return true;
      }
      if (foreign_keys && TableHasForeignKeyInvolvement(*catalog, table)) {
        return true;
      }
      if (table.database_index == kTempDatabaseIndex) {
        if (TableHasAnyTriggerFor(*catalog, table.name, event, false, updated_cols,
                                  SchemaScope::Temp)) {
          return true;
        }
        if (has_upsert_do_update &&
            TableHasAnyTriggerFor(*catalog, table.name, TriggerEvent::Update, false, {},
                                  SchemaScope::Temp)) {
          return true;
        }
        if ((event == TriggerEvent::Insert || event == TriggerEvent::Update) &&
            (conflict == ConflictAction::Replace ||
             TableHasReplaceConstraint(*catalog, *table_id, table)) &&
            (TableHasAnyTriggerFor(*catalog, table.name, TriggerEvent::Delete, false, {},
                                   SchemaScope::Temp) ||
             TableHasVirtualColumnIndex(*catalog, *table_id, table))) {
          return true;
        }
        return false;
      }
      if (table.database_index != kMainDatabaseIndex) {
        return false;
      }
      if (TableHasAnyTriggerFor(*catalog, table.name, event, false, updated_cols)) {
        return true;
      }
      if (has_upsert_do_update &&
          TableHasAnyTriggerFor(*catalog, table.name, TriggerEvent::Update, false, {})) {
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
      for (std::size_t ci = 0U; ci < a.column_count(); ++ci) {
        auto col = DequoteIdent(tree, a.column_span(ci));
        if (!col.has_value()) {
          return std::unexpected(std::move(col.error()));
        }
        cols.push_back(std::move(*col));
      }
    }
    if (auto tname = DequoteIdent(tree, upd->table.parts.back()); tname.has_value()) {
      std::optional<TableId> tid;
      if (upd->table.parts.size() == 2U) {
        if (auto sname = DequoteIdent(tree, upd->table.parts.front()); sname.has_value()) {
          if (const auto db_idx = catalog->FindSchemaDatabaseIndex(*sname); db_idx.has_value()) {
            tid = catalog->FindTable(*tname, *db_idx);
          }
        }
      } else {
        tid = catalog->FindTable(*tname);
      }
      if (tid.has_value()) {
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
    auto valid = trigger_internal::ValidateViewDmlAtPrepare(
        tree, catalog, *matched_view, params->second, schema_check, options.registrations);
    if (!valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  } else if (has_complex_update && matched_table.has_value()) {
    auto valid = trigger_internal::ValidateComplexUpdateAtPrepare(
        tree, catalog, *matched_table, params->second, schema_check, options.registrations);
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
      std::size_t base_end = del->table.span.end().value();
      if (del->alias.has_value()) {
        base_end = del->alias->end().value();
      }
      if (del->index_hint.kind != IndexHintKind::None) {
        base_end = del->index_hint.span.end().value();
      }
      if (del->where.has_value()) {
        base_end = tree.expression(*del->where).span.end().value();
      }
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
    const CatalogTable& tbl = catalog->table(*matched_table);
    result->target_database_index = tbl.database_index;
    if (!matched_view.has_value()) {
      result->target_table_root_page = tbl.root_page;
    }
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
