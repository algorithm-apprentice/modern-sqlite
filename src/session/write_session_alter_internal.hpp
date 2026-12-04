#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_INTERNAL_HPP_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail::alter_internal {

struct SchemaRow {
  std::int64_t rowid = 0;
  std::string type{};
  std::string name{};
  std::string tbl_name{};
  std::int64_t rootpage = 0;
  std::optional<std::string> sql{};
  bool modified = false;
};

struct RenameTableSpec {
  std::string_view old_table{};
  std::string_view new_table{};
  bool force_quote_new = false;
};

struct RenameColumnSpec {
  std::string_view target_table{};
  std::string_view old_col{};
  std::string_view new_col{};
  bool force_quote_new = false;
};

[[nodiscard]] Error AlterError(ErrorCode code, std::string message);

[[nodiscard]] Result<SyntaxTree> ParseAlterSql(Utf8View sql, std::string_view context);

[[nodiscard]] bool HasSqliteInternalPrefix(std::string_view name) noexcept;

[[nodiscard]] Status FixSchemaDoubleQuotedStrings(
    std::vector<SchemaRow>& rows, const CatalogSnapshotPtr& catalog,
    const SessionRegistrationSnapshot* registrations = nullptr);

[[nodiscard]] Result<std::optional<std::string>> RewriteSqlForRenameTable(
    const SchemaRow& row, const RenameTableSpec& spec);

[[nodiscard]] Result<std::optional<std::string>> RewriteSqlForRenameColumn(
    const SchemaRow& row, const CatalogSnapshot& catalog, const RenameColumnSpec& spec);

}  // namespace modern_sqlite::session_detail::alter_internal

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ALTER_INTERNAL_HPP_
