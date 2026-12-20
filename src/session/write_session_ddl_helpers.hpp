#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"

namespace modern_sqlite::session_detail {

[[nodiscard]] inline Error DdlStepError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] inline Error DdlStepInternal(std::string message) {
  return Error::Create(ErrorCode::Internal, std::move(message));
}

constexpr int kStatementTriggerVtabSavepointId = -3;

struct VersionedDdlDescriptor {
  bool present = false;
  CatalogVersion required_version{};
  std::uint16_t target_db = kMainDatabaseIndex;
  bool no_op = false;
  bool always_write_main = false;
  bool write_all_extra_writable = false;
};

struct VersionedDdlAcquireOptions {
  std::string_view label{};
  bool check_interrupted_before_tx = false;
  bool ensure_temp_database = false;
  bool begin_extra_when_any_attached = false;
  bool write_all_extra_writable = false;
  bool sync_shadow_tables = false;
  bool allow_downgrade_to_data_statement = false;
};

struct AcquiredDdlTransaction {
  bool downgraded_to_data_statement = false;
  bool no_op = false;
  bool was_autocommit = false;
  BtreeDatabase* target_database = nullptr;
  Pager* target_pager = nullptr;
  TransactionWriter* writer = nullptr;
};

void AppendExpandedSqlLiteral(const SqlValue& value, std::string& out);

[[nodiscard]] Result<std::string> ExpandStatementSql(
    std::string_view sql, std::span<const std::optional<std::string>> param_names,
    std::span<const SqlValue> bound_values);

[[nodiscard]] int DetectExplainMode(std::string_view sql) noexcept;

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_
