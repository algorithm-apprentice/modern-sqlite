#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_HPP_

#include <atomic>
#include <cstdint>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct AlterTableExecutionContext {
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  CatalogSnapshotPtr current_catalog{};
  std::uint64_t catalog_generation = 0U;
  std::uint32_t schema_format = 4U;
  const TemporaryStorageFactory* temporary_storage = nullptr;
  const std::atomic<bool>* interrupted = nullptr;
  bool foreign_keys = false;
  const SessionRegistrationSnapshot* registrations = nullptr;
};

[[nodiscard]] Status ExecuteAlterTable(const BoundAlterTable& alter,
                                       const AlterTableExecutionContext& ctx);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_HPP_
