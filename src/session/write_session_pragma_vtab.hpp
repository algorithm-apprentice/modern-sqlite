#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_VTAB_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_VTAB_HPP_

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "write_session_pragma.hpp"

namespace modern_sqlite::session_detail {

class PragmaVtabSessionHost {
 public:
  PragmaVtabSessionHost() = default;
  PragmaVtabSessionHost(const PragmaVtabSessionHost&) = delete;
  PragmaVtabSessionHost& operator=(const PragmaVtabSessionHost&) = delete;
  PragmaVtabSessionHost(PragmaVtabSessionHost&&) = delete;
  PragmaVtabSessionHost& operator=(PragmaVtabSessionHost&&) = delete;
  virtual ~PragmaVtabSessionHost() = default;

  [[nodiscard]] virtual Result<std::vector<std::vector<SqlValue>>> ExecutePragmaForVtab(
      BoundPragma pragma, std::optional<std::string_view> schema_name, bool null_arg_empty) = 0;
};

[[nodiscard]] const char* PragmaNameForKind(BoundPragmaKind kind) noexcept;

[[nodiscard]] std::optional<std::uint16_t> ResolvePragmaDatabaseIndex(
    const CatalogSnapshot& catalog, std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) noexcept;

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildIndexListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt);

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildIndexInfoRows(
    const CatalogSnapshot& catalog, std::string_view index_name, bool xinfo,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt);

[[nodiscard]] std::vector<std::vector<SqlValue>> BuildForeignKeyListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt);

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteIntrospectionPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx);

[[nodiscard]] std::shared_ptr<const EponymousTableResolver> CreatePragmaEponymousResolver(
    std::weak_ptr<PragmaVtabSessionHost> host);

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_VTAB_HPP_
