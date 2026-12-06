#include <algorithm>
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

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "write_session_triggers_internal.hpp"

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
  const auto parent_id = catalog.FindTable(fk.parent_table);
  if (!parent_id.has_value()) {
    if (const auto view_id = catalog.FindView(fk.parent_table); view_id.has_value()) {
      return std::unexpected(TriggerError(
          ErrorCode::kGeneric, "foreign key mismatch - \"" + child.name + "\" referencing \"" +
                                   catalog.view(*view_id).name + "\""));
    }
    return std::unexpected(TriggerError(
        ErrorCode::kGeneric,
        "no such table: " + std::string{catalog.schema_name()} + "." + fk.parent_table));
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
      if (idx.origin != IndexOrigin::kPrimaryKey) {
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

  return std::unexpected(TriggerError(
      ErrorCode::kGeneric,
      "foreign key mismatch - \"" + child.name + "\" referencing \"" + parent.name + "\""));
}

[[nodiscard]] bool KeyContainsNull(std::span<const SqlValue> row_vals,
                                   std::span<const ColumnId> key_cols) noexcept {
  for (const ColumnId col : key_cols) {
    if (col.value >= row_vals.size() || row_vals[col.value].type() == SqlValueType::kNull) {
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
    if (idx.origin != IndexOrigin::kPrimaryKey) {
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
    if (old_v.type() == SqlValueType::kNull && new_v.type() == SqlValueType::kNull) {
      continue;
    }
    if (old_v.type() == SqlValueType::kNull || new_v.type() == SqlValueType::kNull) {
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
    where.append(QuoteIdent(pcol.name));
    if (custom_pk_coll) {
      where.append(" COLLATE ");
      where.append(QuoteIdent(pcoll));
    }
    where.append(" = ");
    if (!same_aff_coll) {
      where.push_back('+');
    }
    if (!child_qualifier.empty()) {
      where.append(child_qualifier);
      where.push_back('.');
    }
    where.append(QuoteIdent(ccol.name));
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
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        TriggerError(ErrorCode::kGeneric, "unable to parse foreign_key_check query"));
  }
  auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!bound.has_value()) {
    return std::unexpected(TriggerError(bound.error().base_error_code(), bound.error().detail));
  }
  auto logical = BuildLogicalStatementPlan(std::move(*bound));
  if (!logical.has_value()) {
    return std::unexpected(TriggerError(logical.error().base_error_code(), logical.error().detail));
  }
  auto physical = OptimizeLogicalStatementPlan(
      std::move(*logical),
      OptimizerOptions{
          .allow_file_backed_automatic_indexes =
              temporary_storage != nullptr && temporary_storage->file_spill_enabled(),
      });
  if (!physical.has_value()) {
    return std::unexpected(
        TriggerError(physical.error().base_error_code(), physical.error().detail));
  }
  const auto* read_plan = std::get_if<PhysicalPlan>(&*physical);
  if (read_plan == nullptr) {
    return std::unexpected(TriggerError(ErrorCode::kInternal, "expected read plan"));
  }
  auto lowered = LowerPlan(*read_plan);
  if (!lowered.has_value()) {
    return std::unexpected(TriggerError(lowered.error().base_error_code(), lowered.error().detail));
  }
  auto vm = Vm::Create(*lowered, VmEnvOrCore(registrations));
  if (!vm.has_value()) {
    return std::unexpected(std::move(vm.error()));
  }
  for (std::size_t idx = 0; idx < lowered->parameter_count() && idx < params.size(); ++idx) {
    if (auto status = vm->Bind(ParameterId{static_cast<std::uint32_t>(idx)}, params[idx]);
        !status.has_value()) {
      return std::unexpected(std::move(status.error()));
    }
  }
  VmExecutionContext vm_ctx =
      temporary_storage != nullptr
          ? VmExecutionContext{database, catalog_generation, *temporary_storage, interrupted}
          : VmExecutionContext{database, catalog_generation, interrupted};
  if (!extra_databases.empty()) {
    vm_ctx.WithExtraDatabases(extra_databases);
  }
  auto attached = vm->AttachExecutionContext(vm_ctx);
  if (!attached.has_value()) {
    return std::unexpected(std::move(attached.error()));
  }
  SubQueryResult out;
  for (const auto& col : lowered->result_columns()) {
    out.column_names.push_back(col.name);
  }
  while (true) {
    auto step = vm->Step();
    if (!step.has_value()) {
      if (const auto detached = vm->DetachExecutionContext(); !detached.has_value()) {
        return std::unexpected(std::move(step.error()));
      }
      return std::unexpected(std::move(step.error()));
    }
    if (*step == VmStep::kDone) {
      break;
    }
    out.rows.push_back(CloneValues(vm->row()));
  }
  if (auto detached = vm->DetachExecutionContext(); !detached.has_value()) {
    return std::unexpected(std::move(detached.error()));
  }
  return out;
}

bool TableHasForeignKeyInvolvement(const CatalogSnapshot& catalog,
                                   const CatalogTable& table) noexcept {
  if (!table.foreign_keys.empty()) {
    return true;
  }
  for (const CatalogTable& other : catalog.tables()) {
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
    if (event == TriggerEvent::kUpdate && !updated_cols.empty() &&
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
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, table.name)) {
        continue;
      }
      if (event == TriggerEvent::kUpdate && !updated_cols.empty() &&
          !ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols)) {
        continue;
      }
      const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::kDeferrableInitiallyDeferred;
      if (event == TriggerEvent::kInsert && is_single_row_top_level_insert && !is_deferred &&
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
    std::int64_t old_rowid, const std::vector<SqlValue>* new_vals, std::int64_t new_rowid,
    std::span<const std::string> updated_cols, bool skip_immediate_parent_check) {
  if (!ctx_.foreign_keys) {
    return {};
  }

  // Helper: check whether a parent row matches the child key values (using parent affinity & coll).
  const auto parent_row_exists =
      [&](const CatalogTable& parent, const ResolvedForeignKey& resolved,
          std::span<const SqlValue> child_vals,
          std::span<const ColumnId> child_cols) -> std::expected<bool, TriggeredExecutionFailure> {
    if (resolved.is_parent_ipk) {
      const SqlValue& raw = child_vals[child_cols[0].value];
      const auto coerced = LosslessRowIdValue(raw);
      if (!coerced.has_value()) {
        return false;
      }
      const std::string sql = "SELECT 1 FROM " + QualifiedTargetSql(*ctx_.catalog, parent.name) +
                              " AS __fk_parent WHERE __fk_parent." +
                              QuoteIdent(parent.columns[resolved.parent_columns[0].value].name) +
                              " = " + std::to_string(*coerced) + " LIMIT 1";
      auto res = ExecuteSubSelect(sql, {}, nullptr);
      if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
      }
      return !res->rows.empty();
    }
    std::string sql = "SELECT 1 FROM " + QualifiedTargetSql(*ctx_.catalog, parent.name) +
                      " AS __fk_parent WHERE ";
    std::vector<SqlValue> params;
    params.reserve(child_cols.size());
    for (std::size_t i = 0; i < child_cols.size(); ++i) {
      if (i > 0U) {
        sql.append(" AND ");
      }
      const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
      const std::string_view pcoll = resolved.parent_collations[i];
      sql.append("__fk_parent." + QuoteIdent(pcol.name));
      if (!CatalogNamesEqual(pcoll, pcol.collation_name)) {
        sql.append(" COLLATE " + QuoteIdent(pcoll));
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

  // Helper: count child rows matching parent row's key (excluding exclude_rowid when self-ref).
  const auto count_matching_children =
      [&](const CatalogTable& parent, const CatalogTable& child, const CatalogForeignKey& fk,
          const ResolvedForeignKey& resolved, const std::vector<SqlValue>& parent_vals,
          std::int64_t parent_rowid, std::optional<std::int64_t> exclude_rowid)
      -> std::expected<std::int64_t, TriggeredExecutionFailure> {
    const TriggerRowValues parent_row =
        MakeTableTriggerRow(parent, CloneValues(parent_vals), parent_rowid);
    const TriggerBindContext bind_ctx{
        .old_row = &parent_row,
        .new_row = nullptr,
        .conflict_override = ConflictAction::kAbort,
    };
    const std::string pred = BuildChildMatchPredicate(parent, child, fk, resolved, "__fk_child");
    if (!exclude_rowid.has_value()) {
      const std::string sql = "SELECT COUNT(*) FROM " +
                              QualifiedTargetSql(*ctx_.catalog, child.name) +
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
    if (const auto rowid_ref = RowIdReferenceForTable(child); rowid_ref.has_value()) {
      const std::string sql = "SELECT COUNT(*) FROM " +
                              QualifiedTargetSql(*ctx_.catalog, child.name) +
                              " AS __fk_child WHERE " + pred + " AND __fk_child." + *rowid_ref +
                              " != " + std::to_string(*exclude_rowid);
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
      if (*rid != *exclude_rowid) {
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
          if (cv.type() == SqlValueType::kNull) {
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
        const bool is_deferred =
            fk.deferrable == ForeignKeyDeferrable::kDeferrableInitiallyDeferred;
        if (!ctx_.catalog->FindTable(fk.parent_table).has_value() && old_vals != nullptr &&
            !IsFkCounterZero(is_deferred) && !KeyContainsNull(*old_vals, fk.child_columns)) {
          AdjustFkCounter(is_deferred, -1);
        }
        continue;
      }
      return std::unexpected(MakeFailure(std::move(resolved.error())));
    }
    const CatalogTable& parent = ctx_.catalog->table(resolved->parent_table_id);
    const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::kDeferrableInitiallyDeferred;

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
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, table.name)) {
        continue;
      }
      if (!updated_cols.empty() &&
          !ParentColumnsMightBeModified(*ctx_.catalog, table_id, table, fk, updated_cols)) {
        continue;
      }
      const bool is_deferred = fk.deferrable == ForeignKeyDeferrable::kDeferrableInitiallyDeferred;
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
          const std::optional<std::int64_t> exclude =
              is_self_ref ? std::optional<std::int64_t>{new_rowid} : std::nullopt;
          auto count =
              count_matching_children(table, child, fk, *resolved, *new_vals, new_rowid, exclude);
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
          const std::optional<std::int64_t> exclude =
              is_self_ref ? std::optional<std::int64_t>{old_rowid} : std::nullopt;
          auto count =
              count_matching_children(table, child, fk, *resolved, *old_vals, old_rowid, exclude);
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
    for (const CatalogForeignKey& fk : child.foreign_keys) {
      if (!CatalogNamesEqual(fk.parent_table, parent.name)) {
        continue;
      }
      const ForeignKeyAction act = (event == TriggerEvent::kUpdate) ? fk.on_update : fk.on_delete;
      if (act != ForeignKeyAction::kNoAction) {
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
    if (f.fk_index >= child.foreign_keys.size()) {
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
    const ForeignKeyAction action =
        (f.event == TriggerEvent::kUpdate) ? fk.on_update : fk.on_delete;
    if (action == ForeignKeyAction::kNoAction) {
      continue;
    }
    if (action == ForeignKeyAction::kRestrict && ctx_.defer_foreign_keys) {
      continue;
    }
    if (f.event == TriggerEvent::kUpdate &&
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
    if (f.event == TriggerEvent::kUpdate) {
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
        .conflict_override = ConflictAction::kAbort,
    };
    const std::string check_where =
        BuildChildMatchPredicate(parent, child, fk, *resolved, "__fk_child");
    const std::string check_sql = "SELECT 1 FROM " + QualifiedTargetSql(*ctx_.catalog, child.name) +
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
            MakeFailure(TriggerError(ErrorCode::kGeneric, "too many levels of trigger recursion")));
      }
      ++depth_;
      f.depth_entered = true;
    }

    if (action == ForeignKeyAction::kRestrict) {
      return std::unexpected(
          MakeFailure(TriggerError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"),
                      VmFailureAction::kAbort));
    }

    const bool child_shadows_old_new =
        CatalogNamesEqual(child.name, "OLD") || CatalogNamesEqual(child.name, "NEW");
    std::vector<SqlValue> bound_params;
    std::vector<TriggeredParameterOccurrence> param_occs;
    std::string dml_where;
    if (!child_shadows_old_new) {
      dml_where = BuildChildMatchPredicate(parent, child, fk, *resolved, "");
    } else {
      const auto child_rowid_ref = RowIdReferenceForTable(child);
      if (!child_rowid_ref.has_value()) {
        return std::unexpected(
            MakeFailure(TriggerError(ErrorCode::kGeneric,
                                     "FK action on table named OLD/NEW shadowing rowid, _rowid_, "
                                     "and oid is not supported")));
      }
      dml_where = *child_rowid_ref + " IN (SELECT __fk_child." + *child_rowid_ref + " FROM " +
                  QualifiedTargetSql(*ctx_.catalog, child.name) + " AS __fk_child WHERE " +
                  check_where + ")";
    }

    std::string dml_sql;
    if (f.event == TriggerEvent::kDelete && action == ForeignKeyAction::kCascade) {
      dml_sql = "DELETE FROM " + QuoteIdent(child.name) + " WHERE " + dml_where;
    } else {
      dml_sql = "UPDATE " + QuoteIdent(child.name) + " SET ";
      for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
        if (i > 0U) {
          dml_sql.append(", ");
        }
        const CatalogColumn& ccol = child.columns[fk.child_columns[i].value];
        dml_sql.append(QuoteIdent(ccol.name));
        dml_sql.append(" = ");
        if (action == ForeignKeyAction::kCascade) {
          const ColumnId pcol = resolved->parent_columns[i];
          if (!child_shadows_old_new) {
            dml_sql.append("NEW.");
            dml_sql.append(QuoteIdent(parent.columns[pcol.value].name));
          } else if (f.new_row.has_value()) {
            bound_params.push_back(f.new_row->values[pcol.value].Clone());
            dml_sql.append("?" + std::to_string(bound_params.size()));
          } else {
            dml_sql.append("NULL");
          }
        } else if (action == ForeignKeyAction::kSetNull) {
          dml_sql.append("NULL");
        } else if (action == ForeignKeyAction::kSetDefault) {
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
          MakeFailure(TriggerError(ErrorCode::kInternal, "unable to parse FK action DML")));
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
    auto pushed = PushDmlFrame(dml_sql, std::move(*parsed->tree), param_occs, bound_params,
                               &check_ctx, false);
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
    const SessionRegistrationSnapshot* registrations) {
  using namespace trigger_internal;
  std::vector<ForeignKeyCheckViolation> violations;
  if (catalog == nullptr) {
    return violations;
  }

  std::vector<TableId> tables_to_check;
  if (target_table.has_value()) {
    const auto found = catalog->FindTable(*target_table);
    if (!found.has_value()) {
      if (catalog->FindView(*target_table).has_value()) {
        return violations;
      }
      return std::unexpected(TriggerError(ErrorCode::kGeneric, "no such table: " + *target_table));
    }
    tables_to_check.push_back(*found);
  } else {
    const auto all = catalog->tables();
    tables_to_check.reserve(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
      tables_to_check.push_back(TableId{i});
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
      if (!catalog->FindTable(fk.parent_table).has_value() &&
          !catalog->FindView(fk.parent_table).has_value()) {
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
        scan_sql.append(", " + QuoteIdent(col.name));
      }
      scan_sql.append(" FROM " + QualifiedTargetSql(*catalog, child.name));
      auto scanned = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                      interrupted, scan_sql, {}, registrations);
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
      auto cursor = TableBtreeCursor::Open(database, PageNumber{child.root_page.value});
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
            if (col.affinity == TypeAffinity::kReal && val.type() == SqlValueType::kInteger) {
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
        scan_sql.append(QuoteIdent(child.columns[c].name));
      }
      scan_sql.append(" FROM " + QualifiedTargetSql(*catalog, child.name));
      auto scanned = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                      interrupted, scan_sql, {}, registrations);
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
                "SELECT 1 FROM " + QualifiedTargetSql(*catalog, parent.name) +
                " AS __fk_parent WHERE __fk_parent." +
                QuoteIdent(parent.columns[resolved.parent_columns[0].value].name) + " = " +
                std::to_string(*coerced) + " LIMIT 1";
            auto found = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                          interrupted, sql, {}, registrations);
            if (!found.has_value()) {
              return std::unexpected(std::move(found.error()));
            }
            matched = !found->rows.empty();
          }
        } else {
          std::string sql = "SELECT 1 FROM " + QualifiedTargetSql(*catalog, parent.name) +
                            " AS __fk_parent WHERE ";
          std::vector<SqlValue> params;
          params.reserve(fk.child_columns.size());
          for (std::size_t i = 0; i < fk.child_columns.size(); ++i) {
            if (i > 0U) {
              sql.append(" AND ");
            }
            const CatalogColumn& pcol = parent.columns[resolved.parent_columns[i].value];
            const std::string_view pcoll = resolved.parent_collations[i];
            sql.append("__fk_parent." + QuoteIdent(pcol.name));
            if (!CatalogNamesEqual(pcoll, pcol.collation_name)) {
              sql.append(" COLLATE " + QuoteIdent(pcoll));
            }
            sql.append(" = ?" + std::to_string(i + 1U));
            params.push_back(crow.values[fk.child_columns[i].value].Clone());
          }
          sql.append(" LIMIT 1");
          auto found = RunReadOnlyQuery(catalog, catalog_generation, database, temporary_storage,
                                        interrupted, sql, params, registrations);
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
