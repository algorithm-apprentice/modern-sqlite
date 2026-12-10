#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DROP_CTAS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DROP_CTAS_HPP_

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct VirtualTableTransactionState;

struct DropExecutionContext {
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  BtreeDatabase* main_database = nullptr;
  TransactionWriter* main_writer = nullptr;
  CatalogSnapshotPtr current_catalog{};
  std::uint64_t catalog_generation = 0U;
  std::uint32_t schema_format = 4U;
  TemporaryStorageFactory* temporary_storage = nullptr;
  std::atomic<bool>* interrupted = nullptr;
  bool recursive_triggers = false;
  bool foreign_keys = false;
  bool defer_foreign_keys = false;
  bool reverse_unordered_selects = false;
  std::int64_t deferred_fk_violations = 0;
  std::int64_t deferred_imm_fk_violations = 0;
  const SessionRegistrationSnapshot* registrations = nullptr;
  const VmUpdateHook* update_hook = nullptr;
  std::span<const VmAttachedDatabase> extra_databases{};
  VirtualTableTransactionState* vtab_tx_state = nullptr;
};

struct DropExecutionOutcome {
  std::int64_t delta_deferred_fk = 0;
  std::int64_t delta_deferred_imm_fk = 0;
  std::optional<std::uint64_t> fk_delete_changes{};
};

struct CtasExecutionSpec {
  CatalogVersion required_catalog_version{};
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string table_name{};
  std::string canonical_sql{};
  std::vector<BoundCreateTableAsSelectColumn> columns{};
  bool no_op = false;
};

struct CtasExecutionContext {
  BtreeDatabase* database = nullptr;
  Pager* pager = nullptr;
  TransactionWriter* writer = nullptr;
  BtreeDatabase* query_database = nullptr;
  std::span<const VmAttachedDatabase> extra_databases{};
  std::uint64_t catalog_generation = 0U;
  TemporaryStorageFactory* temporary_storage = nullptr;
  const std::atomic<bool>* interrupted = nullptr;
};

[[nodiscard]] Result<DropExecutionOutcome> ExecuteDropObject(const BoundDropObject& drop,
                                                             const DropExecutionContext& ctx);

[[nodiscard]] Status ExecuteReindex(const BoundReindex& reindex, const DropExecutionContext& ctx);

[[nodiscard]] Status ExecuteCreateTableAsSelect(const CtasExecutionSpec& ctas, Vm* select_vm,
                                                const CtasExecutionContext& ctx);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DROP_CTAS_HPP_
