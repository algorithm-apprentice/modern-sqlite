#include "write_session_drop_ctas.hpp"

#include <algorithm>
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
#include "modern_sqlite/runtime/collation.hpp"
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
    return std::unexpected(DdlError(ErrorCode::Interrupted, "statement execution was interrupted"));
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
    std::uint16_t database_index, std::string_view table_name, std::size_t col_index,
    std::string_view match_value, const RecordCodecOptions& record_options,
    const std::atomic<bool>* interrupted) {
  const auto tid = catalog.FindTable(table_name, database_index);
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
                                     const CatalogSnapshot& catalog, std::uint16_t database_index,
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
    if (auto cleared = DeleteMatchingRowsByTextColumn(
            database, writer, catalog, database_index, stat_name, filter.col_index,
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
        DdlError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
  }
  const CatalogIndex& pk_idx = catalog.index(*pk_id);
  std::vector<IndexColumnOrder> orders;
  orders.reserve(pk_idx.key_term_count);
  for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
    const std::string_view cname = pk_idx.terms[t].collation_name;
    const Collation& coll = ResolveSessionCollation(CollationsOrEmpty(registrations), cname);
    const bool desc = pk_idx.terms[t].order == SortOrder::Descending;
    orders.emplace_back(coll, desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                        desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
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
    if (fk.deferrable == ForeignKeyDeferrable::DeferrableInitiallyDeferred ||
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
        ErrorCode::Generic,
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
      .update_hook = ctx.update_hook,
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
  std::optional<std::string> shadow_table_to_drop;
  std::vector<RootPageId> shadow_roots_to_drop;
  if (drop.kind == BoundDropObjectKind::Table && drop.is_virtual_table) {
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
          DdlError(ErrorCode::Generic, mod_name.empty()
                                           ? "no such module for virtual table " + drop.object_name
                                           : "no such module: " + mod_name));
    }
    if (vtab->has_open_cursors()) {
      return std::unexpected(
          DdlError(ErrorCode::Locked, "database table is locked: " + drop.object_name));
    }
    const VirtualTableShadowPersistence shadow = vtab->shadow_persistence();
    if (shadow.uses_content_shadow_table && !shadow.content_table_name.empty()) {
      const auto shadow_id =
          ctx.current_catalog->FindTable(shadow.content_table_name, drop.database_index);
      if (shadow_id.has_value()) {
        shadow_table_to_drop = std::string{shadow.content_table_name};
        const CatalogTable& shadow_tbl = ctx.current_catalog->table(*shadow_id);
        if (shadow_tbl.root_page.value >= 2U) {
          shadow_roots_to_drop.push_back(shadow_tbl.root_page);
        }
        // Also collect secondary index roots on the shadow table so their B-tree pages are
        // reclaimed onto the freelist when their sqlite_schema entries are deleted below.
        for (const IndexId idx_id : ctx.current_catalog->table_indexes(*shadow_id)) {
          const RootPageId idx_root = ctx.current_catalog->index(idx_id).root_page;
          if (idx_root.value >= 2U) {
            shadow_roots_to_drop.push_back(idx_root);
          }
        }
        std::ranges::sort(shadow_roots_to_drop,
                          [](RootPageId a, RootPageId b) noexcept { return a.value > b.value; });
      }
    }
  } else if (drop.kind == BoundDropObjectKind::Table) {
    if (drop.database_index == kMainDatabaseIndex) {
      auto fk_res = RunForeignKeyDropTableDelete(drop, ctx);
      if (!fk_res.has_value()) {
        return std::unexpected(std::move(fk_res.error()));
      }
      outcome = *fk_res;
    }

    if (auto cleared =
            ClearStatTables(*ctx.database, *ctx.writer, *ctx.current_catalog, drop.database_index,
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
              *ctx.database, *ctx.writer, *ctx.current_catalog, drop.database_index,
              "sqlite_sequence", 0U, drop.object_name, *record_options, ctx.interrupted);
          !cleared.has_value()) {
        return std::unexpected(std::move(cleared.error()));
      }
    }
  } else {
    if (auto cleared =
            ClearStatTables(*ctx.database, *ctx.writer, *ctx.current_catalog, drop.database_index,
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
        if (drop.kind == BoundDropObjectKind::Table) {
          const bool tbl_match =
              row_tbl.has_value() && (CatalogNamesEqual(row_tbl->bytes(), drop.object_name) ||
                                      (shadow_table_to_drop.has_value() &&
                                       CatalogNamesEqual(row_tbl->bytes(), *shadow_table_to_drop)));
          matches = row_type.has_value() && tbl_match &&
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
  for (const RootPageId shadow_root : shadow_roots_to_drop) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    if (auto dropped = ctx.writer->DropBtree(PageNumber{shadow_root.value}); !dropped.has_value()) {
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
    return std::unexpected(DdlError(ErrorCode::Internal, "CTAS requires a compiled SELECT VM"));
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
        return std::unexpected(DdlError(ErrorCode::Full, "database or disk is full"));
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
            schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::InsertOnly);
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
  BtreeDatabase& query_db = ctx.query_database != nullptr ? *ctx.query_database : *ctx.database;
  VmExecutionContext vm_ctx =
      ctx.temporary_storage != nullptr
          ? VmExecutionContext{query_db, ctx.catalog_generation, *ctx.temporary_storage,
                               ctx.interrupted}
          : VmExecutionContext{query_db, ctx.catalog_generation, ctx.interrupted};
  if (!ctx.extra_databases.empty()) {
    vm_ctx.WithExtraDatabases(ctx.extra_databases);
  }
  auto attached = select_vm->AttachExecutionContext(vm_ctx);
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
    if (*step == VmStep::Done) {
      break;
    }
    const std::span<const SqlValue> src_row = select_vm->row();
    if (src_row.size() != ctas.columns.size()) {
      return std::unexpected(
          DdlError(ErrorCode::Internal, "CTAS result column count mismatch during execution"));
    }
    coerced_row.clear();
    coerced_row.reserve(src_row.size());
    for (std::size_t i = 0U; i < src_row.size(); ++i) {
      const BoundCreateTableAsSelectColumn& col = ctas.columns[i];
      if (col.flex_numeric) {
        // SQLITE_AFF_FLEXNUM coerces TEXT to numeric but leaves REAL values (e.g. 50.0) intact.
        if (src_row[i].type() == SqlValueType::Text) {
          coerced_row.push_back(ApplyAffinity(src_row[i].Clone(), TypeAffinity::Numeric));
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
      return std::unexpected(DdlError(ErrorCode::Full, "database or disk is full"));
    }
    ++next_rowid;
    if (auto ins = dest_table->Insert(next_rowid, encoded->view(), BtreeInsertMode::InsertOnly);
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
            schema_writer->Insert(schema_rowid, encoded->view(), BtreeInsertMode::Replace);
        !replaced.has_value()) {
      return std::unexpected(std::move(replaced.error()));
    }
  }

  if (auto cookie = ctx.writer->IncrementSchemaCookie(); !cookie.has_value()) {
    return std::unexpected(std::move(cookie.error()));
  }
  return {};
}

namespace {

[[nodiscard]] const Collation& ResolveReindexCollation(const SessionRegistrationSnapshot* regs,
                                                       std::string_view name) noexcept {
  if (regs != nullptr) {
    for (const Collation* coll : regs->bind_environment().collations()) {
      if (coll != nullptr && CatalogNamesEqual(coll->name(), name)) {
        return *coll;
      }
    }
  }
  if (CatalogNamesEqual(name, "NOCASE")) {
    return NoCaseCollation();
  }
  if (CatalogNamesEqual(name, "RTRIM")) {
    return RTrimCollation();
  }
  return BinaryCollation();
}

}  // namespace

Status ExecuteReindex(const BoundReindex& reindex, const DropExecutionContext& ctx) {
  if (ctx.database == nullptr || ctx.writer == nullptr || ctx.current_catalog == nullptr) {
    return std::unexpected(DdlError(ErrorCode::Internal, "REINDEX context is incomplete"));
  }
  if (reindex.indexes.empty()) {
    return {};
  }
  auto record_options = RecordOptionsForSchemaFormat(ctx.schema_format);
  if (!record_options.has_value()) {
    return std::unexpected(std::move(record_options.error()));
  }
  const CatalogSnapshot& catalog = *ctx.current_catalog;

  for (const IndexId idx_id : reindex.indexes) {
    if (auto interrupted = CheckInterrupted(ctx.interrupted); !interrupted.has_value()) {
      return interrupted;
    }
    const CatalogIndex& idx = catalog.index(idx_id);
    const CatalogTable& tbl = catalog.table(idx.table);
    if (tbl.without_rowid && idx.root_page == tbl.root_page) {
      continue;
    }

    std::vector<IndexColumnOrder> orders;
    orders.reserve(idx.terms.size());
    for (const CatalogIndexTerm& term : idx.terms) {
      const Collation& coll = ResolveReindexCollation(ctx.registrations, term.collation_name);
      const bool desc = term.order == SortOrder::Descending;
      orders.emplace_back(coll,
                          desc ? IndexSortDirection::Descending : IndexSortDirection::Ascending,
                          desc ? IndexNullPlacement::Last : IndexNullPlacement::First);
    }
    auto full_cmp = IndexComparisonInfo::CopyOf(orders, IndexKeyShape{
                                                            .key_field_count = idx.terms.size(),
                                                            .all_field_count = idx.terms.size(),
                                                        });
    if (!full_cmp.has_value()) {
      return std::unexpected(std::move(full_cmp.error()));
    }

    bool needs_sql_eval = idx.partial_predicate.has_value() || tbl.without_rowid;
    if (!needs_sql_eval) {
      for (const CatalogIndexTerm& term : idx.terms) {
        if (std::holds_alternative<SchemaExpression>(term.target)) {
          needs_sql_eval = true;
          break;
        }
        if (const auto* col_id = std::get_if<ColumnId>(&term.target);
            col_id != nullptr && col_id->value < tbl.columns.size() &&
            tbl.columns[col_id->value].is_virtual()) {
          needs_sql_eval = true;
          break;
        }
      }
    }

    std::vector<std::vector<SqlValue>> entries;
    if (needs_sql_eval) {
      std::optional<std::string> rowid_ref;
      if (!tbl.without_rowid) {
        rowid_ref = trigger_internal::RowIdReferenceForTable(tbl);
      }
      std::string sql = "SELECT ";
      for (std::size_t t = 0U; t < idx.terms.size(); ++t) {
        if (t > 0U) {
          sql.append(", ");
        }
        const CatalogIndexTerm& term = idx.terms[t];
        if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
          sql.append(trigger_internal::QuoteIdent(tbl.columns[col_id->value].name));
        } else if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
          if (!rowid_ref.has_value()) {
            return std::unexpected(
                DdlError(ErrorCode::Generic, "REINDEX cannot reference shadowed rowid"));
          }
          sql.append(*rowid_ref);
        } else {
          const auto& expr = std::get<SchemaExpression>(term.target);
          const SyntaxTree& def_tree = catalog.definition(expr.definition);
          sql.push_back('(');
          sql.append(
              trigger_internal::SliceSpan(def_tree, def_tree.expression(expr.expression).span));
          sql.push_back(')');
        }
      }
      sql.append(" FROM ");
      if (tbl.database_index == kMainDatabaseIndex) {
        sql.append(QualifiedTargetSql(catalog, tbl.name));
      } else {
        sql.append(trigger_internal::QuoteIdent(tbl.schema_name));
        sql.push_back('.');
        sql.append(trigger_internal::QuoteIdent(tbl.name));
      }
      sql.append(" NOT INDEXED");
      if (idx.partial_predicate.has_value()) {
        const auto& pred = *idx.partial_predicate;
        const SyntaxTree& def_tree = catalog.definition(pred.definition);
        sql.append(" WHERE (");
        sql.append(
            trigger_internal::SliceSpan(def_tree, def_tree.expression(pred.expression).span));
        sql.push_back(')');
      }
      auto rows = trigger_internal::RunReadOnlyQuery(ctx.current_catalog, ctx.catalog_generation,
                                                     *ctx.database, ctx.temporary_storage,
                                                     ctx.interrupted, sql, {}, ctx.registrations);
      if (!rows.has_value()) {
        return std::unexpected(std::move(rows.error()));
      }
      entries = std::move(rows->rows);
    } else {
      auto tbl_cursor = TableBtreeCursor::Open(*ctx.database, PageNumber{tbl.root_page.value});
      if (!tbl_cursor.has_value()) {
        return std::unexpected(std::move(tbl_cursor.error()));
      }
      auto pos = tbl_cursor->First();
      if (!pos.has_value()) {
        return std::unexpected(std::move(pos.error()));
      }
      while (*pos) {
        if (auto interrupted = CheckInterrupted(ctx.interrupted); !interrupted.has_value()) {
          return interrupted;
        }
        auto rowid = tbl_cursor->rowid();
        if (!rowid.has_value()) {
          return std::unexpected(std::move(rowid.error()));
        }
        auto payload = tbl_cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        auto decoded = DecodeRecord(payload->view(), *record_options);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        std::vector<SqlValue> row_vals;
        row_vals.reserve(idx.terms.size());
        for (const CatalogIndexTerm& term : idx.terms) {
          if (std::holds_alternative<RowIdIndexTerm>(term.target)) {
            row_vals.push_back(SqlValue::Integer(*rowid));
            continue;
          }
          const ColumnId col_id = std::get<ColumnId>(term.target);
          if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value == col_id.value) {
            row_vals.push_back(SqlValue::Integer(*rowid));
            continue;
          }
          const CatalogColumn& col = tbl.columns[col_id.value];
          SqlValue val;
          if (col.storage_index.has_value() && *col.storage_index < decoded->size()) {
            val = (*decoded)[*col.storage_index].Clone();
          } else if (col.missing_record_value != nullptr) {
            val = col.missing_record_value->Clone();
          }
          if (col.affinity == TypeAffinity::Real && val.type() == SqlValueType::Integer) {
            val = SqlValue::Real(static_cast<double>(*val.integer_value()));
          }
          row_vals.push_back(std::move(val));
        }
        entries.push_back(std::move(row_vals));
        pos = tbl_cursor->Next();
        if (!pos.has_value()) {
          return std::unexpected(std::move(pos.error()));
        }
      }
    }

    const auto compare_entries = [&](const std::vector<SqlValue>& a, const std::vector<SqlValue>& b,
                                     std::size_t count) noexcept -> std::weak_ordering {
      for (std::size_t i = 0U; i < count; ++i) {
        const auto& ord = orders[i];
        std::weak_ordering c = CompareSqlValues(a[i], b[i], ord.collation());
        if (ord.direction() == IndexSortDirection::Descending) {
          if (c == std::weak_ordering::less) {
            c = std::weak_ordering::greater;
          } else if (c == std::weak_ordering::greater) {
            c = std::weak_ordering::less;
          }
        }
        if (c != std::weak_ordering::equivalent) {
          return c;
        }
      }
      return std::weak_ordering::equivalent;
    };

    std::vector<std::size_t> entry_order(entries.size());
    for (std::size_t i = 0U; i < entry_order.size(); ++i) {
      entry_order[i] = i;
    }
    std::ranges::sort(entry_order, [&](std::size_t lhs, std::size_t rhs) {
      return compare_entries(entries[lhs], entries[rhs], idx.terms.size()) ==
             std::weak_ordering::less;
    });

    if (idx.unique && entry_order.size() >= 2U) {
      for (std::size_t i = 1U; i < entry_order.size(); ++i) {
        const auto& prev = entries[entry_order[i - 1U]];
        const auto& curr = entries[entry_order[i]];
        bool any_null = false;
        for (std::size_t k = 0U; k < idx.key_term_count; ++k) {
          if (curr[k].type() == SqlValueType::Null || prev[k].type() == SqlValueType::Null) {
            any_null = true;
            break;
          }
        }
        if (!any_null &&
            compare_entries(prev, curr, idx.key_term_count) == std::weak_ordering::equivalent) {
          return std::unexpected(DdlError(ErrorCode::Constraint,
                                          "UNIQUE constraint failed: index '" + idx.name + "'"));
        }
      }
    }

    auto idx_writer =
        ctx.writer->OpenIndexBtree(PageNumber{idx.root_page.value}, std::move(*full_cmp));
    if (!idx_writer.has_value()) {
      return std::unexpected(std::move(idx_writer.error()));
    }
    if (auto cleared = idx_writer->Clear(); !cleared.has_value()) {
      return std::unexpected(std::move(cleared.error()));
    }
    auto appender = idx_writer->OpenAppendCursor();
    if (!appender.has_value()) {
      return std::unexpected(std::move(appender.error()));
    }
    for (const std::size_t entry_idx : entry_order) {
      auto encoded = EncodeRecord(entries[entry_idx], *record_options);
      if (!encoded.has_value()) {
        return std::unexpected(std::move(encoded.error()));
      }
      auto parsed = RecordView::Parse(encoded->view());
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      if (auto app = appender->AppendSorted(*parsed); !app.has_value()) {
        return std::unexpected(std::move(app.error()));
      }
    }
  }
  return {};
}

}  // namespace modern_sqlite::session_detail
