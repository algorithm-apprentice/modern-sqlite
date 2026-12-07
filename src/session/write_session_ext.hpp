#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_

#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite::session_detail {

enum class AuthorizationOutcome : std::uint8_t {
  kAllow,
  kIgnoreStatement,
};

[[nodiscard]] Result<AuthorizationOutcome> AuthorizeBoundStatement(
    const SessionAuthorizerState& authorizer, BoundStatement& statement,
    const CatalogSnapshot& catalog);

[[nodiscard]] Status ValidateStatementLimits(const SessionLimitsState& limits,
                                             const BoundStatement& statement);

[[nodiscard]] Status CheckNonVmProgressHook(const VmProgressHandler& handler);

[[nodiscard]] Status InvokeCommitHookIfSet(const SessionTransactionHooks& hooks);
void InvokeRollbackHookIfSet(const SessionTransactionHooks& hooks) noexcept;
void InvokeWalHookIfSet(const SessionTransactionHooks& hooks, std::string_view schema,
                        int page_count) noexcept;

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_
