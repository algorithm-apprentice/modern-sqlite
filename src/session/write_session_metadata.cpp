#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] bool IsRowIdName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "rowid") || CatalogNamesEqual(name, "_rowid_") ||
         CatalogNamesEqual(name, "oid");
}

[[nodiscard]] bool IsSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_master") || CatalogNamesEqual(name, "sqlite_schema");
}

[[nodiscard]] bool IsTempSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_temp_master") ||
         CatalogNamesEqual(name, "sqlite_temp_schema");
}

}  // namespace

std::optional<std::string_view> WriteSession::SchemaNameAt(std::size_t index) const noexcept {
  if (!valid()) {
    return std::nullopt;
  }
  if (index == 0U) {
    return std::string_view{"main"};
  }
  if (index == 1U) {
    return std::string_view{"temp"};
  }
  return state_->attached_dbs.AttachedSchemaNameAt(index - 2U);
}

Result<WriteSession::TableColumnMetadataInfo> WriteSession::TableColumnMetadata(
    std::optional<std::string_view> schema, std::string_view table_name,
    std::optional<std::string_view> column_name) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Misuse("session is closed"));
    }
    if (const Status init = state_->InitializePrepareCatalog(); !init.has_value()) {
      return std::unexpected(init.error());
    }
    const CatalogSnapshotPtr& catalog = state_->catalog;
    if (catalog == nullptr) {
      return std::unexpected(Error::Internal("catalog is unavailable"));
    }

    std::optional<std::uint16_t> target_db;
    if (schema.has_value()) {
      target_db = catalog->FindSchemaDatabaseIndex(*schema);
      if (!target_db.has_value()) {
        return std::unexpected(Error::Create(
            ErrorCode::Generic,
            "no such table: " + std::string{*schema} + "." + std::string{table_name}));
      }
    }

    const auto resolve_regular_table =
        [&](TableId table_id) -> Result<WriteSession::TableColumnMetadataInfo> {
      const CatalogTable& tbl = catalog->table(table_id);
      if (!column_name.has_value()) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INTEGER"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = true,
            .autoincrement = false,
        };
      }
      if (const auto col_id = catalog->FindColumn(table_id, *column_name); col_id.has_value()) {
        const CatalogColumn& col = tbl.columns[col_id->value];
        const bool is_autoinc =
            tbl.autoincrement && tbl.rowid_alias.has_value() && *tbl.rowid_alias == *col_id;
        return TableColumnMetadataInfo{
            .declared_type = col.declared_type,
            .collation = col.collation_name.empty() ? std::string{"BINARY"} : col.collation_name,
            .not_null = col.effective_not_null_conflict.has_value(),
            .primary_key = col.primary_key,
            .autoincrement = is_autoinc,
        };
      }
      if (!tbl.without_rowid && IsRowIdName(*column_name)) {
        if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value < tbl.columns.size()) {
          const CatalogColumn& ipk = tbl.columns[tbl.rowid_alias->value];
          return TableColumnMetadataInfo{
              .declared_type = ipk.declared_type.has_value()
                                   ? ipk.declared_type
                                   : std::optional<std::string>{"INTEGER"},
              .collation = ipk.collation_name.empty() ? std::string{"BINARY"} : ipk.collation_name,
              .not_null = ipk.effective_not_null_conflict.has_value(),
              .primary_key = true,
              .autoincrement = tbl.autoincrement,
          };
        }
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INTEGER"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = true,
            .autoincrement = false,
        };
      }
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "no such table column: " + tbl.name + "." + std::string{*column_name}));
    };

    const auto resolve_schema_table = [&]() -> Result<WriteSession::TableColumnMetadataInfo> {
      if (!column_name.has_value() || IsRowIdName(*column_name)) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INTEGER"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = true,
            .autoincrement = false,
        };
      }
      if (CatalogNamesEqual(*column_name, "type") || CatalogNamesEqual(*column_name, "name") ||
          CatalogNamesEqual(*column_name, "tbl_name") || CatalogNamesEqual(*column_name, "sql")) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"TEXT"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = false,
            .autoincrement = false,
        };
      }
      if (CatalogNamesEqual(*column_name, "rootpage")) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INT"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = false,
            .autoincrement = false,
        };
      }
      return std::unexpected(Error::Create(
          ErrorCode::Generic,
          "no such table column: " + std::string{table_name} + "." + std::string{*column_name}));
    };

    const auto resolve_main_vtab =
        [&](VirtualTableId vtab_id) -> Result<WriteSession::TableColumnMetadataInfo> {
      const CatalogVirtualTable& cvtab = catalog->virtual_table(vtab_id);
      const auto snap = state_->registrations.snapshot();
      const VirtualTableRegistry* reg =
          snap != nullptr ? snap->virtual_table_registry() : &CoreVirtualTableRegistry();
      const auto inst = reg->FindConnectedTable(cvtab.name);
      if (inst == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "no such table: " + std::string{table_name}));
      }
      if (!column_name.has_value()) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INTEGER"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = true,
            .autoincrement = false,
        };
      }
      const VirtualTableSchema& vschema = inst->schema();
      for (const VirtualTableColumnSpec& vcol : vschema.columns) {
        if (CatalogNamesEqual(vcol.name, *column_name)) {
          return TableColumnMetadataInfo{
              .declared_type = vcol.declared_type,
              .collation =
                  vcol.collation_name.empty() ? std::string{"BINARY"} : vcol.collation_name,
              .not_null = false,
              .primary_key = false,
              .autoincrement = false,
          };
        }
      }
      if (!vschema.without_rowid && IsRowIdName(*column_name)) {
        return TableColumnMetadataInfo{
            .declared_type = std::string{"INTEGER"},
            .collation = "BINARY",
            .not_null = false,
            .primary_key = true,
            .autoincrement = false,
        };
      }
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "no such table column: " + cvtab.name + "." + std::string{*column_name}));
    };

    if (target_db.has_value()) {
      if (const auto table_id = catalog->FindTable(table_name, *target_db); table_id.has_value()) {
        return resolve_regular_table(*table_id);
      }
      if (*target_db == kMainDatabaseIndex) {
        if (const auto vtab_id = catalog->FindVirtualTable(table_name); vtab_id.has_value()) {
          return resolve_main_vtab(*vtab_id);
        }
      }
      if (IsSchemaTableName(table_name) ||
          (*target_db == kTempDatabaseIndex && IsTempSchemaTableName(table_name))) {
        return resolve_schema_table();
      }
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "no such table: " + std::string{table_name}));
    }

    // Unqualified search follows SQLite schema precedence strictly:
    // temp (table -> view error -> temp schema) -> main (table -> view error -> vtab -> schema)
    // -> attached databases in attachment order.
    if (const auto temp_tbl = catalog->FindTable(table_name, kTempDatabaseIndex);
        temp_tbl.has_value()) {
      return resolve_regular_table(*temp_tbl);
    }
    if (catalog->FindView(table_name, SchemaScope::Temp).has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "no such table: " + std::string{table_name}));
    }
    if (IsTempSchemaTableName(table_name)) {
      return resolve_schema_table();
    }

    if (const auto main_tbl = catalog->FindTable(table_name, kMainDatabaseIndex);
        main_tbl.has_value()) {
      return resolve_regular_table(*main_tbl);
    }
    if (catalog->FindView(table_name, SchemaScope::Main).has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "no such table: " + std::string{table_name}));
    }
    if (const auto vtab_id = catalog->FindVirtualTable(table_name); vtab_id.has_value()) {
      return resolve_main_vtab(*vtab_id);
    }
    if (IsSchemaTableName(table_name)) {
      return resolve_schema_table();
    }

    if (const auto attached_tbl = catalog->FindTable(table_name); attached_tbl.has_value()) {
      return resolve_regular_table(*attached_tbl);
    }

    return std::unexpected(
        Error::Create(ErrorCode::Generic, "no such table: " + std::string{table_name}));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

WriteSession::DatabaseStatusSnapshot WriteSession::DatabaseStatus(
    std::string_view schema) const noexcept {
  DatabaseStatusSnapshot snap;
  if (!valid()) {
    return snap;
  }
  const Pager* target_pager = state_->pager;
  if (!schema.empty() && !CatalogNamesEqual(schema, "main")) {
    if (CatalogNamesEqual(schema, "temp")) {
      if (const auto* slot = state_->attached_dbs.FindSlot(kTempDatabaseIndex); slot != nullptr) {
        target_pager = slot->pager;
      } else {
        target_pager = nullptr;
      }
    } else if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
      target_pager = slot->pager;
    } else {
      target_pager = nullptr;
    }
  }
  if (target_pager != nullptr) {
    const std::size_t pg_bytes = target_pager->page_size().value();
    snap.cache_used_bytes = target_pager->cache_allocated_page_count() * pg_bytes;
    snap.cache_peak_bytes = target_pager->cache_peak_allocated_page_count() * pg_bytes;
    snap.data_version =
        1U + target_pager->data_version() + target_pager->write_transaction_generation();
    snap.lock_state = target_pager->database_lock();
  }
  if (state_->catalog != nullptr) {
    const std::size_t schema_objects =
        state_->catalog->tables().size() + state_->catalog->indexes().size() +
        state_->catalog->views().size() + state_->catalog->triggers().size();
    snap.schema_used_bytes = schema_objects * 512U;
  }
  snap.deferred_fks = state_->deferred_fk_violations + state_->deferred_imm_fk_violations;
  return snap;
}

Status WriteSession::FlushCache(std::string_view schema) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("session is closed"));
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main") || CatalogNamesEqual(schema, "temp") ||
      state_->attached_dbs.FindBySchemaName(schema) != nullptr) {
    return {};
  }
  return std::unexpected(Error::Create(ErrorCode::Generic, "unknown database"));
}

void WriteSession::ReleaseMemory() noexcept {
  if (!valid()) {
    return;
  }
  state_->prepared_cache.Clear();
}

}  // namespace modern_sqlite
