#ifndef MODERN_SQLITE_CATALOG_CATALOG_LOADER_HPP_
#define MODERN_SQLITE_CATALOG_CATALOG_LOADER_HPP_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/storage/btree/database.hpp"

namespace modern_sqlite {

struct TempSchemaEntry {
  std::string object_type{};
  std::string object_name{};
  std::string target_name{};
  SchemaScope target_scope = SchemaScope::kMain;
  std::string sql{};

  [[nodiscard]] bool operator==(const TempSchemaEntry&) const noexcept = default;
};

struct AttachedCatalogDatabase {
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name{};
  std::string file_path{};
  BtreeDatabase* database = nullptr;
};

struct CatalogLoadOptions {
  std::string schema_name = "main";
  std::uint64_t generation = 0;
  std::size_t maximum_schema_rows = 10'000'000;
  std::size_t maximum_schema_objects = 10'000'000;
  std::size_t maximum_sql_bytes = 1'000'000'000;
  std::size_t maximum_columns = 2'000;
  std::span<const TempSchemaEntry> temp_entries{};
  BtreeDatabase* temp_database = nullptr;
  std::span<const AttachedCatalogDatabase> attached_databases{};
};

[[nodiscard]] Result<CatalogSnapshotPtr> LoadCatalog(BtreeDatabase& database);
[[nodiscard]] Result<CatalogSnapshotPtr> LoadCatalog(BtreeDatabase& database,
                                                     const CatalogLoadOptions& options);

[[nodiscard]] Result<bool> CatalogRequiresReload(const Pager& pager,
                                                 const CatalogSnapshot& catalog);

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_CATALOG_CATALOG_LOADER_HPP_
