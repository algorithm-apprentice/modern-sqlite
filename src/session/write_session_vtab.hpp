#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct VirtualTableTransactionState {
  std::vector<std::shared_ptr<VirtualTable>> touched{};
  std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> pending_created{};
  std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> pending_dropped{};
};

struct CreateVirtualTableContext {
  Pager* pager = nullptr;
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::uint32_t schema_format = 4U;
  SessionRegistrationTable* registrations = nullptr;
};

[[nodiscard]] Result<std::shared_ptr<VirtualTable>> ExecuteCreateVirtualTable(
    const BoundCreateVirtualTable& vtab, const CreateVirtualTableContext& ctx);

struct PreparedVirtualTableMutation {
  enum class Kind : std::uint8_t {
    kInsert,
    kUpdate,
    kDelete,
  };

  Kind kind = Kind::kInsert;
  std::string table_name{};
  std::string sql_text{};
  CatalogVersion required_catalog_version{};
  std::vector<std::optional<std::string>> parameter_names{};
};

[[nodiscard]] Result<std::unique_ptr<PreparedVirtualTableMutation>>
MaybePrepareVirtualTableMutation(const SyntaxTree& tree, const CatalogSnapshotPtr& catalog,
                                 const SessionRegistrationSnapshot* registrations);

struct VirtualTableMutationContext {
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  std::uint32_t schema_format = 4U;
  CatalogSnapshotPtr catalog{};
  std::uint64_t catalog_generation = 0U;
  TemporaryStorageFactory* temporary_storage = nullptr;
  const std::atomic<bool>* interrupted = nullptr;
  const SessionRegistrationSnapshot* registrations = nullptr;
  VirtualTableTransactionState* tx_state = nullptr;
};

struct VirtualTableMutationResult {
  std::uint64_t changes = 0U;
  std::optional<std::int64_t> last_insert_rowid{};
};

[[nodiscard]] Result<VirtualTableMutationResult> ExecuteVirtualTableMutation(
    const PreparedVirtualTableMutation& mutation, std::span<const SqlValue> parameters,
    const VirtualTableMutationContext& ctx);

[[nodiscard]] Status SyncVirtualTableTransaction(const VirtualTableTransactionState& tx);
void CommitVirtualTableTransaction(VirtualTableTransactionState& tx,
                                   SessionRegistrationTable& registrations) noexcept;
void RollbackVirtualTableTransaction(VirtualTableTransactionState& tx,
                                     SessionRegistrationTable& registrations) noexcept;

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VTAB_HPP_
