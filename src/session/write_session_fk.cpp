#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "session_sql_runner.hpp"
#include "write_session_triggers_internal.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail {
namespace trigger_internal {
namespace {

struct ResolvedForeignKey {
  TableId parent_table_id{};
  std::vector<ColumnId> parent_columns{};
  std::vector<std::string> parent_collations{};
  bool is_parent_ipk = false;
};

[[nodiscard]] Result<ResolvedForeignKey> ResolveForeignKeyParent(const CatalogSnapshot& catalog,
                                                                 const CatalogTable& child,
                                                                 const CatalogForeignKey& fk) {
  const auto parent_id = catalog.FindTable(fk.parent_table, child.database_index);
  if (!parent_id.has_value()) {
    if (child.database_index == kMainDatabaseIndex || child.database_index == kTempDatabaseIndex) {
      const SchemaScope view_scope =
          child.database_index == kTempDatabaseIndex ? SchemaScope::Temp : SchemaScope::Main;
      if (const auto view_id = catalog.FindView(fk.parent_table, view_scope); view_id.has_value()) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic, "foreign key mismatch - \"" + child.name + "\" referencing \"" +
                                    catalog.view(*view_id).name + "\""));
      }
    }
    const std::string_view schema_label =
        child.database_index != kMainDatabaseIndex && !child.schema_name.empty()
            ? std::string_view{child.schema_name}
            : catalog.schema_name();
    return std::unexpected(Error::Create(
        ErrorCode::Generic, "no such table: " + std::string{schema_label} + "." + fk.parent_table));
  }
  const CatalogTable& parent = catalog.table(*parent_id);
  const std::size_t col_count = fk.child_columns.size();

  // Case 1: single-column FK targeting parent's INTEGER PRIMARY KEY.
  if (col_count == 1U && parent.rowid_alias.has_value()) {
    const ColumnId ipk = *parent.rowid_alias;
    if (fk.parent_columns.empty() ||
        CatalogNamesEqual(parent.columns[ipk.value].name, fk.parent_columns[0])) {
      return ResolvedForeignKey{
          .parent_table_id = *parent_id,
          .parent_columns = {ipk},
          .parent_collations = {"BINARY"},
          .is_parent_ipk = true,
      };
    }
  }

  // Case 2: non-partial UNIQUE or PRIMARY KEY index matching parent columns and collations.
  for (const IndexId idx_id : catalog.table_indexes(*parent_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    if (!idx.unique || idx.partial_predicate.has_value() || idx.key_term_count != col_count) {
      continue;
    }
    if (fk.parent_columns.empty()) {
      if (idx.origin != IndexOrigin::PrimaryKey) {
        continue;
      }
      std::vector<ColumnId> mapped;
      std::vector<std::string> colls;
      mapped.reserve(col_count);
      colls.reserve(col_count);
      bool all_cols = true;
      for (std::size_t i = 0; i < col_count; ++i) {
        const auto* col = std::get_if<ColumnId>(&idx.terms[i].target);
        if (col == nullptr) {
          all_cols = false;
          break;
        }
        mapped.push_back(*col);
        colls.push_back(idx.terms[i].collation_name);
      }
      if (all_cols) {
        return ResolvedForeignKey{
            .parent_table_id = *parent_id,
            .parent_columns = std::move(mapped),
            .parent_collations = std::move(colls),
            .is_parent_ipk = false,
        };
      }
    } else {
      std::vector<std::optional<ColumnId>> mapped(col_count);
      std::vector<std::string> colls(col_count);
      bool ok = true;
      for (std::size_t i = 0; i < col_count; ++i) {
        const auto* col = std::get_if<ColumnId>(&idx.terms[i].target);
        if (col == nullptr) {
          ok = false;
          break;
        }
        const CatalogColumn& pcol = parent.columns[col->value];
        if (!CatalogNamesEqual(idx.terms[i].collation_name, pcol.collation_name)) {
          ok = false;
          break;
        }
        bool matched = false;
        for (std::size_t j = 0; j < col_count; ++j) {
          if (!mapped[j].has_value() && CatalogNamesEqual(fk.parent_columns[j], pcol.name)) {
            mapped[j] = *col;
            colls[j] = idx.terms[i].collation_name;
            matched = true;
            break;
          }
        }
        if (!matched) {
          ok = false;
          break;
        }
      }
      if (ok) {
        std::vector<ColumnId> resolved_cols;
        resolved_cols.reserve(col_count);
        for (const auto& entry : mapped) {
          if (!entry.has_value()) {
            ok = false;
            break;
          }
          resolved_cols.push_back(*entry);
        }
        if (ok) {
          return ResolvedForeignKey{
              .parent_table_id = *parent_id,
              .parent_columns = std::move(resolved_cols),
              .parent_collations = std::move(colls),
              .is_parent_ipk = false,
          };
        }
      }
    }
  }

  return std::unexpected(Error::Create(
      ErrorCode::Generic,
      "foreign key mismatch - \"" + child.name + "\" referencing \"" + parent.name + "\""));
}

[[nodiscard]] bool KeyContainsNull(std::span<const SqlValue> row_vals,
                                   std::span<const ColumnId> key_cols) noexcept {
  for (const ColumnId col : key_cols) {
    if (col.value >= row_vals.size() || row_vals[col.value].type() == SqlValueType::Null) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool ChildColumnsModified(const CatalogTable& child, const CatalogForeignKey& fk,
                                        std::span<const std::string> updated_cols) noexcept {
  if (updated_cols.empty()) {
    return true;
  }
  for (const ColumnId col : fk.child_columns) {
    const std::string_view col_name = child.columns[col.value].name;
    for (const std::string& upd : updated_cols) {
      if (CatalogNamesEqual(col_name, upd)) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool ParentColumnsMightBeModified(const CatalogSnapshot& catalog, TableId parent_id,
                                                const CatalogTable& parent,
                                                const CatalogForeignKey& fk,
                                                std::span<const std::string> updated_cols) {
  if (updated_cols.empty()) {
    return true;
  }
  if (!fk.parent_columns.empty()) {
    for (const std::string& pcol : fk.parent_columns) {
      for (const std::string& upd : updated_cols) {
        if (CatalogNamesEqual(pcol, upd)) {
          return true;
        }
      }
    }
    return false;
  }
  if (parent.rowid_alias.has_value()) {
    const std::string_view pk_name = parent.columns[parent.rowid_alias->value].name;
    for (const std::string& upd : updated_cols) {
      if (CatalogNamesEqual(pk_name, upd)) {
        return true;
      }
    }
  }
  for (const IndexId idx_id : catalog.table_indexes(parent_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    if (idx.origin != IndexOrigin::PrimaryKey) {
      continue;
    }
    for (std::size_t i = 0; i < idx.key_term_count; ++i) {
      if (const auto* col = std::get_if<ColumnId>(&idx.terms[i].target); col != nullptr) {
        const std::string_view col_name = parent.columns[col->value].name;
        for (const std::string& upd : updated_cols) {
          if (CatalogNamesEqual(col_name, upd)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

[[nodiscard]] bool ParentKeyUnchanged(const ResolvedForeignKey& resolved,
                                      const TriggerRowValues& old_row,
                                      const TriggerRowValues& new_row,
                                      const SessionRegistrationSnapshot* registrations) noexcept {
  for (std::size_t i = 0; i < resolved.parent_columns.size(); ++i) {
    const ColumnId col = resolved.parent_columns[i];
    const SqlValue& old_v = old_row.values[col.value];
    const SqlValue& new_v = new_row.values[col.value];
    if (old_v.type() == SqlValueType::Null && new_v.type() == SqlValueType::Null) {
      continue;
    }
    if (old_v.type() == SqlValueType::Null || new_v.type() == SqlValueType::Null) {
      return false;
    }
    const Collation& coll =
        ResolveSessionCollation(CollationsOrEmpty(registrations), resolved.parent_collations[i]);
    if (CompareSqlValues(old_v, new_v, coll) != std::weak_ordering::equivalent) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::string BuildChildMatchPredicate(const CatalogTable& parent,
                                                   const CatalogTable& child,
                                                   const CatalogForeignKey& fk,
                                                   const ResolvedForeignKey& resolved,
                                                   std::string_view child_qualifier) {
  std::string where;
  for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
    if (i > 0U) {
      where.append(" AND ");
    }
    const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
    const CatalogColumn& ccol = child.columns[fk.child_columns[i].value];
    const std::string_view pcoll = resolved.parent_collations[i];
    const bool same_aff_coll =
        (pcol.affinity == ccol.affinity) && CatalogNamesEqual(pcoll, ccol.collation_name);
    const bool custom_pk_coll = !CatalogNamesEqual(pcoll, pcol.collation_name);
    where.append("OLD.");
    where.append(QuoteSqlIdentifier(pcol.name));
    if (custom_pk_coll) {
      where.append(" COLLATE ");
      where.append(QuoteSqlIdentifier(pcoll));
    }
    where.append(" = ");
    if (!same_aff_coll) {
      where.push_back('+');
    }
    if (!child_qualifier.empty()) {
      where.append(child_qualifier);
      where.push_back('.');
    }
    where.append(QuoteSqlIdentifier(ccol.name));
  }
  return where;
}

}  // namespace

[[nodiscard]] Result<SubQueryResult> RunReadOnlyQuery(
    const CatalogSnapshotPtr& catalog, std::uint64_t catalog_generation, BtreeDatabase& database,
    const TemporaryStorageFactory* temporary_storage, const std::atomic<bool>* interrupted,
    std::string_view sql, std::span<const SqlValue> params,
    const SessionRegistrationSnapshot* registrations,
    std::span<const VmAttachedDatabase> extra_databases) {
  const InternalSqlContext sql_ctx{
      .catalog = catalog,
      .catalog_generation = catalog_generation,
      .database = &database,
      .temporary_storage = temporary_storage,
      .interrupted = interrupted,
      .registrations = registrations,
      .extra_databases = extra_databases,
  };
  auto res = RunInternalReadOnlyQuery(sql_ctx, sql, params);
  if (!res.has_value()) {
    return std::unexpected(std::move(res.error()));
  }
  return SubQueryResult{
      .rows = std::move(res->rows),
      .column_names = std::move(res->column_names),
  };
}

bool TableHasForeignKeyInvolvement(const CatalogSnapshot& catalog,
                                   const CatalogTable& table) noexcept {
  if (!table.foreign_keys.empty()) {
    return true;
  }
  for (const CatalogTable& other : catalog.tables()) {
    if (other.database_index != table.database_index) {
      continue;
    }
    for (const CatalogForeignKey& fk : other.foreign_keys) {
      if (CatalogNamesEqual(fk.parent_table, table.name)) {
        return true;
      }
    }
  }
  return false;
}

bool TriggerExecutor::IsFkCounterZero(bool is_deferred) const noexcept {
  if (is_deferred) {
    return (ctx_.initial_deferred_fk + delta_deferred_fk_) == 0 &&
           (ctx_.initial_deferred_imm_fk + delta_deferred_imm_fk_) == 0;
  }
  return immediate_fk_violations_ == 0 &&
         (ctx_.initial_deferred_imm_fk + delta_deferred_imm_fk_) == 0;
}

void TriggerExecutor::AdjustFkCounter(bool is_deferred, std::int64_t delta) noexcept {
  if (is_deferred) {
    delta_deferred_fk_ += delta;
  } else if (ctx_.defer_foreign_keys) {
    delta_deferred_imm_fk_ += delta;
  } else {
    immediate_fk_violations_ += delta;
  }
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::ValidateForeignKeysForDml(
    TableId table_id, TriggerEvent event, std::span<const std::string> updated_cols,
    bool is_single_row_top_level_insert) {
  if (!ctx_.foreign_keys) {
    return {};
  }
  const CatalogTable& table = ctx_.catalog->table(table_id);

  // Child-side FKs (matches compile-time parent resolution even when 0 rows are affected).
  for (const CatalogForeignKey& fk : table.foreign_keys) {
    if (event == TriggerEvent::Update && !updated_cols.empty() &&
        !ChildColumnsModified(table, fk, updated_cols) &&
        !(CatalogNamesEqual(table.name, fk.parent_table) &&
          ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols))) {
      continue;
    }
    auto resolved = ResolveForeignKeyParent(*ctx_.catalog, table, fk);
    if (!resolved.has_value()) {
      if (ctx_.suppress_top_level_triggers && depth_ == 0U) {
        continue;
      }
      return std::unexpected(MakeFailure(std::move(resolved.error())));
    }
  }

  // Parent-side FKs (single-row top-level INSERT skips immediate non-deferred broken FKs per
  // SQLite).
  const auto all_tables = ctx_.catalog->tables();
  for (const CatalogTable& child : all_tables) {
    if (child.database_index != table.database_index) {
      continue;
    }
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, table.name)) {
        continue;
      }
      if (event == TriggerEvent::Update && !updated_cols.empty() &&
          !ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols)) {
        continue;
      }
      const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::DeferrableInitiallyDeferred;
      if (event == TriggerEvent::Insert && is_single_row_top_level_insert && !is_deferred &&
          !ctx_.defer_foreign_keys) {
        continue;
      }
      auto resolved = ResolveForeignKeyParent(*ctx_.catalog, child, fk);
      if (!resolved.has_value()) {
        if (ctx_.suppress_top_level_triggers && depth_ == 0U) {
          continue;
        }
        return std::unexpected(MakeFailure(std::move(resolved.error())));
      }
    }
  }
  return {};
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::CheckForeignKeysForRow(
    TableId table_id, const CatalogTable& table, const std::vector<SqlValue>* old_vals,
    const RowKey* old_key, const std::vector<SqlValue>* new_vals, const RowKey* new_key,
    std::span<const std::string> updated_cols, bool skip_immediate_parent_check) {
  if (!ctx_.foreign_keys) {
    return {};
  }

  // Helper: check whether a parent row matches the child key values (using parent affinity & coll).
  const auto parent_row_exists =
      [&](const CatalogTable& parent, const ResolvedForeignKey& resolved,
          std::span<const SqlValue> child_vals,
          std::span<const ColumnId> child_cols) -> std::expected<bool, TriggeredExecutionFailure> {
    if (resolved.is_parent_ipk && !parent.without_rowid) {
      const SqlValue& raw = child_vals[child_cols[0].value];
      const auto coerced = LosslessRowIdValue(raw);
      if (!coerced.has_value()) {
        return false;
      }
      BtreeDatabase* const parent_db = DatabaseFor(parent.database_index);
      if (parent_db == nullptr) {
        return std::unexpected(
            MakeFailure(Error::Create(ErrorCode::Internal, "parent database is unavailable")));
      }
      auto cursor = TableBtreeCursor::Open(*parent_db, PageNumber{parent.root_page.value});
      if (!cursor.has_value()) {
        return std::unexpected(MakeFailure(std::move(cursor.error())));
      }
      auto seeked = cursor->Seek(*coerced, BtreeSeekMode::Equal);
      if (!seeked.has_value()) {
        return std::unexpected(MakeFailure(std::move(seeked.error())));
      }
      return *seeked;
    }
    std::string sql =
        "SELECT 1 FROM " + QualifiedTableSql(*ctx_.catalog, parent) + " AS __fk_parent WHERE ";
    std::vector<SqlValue> params;
    params.reserve(child_cols.size());
    for (std::size_t i = 0; i < child_cols.size(); ++i) {
      if (i > 0U) {
        sql.append(" AND ");
      }
      const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
      const std::string_view pcoll = resolved.parent_collations[i];
      sql.append("__fk_parent." + QuoteSqlIdentifier(pcol.name));
      if (!CatalogNamesEqual(pcoll, pcol.collation_name)) {
        sql.append(" COLLATE " + QuoteSqlIdentifier(pcoll));
      }
      sql.append(" = ?" + std::to_string(i + 1U));
      params.push_back(child_vals[child_cols[i].value].Clone());
    }
    sql.append(" LIMIT 1");
    auto res = ExecuteSubSelect(sql, params, nullptr);
    if (!res.has_value()) {
      return std::unexpected(std::move(res.error()));
    }
    return !res->rows.empty();
  };

  // Helper: count child rows matching parent row's key (excluding exclude_key when self-ref).
  const auto count_matching_children =
      [&](const CatalogTable& parent, TableId child_id, const CatalogTable& child,
          const CatalogForeignKey& fk, const ResolvedForeignKey& resolved,
          const std::vector<SqlValue>& parent_vals, const RowKey* parent_key,
          const RowKey* exclude_key) -> std::expected<std::int64_t, TriggeredExecutionFailure> {
    const std::int64_t parent_rowid = parent_key != nullptr ? parent_key->rowid : -1;
    const TriggerRowValues parent_row =
        MakeTableTriggerRow(parent, CloneValues(parent_vals), parent_rowid);
    const TriggerBindContext bind_ctx{
        .old_row = &parent_row,
        .new_row = nullptr,
        .conflict_override = ConflictAction::Abort,
    };
    const std::string pred = BuildChildMatchPredicate(parent, child, fk, resolved, "__fk_child");
    if (exclude_key == nullptr) {
      const std::string sql = "SELECT COUNT(*) FROM " + QualifiedTableSql(*ctx_.catalog, child) +
                              " AS __fk_child WHERE " + pred;
      auto res = ExecuteSubSelect(sql, {}, &bind_ctx);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      if (!res->rows.empty() && !res->rows[0].empty()) {
        if (const auto iv = res->rows[0][0].integer_value(); iv.has_value()) {
          return *iv;
        }
      }
      return 0;
    }
    if (child.without_rowid) {
      const auto pk_id = ctx_.catalog->primary_key_index(child_id);
      if (!pk_id.has_value()) {
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
      }
      std::vector<SqlValue> params;
      auto pk_where = BuildWithoutRowIdPkWhereClause(child, ctx_.catalog->index(*pk_id),
                                                     "__fk_child", params, exclude_key->pk_values);
      if (!pk_where.has_value()) {
        return std::unexpected(MakeFailure(std::move(pk_where.error())));
      }
      const std::string sql = "SELECT COUNT(*) FROM " + QualifiedTableSql(*ctx_.catalog, child) +
                              " AS __fk_child WHERE " + pred + " AND NOT (" + *pk_where + ")";
      auto res = ExecuteSubSelect(sql, params, &bind_ctx);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      if (!res->rows.empty() && !res->rows[0].empty()) {
        if (const auto iv = res->rows[0][0].integer_value(); iv.has_value()) {
          return *iv;
        }
      }
      return 0;
    }
    const std::int64_t exclude_rowid = exclude_key->rowid;
    if (const auto rowid_ref = RowIdReferenceForTable(child); rowid_ref.has_value()) {
      const std::string sql = "SELECT COUNT(*) FROM " + QualifiedTableSql(*ctx_.catalog, child) +
                              " AS __fk_child WHERE " + pred + " AND __fk_child." + *rowid_ref +
                              " != ?1";
      const std::array<SqlValue, 1U> params{SqlValue::Integer(exclude_rowid)};
      auto res = ExecuteSubSelect(sql, params, &bind_ctx);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      if (!res->rows.empty() && !res->rows[0].empty()) {
        if (const auto iv = res->rows[0][0].integer_value(); iv.has_value()) {
          return *iv;
        }
      }
      return 0;
    }
    // Fallback when self-referencing table shadows rowid, _rowid_, and oid.
    auto cursor = TableBtreeCursor::Open(*ctx_.database, PageNumber{child.root_page.value});
    if (!cursor.has_value()) {
      return std::unexpected(MakeFailure(std::move(cursor.error())));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      return std::unexpected(MakeFailure(std::move(positioned.error())));
    }
    std::int64_t count = 0;
    while (*positioned) {
      auto rid = cursor->rowid();
      if (!rid.has_value()) {
        return std::unexpected(MakeFailure(std::move(rid.error())));
      }
      if (*rid != exclude_rowid) {
        auto payload = cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(MakeFailure(std::move(payload.error())));
        }
        auto row_vals = DecodeTablePayload(child, *rid, payload->view());
        if (!row_vals.has_value()) {
          return std::unexpected(std::move(row_vals.error()));
        }
        bool match = true;
        for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
          const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
          const SqlValue& pv = parent_vals[resolved.parent_columns[i].value];
          const SqlValue& cv = (*row_vals)[fk.child_columns[i].value];
          if (cv.type() == SqlValueType::Null) {
            match = false;
            break;
          }
          const SqlValue coerced = ApplyAffinity(cv.Clone(), pcol.affinity);
          const Collation& coll = ResolveSessionCollation(CollationsOrEmpty(ctx_.registrations),
                                                          resolved.parent_collations[i]);
          if (CompareSqlValues(pv, coerced, coll) != std::weak_ordering::equivalent) {
            match = false;
            break;
          }
        }
        if (match) {
          ++count;
        }
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        return std::unexpected(MakeFailure(std::move(positioned.error())));
      }
    }
    return count;
  };

  // Loop 1: Foreign keys where `table` is the child table.
  for (const CatalogForeignKey& fk : table.foreign_keys) {
    if (!updated_cols.empty() && !ChildColumnsModified(table, fk, updated_cols) &&
        !(CatalogNamesEqual(table.name, fk.parent_table) &&
          ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols))) {
      continue;
    }
    auto resolved = ResolveForeignKeyParent(*ctx_.catalog, table, fk);
    if (!resolved.has_value()) {
      if (ctx_.suppress_top_level_triggers && depth_ == 0U) {
        const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::DeferrableInitiallyDeferred;
        if (!ctx_.catalog->FindTable(fk.parent_table, table.database_index).has_value() &&
            old_vals != nullptr && !IsFkCounterZero(is_deferred) &&
            !KeyContainsNull(*old_vals, fk.child_columns)) {
          AdjustFkCounter(is_deferred, -1);
        }
        continue;
      }
      return std::unexpected(MakeFailure(std::move(resolved.error())));
    }
    const CatalogTable& parent = ctx_.catalog->table(resolved->parent_table_id);
    const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::DeferrableInitiallyDeferred;

    if (old_vals != nullptr) {
      if (!IsFkCounterZero(is_deferred) && !KeyContainsNull(*old_vals, fk.child_columns)) {
        auto exists = parent_row_exists(parent, *resolved, *old_vals, fk.child_columns);
        if (!exists.has_value()) {
          return std::unexpected(std::move(exists.error()));
        }
        if (!*exists) {
          AdjustFkCounter(is_deferred, -1);
        }
      }
    }
    if (new_vals != nullptr) {
      if (!KeyContainsNull(*new_vals, fk.child_columns)) {
        auto exists = parent_row_exists(parent, *resolved, *new_vals, fk.child_columns);
        if (!exists.has_value()) {
          return std::unexpected(std::move(exists.error()));
        }
        if (!*exists) {
          AdjustFkCounter(is_deferred, +1);
        }
      }
    }
  }

  // Loop 2: Foreign keys in all tables referencing `table` as parent.
  const auto all_tables = ctx_.catalog->tables();
  for (std::size_t child_idx = 0; child_idx < all_tables.size(); ++child_idx) {
    const CatalogTable& child = all_tables[child_idx];
    if (child.database_index != table.database_index) {
      continue;
    }
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, table.name)) {
        continue;
      }
      if (!updated_cols.empty() &&
          !ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols)) {
        continue;
      }
      const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::DeferrableInitiallyDeferred;
      if (skip_immediate_parent_check && !is_deferred && !ctx_.defer_foreign_keys) {
        continue;
      }
      auto resolved = ResolveForeignKeyParent(*ctx_.catalog, child, fk);
      if (!resolved.has_value()) {
        if (ctx_.suppress_top_level_triggers && depth_ == 0U) {
          continue;
        }
        return std::unexpected(MakeFailure(std::move(resolved.error())));
      }
      const bool is_self_ref = (child_idx == table_id.value);

      if (new_vals != nullptr) {
        if (!IsFkCounterZero(is_deferred) &&
            !KeyContainsNull(*new_vals, resolved->parent_columns)) {
          const RowKey* const exclude = is_self_ref ? new_key : nullptr;
          auto count = count_matching_children(table, TableId{child_idx}, child, fk, *resolved,
                                               *new_vals, new_key, exclude);
          if (!count.has_value()) {
            return std::unexpected(std::move(count.error()));
          }
          if (*count > 0) {
            AdjustFkCounter(is_deferred, -(*count));
          }
        }
      }
      if (old_vals != nullptr) {
        if (!KeyContainsNull(*old_vals, resolved->parent_columns)) {
          const RowKey* const exclude = is_self_ref ? old_key : nullptr;
          auto count = count_matching_children(table, TableId{child_idx}, child, fk, *resolved,
                                               *old_vals, old_key, exclude);
          if (!count.has_value()) {
            return std::unexpected(std::move(count.error()));
          }
          if (*count > 0) {
            AdjustFkCounter(is_deferred, *count);
          }
        }
      }
    }
  }
  return {};
}

void TriggerExecutor::PushFkActions(TableId parent_table_id, TriggerEvent event,
                                    TriggerRowValues old_row,
                                    std::optional<TriggerRowValues> new_row,
                                    std::span<const std::string> updated_cols) {
  if (!ctx_.foreign_keys) {
    return;
  }
  const CatalogTable& parent = ctx_.catalog->table(parent_table_id);
  bool any_action = false;
  for (const CatalogTable& child : ctx_.catalog->tables()) {
    if (child.database_index != parent.database_index) {
      continue;
    }
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, parent.name)) {
        continue;
      }
      const ForeignKeyAction act = (event == TriggerEvent::Update) ? fk.on_update : fk.on_delete;
      if (act != ForeignKeyAction::NoAction) {
        any_action = true;
        break;
      }
    }
    if (any_action) {
      break;
    }
  }
  if (!any_action) {
    return;
  }
  FkActionsFrame frame{
      .parent_table_id = parent_table_id,
      .event = event,
      .old_row = std::move(old_row),
      .new_row = std::move(new_row),
      .updated_cols = {updated_cols.begin(), updated_cols.end()},
  };
  frames_.push_back(std::make_unique<ExecFrame>(std::move(frame)));
}

std::expected<void, TriggeredExecutionFailure> TriggerExecutor::StepFkActions(FkActionsFrame& f) {
  const CatalogTable& parent = ctx_.catalog->table(f.parent_table_id);
  const auto all_tables = ctx_.catalog->tables();

  while (f.child_table_index < all_tables.size()) {
    const CatalogTable& child = all_tables[f.child_table_index];
    if (child.database_index != parent.database_index || f.fk_index >= child.foreign_keys.size()) {
      ++f.child_table_index;
      f.fk_index = 0U;
      continue;
    }
    // Iterate child's FKs in reverse declaration order (matching SQLite's FK list order).
    const std::size_t rev_idx = child.foreign_keys.size() - 1U - f.fk_index;
    ++f.fk_index;
    const CatalogForeignKey& fk = child.foreign_keys[rev_idx];
    if (!CatalogNamesEqual(fk.parent_table, parent.name)) {
      continue;
    }
    const ForeignKeyAction action = (f.event == TriggerEvent::Update) ? fk.on_update : fk.on_delete;
    if (action == ForeignKeyAction::NoAction) {
      continue;
    }
    if (action == ForeignKeyAction::Restrict && ctx_.defer_foreign_keys) {
      continue;
    }
    if (f.event == TriggerEvent::Update &&
        !ParentColumnsMightBeModified(*ctx_.catalog, f.parent_table_id, parent, fk,
                                      f.updated_cols)) {
      continue;
    }
    auto resolved = ResolveForeignKeyParent(*ctx_.catalog, child, fk);
    if (!resolved.has_value()) {
      const std::size_t frame_depth = f.depth_entered ? depth_ - 1U : depth_;
      if (ctx_.suppress_top_level_triggers && frame_depth == 0U) {
        continue;
      }
      return std::unexpected(MakeFailure(std::move(resolved.error())));
    }
    if (!f.old_row.has_value() || KeyContainsNull(f.old_row->values, resolved->parent_columns)) {
      continue;
    }
    if (f.event == TriggerEvent::Update) {
      if (!f.new_row.has_value() ||
          ParentKeyUnchanged(*resolved, *f.old_row, *f.new_row, ctx_.registrations)) {
        continue;
      }
    }

    // Check if any child row matches OLD parent key (using aliased __fk_child to avoid OLD
    // shadowing).
    const TriggerBindContext check_ctx{
        .old_row = &*f.old_row,
        .new_row = f.new_row.has_value() ? &*f.new_row : nullptr,
        .conflict_override = ConflictAction::Abort,
    };
    const std::string check_where =
        BuildChildMatchPredicate(parent, child, fk, *resolved, "__fk_child");
    const std::string check_sql = "SELECT 1 FROM " + QualifiedTableSql(*ctx_.catalog, child) +
                                  " AS __fk_child WHERE " + check_where + " LIMIT 1";
    auto has_match = ExecuteSubSelect(check_sql, {}, &check_ctx);
    if (!has_match.has_value()) {
      return std::unexpected(std::move(has_match.error()));
    }
    if (has_match->rows.empty()) {
      continue;
    }

    if (!f.depth_entered) {
      if (depth_ >= kMaxTriggerDepth) {
        return std::unexpected(
            MakeFailure(Error::Create(ErrorCode::Generic, "too many levels of trigger recursion")));
      }
      ++depth_;
      f.depth_entered = true;
    }

    if (action == ForeignKeyAction::Restrict) {
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"),
                      VmFailureAction::Abort));
    }

    const bool child_shadows_old_new =
        CatalogNamesEqual(child.name, "OLD") || CatalogNamesEqual(child.name, "NEW");
    std::vector<SqlValue> bound_params;
    std::vector<TriggeredParameterOccurrence> param_occs;
    std::string dml_where;
    if (!child_shadows_old_new) {
      dml_where = BuildChildMatchPredicate(parent, child, fk, *resolved, "");
    } else if (child.without_rowid) {
      const auto pk_id = ctx_.catalog->primary_key_index(TableId{f.child_table_index});
      if (!pk_id.has_value()) {
        return std::unexpected(MakeFailure(
            Error::Create(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index")));
      }
      const CatalogIndex& pk_idx = ctx_.catalog->index(*pk_id);
      std::string pk_select = "SELECT ";
      for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
        if (t > 0U) {
          pk_select.append(", ");
        }
        const auto* cid = std::get_if<ColumnId>(&pk_idx.terms[t].target);
        if (cid == nullptr || cid->value >= child.columns.size()) {
          return std::unexpected(MakeFailure(
              Error::Create(ErrorCode::Corruption, "WITHOUT ROWID primary key term out of range")));
        }
        pk_select.append("__fk_child." + QuoteSqlIdentifier(child.columns[cid->value].name));
      }
      pk_select.append(" FROM " + QualifiedTableSql(*ctx_.catalog, child) +
                       " AS __fk_child WHERE " + check_where);
      auto matched_pks = ExecuteSubSelect(pk_select, {}, &check_ctx);
      if (!matched_pks.has_value()) {
        return std::unexpected(std::move(matched_pks.error()));
      }
      if (matched_pks->rows.empty()) {
        continue;
      }
      for (std::size_t r = 0U; r < matched_pks->rows.size(); ++r) {
        if (r > 0U) {
          dml_where.append(" OR ");
        }
        auto clause =
            BuildWithoutRowIdPkWhereClause(child, pk_idx, "", bound_params, matched_pks->rows[r]);
        if (!clause.has_value()) {
          return std::unexpected(MakeFailure(std::move(clause.error())));
        }
        dml_where.push_back('(');
        dml_where.append(*clause);
        dml_where.push_back(')');
      }
    } else {
      const auto child_rowid_ref = RowIdReferenceForTable(child);
      if (!child_rowid_ref.has_value()) {
        return std::unexpected(
            MakeFailure(Error::Create(ErrorCode::Generic,
                                      "FK action on table named OLD/NEW shadowing rowid, _rowid_, "
                                      "and oid is not supported")));
      }
      dml_where = *child_rowid_ref + " IN (SELECT __fk_child." + *child_rowid_ref + " FROM " +
                  QualifiedTargetSql(*ctx_.catalog, child.name) + " AS __fk_child WHERE " +
                  check_where + ")";
    }

    std::string dml_sql;
    const std::string child_target = child.database_index != kMainDatabaseIndex
                                         ? QualifiedTableSql(*ctx_.catalog, child)
                                         : QuoteSqlIdentifier(child.name);
    if (f.event == TriggerEvent::Delete && action == ForeignKeyAction::Cascade) {
      dml_sql = "DELETE FROM ";
      dml_sql.append(child_target);
      dml_sql.append(" WHERE ");
      dml_sql.append(dml_where);
    } else {
      dml_sql = "UPDATE " + child_target + " SET ";
      for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
        if (i > 0U) {
          dml_sql.append(", ");
        }
        const CatalogColumn& ccol = child.columns[fk.child_columns[i].value];
        dml_sql.append(QuoteSqlIdentifier(ccol.name));
        dml_sql.append(" = ");
        if (action == ForeignKeyAction::Cascade) {
          const ColumnId pcol = resolved->parent_columns[i];
          if (!child_shadows_old_new) {
            dml_sql.append("NEW.");
            dml_sql.append(QuoteSqlIdentifier(parent.columns[pcol.value].name));
          } else if (f.new_row.has_value()) {
            bound_params.push_back(f.new_row->values[pcol.value].Clone());
            dml_sql.append("?" + std::to_string(bound_params.size()));
          } else {
            dml_sql.append("NULL");
          }
        } else if (action == ForeignKeyAction::SetNull) {
          dml_sql.append("NULL");
        } else if (action == ForeignKeyAction::SetDefault) {
          if (ccol.missing_record_value != nullptr) {
            bound_params.push_back(ccol.missing_record_value->Clone());
            dml_sql.append("?" + std::to_string(bound_params.size()));
          } else if (ccol.default_expression.has_value()) {
            const SyntaxTree& def_tree =
                ctx_.catalog->definition(ccol.default_expression->definition);
            const SourceSpan expr_span =
                def_tree.expression(ccol.default_expression->expression).span;
            dml_sql.push_back('(');
            dml_sql.append(SliceSpan(def_tree, expr_span));
            dml_sql.push_back(')');
          } else {
            dml_sql.append("NULL");
          }
        }
      }
      dml_sql.append(" WHERE ");
      dml_sql.append(dml_where);
    }

    auto parsed = ParseOne(Utf8View{dml_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return std::unexpected(
          MakeFailure(Error::Create(ErrorCode::Internal, "unable to parse FK action DML")));
    }
    if (!bound_params.empty()) {
      for (const Expression& expr : parsed->tree->expressions()) {
        if (std::holds_alternative<VariableExpression>(expr.payload)) {
          const std::string_view tok = SliceSpan(*parsed->tree, expr.span);
          if (tok.size() >= 2U && tok.front() == '?') {
            std::size_t idx_val = 0U;
            for (std::size_t k = 1U; k < tok.size(); ++k) {
              idx_val = (idx_val * 10U) + static_cast<std::size_t>(tok[k] - '0');
            }
            param_occs.push_back(TriggeredParameterOccurrence{.span = expr.span, .index = idx_val});
          }
        }
      }
      std::ranges::sort(param_occs, [](const TriggeredParameterOccurrence& a,
                                       const TriggeredParameterOccurrence& b) {
        return a.span.begin().value() < b.span.begin().value();
      });
    }
    auto pushed = PushDmlFrame(
        DmlFrameSource{
            .full_sql = dml_sql,
            .stmt_sql = dml_sql,
            .tree = &*parsed->tree,
            .body_stmt_override = nullptr,
        },
        param_occs, bound_params, &check_ctx, false, nullptr, true);
    if (!pushed.has_value()) {
      return std::unexpected(std::move(pushed.error()));
    }
    return {};
  }

  if (f.depth_entered) {
    --depth_;
  }
  frames_.pop_back();
  return {};
}

}  // namespace trigger_internal

Result<std::vector<ForeignKeyCheckViolation>> ExecuteForeignKeyCheck(
    const CatalogSnapshotPtr& catalog, std::uint64_t catalog_generation, BtreeDatabase& database,
    const TemporaryStorageFactory* temporary_storage, const std::atomic<bool>* interrupted,
    const std::optional<std::string>& target_table,
    const SessionRegistrationSnapshot* registrations,
    std::span<const VmAttachedDatabase> extra_databases,
    std::optional<std::uint16_t> target_database_index) {
  using namespace trigger_internal;
  std::vector<ForeignKeyCheckViolation> violations;
  if (catalog == nullptr) {
    return violations;
  }

  const auto db_for = [&](std::uint16_t db_index) -> BtreeDatabase* {
    if (db_index == kMainDatabaseIndex) {
      return &database;
    }
    for (const VmAttachedDatabase& extra : extra_databases) {
      if (extra.database_index == db_index) {
        return extra.database;
      }
    }
    return nullptr;
  };

  std::vector<TableId> tables_to_check;
  if (target_table.has_value()) {
    const auto found = target_database_index.has_value()
                           ? catalog->FindTable(*target_table, *target_database_index)
                           : catalog->FindTable(*target_table);
    if (!found.has_value()) {
      const bool view_found =
          target_database_index.has_value()
              ? ((*target_database_index == kMainDatabaseIndex ||
                  *target_database_index == kTempDatabaseIndex) &&
                 catalog
                     ->FindView(*target_table, *target_database_index == kTempDatabaseIndex
                                                   ? SchemaScope::Temp
                                                   : SchemaScope::Main)
                     .has_value())
              : catalog->FindView(*target_table).has_value();
      if (view_found) {
        return violations;
      }
      return std::unexpected(Error::Create(ErrorCode::Generic, "no such table: " + *target_table));
    }
    tables_to_check.push_back(*found);
  } else {
    const std::uint16_t check_db = target_database_index.value_or(kMainDatabaseIndex);
    const auto all = catalog->tables();
    tables_to_check.reserve(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
      if (all[i].database_index == check_db) {
        tables_to_check.push_back(TableId{i});
      }
    }
  }

  for (const TableId child_id : tables_to_check) {
    const CatalogTable& child = catalog->table(child_id);
    if (child.foreign_keys.empty()) {
      continue;
    }

    // Order FKs by fkid ascending (reverse declaration order, matching SQLite).
    std::vector<std::size_t> fk_order(child.foreign_keys.size());
    for (std::size_t i = 0; i < child.foreign_keys.size(); ++i) {
      fk_order[i] = child.foreign_keys.size() - 1U - i;
    }

    // Pre-validate all FKs whose parent table or view exists (matching PRAGMA foreign_key_check).
    std::vector<std::optional<ResolvedForeignKey>> resolved_fks(fk_order.size());
    for (std::size_t pos = 0; pos < fk_order.size(); ++pos) {
      const CatalogForeignKey& fk = child.foreign_keys[fk_order[pos]];
      const bool parent_table_exists =
          catalog->FindTable(fk.parent_table, child.database_index).has_value();
      const bool parent_view_exists =
          (child.database_index == kMainDatabaseIndex ||
           child.database_index == kTempDatabaseIndex) &&
          catalog
              ->FindView(fk.parent_table, child.database_index == kTempDatabaseIndex
                                              ? SchemaScope::Temp
                                              : SchemaScope::Main)
              .has_value();
      if (!parent_table_exists && !parent_view_exists) {
        continue;
      }
      auto resolved = ResolveForeignKeyParent(*catalog, child, fk);
      if (!resolved.has_value()) {
        return std::unexpected(std::move(resolved.error()));
      }
      resolved_fks[pos] = std::move(*resolved);
    }

    // Scan child rows (rowid + column values).
    struct ChildRow {
      std::optional<std::int64_t> rowid{};
      std::vector<SqlValue> values{};
    };
    std::vector<ChildRow> rows;
    const std::optional<std::string> child_rref =
        (!child.without_rowid && child.has_virtual_columns) ? RowIdReferenceForTable(child)
                                                            : std::nullopt;
    if (child_rref.has_value()) {
      std::string scan_sql = "SELECT " + *child_rref;
      for (const CatalogColumn& col : child.columns) {
        scan_sql.append(", " + QuoteSqlIdentifier(col.name));
      }
      scan_sql.append(" FROM " + QualifiedTableSql(*catalog, child));
      auto scanned = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                      interrupted, scan_sql, {}, registrations, extra_databases);
      if (!scanned.has_value()) {
        return std::unexpected(std::move(scanned.error()));
      }
      for (auto& r : scanned->rows) {
        if (r.size() != child.columns.size() + 1U) {
          continue;
        }
        const std::optional<std::int64_t> rid = r[0].integer_value();
        std::vector<SqlValue> vals;
        vals.reserve(child.columns.size());
        for (std::size_t c = 0; c < child.columns.size(); ++c) {
          vals.push_back(std::move(r[c + 1U]));
        }
        rows.push_back(ChildRow{.rowid = rid, .values = std::move(vals)});
      }
    } else if (!child.without_rowid) {
      BtreeDatabase* const child_db = db_for(child.database_index);
      if (child_db == nullptr) {
        return std::unexpected(Error::Create(
            ErrorCode::Internal, "attached database unavailable for foreign_key_check"));
      }
      auto cursor = TableBtreeCursor::Open(*child_db, PageNumber{child.root_page.value});
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      auto positioned = cursor->First();
      if (!positioned.has_value()) {
        return std::unexpected(std::move(positioned.error()));
      }
      while (*positioned) {
        auto rid = cursor->rowid();
        if (!rid.has_value()) {
          return std::unexpected(std::move(rid.error()));
        }
        auto payload = cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        auto decoded = DecodeRecord(payload->view());
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        std::vector<SqlValue> vals;
        vals.reserve(child.columns.size());
        for (std::size_t c = 0; c < child.columns.size(); ++c) {
          const CatalogColumn& col = child.columns[c];
          if (child.rowid_alias.has_value() && child.rowid_alias->value == c) {
            vals.push_back(SqlValue::Integer(*rid));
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
        rows.push_back(ChildRow{.rowid = *rid, .values = std::move(vals)});
        positioned = cursor->Next();
        if (!positioned.has_value()) {
          return std::unexpected(std::move(positioned.error()));
        }
      }
    } else {
      std::string scan_sql = "SELECT ";
      for (std::size_t c = 0; c < child.columns.size(); ++c) {
        if (c > 0U) {
          scan_sql.append(", ");
        }
        scan_sql.append(QuoteSqlIdentifier(child.columns[c].name));
      }
      scan_sql.append(" FROM " + QualifiedTableSql(*catalog, child));
      auto scanned = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                      interrupted, scan_sql, {}, registrations, extra_databases);
      if (!scanned.has_value()) {
        return std::unexpected(std::move(scanned.error()));
      }
      for (auto& r : scanned->rows) {
        rows.push_back(ChildRow{.rowid = std::nullopt, .values = std::move(r)});
      }
    }

    for (const ChildRow& crow : rows) {
      for (std::size_t pos = 0; pos < fk_order.size(); ++pos) {
        const CatalogForeignKey& fk = child.foreign_keys[fk_order[pos]];
        if (KeyContainsNull(crow.values, fk.child_columns)) {
          continue;
        }
        if (!resolved_fks[pos].has_value()) {
          violations.push_back(ForeignKeyCheckViolation{
              .table = child.name,
              .rowid = crow.rowid,
              .parent = fk.parent_table,
              .fkid = static_cast<std::int64_t>(fk.fkid),
          });
          continue;
        }
        const ResolvedForeignKey& resolved = *resolved_fks[pos];
        const CatalogTable& parent = catalog->table(resolved.parent_table_id);
        bool matched = false;
        if (resolved.is_parent_ipk) {
          const SqlValue& raw = crow.values[fk.child_columns[0].value];
          if (const auto coerced = LosslessRowIdValue(raw); coerced.has_value()) {
            const std::string sql =
                "SELECT 1 FROM " + QualifiedTableSql(*catalog, parent) +
                " AS __fk_parent WHERE __fk_parent." +
                QuoteSqlIdentifier(parent.columns[resolved.parent_columns[0].value].name) + " = " +
                std::to_string(*coerced) + " LIMIT 1";
            auto found = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                          interrupted, sql, {}, registrations, extra_databases);
            if (!found.has_value()) {
              return std::unexpected(std::move(found.error()));
            }
            matched = !found->rows.empty();
          }
        } else {
          std::string sql =
              "SELECT 1 FROM " + QualifiedTableSql(*catalog, parent) + " AS __fk_parent WHERE ";
          std::vector<SqlValue> params;
          params.reserve(fk.child_columns.size());
          for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
            if (i > 0U) {
              sql.append(" AND ");
            }
            const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
            const std::string_view pcoll = resolved.parent_collations[i];
            sql.append("__fk_parent." + QuoteSqlIdentifier(pcol.name));
            if (!CatalogNamesEqual(pcoll, pcol.collation_name)) {
              sql.append(" COLLATE " + QuoteSqlIdentifier(pcoll));
            }
            sql.append(" = ?" + std::to_string(i + 1U));
            params.push_back(crow.values[fk.child_columns[i].value].Clone());
          }
          sql.append(" LIMIT 1");
          auto found = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                        interrupted, sql, params, registrations, extra_databases);
          if (!found.has_value()) {
            return std::unexpected(std::move(found.error()));
          }
          matched = !found->rows.empty();
        }
        if (!matched) {
          violations.push_back(ForeignKeyCheckViolation{
              .table = child.name,
              .rowid = crow.rowid,
              .parent = fk.parent_table,
              .fkid = static_cast<std::int64_t>(fk.fkid),
          });
        }
      }
    }
  }
  return violations;
}

}  // namespace modern_sqlite::session_detail
