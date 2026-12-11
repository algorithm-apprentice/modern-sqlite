#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/parser.hpp"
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

std::uint64_t WriteSession::changes() const noexcept { return valid() ? state_->changes : 0U; }

std::uint64_t WriteSession::total_changes() const noexcept {
  return valid() ? state_->total_changes : 0U;
}

std::int64_t WriteSession::last_insert_rowid() const noexcept {
  return valid() ? state_->last_insert_rowid : 0;
}

void WriteSession::SetLastInsertRowId(std::int64_t rowid) noexcept {
  if (valid()) {
    state_->last_insert_rowid = rowid;
  }
}

bool WriteSession::autocommit() const noexcept {
  return valid() && state_->coordinator.autocommit();
}

WriteSession::TransactionState WriteSession::transaction_state() const noexcept {
  if (!valid()) {
    return TransactionState::None;
  }
  switch (state_->pager->state()) {
    case PagerState::Reader:
      return TransactionState::Read;
    case PagerState::WriterLocked:
    case PagerState::WriterCacheModified:
    case PagerState::WriterDatabaseModified:
    case PagerState::WriterFinished:
      return TransactionState::Write;
    case PagerState::Open:
    case PagerState::Error:
      return TransactionState::None;
  }
  return TransactionState::None;
}

bool WriteSession::foreign_keys() const noexcept { return valid() && state_->foreign_keys; }

bool WriteSession::SetForeignKeys(bool enabled) noexcept {
  if (!valid()) {
    return false;
  }
  if (state_->coordinator.autocommit() && state_->foreign_keys != enabled) {
    state_->foreign_keys = enabled;
    ++state_->fk_config_generation;
  }
  return state_->foreign_keys;
}

void WriteSession::SetBusyHandler(BusyHandler handler) {
  if (valid()) {
    BusyHandler stored_copy = handler;
    state_->coordinator.SetBusyHandler(std::move(handler));
    state_->custom_busy_handler = std::move(stored_copy);
    state_->busy_timeout_ms = 0;
  }
}

void WriteSession::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (valid()) {
    const std::int64_t ms = timeout.count() < 0 ? 0 : timeout.count();
    state_->coordinator.SetBusyTimeout(std::chrono::milliseconds{ms});
    state_->custom_busy_handler = {};
    state_->busy_timeout_ms = ms;
  }
}

void WriteSession::Interrupt() noexcept {
  if (state_ != nullptr) {
    state_->interrupted.store(true, std::memory_order_release);
  }
}

bool WriteSession::is_interrupted() const noexcept {
  return state_ != nullptr && state_->interrupted.load(std::memory_order_acquire);
}

DatabaseLock WriteSession::database_lock() const noexcept {
  return valid() ? state_->coordinator.database_lock() : DatabaseLock::None;
}

bool WriteSession::wal_mode() const noexcept {
  return valid() && state_->coordinator.journal_mode() == JournalMode::Wal;
}

Result<bool> WriteSession::SetWalMode(bool enabled) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Misuse("cannot change WAL mode on a moved-from write session"));
    }
    if (state_->in_memory) {
      return false;
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    auto switched =
        state_->coordinator.SetJournalMode(enabled ? JournalMode::Wal : JournalMode::Delete);
    if (!switched.has_value()) {
      if (switched.error().code() == ErrorCode::Interrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(switched.error()));
    }
    return *switched == JournalMode::Wal;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession::CheckpointResult> WriteSession::CheckpointWal(CheckpointMode mode) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Misuse("cannot checkpoint WAL on a moved-from write session"));
    }
    if (state_->in_memory) {
      return CheckpointResult{};
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    WalCheckpointMode internal_mode = WalCheckpointMode::Passive;
    switch (mode) {
      case CheckpointMode::Passive:
        internal_mode = WalCheckpointMode::Passive;
        break;
      case CheckpointMode::Full:
        internal_mode = WalCheckpointMode::Full;
        break;
      case CheckpointMode::Restart:
        internal_mode = WalCheckpointMode::Restart;
        break;
      case CheckpointMode::Truncate:
        internal_mode = WalCheckpointMode::Truncate;
        break;
      case CheckpointMode::NoOp:
        internal_mode = WalCheckpointMode::NoOp;
        break;
    }
    auto result = state_->coordinator.CheckpointWal(internal_mode);
    if (!result.has_value()) {
      if (result.error().code() == ErrorCode::Interrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(result.error()));
    }
    return CheckpointResult{
        .busy = result->busy,
        .log_frames = result->log_frames,
        .checkpointed_frames = result->checkpointed_frames,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void WriteSession::SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
  if (valid()) {
    state_->coordinator.SetWalAutoCheckpoint(frame_threshold);
  }
}

std::uint32_t WriteSession::wal_auto_checkpoint() const noexcept {
  return valid() ? state_->coordinator.wal_auto_checkpoint() : 0U;
}

void WriteSession::SetRecursiveTriggers(bool enabled) noexcept {
  if (valid()) {
    state_->recursive_triggers = enabled;
  }
}

bool WriteSession::recursive_triggers() const noexcept {
  return valid() && state_->recursive_triggers;
}

void WriteSession::SetReverseUnorderedSelects(bool enabled) noexcept {
  if (valid() && state_->reverse_unordered_selects != enabled) {
    state_->reverse_unordered_selects = enabled;
    ++state_->fk_config_generation;
  }
}

bool WriteSession::reverse_unordered_selects() const noexcept {
  return valid() && state_->reverse_unordered_selects;
}

Status WriteSession::RegisterScalarFunction(std::string name, FunctionArity arity,
                                            FunctionDeterminism determinism,
                                            CustomScalarFunctionCallback callback,
                                            std::shared_ptr<void> user_data) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot register function on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RegisterScalar(std::move(name), arity, determinism, callback,
                                              std::move(user_data));
}

Status WriteSession::RegisterAggregateFunction(std::string name, FunctionArity arity,
                                               FunctionDeterminism determinism,
                                               CustomAggregateHooks hooks,
                                               std::shared_ptr<void> user_data) {
  if (!valid()) {
    return std::unexpected(
        Error::Misuse("cannot register aggregate on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RegisterAggregate(std::move(name), arity, determinism, hooks,
                                                 std::move(user_data));
}

Status WriteSession::RemoveFunction(std::string_view name, std::optional<FunctionArity> arity) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot remove function on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RemoveFunction(name, arity);
}

Status WriteSession::RegisterCollation(std::shared_ptr<Collation> collation) {
  if (!valid()) {
    return std::unexpected(
        Error::Misuse("cannot register collation on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RegisterCollation(std::move(collation));
}

Status WriteSession::RemoveCollation(std::string_view name) {
  if (!valid()) {
    return std::unexpected(Error::Misuse("cannot remove collation on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RemoveCollation(name);
}

void WriteSession::SetCollationNeededCallback(CollationNeededCallback callback,
                                              void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->collation_needed_callback = callback;
  state_->collation_needed_user_data = callback != nullptr ? user_data : nullptr;
}

BindStatementResult WriteSession::State::BindWithCollationNeededRetry(
    SyntaxTree tree, std::shared_ptr<const session_detail::SessionRegistrationSnapshot>& reg_snap) {
  std::string retry_sql;
  if (collation_needed_callback != nullptr) {
    try {
      retry_sql.assign(tree.source().bytes());
    } catch (const std::bad_alloc&) {
      retry_sql.clear();
    }
  }
  auto bound = BindStatement(
      std::move(tree), catalog,
      reg_snap->bind_environment().WithAllowVirtualTables(compile_allow_virtual_tables));
  if (bound.has_value() || bound.error().code != BindErrorCode::NoSuchCollation ||
      collation_needed_callback == nullptr || retry_sql.empty()) {
    return bound;
  }
  constexpr std::string_view kPrefix = "no such collation sequence: ";
  std::vector<std::string> requested_collations;
  while (!bound.has_value() && bound.error().code == BindErrorCode::NoSuchCollation &&
         requested_collations.size() < 64U) {
    const std::string_view msg = bound.error().detail;
    if (msg.size() <= kPrefix.size() || !msg.starts_with(kPrefix)) {
      break;
    }
    const std::string_view missing = msg.substr(kPrefix.size());
    const bool already_requested = std::ranges::any_of(
        requested_collations,
        [&](const std::string& prev) { return CatalogNamesEqual(prev, missing); });
    if (already_requested) {
      break;
    }
    try {
      requested_collations.emplace_back(missing);
    } catch (const std::bad_alloc&) {
      break;
    }
    const auto cb = collation_needed_callback;
    void* const arg = collation_needed_user_data;
    if (cb == nullptr) {
      break;
    }
    cb(arg, missing);
    reg_snap = registrations.snapshot();
    auto reparsed = ParseOne(Utf8View{retry_sql});
    if (!reparsed.has_value() || !reparsed->tree.has_value()) {
      break;
    }
    bound = BindStatement(
        std::move(*reparsed->tree), catalog,
        reg_snap->bind_environment().WithAllowVirtualTables(compile_allow_virtual_tables));
  }
  return bound;
}

Status WriteSession::RegisterVirtualTableModule(std::shared_ptr<VirtualTableModule> module) {
  if (!valid()) {
    return std::unexpected(
        Error::Misuse("cannot register virtual table module on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RegisterModule(std::move(module));
}

Status WriteSession::RemoveVirtualTableModule(std::string_view name) {
  if (!valid()) {
    return std::unexpected(
        Error::Misuse("cannot remove virtual table module on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.RemoveModule(name);
}

Status WriteSession::DropVirtualTableModules(std::span<const std::string_view> keep_names) {
  if (!valid()) {
    return std::unexpected(
        Error::Misuse("cannot drop virtual table modules on a moved-from write session"));
  }
  state_->prepared_cache.Clear();
  return state_->registrations.DropModules(keep_names);
}

}  // namespace modern_sqlite
