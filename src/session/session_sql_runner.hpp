#ifndef MODERN_SQLITE_SRC_SESSION_SESSION_SQL_RUNNER_HPP_
#define MODERN_SQLITE_SRC_SESSION_SESSION_SQL_RUNNER_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "internal_sql_cache.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_registrations.hpp"
#include "write_session_ext.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite::session_detail {

struct InternalSqlContext {
  CatalogSnapshotPtr catalog{};
  std::uint64_t catalog_generation = 0U;
  BtreeDatabase* database = nullptr;
  TransactionWriter* writer = nullptr;
  const TemporaryStorageFactory* temporary_storage = nullptr;
  const std::atomic<bool>* interrupted = nullptr;
  const SessionRegistrationSnapshot* registrations = nullptr;
  std::shared_ptr<const SessionRegistrationSnapshot> registrations_owner{};
  InternalSqlCache* internal_sql_cache = nullptr;
  std::span<const VmAttachedDatabase> extra_databases{};
  const TriggerBindContext* trigger_bind_context = nullptr;
  const SessionLimitsState* limits = nullptr;
  const SessionAuthorizerState* authorizer = nullptr;
  const VmUpdateHook* update_hook = nullptr;
  AuthorizeSelectOptions auth_options{};
  VmLimits vm_limits{};
  std::size_t synthetic_parameter_count = 0U;
  bool check_limits = false;
  bool check_authorizer = false;
  bool allow_empty_sql = false;
  bool reverse_unordered_selects = false;
};

struct InternalQueryResult {
  std::vector<std::vector<SqlValue>> rows{};
  std::vector<std::string> column_names{};
};

struct InternalDmlResult {
  std::uint64_t changes = 0U;
  std::optional<std::int64_t> last_insert_rowid{};
};

struct InternalSqlFailure {
  Error error;
  VmFailureAction action = VmFailureAction::Abort;
  std::uint64_t partial_changes = 0U;
  std::optional<std::int64_t> last_insert_rowid{};
};

[[nodiscard]] std::expected<InternalQueryResult, InternalSqlFailure> RunInternalQuery(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params = {});

[[nodiscard]] Result<InternalQueryResult> RunInternalReadOnlyQuery(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params = {});

[[nodiscard]] std::expected<InternalDmlResult, InternalSqlFailure> RunInternalDml(
    const InternalSqlContext& ctx, SyntaxTree tree, std::span<const SqlValue> params = {});

[[nodiscard]] std::expected<InternalDmlResult, InternalSqlFailure> RunInternalDmlSql(
    const InternalSqlContext& ctx, std::string_view sql, std::span<const SqlValue> params = {});

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_SESSION_SQL_RUNNER_HPP_
