#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_

#include <limits>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite::session_detail {

enum class AuthorizationOutcome : std::uint8_t {
  Allow,
  IgnoreStatement,
};

struct AuthorizeSelectOptions {
  bool emit_select_action = true;
  std::size_t skip_leading_projection_exprs = 0U;
  std::size_t skip_projection_exprs_from = std::numeric_limits<std::size_t>::max();
  bool skip_table_only_read_check = false;
  bool skip_last_root_source_table_only_read = false;
  bool skip_root_where_expr = false;
  const char* trigger_or_view = nullptr;
  std::optional<BoundSourceId> extra_rowid_source{};
  std::string_view extra_rowid_table{};
  std::string_view extra_rowid_db{};
};

[[nodiscard]] Result<AuthorizationOutcome> AuthorizeBoundStatement(
    const SessionAuthorizerState& authorizer, BoundStatement& statement,
    const CatalogSnapshot& catalog, const AuthorizeSelectOptions& select_opts = {});

struct SessionRegistrationSnapshot;

[[nodiscard]] Result<AuthorizationOutcome> AuthorizeSyntaxDmlStatement(
    const SessionAuthorizerState& authorizer, const SyntaxTree& tree,
    const CatalogSnapshotPtr& catalog, const SessionRegistrationSnapshot* registrations = nullptr,
    const SessionLimitsState* limits = nullptr, bool probe_subclauses = true,
    const char* trigger_or_view = nullptr);

[[nodiscard]] Status ValidateParameterCountLimit(const SessionLimitsState& limits,
                                                 std::size_t parameter_count);

[[nodiscard]] Status ValidateSelectLimits(const SessionLimitsState& limits,
                                          const BoundSelect& select,
                                          std::size_t synthetic_parameter_count = 0U);

[[nodiscard]] Status ValidateStatementLimits(const SessionLimitsState& limits,
                                             const BoundStatement& statement,
                                             std::size_t synthetic_parameter_count = 0U);

[[nodiscard]] Status CheckNonVmProgressHook(const VmProgressHandler& handler);

[[nodiscard]] Status InvokeCommitHookIfSet(const SessionTransactionHooks& hooks);
void InvokeRollbackHookIfSet(const SessionTransactionHooks& hooks) noexcept;
void InvokeWalHookIfSet(const SessionTransactionHooks& hooks, const char* schema,
                        int page_count) noexcept;

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_EXT_HPP_
