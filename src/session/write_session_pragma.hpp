#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"
#include "write_session_attached.hpp"

namespace modern_sqlite::session_detail {

struct PragmaExecutionContext {
  BtreeDatabase* database = nullptr;
  Pager* pager = nullptr;
  TransactionCoordinator* coordinator = nullptr;
  TemporaryStorageFactory* temporary_storage = nullptr;
  CatalogSnapshotPtr* catalog = nullptr;
  bool* catalog_initialized = nullptr;
  std::uint64_t* catalog_generation = nullptr;
  std::uint64_t* expired_catalog_generation = nullptr;
  std::uint64_t* fk_config_generation = nullptr;
  bool* recursive_triggers = nullptr;
  bool* foreign_keys = nullptr;
  bool* defer_foreign_keys = nullptr;
  bool* reverse_unordered_selects = nullptr;
  std::int64_t* deferred_fk_violations = nullptr;
  std::int64_t* deferred_imm_fk_violations = nullptr;
  std::int64_t* configured_cache_size = nullptr;
  std::int64_t* busy_timeout_ms = nullptr;
  BusyHandler* custom_busy_handler = nullptr;
  std::atomic<bool>* interrupted = nullptr;
  bool in_memory = false;
  bool temp_schema_active = false;
  std::span<const TempSchemaEntry> temp_schema_entries{};
  std::string_view display_path{};
  const SessionRegistrationSnapshot* registrations = nullptr;
  AttachedDatabaseManager* attached_dbs = nullptr;
};

[[nodiscard]] std::vector<ResultColumnMetadata> PragmaResultColumns(const BoundPragma& pragma);

[[nodiscard]] Result<std::vector<std::string>> RunLiveIntegrityCheck(
    Pager& pager, BtreeDatabase& database, CatalogSnapshotPtr catalog,
    std::uint64_t catalog_generation, TemporaryStorageFactory* temporary_storage,
    const std::atomic<bool>* interrupted, std::size_t max_errors, bool full_check,
    const std::optional<std::string>& target, const SessionRegistrationSnapshot* registrations,
    std::uint16_t database_index = kMainDatabaseIndex, BtreeDatabase* main_database = nullptr);

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecutePragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_HPP_
