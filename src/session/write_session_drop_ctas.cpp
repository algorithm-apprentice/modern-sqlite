#include "write_session_drop_ctas.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_triggers.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

using trigger_internal::QualifiedTargetSql;

[[nodiscard]] Error DdlError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Status CheckInterrupted(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(
        DdlError(ErrorCode::kInterrupted, "statement execution was interrupted"));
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

[[nodiscard]] Status DeleteMatchingRowsByTextColumn(
    BtreeDatabase& database, TransactionWriter& writer, const CatalogSnapshot& catalog,
    std::string_view table_name, std::size_t col_index, std::string_view match_value,
    const RecordCodecOptions& record_options, const std::atomic<bool>* interrupted) {
  const auto tid = catalog.FindTable(table_name);
  if (!tid.has_value()) {
    return {};
  }
  const CatalogTable& tbl = catalog.table(*tid);
  if (tbl.without_rowid || tbl.root_page.value < 2U) {
    return {};
  }
  std::vector<std::int64_t> rowids_to_delete;
  {
    auto cursor = TableBtreeCursor::Open(database, PageNumber{tbl.root_page.value});
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    while (*positioned) {
      if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
        return ok;
      }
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
      if (col_index < decoded->size()) {
        if (const auto tv = (*decoded)[col_index].text_value();
            tv.has_value() && tv->bytes() == match_value) {
          rowids_to_delete.push_back(*rid);
        }
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        return std::unexpected(std::move(positioned.error()));
      }
    }
  }
  if (rowids_to_delete.empty()) {
    return {};
  }
  auto tbl_writer = writer.OpenTableBtree(PageNumber{tbl.root_page.value});
  if (!tbl_writer.has_value()) {
    return std::unexpected(std::move(tbl_writer.error()));
  }
  for (const std::int64_t rid : rowids_to_delete) {
    if (auto del = tbl_writer->Delete(rid); !del.has_value()) {
      return std::unexpected(std::move(del.error()));
    }
  }
  return {};
}

struct StatTableClearFilter {
  std::size_t col_index = 0U;
  std::string_view match_value{};
  std::string_view skip_table_name{};
};

[[nodiscard]] Status ClearStatTables(BtreeDatabase& database, TransactionWriter& writer,
                                     const CatalogSnapshot& catalog,
                                     const StatTableClearFilter& filter,
                                     const RecordCodecOptions& record_options,
                                     const std::atomic<bool>* interrupted) {
  constexpr std::array<std::string_view, 4U> kStatTables = {
      "sqlite_stat1",
      "sqlite_stat2",
      "sqlite_stat3",
      "sqlite_stat4",
  };
  for (const std::string_view stat_name : kStatTables) {
    if (!filter.skip_table_name.empty() && CatalogNamesEqual(stat_name, filter.skip_table_name)) {
      continue;
    }
    if (auto cleared =
            DeleteMatchingRowsByTextColumn(database, writer, catalog, stat_name, filter.col_index,
                                           filter.match_value, record_options, interrupted);
        !cleared.has_value()) {
      return cleared;
    }
  }
  return {};
}

[[nodiscard]] Result<bool> IsWithoutRowIdTableEmpty(
    BtreeDatabase& database, const CatalogSnapshot& catalog, TableId table_id,
    const SessionRegistrationSnapshot* registrations) {
  const auto pk_id = catalog.primary_key_index(table_id);
  if (!pk_id.has_value()) {
    return std::unexpected(
        DdlError(ErrorCode::kCorruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  std::vector<IndexColumnOrder> orders;
  orders.reserve(pk_idx.key_term_count);
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    const std::string_view cname = pk_idx.terms[t].collation_name;
    const Collation& coll = ResolveSessionCollation(CollationsOrEmpty(registrations), cname);
    const bool desc = pk_idx.terms[t].order == SortOrder::kDescending;
    orders.emplace_back(coll,
                        desc ? IndexSortDirection::kDescending : IndexSortDirection::kAscending,
                        desc ? IndexNullPlacement::kLast : IndexNullPlacement::kFirst);
  }
  auto comp_info = IndexComparisonInfo::CopyOf(
      orders, IndexKeyShape{
                  .key_field_count = pk_idx.key_term_count,
                  .all_field_count = std::max(pk_idx.terms.size(), pk_idx.key_term_count + 1U),
              });
  if (!comp_info.has_value()) {
    return std::unexpected(std::move(comp_info.error()));
  }
  auto cursor =
      IndexBtreeCursor::Open(database, PageNumber{pk_idx.root_page.value}, std::move(*comp_info));
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return !(*positioned);
}

[[nodiscard]] Result<bool> IsTableEmptyForDrop(BtreeDatabase& database,
                                               const CatalogSnapshot& catalog, TableId table_id,
                                               const SessionRegistrationSnapshot* registrations) {
  const CatalogTable& tbl = catalog.table(table_id);
  if (tbl.root_page.value < 2U) {
    return true;
  }
  if (tbl.without_rowid) {
    return IsWithoutRowIdTableEmpty(database, catalog, table_id, registrations);
  }
  auto cursor = TableBtreeCursor::Open(database, PageNumber{tbl.root_page.value});
  if (!cursor.has_value()) {
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    return std::unexpected(std::move(positioned.error()));
  }
  return !(*positioned);
}

[[nodiscard]] Result<DropExecutionOutcome> RunForeignKeyDropTableDelete(
    const BoundDropObject& drop, const DropExecutionContext& ctx) {
  DropExecutionOutcome outcome{};
  if (!ctx.foreign_keys || !drop.table_id.has_value()) {
    return outcome;
  }
  const CatalogTable& tbl = ctx.current_catalog->table(*drop.table_id);

  bool referenced_by_fk = false;
  for (const CatalogTable& other : ctx.current_catalog->tables()) {
    for (const CatalogForeignKey& fk : other.foreign_keys) {
      if (CatalogNamesEqual(fk.parent_table, tbl.name)) {
        referenced_by_fk = true;
        break;
      }
    }
    if (referenced_by_fk) {
      break;
    }
  }

  bool has_deferred_child_fk = false;
  for (const CatalogForeignKey& fk : tbl.foreign_keys) {
    if (fk.deferrable == ForeignKeyDeferrable::kDeferrableInitiallyDeferred ||
        ctx.defer_foreign_keys) {
      has_deferred_child_fk = true;
      break;
    }
  }
  const bool has_pending_deferred =
      (ctx.deferred_fk_violations != 0 || ctx.deferred_imm_fk_violations != 0);
  if (!referenced_by_fk && !has_deferred_child_fk) {
    return outcome;
  }
  // When only deferred child FKs exist and there are no pending deferred violations, SQLite
  // skips the DELETE via OP_FkIfZero but still sets changes() = 0 because changeCntOn was enabled.
  if (!referenced_by_fk && !has_pending_deferred) {
    outcome.fk_delete_changes = 0U;
    return outcome;
  }

  if (tbl.without_rowid) {
    auto empty =
        IsTableEmptyForDrop(*ctx.database, *ctx.current_catalog, *drop.table_id, ctx.registrations);
    if (!empty.has_value()) {
      return std::unexpected(std::move(empty.error()));
    }
    if (*empty) {
      outcome.fk_delete_changes = 0U;
      return outcome;
    }
    // Check whether any referencing child table is actually non-empty or deferred child checks
    // are pending; if not, dropping this WITHOUT ROWID table has no FK effect.
    bool needs_row_enforcement = has_deferred_child_fk && has_pending_deferred;
    if (!needs_row_enforcement) {
      const auto all_tables = ctx.current_catalog->tables();
      for (std::size_t idx = 0U; idx < all_tables.size(); ++idx) {
        const CatalogTable& child = all_tables[idx];
        bool references_tbl = false;
        for (const CatalogForeignKey& fk : child.foreign_keys) {
          if (CatalogNamesEqual(fk.parent_table, tbl.name)) {
            references_tbl = true;
            break;
          }
        }
        if (!references_tbl) {
          continue;
        }
        auto child_empty = IsTableEmptyForDrop(*ctx.database, *ctx.current_catalog, TableId{idx},
                                               ctx.registrations);
        if (!child_empty.has_value()) {
          return std::unexpected(std::move(child_empty.error()));
        }
        if (!(*child_empty)) {
          needs_row_enforcement = true;
          break;
        }
      }
    }
    if (!needs_row_enforcement) {
      outcome.fk_delete_changes = 0U;
      return outcome;
    }
    return std::unexpected(DdlError(
        ErrorCode::kGeneric,
        "DROP TABLE with active foreign keys on non-empty WITHOUT ROWID table is not supported"));
  }

  const std::string delete_sql =
      "DELETE FROM " + QualifiedTargetSql(*ctx.current_catalog, tbl.name);
  const TriggeredMutation synthetic_mutation{
      .catalog = ctx.current_catalog,
      .required_catalog_version = ctx.current_catalog->version(),
      .sql = delete_sql,
      .parameter_names = {},
      .parameter_occurrences = {},
      .returning_columns = {},
      .targets_view = false,
      .publishes_changes = false,
      .publishes_last_insert_rowid = false,
  };
  const TriggeredExecutionContext trig_ctx{
      .catalog = ctx.current_catalog,
      .catalog_generation = ctx.catalog_generation,
      .database = ctx.database,
      .writer = ctx.writer,
      .temporary_storage = ctx.temporary_storage,
      .interrupted = ctx.interrupted,
      .recursive_triggers = ctx.recursive_triggers,
      .foreign_keys = true,
      .defer_foreign_keys = ctx.defer_foreign_keys,
      .initial_deferred_fk = ctx.deferred_fk_violations,
      .initial_deferred_imm_fk = ctx.deferred_imm_fk_violations,
      .suppress_top_level_triggers = true,
      .registrations = ctx.registrations,
  };
  auto deleted = ExecuteTriggeredMutation(trig_ctx, synthetic_mutation, {});
  if (!deleted.has_value()) {
    return std::unexpected(std::move(deleted.error().error));
  }
  outcome.delta_deferred_fk = deleted->delta_deferred_fk;
  outcome.delta_deferred_imm_fk = deleted->delta_deferred_imm_fk;
  outcome.fk_delete_changes = deleted->top_level_changes;
  return outcome;
}

}  // namespace

Result<DropExecutionOutcome> ExecuteDropObject(const BoundDropObject& drop,
                                               const DropExecutionContext& ctx) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return std::unexpected(std::move(ok.error()));
  }
  if (drop.no_op) {
    return DropExecutionOutcome{};
  }
  auto record_options = RecordOptionsForSchemaFormat(ctx.schema_format);
  if (!record_options.has_value()) {
    return std::unexpected(std::move(record_options.error()));
  }

  DropExecutionOutcome outcome{};
  if (drop.kind == BoundDropObjectKind::kTable && drop.is_virtual_table) {
    const VirtualTableRegistry* reg = ctx.registrations != nullptr
                                          ? ctx.registrations->virtual_table_registry()
                                          : &CoreVirtualTableRegistry();
    const auto vtab = reg->FindConnectedTable(drop.object_name);
    if (vtab == nullptr) {
      std::string mod_name;
      if (drop.virtual_table_id.has_value()) {
        mod_name = ctx.current_catalog->virtual_table(*drop.virtual_table_id).module_name;
      }
      return std::unexpected(
          DdlError(ErrorCode::kGeneric, mod_name.empty()
                                            ? "no such module for virtual table " + drop.object_name
                                            : "no such module: " + mod_name));
    }
    if (vtab->has_open_cursors()) {
      return std::unexpected(
          DdlError(ErrorCode::kLocked, "database table is locked: " + drop.object_name));
    }
  } else if (drop.kind == BoundDropObjectKind::kTable) {
    auto fk_res = RunForeignKeyDropTableDelete(drop, ctx);
    if (!fk_res.has_value()) {
      return std::unexpected(std::move(fk_res.error()));
    }
    outcome = *fk_res;

    if (auto cleared = ClearStatTables(*ctx.database, *ctx.writer, *ctx.current_catalog,
                                       StatTableClearFilter{
                                           .col_index = 0U,
                                           .match_value = drop.object_name,
                                           .skip_table_name = drop.object_name,
                                       },
                                       *record_options, ctx.interrupted);
        !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    if (drop.clear_sqlite_sequence) {
      if (auto cleared = DeleteMatchingRowsByTextColumn(
              *ctx.database, *ctx.writer, *ctx.current_catalog, "sqlite_sequence", 0U,
              drop.object_name, *record_options, ctx.interrupted);
          !cleared.has_value()) {
        return std::unexpected(std::move(cleared.error()));
      }
    }
  } else {
    if (auto cleared = ClearStatTables(*ctx.database, *ctx.writer, *ctx.current_catalog,
                                       StatTableClearFilter{
                                           .col_index = 1U,
                                           .match_value = drop.object_name,
                                           .skip_table_name = {},
                                       },
                                       *record_options, ctx.interrupted);
        !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
  }

  // Delete matching sqlite_schema rows.
  std::vector<std::int64_t> schema_rowids;
  {
    auto cursor = TableBtreeCursor::Open(*ctx.database, PageNumber{1U});
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      return std::unexpected(std::move(positioned.error()));
    }
    while (*positioned) {
      if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      auto rid = cursor->rowid();
      if (!rid.has_value()) {
        return std::unexpected(std::move(rid.error()));
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        return std::unexpected(std::move(payload.error()));
      }
      auto decoded = DecodeRecord(payload->view(), *record_options);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      if (decoded->size() >= 3U) {
        const auto row_type = (*decoded)[0].text_value();
        const auto row_name = (*decoded)[1].text_value();
        const auto row_tbl = (*decoded)[2].text_value();
        bool matches = false;
        if (drop.kind == BoundDropObjectKind::kTable) {
          matches = row_type.has_value() && row_tbl.has_value() &&
                    CatalogNamesEqual(row_tbl->bytes(), drop.object_name) &&
                    (CatalogNamesEqual(row_type->bytes(), "table") ||
                     CatalogNamesEqual(row_type->bytes(), "index") ||
                     CatalogNamesEqual(row_type->bytes(), "trigger"));
        } else {
          matches = row_type.has_value() && row_name.has_value() &&
                    CatalogNamesEqual(row_type->bytes(), "index") &&
                    CatalogNamesEqual(row_name->bytes(), drop.object_name);
        }
        if (matches) {
          schema_rowids.push_back(*rid);
        }
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        return std::unexpected(std::move(positioned.error()));
      }
    }
  }
  if (!schema_rowids.empty()) {
    auto schema_writer = ctx.writer->OpenTableBtree(PageNumber{1U});
    if (!schema_writer.has_value()) {
      return std::unexpected(std::move(schema_writer.error()));
    }
    for (const std::int64_t rid : schema_rowids) {
      if (auto del = schema_writer->Delete(rid); !del.has_value()) {
        return std::unexpected(std::move(del.error()));
      }
    }
  }

  // Reclaim all table and index B-tree pages onto the freelist in descending root-page order.
  for (const RootPageId root : drop.root_pages_to_drop) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    if (auto dropped = ctx.writer->DropBtree(PageNumber{root.value}); !dropped.has_value()) {
      return std::unexpected(std::move(dropped.error()));
    }
  }

  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  return outcome;
}

Status ExecuteCreateTableAsSelect(const CtasExecutionSpec& ctas, Vm* select_vm,
                                  const CtasExecutionContext& ctx) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }
  if (ctas.no_op) {
    return {};
  }
  if (select_vm == nullptr) {
    return std::unexpected(DdlError(ErrorCode::kInternal, "CTAS requires a compiled SELECT VM"));
  }
  if (ctx.pager->page_count() == 0U) {
    if (auto init = ctx.writer->InitializeDatabase(); !init.has_value()) {
      return init;
    }
  }
  const std::uint32_t schema_format =
      ctx.pager->header() != nullptr ? ctx.pager->header()->schema_format() : 4U;
  auto record_options = RecordOptionsForSchemaFormat(schema_format);
  if (!record_options.has_value()) {
    return std::unexpected(std::move(record_options.error()));
  }

  // Reserve a sqlite_schema rowid and write a 5-NULL placeholder row (matching SQLite).
  std::int64_t schema_rowid = 1;
  {
    auto cursor = TableBtreeCursor::Open(*ctx.database, PageNumber{1U});
    if (!cursor.has_value()) {
      return std::unexpected(std::move(cursor.error()));
    }
    auto last = cursor->Last();
    if (!last.has_value()) {
      return std::unexpected(std::move(last.error()));
    }
    if (*last) {
      auto max_rid = cursor->rowid();
      if (!max_rid.has_value()) {
        return std::unexpected(std::move(max_rid.error()));
      }
      if (*max_rid == (std::numeric_limits<std::int64_t>::max)()) {
        return std::unexpected(DdlError(ErrorCode::kFull, "database or disk is full"));
      }
      schema_rowid = *max_rid + 1;
    }
  }
  {
    const std::array<SqlValue, 5U> placeholder{};
    auto encoded = EncodeRecord(placeholder, *record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto schema_writer = ctx.writer->OpenTableBtree(PageNumber{1U});
    if (!schema_writer.has_value()) {
      return std::unexpected(std::move(schema_writer.error()));
    }
    if (auto ins =
            schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::kInsertOnly);
        !ins.has_value()) {
      return std::unexpected(std::move(ins.error()));
    }
  }

  // Create the destination table B-tree.
  auto dest_table = ctx.writer->CreateTableBtree();
  if (!dest_table.has_value()) {
    return std::unexpected(std::move(dest_table.error()));
  }
  const PageNumber new_root = dest_table->root_page();

  // Stream rows from the SELECT VM directly into the new table B-tree.
  auto attached =
      ctx.temporary_storage != nullptr
          ? select_vm->AttachExecutionContext(VmExecutionContext{
                *ctx.database, ctx.catalog_generation, *ctx.temporary_storage, ctx.interrupted})
          : select_vm->AttachExecutionContext(
                VmExecutionContext{*ctx.database, ctx.catalog_generation, ctx.interrupted});
  if (!attached.has_value()) {
    return std::unexpected(std::move(attached.error()));
  }

  struct SelectVmScopeGuard {
    Vm* vm = nullptr;
    bool active = true;
    ~SelectVmScopeGuard() noexcept {
      if (active && vm != nullptr) {
        try {
          [[maybe_unused]] const Status detached = vm->DetachExecutionContext();
          [[maybe_unused]] const Status reset = vm->Reset();
        } catch (...) {
          return;
        }
      }
    }
  };
  SelectVmScopeGuard vm_guard{.vm = select_vm, .active = true};

  std::int64_t next_rowid = 0;
  std::vector<SqlValue> coerced_row;
  while (true) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return ok;
    }
    auto step = select_vm->Step();
    if (!step.has_value()) {
      return std::unexpected(std::move(step.error()));
    }
    if (*step == VmStep::kDone) {
      break;
    }
    const std::span<const SqlValue> src_row = select_vm->row();
    if (src_row.size() != ctas.columns.size()) {
      return std::unexpected(
          DdlError(ErrorCode::kInternal, "CTAS result column count mismatch during execution"));
    }
    coerced_row.clear();
    coerced_row.reserve(src_row.size());
    for (std::size_t i = 0U; i < src_row.size(); ++i) {
      const BoundCreateTableAsSelectColumn& col = ctas.columns[i];
      if (col.flex_numeric) {
        // SQLITE_AFF_FLEXNUM coerces TEXT to numeric but leaves REAL values (e.g. 50.0) intact.
        if (src_row[i].type() == SqlValueType::kText) {
          coerced_row.push_back(ApplyAffinity(src_row[i].Clone(), TypeAffinity::kNumeric));
        } else {
          coerced_row.push_back(src_row[i].Clone());
        }
      } else {
        coerced_row.push_back(ApplyAffinity(src_row[i].Clone(), col.affinity));
      }
    }
    auto encoded = EncodeRecord(coerced_row, *record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    if (next_rowid == (std::numeric_limits<std::int64_t>::max)()) {
      return std::unexpected(DdlError(ErrorCode::kFull, "database or disk is full"));
    }
    ++next_rowid;
    if (auto ins = dest_table->Insert(next_rowid, encoded->view(), BtreeInsertMode::kInsertOnly);
        !ins.has_value()) {
      return std::unexpected(std::move(ins.error()));
    }
  }
  vm_guard.active = false;
  if (auto detached = select_vm->DetachExecutionContext(); !detached.has_value()) {
    [[maybe_unused]] const Status reset = select_vm->Reset();
    return std::unexpected(std::move(detached.error()));
  }
  if (auto reset = select_vm->Reset(); !reset.has_value()) {
    return std::unexpected(std::move(reset.error()));
  }

  // Finalize the sqlite_schema entry with the synthesized CREATE TABLE SQL.
  {
    const std::array<SqlValue, 5U> schema_vals = {
        SqlValue::Text("table"),
        SqlValue::Text(ctas.table_name),
        SqlValue::Text(ctas.table_name),
        SqlValue::Integer(static_cast<std::int64_t>(new_root.value())),
        SqlValue::Text(ctas.canonical_sql),
    };
    auto encoded = EncodeRecord(schema_vals, *record_options);
    if (!encoded.has_value()) {
      return std::unexpected(std::move(encoded.error()));
    }
    auto schema_writer = ctx.writer->OpenTableBtree(PageNumber{1U});
    if (!schema_writer.has_value()) {
      return std::unexpected(std::move(schema_writer.error()));
    }
    if (auto replaced =
            schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::kReplace);
        !replaced.has_value()) {
      return std::unexpected(std::move(replaced.error()));
    }
  }

  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  return {};
}

}  // namespace modern_sqlite::session_detail
