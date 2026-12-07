#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VACUUM_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VACUUM_HPP_

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"

namespace modern_sqlite::session_detail {

struct VacuumCommand {
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name = "main";
  bool has_into = false;
  std::optional<std::string> into_literal_path{};
};

struct VacuumExecutionContext {
  BtreeDatabase* source_database = nullptr;
  Pager* source_pager = nullptr;
  TransactionCoordinator* source_coordinator = nullptr;
  bool source_read_only = false;
  const std::atomic<bool>* interrupted = nullptr;
};

[[nodiscard]] Status ExecuteVacuum(const VacuumExecutionContext& ctx, bool has_into,
                                   std::string_view into_path);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_VACUUM_HPP_
