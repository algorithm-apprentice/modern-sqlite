#ifndef MODERN_SQLITE_RUNTIME_VIRTUAL_TABLE_HPP_
#define MODERN_SQLITE_RUNTIME_VIRTUAL_TABLE_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

enum class VirtualTableConstraintOp : std::uint8_t {
  Eq = 2U,
  Gt = 4U,
  Le = 8U,
  Lt = 16U,
  Ge = 32U,
  Match = 64U,
  Like = 65U,
  Glob = 66U,
  Regexp = 67U,
  Ne = 68U,
  IsNot = 69U,
  IsNotNull = 70U,
  IsNull = 71U,
  Is = 72U,
  Limit = 73U,
  Offset = 74U,
  Function = 150U,
};

constexpr std::uint32_t kVirtualTableScanUnique = 1U;

struct VirtualTableConstraint {
  int column = -1;
  VirtualTableConstraintOp op = VirtualTableConstraintOp::Eq;
  bool usable = true;
  std::string collation_name{};
};

struct VirtualTableOrderBy {
  int column = -1;
  bool desc = false;
};

struct VirtualTableConstraintUsage {
  int argv_index = 0;
  bool omit = false;
};

struct VirtualTableIndexInfo {
  std::vector<VirtualTableConstraint> constraints{};
  std::vector<VirtualTableOrderBy> order_by{};
  std::vector<VirtualTableConstraintUsage> constraint_usage{};
  int idx_num = 0;
  std::string idx_str{};
  bool order_by_consumed = false;
  double estimated_cost = 1'000'000.0;
  std::int64_t estimated_rows = 1'000'000;
  std::uint32_t idx_flags = 0U;
  std::uint64_t col_used = ~std::uint64_t{0U};
};

struct VirtualTableColumnSpec {
  std::string name{};
  std::optional<std::string> declared_type{};
  std::string collation_name{"BINARY"};
  bool hidden = false;
};

struct VirtualTableSchema {
  std::vector<VirtualTableColumnSpec> columns{};
  bool without_rowid = false;
};

enum class VirtualTableConflictAction : std::uint8_t {
  Rollback = 1U,
  Ignore = 2U,
  Fail = 3U,
  Abort = 4U,
  Replace = 5U,
};

struct VirtualTableUpdateRequest {
  enum class Kind : std::uint8_t {
    Delete,
    Insert,
    Update,
  };

  Kind kind = Kind::Insert;
  std::optional<std::int64_t> old_rowid{};
  std::optional<std::int64_t> new_rowid{};
  std::vector<SqlValue> column_values{};
  VirtualTableConflictAction on_conflict = VirtualTableConflictAction::Abort;
};

struct VirtualTableShadowRow {
  std::int64_t rowid = 0;
  std::vector<SqlValue> columns{};

  VirtualTableShadowRow() = default;
  VirtualTableShadowRow(const VirtualTableShadowRow&) = delete;
  VirtualTableShadowRow& operator=(const VirtualTableShadowRow&) = delete;
  VirtualTableShadowRow(VirtualTableShadowRow&&) noexcept = default;
  VirtualTableShadowRow& operator=(VirtualTableShadowRow&&) noexcept = default;
  ~VirtualTableShadowRow() = default;

  [[nodiscard]] VirtualTableShadowRow Clone() const {
    VirtualTableShadowRow copy{};
    copy.rowid = rowid;
    copy.columns.reserve(columns.size());
    for (const SqlValue& v : columns) {
      copy.columns.push_back(v.Clone());
    }
    return copy;
  }
};

struct VirtualTableShadowTableSpec {
  std::string name{};
  std::string create_sql{};
  bool without_rowid = false;
  std::size_t pk_column_count = 1U;
  std::size_t column_count = 0U;
  std::vector<VirtualTableShadowRow> initial_rows{};
};

struct VirtualTableShadowPersistence {
  bool uses_shadow_tables = false;
  std::string primary_shadow_table{};
  std::vector<VirtualTableShadowTableSpec> tables{};
  std::string external_content_table{};
  std::string external_content_rowid{};
  std::vector<std::string> external_content_columns{};
};

struct VirtualTableShadowTableSnapshot {
  std::string table_name{};
  bool exists = false;
  std::vector<VirtualTableShadowRow> rows{};
};

struct VirtualTableShadowSnapshot {
  std::vector<VirtualTableShadowTableSnapshot> tables{};
  bool external_content_exists = false;
  std::vector<VirtualTableShadowRow> external_content_rows{};
  std::optional<Error> external_content_error{};
};

struct VirtualTableShadowWriteOp {
  enum class Kind : std::uint8_t {
    Upsert,
    Delete,
    DeleteAll,
    DeleteKeyRange,
  };

  std::string target_table{};
  Kind kind = Kind::Upsert;
  std::int64_t rowid = 0;
  std::int64_t end_rowid = 0;
  std::vector<SqlValue> columns{};
};

class VirtualTableCursor {
 public:
  VirtualTableCursor() = default;
  VirtualTableCursor(const VirtualTableCursor&) = delete;
  VirtualTableCursor& operator=(const VirtualTableCursor&) = delete;
  VirtualTableCursor(VirtualTableCursor&&) = delete;
  VirtualTableCursor& operator=(VirtualTableCursor&&) = delete;
  virtual ~VirtualTableCursor() = default;

  [[nodiscard]] virtual Status Filter(int idx_num, std::string_view idx_str,
                                      std::span<const SqlValue> args) = 0;
  [[nodiscard]] virtual Status Next() = 0;
  [[nodiscard]] virtual bool Eof() const noexcept = 0;
  [[nodiscard]] virtual Result<SqlValue> Column(std::size_t column_index) = 0;
  [[nodiscard]] virtual Result<std::int64_t> Rowid() = 0;
};

class VirtualTable {
 public:
  VirtualTable() = default;
  VirtualTable(const VirtualTable&) = delete;
  VirtualTable& operator=(const VirtualTable&) = delete;
  VirtualTable(VirtualTable&&) = delete;
  VirtualTable& operator=(VirtualTable&&) = delete;
  virtual ~VirtualTable() = default;

  [[nodiscard]] virtual const VirtualTableSchema& schema() const noexcept = 0;
  [[nodiscard]] virtual Status BestIndex(VirtualTableIndexInfo& info) = 0;
  [[nodiscard]] virtual Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() = 0;
  [[nodiscard]] virtual bool has_open_cursors() const noexcept { return false; }

  [[nodiscard]] virtual bool supports_update() const noexcept { return false; }
  [[nodiscard]] virtual Result<std::int64_t> Update(const VirtualTableUpdateRequest&) {
    return std::unexpected(Error::Create(ErrorCode::ReadOnly, "virtual table is read-only"));
  }
  [[nodiscard]] virtual Status Begin() { return {}; }
  [[nodiscard]] virtual Status Sync() { return {}; }
  [[nodiscard]] virtual Status Commit() { return {}; }
  [[nodiscard]] virtual Status Rollback() { return {}; }
  [[nodiscard]] virtual Status Savepoint(int /*savepoint_id*/) { return {}; }
  [[nodiscard]] virtual Status Release(int /*savepoint_id*/) { return {}; }
  [[nodiscard]] virtual Status RollbackTo(int /*savepoint_id*/) { return {}; }
  [[nodiscard]] virtual Status Rename(std::string_view) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic, "virtual table does not support RENAME"));
  }
  [[nodiscard]] virtual Status Destroy() { return {}; }
  virtual void Disconnect() noexcept {}

  [[nodiscard]] virtual bool uses_shadow_tables() const noexcept { return false; }
  [[nodiscard]] virtual VirtualTableShadowPersistence shadow_persistence() const { return {}; }
  [[nodiscard]] virtual Status LoadPersistedShadowState(const VirtualTableShadowSnapshot&) {
    return {};
  }
  [[nodiscard]] virtual Status RefreshExternalContent(
      bool /*exists*/, std::span<const VirtualTableShadowRow>,
      std::optional<Error> /*error*/ = std::nullopt) {
    return {};
  }
  [[nodiscard]] virtual std::vector<VirtualTableShadowWriteOp> TakeShadowWriteOps() { return {}; }
};

class VirtualTableModule {
 public:
  VirtualTableModule() = default;
  VirtualTableModule(const VirtualTableModule&) = delete;
  VirtualTableModule& operator=(const VirtualTableModule&) = delete;
  VirtualTableModule(VirtualTableModule&&) = delete;
  VirtualTableModule& operator=(VirtualTableModule&&) = delete;
  virtual ~VirtualTableModule() = default;

  [[nodiscard]] virtual std::string_view name() const noexcept = 0;
  [[nodiscard]] virtual bool supports_create() const noexcept { return true; }
  [[nodiscard]] virtual bool is_eponymous() const noexcept { return false; }

  [[nodiscard]] virtual Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view db_name, std::string_view table_name,
      std::span<const std::string_view> args) = 0;
  [[nodiscard]] virtual Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view db_name, std::string_view table_name,
      std::span<const std::string_view> args) = 0;
};

// Parses a virtual table's declared CREATE TABLE(...) schema SQL into column specs.
[[nodiscard]] Result<VirtualTableSchema> ParseVirtualTableSchemaSql(std::string_view sql);

struct ConnectedVirtualTableEntry {
  std::string table_name{};
  std::string module_name{};
  std::vector<std::string> module_arguments{};
  std::shared_ptr<VirtualTable> instance{};
};

class EponymousTableResolver {
 public:
  EponymousTableResolver() = default;
  EponymousTableResolver(const EponymousTableResolver&) = delete;
  EponymousTableResolver& operator=(const EponymousTableResolver&) = delete;
  EponymousTableResolver(EponymousTableResolver&&) = delete;
  EponymousTableResolver& operator=(EponymousTableResolver&&) = delete;
  virtual ~EponymousTableResolver() = default;

  [[nodiscard]] virtual std::shared_ptr<VirtualTable> ResolveEponymous(
      std::string_view name) const = 0;
};

class VirtualTableRegistry final {
 public:
  VirtualTableRegistry() = default;
  VirtualTableRegistry(
      std::vector<std::shared_ptr<VirtualTableModule>> modules,
      std::vector<ConnectedVirtualTableEntry> connected_tables,
      std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> eponymous_tables = {},
      std::shared_ptr<const EponymousTableResolver> fallback_eponymous_resolver = {});

  [[nodiscard]] std::shared_ptr<VirtualTableModule> FindModule(std::string_view name) const;
  [[nodiscard]] std::shared_ptr<VirtualTable> FindConnectedTable(std::string_view table_name) const;
  [[nodiscard]] std::shared_ptr<VirtualTable> FindEponymousTable(
      std::string_view module_name) const;

  [[nodiscard]] std::span<const std::shared_ptr<VirtualTableModule>> modules() const noexcept {
    return modules_;
  }
  [[nodiscard]] std::span<const ConnectedVirtualTableEntry> connected_tables() const noexcept {
    return connected_tables_;
  }

 private:
  std::vector<std::shared_ptr<VirtualTableModule>> modules_{};
  std::vector<ConnectedVirtualTableEntry> connected_tables_{};
  std::shared_ptr<const EponymousTableResolver> fallback_eponymous_resolver_{};
  mutable std::mutex eponymous_mutex_{};
  mutable std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> eponymous_tables_{};
};

// Built-in core virtual table modules (e.g., generate_series).
[[nodiscard]] bool IsCoreVirtualTableModuleName(std::string_view name) noexcept;
[[nodiscard]] const VirtualTableRegistry& CoreVirtualTableRegistry();

// Creates the built-in generate_series eponymous virtual table module.
[[nodiscard]] std::shared_ptr<VirtualTableModule> CreateGenerateSeriesModule();

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_VIRTUAL_TABLE_HPP_
