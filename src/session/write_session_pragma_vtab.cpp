#include "write_session_pragma_vtab.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "write_session_optimize.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite::session_detail {
namespace {

constexpr std::uint32_t kPragmaArgBound = 1U << 0U;
constexpr std::uint32_t kPragmaSchemaBound = 1U << 1U;

constexpr std::array<const char*, 36U> kSupportedPragmaNames = {
    "application_id", "auto_vacuum",       "busy_timeout",       "cache_size",
    "collation_list", "compile_options",   "database_list",      "defer_foreign_keys",
    "encoding",       "foreign_key_check", "foreign_key_list",   "foreign_keys",
    "freelist_count", "function_list",     "incremental_vacuum", "index_info",
    "index_list",     "index_xinfo",       "integrity_check",    "journal_mode",
    "module_list",    "optimize",          "page_count",         "page_size",
    "pragma_list",    "quick_check",       "recursive_triggers", "reverse_unordered_selects",
    "schema_version", "synchronous",       "table_info",         "table_list",
    "table_xinfo",    "user_version",      "wal_autocheckpoint", "wal_checkpoint",
};

struct PragmaVtabSpec {
  std::string_view pragma_name;
  BoundPragmaKind kind;
  bool has_arg;
  bool has_schema;
  bool null_arg_empty;
};

constexpr std::array<PragmaVtabSpec, 32U> kPragmaVtabSpecs = {{
    {.pragma_name = "table_info",
     .kind = BoundPragmaKind::TableInfo,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "table_xinfo",
     .kind = BoundPragmaKind::TableXInfo,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "index_list",
     .kind = BoundPragmaKind::IndexList,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "index_info",
     .kind = BoundPragmaKind::IndexInfo,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "index_xinfo",
     .kind = BoundPragmaKind::IndexXInfo,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "foreign_key_list",
     .kind = BoundPragmaKind::ForeignKeyList,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = true},
    {.pragma_name = "foreign_key_check",
     .kind = BoundPragmaKind::ForeignKeyCheck,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "table_list",
     .kind = BoundPragmaKind::TableList,
     .has_arg = true,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "database_list",
     .kind = BoundPragmaKind::DatabaseList,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "integrity_check",
     .kind = BoundPragmaKind::IntegrityCheck,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "quick_check",
     .kind = BoundPragmaKind::QuickCheck,
     .has_arg = true,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "compile_options",
     .kind = BoundPragmaKind::CompileOptions,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "collation_list",
     .kind = BoundPragmaKind::CollationList,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "function_list",
     .kind = BoundPragmaKind::FunctionList,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "module_list",
     .kind = BoundPragmaKind::ModuleList,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "pragma_list",
     .kind = BoundPragmaKind::PragmaList,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "journal_mode",
     .kind = BoundPragmaKind::JournalMode,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "foreign_keys",
     .kind = BoundPragmaKind::ForeignKeys,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "defer_foreign_keys",
     .kind = BoundPragmaKind::DeferForeignKeys,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "recursive_triggers",
     .kind = BoundPragmaKind::RecursiveTriggers,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "reverse_unordered_selects",
     .kind = BoundPragmaKind::ReverseUnorderedSelects,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "synchronous",
     .kind = BoundPragmaKind::Synchronous,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "page_size",
     .kind = BoundPragmaKind::PageSize,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "cache_size",
     .kind = BoundPragmaKind::CacheSize,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "page_count",
     .kind = BoundPragmaKind::PageCount,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "freelist_count",
     .kind = BoundPragmaKind::FreelistCount,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "auto_vacuum",
     .kind = BoundPragmaKind::AutoVacuum,
     .has_arg = false,
     .has_schema = true,
     .null_arg_empty = false},
    {.pragma_name = "user_version",
     .kind = BoundPragmaKind::UserVersion,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "schema_version",
     .kind = BoundPragmaKind::SchemaVersion,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "application_id",
     .kind = BoundPragmaKind::ApplicationId,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "encoding",
     .kind = BoundPragmaKind::Encoding,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
    {.pragma_name = "busy_timeout",
     .kind = BoundPragmaKind::BusyTimeout,
     .has_arg = false,
     .has_schema = false,
     .null_arg_empty = false},
}};

[[nodiscard]] ResultColumnMetadata MakePragmaColumn(std::string name) {
  return ResultColumnMetadata{
      .name = std::move(name),
      .declared_type = std::nullopt,
      .affinity = TypeAffinity::None,
  };
}

class PragmaVirtualCursor final : public VirtualTableCursor {
 public:
  PragmaVirtualCursor(PragmaVtabSpec spec, std::size_t visible_column_count,
                      std::weak_ptr<PragmaVtabSessionHost> host) noexcept
      : spec_(spec), visible_column_count_(visible_column_count), host_(std::move(host)) {}

  [[nodiscard]] Status Filter(int idx_num, std::string_view,
                              std::span<const SqlValue> args) override {
    try {
      rows_.clear();
      cursor_pos_ = 0U;
      bound_arg_ = SqlValue{};
      bound_schema_ = SqlValue{};

      const auto uflags = static_cast<std::uint32_t>(idx_num);
      std::size_t arg_pos = 0U;
      if ((uflags & kPragmaArgBound) != 0U && arg_pos < args.size()) {
        bound_arg_ = CastValue(args[arg_pos++].Clone(), CastTarget::Text);
      }
      if ((uflags & kPragmaSchemaBound) != 0U && arg_pos < args.size()) {
        bound_schema_ = CastValue(args[arg_pos++].Clone(), CastTarget::Text);
      }

      const auto host = host_.lock();
      if (host == nullptr) {
        return std::unexpected(Error::Misuse("session is closed"));
      }

      BoundPragma pragma{};
      pragma.kind = spec_.kind;
      if (const auto arg_text = bound_arg_.text_value(); arg_text.has_value()) {
        pragma.target_name = std::string{arg_text->bytes()};
        pragma.has_argument = true;
      }
      std::optional<std::string_view> schema_view;
      if (const auto schema_text = bound_schema_.text_value(); schema_text.has_value()) {
        schema_view = schema_text->bytes();
      }
      auto executed =
          host->ExecutePragmaForVtab(std::move(pragma), schema_view, spec_.null_arg_empty);
      if (!executed.has_value()) {
        return std::unexpected(std::move(executed.error()));
      }
      rows_ = std::move(*executed);
      return {};
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

  [[nodiscard]] Status Next() override {
    if (cursor_pos_ < rows_.size()) {
      ++cursor_pos_;
    }
    return {};
  }

  [[nodiscard]] bool Eof() const noexcept override { return cursor_pos_ >= rows_.size(); }

  [[nodiscard]] Result<SqlValue> Column(std::size_t column_index) override {
    if (cursor_pos_ >= rows_.size()) {
      return SqlValue{};
    }
    if (column_index < visible_column_count_) {
      const auto& row = rows_[cursor_pos_];
      return column_index < row.size() ? row[column_index].Clone() : SqlValue{};
    }
    std::size_t hidden_idx = column_index - visible_column_count_;
    if (spec_.has_arg) {
      if (hidden_idx == 0U) {
        return bound_arg_.Clone();
      }
      --hidden_idx;
    }
    if (spec_.has_schema && hidden_idx == 0U) {
      return bound_schema_.Clone();
    }
    return SqlValue{};
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override {
    return static_cast<std::int64_t>(cursor_pos_ + 1U);
  }

 private:
  PragmaVtabSpec spec_;
  std::size_t visible_column_count_ = 0U;
  std::weak_ptr<PragmaVtabSessionHost> host_;
  std::vector<std::vector<SqlValue>> rows_{};
  std::size_t cursor_pos_ = 0U;
  SqlValue bound_arg_{};
  SqlValue bound_schema_{};
};

class PragmaVirtualTable final : public VirtualTable {
 public:
  PragmaVirtualTable(PragmaVtabSpec spec, std::weak_ptr<PragmaVtabSessionHost> host)
      : spec_(spec), host_(std::move(host)) {
    BoundPragma probe{};
    probe.kind = spec.kind;
    const auto visible = PragmaResultColumns(probe);
    visible_column_count_ = visible.size();
    schema_.columns.reserve(visible.size() + (spec.has_arg ? 1U : 0U) +
                            (spec.has_schema ? 1U : 0U));
    for (const ResultColumnMetadata& col : visible) {
      schema_.columns.push_back(VirtualTableColumnSpec{
          .name = col.name,
          .declared_type = col.declared_type,
          .hidden = false,
      });
    }
    if (spec.has_arg) {
      arg_col_index_ = static_cast<int>(schema_.columns.size());
      schema_.columns.push_back(VirtualTableColumnSpec{
          .name = "arg",
          .declared_type = std::nullopt,
          .hidden = true,
      });
    }
    if (spec.has_schema) {
      schema_col_index_ = static_cast<int>(schema_.columns.size());
      schema_.columns.push_back(VirtualTableColumnSpec{
          .name = "schema",
          .declared_type = std::nullopt,
          .hidden = true,
      });
    }
  }

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override {
    info.constraint_usage.assign(info.constraints.size(), VirtualTableConstraintUsage{});
    int arg_constraint = -1;
    int schema_constraint = -1;
    bool has_unusable_arg = false;
    bool has_unusable_schema = false;

    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      const auto& c = info.constraints[i];
      if (c.op != VirtualTableConstraintOp::Eq) {
        continue;
      }
      const bool is_arg = arg_col_index_ >= 0 && c.column == arg_col_index_;
      const bool is_schema = schema_col_index_ >= 0 && c.column == schema_col_index_;
      if (!is_arg && !is_schema) {
        continue;
      }
      if (!c.usable) {
        if (is_arg) {
          has_unusable_arg = true;
        } else {
          has_unusable_schema = true;
        }
        continue;
      }
      if (is_arg && arg_constraint < 0) {
        arg_constraint = static_cast<int>(i);
      } else if (is_schema && schema_constraint < 0) {
        schema_constraint = static_cast<int>(i);
      }
    }

    if ((has_unusable_arg && arg_constraint < 0) ||
        (has_unusable_schema && schema_constraint < 0)) {
      return std::unexpected(
          Error::Create(ErrorCode::Constraint, "pragma TVF hidden constraint is not usable"));
    }

    std::uint32_t idx_flags = 0U;
    int next_argv = 1;
    if (arg_constraint >= 0) {
      idx_flags |= kPragmaArgBound;
      info.constraint_usage[static_cast<std::size_t>(arg_constraint)].argv_index = next_argv++;
      info.constraint_usage[static_cast<std::size_t>(arg_constraint)].omit = true;
    }
    if (schema_constraint >= 0) {
      idx_flags |= kPragmaSchemaBound;
      info.constraint_usage[static_cast<std::size_t>(schema_constraint)].argv_index = next_argv++;
      info.constraint_usage[static_cast<std::size_t>(schema_constraint)].omit = true;
    }

    info.idx_num = static_cast<std::int32_t>(idx_flags);
    if (spec_.has_arg && arg_constraint < 0) {
      info.estimated_cost = 2147483647.0;
      info.estimated_rows = 2147483647;
    } else {
      info.estimated_cost = 10.0;
      info.estimated_rows = 10;
    }
    return {};
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override {
    try {
      return std::make_unique<PragmaVirtualCursor>(spec_, visible_column_count_, host_);
    } catch (const std::bad_alloc&) {
      return std::unexpected(Error::OutOfMemory());
    }
  }

 private:
  PragmaVtabSpec spec_;
  std::size_t visible_column_count_ = 0U;
  int arg_col_index_ = -1;
  int schema_col_index_ = -1;
  VirtualTableSchema schema_{};
  std::weak_ptr<PragmaVtabSessionHost> host_;
};

class PragmaEponymousResolver final : public EponymousTableResolver {
 public:
  explicit PragmaEponymousResolver(std::weak_ptr<PragmaVtabSessionHost> host) noexcept
      : host_(std::move(host)) {}

  [[nodiscard]] std::shared_ptr<VirtualTable> ResolveEponymous(
      std::string_view name) const override {
    constexpr std::string_view kPrefix = "pragma_";
    if (name.size() <= kPrefix.size() ||
        !CatalogNamesEqual(name.substr(0U, kPrefix.size()), kPrefix)) {
      return nullptr;
    }
    const std::string_view suffix = name.substr(kPrefix.size());
    for (const PragmaVtabSpec& spec : kPragmaVtabSpecs) {
      if (CatalogNamesEqual(suffix, spec.pragma_name)) {
        return std::make_shared<PragmaVirtualTable>(spec, host_);
      }
    }
    return nullptr;
  }

 private:
  std::weak_ptr<PragmaVtabSessionHost> host_;
};

[[nodiscard]] std::string_view ForeignKeyActionText(ForeignKeyAction action) noexcept {
  switch (action) {
    case ForeignKeyAction::NoAction:
      return "NO ACTION";
    case ForeignKeyAction::Restrict:
      return "RESTRICT";
    case ForeignKeyAction::SetNull:
      return "SET NULL";
    case ForeignKeyAction::SetDefault:
      return "SET DEFAULT";
    case ForeignKeyAction::Cascade:
      return "CASCADE";
  }
  return "NO ACTION";
}

}  // namespace

std::optional<std::uint16_t> ResolvePragmaDatabaseIndex(
    const CatalogSnapshot& catalog, std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) noexcept {
  if (attached_schema_name.has_value()) {
    return catalog.FindSchemaDatabaseIndex(*attached_schema_name);
  }
  if (schema_scope.has_value()) {
    return *schema_scope == SchemaScope::Temp ? kTempDatabaseIndex : kMainDatabaseIndex;
  }
  return std::nullopt;
}

std::vector<std::vector<SqlValue>> BuildIndexListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  const auto tid =
      db_idx.has_value() ? catalog.FindTable(target_name, *db_idx) : catalog.FindTable(target_name);
  if (!tid.has_value()) {
    return rows;
  }
  const auto idx_ids = catalog.table_indexes(*tid);
  // SQLite lists indexes in reverse creation order (LIFO linked list).
  std::int64_t seq = 0;
  for (std::size_t i = idx_ids.size(); i > 0U; --i) {
    const CatalogIndex& idx = catalog.index(idx_ids[i - 1U]);
    const char* origin = "c";
    if (idx.origin == IndexOrigin::UniqueConstraint) {
      origin = "u";
    } else if (idx.origin == IndexOrigin::PrimaryKey) {
      origin = "pk";
    }
    std::vector<SqlValue> row;
    row.reserve(5U);
    row.push_back(SqlValue::Integer(seq++));
    row.push_back(SqlValue::Text(idx.name));
    row.push_back(SqlValue::Integer(idx.unique ? 1 : 0));
    row.push_back(SqlValue::Text(origin));
    row.push_back(SqlValue::Integer(idx.partial_predicate.has_value() ? 1 : 0));
    rows.push_back(std::move(row));
  }
  return rows;
}

std::vector<std::vector<SqlValue>> BuildIndexInfoRows(
    const CatalogSnapshot& catalog, std::string_view index_name, bool xinfo,
    std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  std::optional<IndexId> iid =
      db_idx.has_value() ? catalog.FindIndex(index_name, *db_idx) : catalog.FindIndex(index_name);
  if (!iid.has_value()) {
    // SQLite falls back to the primary key index when target names a WITHOUT ROWID table.
    const auto tid =
        db_idx.has_value() ? catalog.FindTable(index_name, *db_idx) : catalog.FindTable(index_name);
    if (tid.has_value() && catalog.table(*tid).without_rowid) {
      iid = catalog.primary_key_index(*tid);
    }
  }
  if (!iid.has_value()) {
    return rows;
  }
  const CatalogIndex& idx = catalog.index(*iid);
  const CatalogTable& tbl = catalog.table(idx.table);
  const std::size_t count = xinfo ? idx.terms.size() : idx.key_term_count;
  for (std::size_t t = 0U; t < count; ++t) {
    const CatalogIndexTerm& term = idx.terms[t];
    std::int64_t cid = -1;
    std::optional<std::string> col_name;
    if (const auto* col_id = std::get_if<ColumnId>(&term.target); col_id != nullptr) {
      cid = static_cast<std::int64_t>(col_id->value);
      if (col_id->value < tbl.columns.size()) {
        col_name = tbl.columns[col_id->value].name;
      }
    } else if (std::holds_alternative<SchemaExpression>(term.target)) {
      cid = -2;
    } else {
      cid = -1;
    }
    std::vector<SqlValue> row;
    row.reserve(xinfo ? 6U : 3U);
    row.push_back(SqlValue::Integer(static_cast<std::int64_t>(t)));
    row.push_back(SqlValue::Integer(cid));
    if (col_name.has_value()) {
      row.push_back(SqlValue::Text(*col_name));
    } else {
      row.emplace_back();
    }
    if (xinfo) {
      row.push_back(SqlValue::Integer(term.order == SortOrder::Descending ? 1 : 0));
      row.push_back(SqlValue::Text(term.collation_name));
      row.push_back(SqlValue::Integer(t < idx.key_term_count ? 1 : 0));
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

std::vector<std::vector<SqlValue>> BuildForeignKeyListRows(
    const CatalogSnapshot& catalog, std::string_view target_name,
    std::optional<SchemaScope> schema_scope,
    const std::optional<std::string>& attached_schema_name) {
  std::vector<std::vector<SqlValue>> rows;
  const auto db_idx = ResolvePragmaDatabaseIndex(catalog, schema_scope, attached_schema_name);
  if (attached_schema_name.has_value() && !db_idx.has_value()) {
    return rows;
  }
  const auto tid =
      db_idx.has_value() ? catalog.FindTable(target_name, *db_idx) : catalog.FindTable(target_name);
  if (!tid.has_value()) {
    return rows;
  }
  const CatalogTable& tbl = catalog.table(*tid);
  // SQLite lists foreign keys in reverse declaration order (LIFO linked list).
  std::int64_t fk_id = 0;
  for (std::size_t i = tbl.foreign_keys.size(); i > 0U; --i) {
    const CatalogForeignKey& fk = tbl.foreign_keys[i - 1U];
    for (std::size_t seq = 0U; seq < fk.child_columns.size(); ++seq) {
      std::vector<SqlValue> row;
      row.reserve(8U);
      row.push_back(SqlValue::Integer(fk_id));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(seq)));
      row.push_back(SqlValue::Text(fk.parent_table));
      const std::size_t cidx = fk.child_columns[seq].value;
      row.push_back(SqlValue::Text(cidx < tbl.columns.size() ? tbl.columns[cidx].name : ""));
      if (seq < fk.parent_columns.size()) {
        row.push_back(SqlValue::Text(fk.parent_columns[seq]));
      } else {
        row.emplace_back();
      }
      row.push_back(SqlValue::Text(std::string{ForeignKeyActionText(fk.on_update)}));
      row.push_back(SqlValue::Text(std::string{ForeignKeyActionText(fk.on_delete)}));
      row.push_back(SqlValue::Text("NONE"));
      rows.push_back(std::move(row));
    }
    ++fk_id;
  }
  return rows;
}

const char* PragmaNameForKind(BoundPragmaKind kind) noexcept {
  switch (kind) {
    case BoundPragmaKind::NoOp:
      return "pragma";
    case BoundPragmaKind::RecursiveTriggers:
      return "recursive_triggers";
    case BoundPragmaKind::ForeignKeys:
      return "foreign_keys";
    case BoundPragmaKind::DeferForeignKeys:
      return "defer_foreign_keys";
    case BoundPragmaKind::ReverseUnorderedSelects:
      return "reverse_unordered_selects";
    case BoundPragmaKind::ForeignKeyCheck:
      return "foreign_key_check";
    case BoundPragmaKind::ForeignKeyList:
      return "foreign_key_list";
    case BoundPragmaKind::TableInfo:
      return "table_info";
    case BoundPragmaKind::TableXInfo:
      return "table_xinfo";
    case BoundPragmaKind::IndexList:
      return "index_list";
    case BoundPragmaKind::IndexInfo:
      return "index_info";
    case BoundPragmaKind::IndexXInfo:
      return "index_xinfo";
    case BoundPragmaKind::TableList:
      return "table_list";
    case BoundPragmaKind::DatabaseList:
      return "database_list";
    case BoundPragmaKind::IntegrityCheck:
      return "integrity_check";
    case BoundPragmaKind::QuickCheck:
      return "quick_check";
    case BoundPragmaKind::JournalMode:
      return "journal_mode";
    case BoundPragmaKind::WalCheckpoint:
      return "wal_checkpoint";
    case BoundPragmaKind::WalAutoCheckpoint:
      return "wal_autocheckpoint";
    case BoundPragmaKind::Synchronous:
      return "synchronous";
    case BoundPragmaKind::PageSize:
      return "page_size";
    case BoundPragmaKind::CacheSize:
      return "cache_size";
    case BoundPragmaKind::PageCount:
      return "page_count";
    case BoundPragmaKind::FreelistCount:
      return "freelist_count";
    case BoundPragmaKind::AutoVacuum:
      return "auto_vacuum";
    case BoundPragmaKind::IncrementalVacuum:
      return "incremental_vacuum";
    case BoundPragmaKind::Optimize:
      return "optimize";
    case BoundPragmaKind::UserVersion:
      return "user_version";
    case BoundPragmaKind::SchemaVersion:
      return "schema_version";
    case BoundPragmaKind::ApplicationId:
      return "application_id";
    case BoundPragmaKind::Encoding:
      return "encoding";
    case BoundPragmaKind::BusyTimeout:
      return "busy_timeout";
    case BoundPragmaKind::CompileOptions:
      return "compile_options";
    case BoundPragmaKind::CollationList:
      return "collation_list";
    case BoundPragmaKind::FunctionList:
      return "function_list";
    case BoundPragmaKind::ModuleList:
      return "module_list";
    case BoundPragmaKind::PragmaList:
      return "pragma_list";
  }
  return "pragma";
}

std::vector<ResultColumnMetadata> PragmaResultColumns(const BoundPragma& pragma) {
  std::vector<ResultColumnMetadata> cols;
  const auto add = [&](std::initializer_list<const char*> names) {
    cols.reserve(names.size());
    for (const char* name : names) {
      cols.push_back(MakePragmaColumn(name));
    }
  };
  switch (pragma.kind) {
    case BoundPragmaKind::NoOp:
      return cols;
    case BoundPragmaKind::RecursiveTriggers:
    case BoundPragmaKind::ForeignKeys:
    case BoundPragmaKind::DeferForeignKeys:
    case BoundPragmaKind::ReverseUnorderedSelects:
      if (!pragma.has_argument) {
        add({pragma.kind == BoundPragmaKind::RecursiveTriggers  ? "recursive_triggers"
             : pragma.kind == BoundPragmaKind::ForeignKeys      ? "foreign_keys"
             : pragma.kind == BoundPragmaKind::DeferForeignKeys ? "defer_foreign_keys"
                                                                : "reverse_unordered_selects"});
      }
      return cols;
    case BoundPragmaKind::ForeignKeyCheck:
      add({"table", "rowid", "parent", "fkid"});
      return cols;
    case BoundPragmaKind::ForeignKeyList:
      add({"id", "seq", "table", "from", "to", "on_update", "on_delete", "match"});
      return cols;
    case BoundPragmaKind::TableInfo:
      add({"cid", "name", "type", "notnull", "dflt_value", "pk"});
      return cols;
    case BoundPragmaKind::TableXInfo:
      add({"cid", "name", "type", "notnull", "dflt_value", "pk", "hidden"});
      return cols;
    case BoundPragmaKind::IndexList:
      add({"seq", "name", "unique", "origin", "partial"});
      return cols;
    case BoundPragmaKind::IndexInfo:
      add({"seqno", "cid", "name"});
      return cols;
    case BoundPragmaKind::IndexXInfo:
      add({"seqno", "cid", "name", "desc", "coll", "key"});
      return cols;
    case BoundPragmaKind::TableList:
      add({"schema", "name", "type", "ncol", "wr", "strict"});
      return cols;
    case BoundPragmaKind::DatabaseList:
      add({"seq", "name", "file"});
      return cols;
    case BoundPragmaKind::IntegrityCheck:
      add({"integrity_check"});
      return cols;
    case BoundPragmaKind::QuickCheck:
      add({"quick_check"});
      return cols;
    case BoundPragmaKind::JournalMode:
      add({"journal_mode"});
      return cols;
    case BoundPragmaKind::WalCheckpoint:
      add({"busy", "log", "checkpointed"});
      return cols;
    case BoundPragmaKind::WalAutoCheckpoint:
      add({"wal_autocheckpoint"});
      return cols;
    case BoundPragmaKind::Synchronous:
      if (!pragma.has_argument) {
        add({"synchronous"});
      }
      return cols;
    case BoundPragmaKind::PageSize:
      if (!pragma.has_argument) {
        add({"page_size"});
      }
      return cols;
    case BoundPragmaKind::CacheSize:
      if (!pragma.has_argument) {
        add({"cache_size"});
      }
      return cols;
    case BoundPragmaKind::PageCount:
      add({"page_count"});
      return cols;
    case BoundPragmaKind::FreelistCount:
      add({"freelist_count"});
      return cols;
    case BoundPragmaKind::AutoVacuum:
      if (!pragma.has_argument) {
        add({"auto_vacuum"});
      }
      return cols;
    case BoundPragmaKind::IncrementalVacuum:
      return cols;
    case BoundPragmaKind::Optimize:
      if (IsPragmaOptimizeDebugOnly(pragma)) {
        add({"optimize"});
      }
      return cols;
    case BoundPragmaKind::UserVersion:
      if (!pragma.has_argument) {
        add({"user_version"});
      }
      return cols;
    case BoundPragmaKind::SchemaVersion:
      if (!pragma.has_argument) {
        add({"schema_version"});
      }
      return cols;
    case BoundPragmaKind::ApplicationId:
      if (!pragma.has_argument) {
        add({"application_id"});
      }
      return cols;
    case BoundPragmaKind::Encoding:
      if (!pragma.has_argument) {
        add({"encoding"});
      }
      return cols;
    case BoundPragmaKind::BusyTimeout:
      add({"timeout"});
      return cols;
    case BoundPragmaKind::CompileOptions:
      add({"compile_options"});
      return cols;
    case BoundPragmaKind::CollationList:
      add({"seq", "name"});
      return cols;
    case BoundPragmaKind::FunctionList:
      add({"name", "builtin", "type", "enc", "narg", "flags"});
      return cols;
    case BoundPragmaKind::ModuleList:
    case BoundPragmaKind::PragmaList:
      add({"name"});
      return cols;
  }
  return cols;
}

Result<std::vector<std::vector<SqlValue>>> ExecuteIntrospectionPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  try {
    std::vector<std::vector<SqlValue>> rows;
    switch (pragma.kind) {
      case BoundPragmaKind::CompileOptions: {
        const auto opts = CompiledOptions();
        rows.reserve(opts.size());
        for (const char* opt : opts) {
          std::vector<SqlValue> row;
          row.push_back(SqlValue::Text(opt));
          rows.push_back(std::move(row));
        }
        return rows;
      }

      case BoundPragmaKind::CollationList: {
        std::vector<std::string_view> names;
        if (ctx.registrations != nullptr) {
          for (const Collation* coll : ctx.registrations->collation_span()) {
            if (coll != nullptr) {
              names.push_back(coll->name());
            }
          }
        }
        for (const std::string_view builtin : {"RTRIM", "NOCASE", "BINARY"}) {
          const bool present = std::ranges::any_of(names, [&](std::string_view existing) {
            return CatalogNamesEqual(existing, builtin);
          });
          if (!present) {
            names.push_back(builtin);
          }
        }
        rows.reserve(names.size());
        for (std::size_t i = 0U; i < names.size(); ++i) {
          std::vector<SqlValue> row;
          row.reserve(2U);
          row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
          row.push_back(SqlValue::Text(std::string{names[i]}));
          rows.push_back(std::move(row));
        }
        return rows;
      }

      case BoundPragmaKind::FunctionList: {
        const FunctionRegistry& reg = ctx.registrations != nullptr
                                          ? ctx.registrations->function_registry()
                                          : CoreFunctionRegistry();
        const auto arity_to_narg = [](FunctionArity arity) -> std::int64_t {
          return arity.is_exact() ? static_cast<std::int64_t>(arity.minimum_argument_count()) : -1;
        };
        const auto emit_fn = [&](std::string_view name, bool builtin, std::string_view type,
                                 std::int64_t narg, std::int64_t flags) {
          std::vector<SqlValue> row;
          row.reserve(6U);
          row.push_back(SqlValue::Text(std::string{name}));
          row.push_back(SqlValue::Integer(builtin ? 1 : 0));
          row.push_back(SqlValue::Text(std::string{type}));
          row.push_back(SqlValue::Text("utf8"));
          row.push_back(SqlValue::Integer(narg));
          row.push_back(SqlValue::Integer(flags));
          rows.push_back(std::move(row));
        };
        for (const ScalarFunction& fn : reg.functions()) {
          emit_fn(fn.name(), fn.is_builtin(), "s", arity_to_narg(fn.arity()),
                  fn.is_deterministic() ? 0x000800 : 0);
        }
        if (!reg.aggregate_pointers().empty()) {
          for (const AggregateFunction* agg : reg.aggregate_pointers()) {
            if (agg != nullptr) {
              emit_fn(agg->name(), !agg->is_custom(), agg->supports_window() ? "w" : "a",
                      arity_to_narg(agg->arity()), agg->is_deterministic() ? 0x000800 : 0);
            }
          }
        } else {
          for (const AggregateFunction& agg : reg.aggregate_functions()) {
            emit_fn(agg.name(), !agg.is_custom(), agg.supports_window() ? "w" : "a",
                    arity_to_narg(agg.arity()), agg.is_deterministic() ? 0x000800 : 0);
          }
        }
        struct BuiltinWindowSpec {
          const char* name;
          std::int64_t narg;
        };
        constexpr std::array<BuiltinWindowSpec, 15U> kBuiltinWindowFunctions = {{
            {.name = "row_number", .narg = 0},
            {.name = "rank", .narg = 0},
            {.name = "dense_rank", .narg = 0},
            {.name = "percent_rank", .narg = 0},
            {.name = "cume_dist", .narg = 0},
            {.name = "ntile", .narg = 1},
            {.name = "first_value", .narg = 1},
            {.name = "last_value", .narg = 1},
            {.name = "nth_value", .narg = 2},
            {.name = "lag", .narg = 1},
            {.name = "lag", .narg = 2},
            {.name = "lag", .narg = 3},
            {.name = "lead", .narg = 1},
            {.name = "lead", .narg = 2},
            {.name = "lead", .narg = 3},
        }};
        for (const BuiltinWindowSpec& wspec : kBuiltinWindowFunctions) {
          emit_fn(wspec.name, true, "w", wspec.narg, 0x00200000);
        }
        return rows;
      }

      case BoundPragmaKind::ModuleList: {
        const VirtualTableRegistry* const reg_vtab =
            ctx.registrations != nullptr ? ctx.registrations->virtual_table_registry() : nullptr;
        const VirtualTableRegistry& vreg =
            reg_vtab != nullptr ? *reg_vtab : CoreVirtualTableRegistry();
        std::vector<std::string> emitted_names;
        for (const auto& mod : vreg.modules()) {
          if (mod != nullptr) {
            std::string mname{mod->name()};
            emitted_names.push_back(mname);
            std::vector<SqlValue> row;
            row.push_back(SqlValue::Text(std::move(mname)));
            rows.push_back(std::move(row));
          }
        }
        for (const PragmaVtabSpec& spec : kPragmaVtabSpecs) {
          std::string pname = "pragma_" + std::string{spec.pragma_name};
          const bool duplicate = std::ranges::any_of(emitted_names, [&](std::string_view existing) {
            return CatalogNamesEqual(existing, pname);
          });
          if (!duplicate) {
            std::vector<SqlValue> row;
            row.push_back(SqlValue::Text(std::move(pname)));
            rows.push_back(std::move(row));
          }
        }
        return rows;
      }

      case BoundPragmaKind::PragmaList:
        rows.reserve(kSupportedPragmaNames.size());
        for (const char* name : kSupportedPragmaNames) {
          std::vector<SqlValue> row;
          row.push_back(SqlValue::Text(name));
          rows.push_back(std::move(row));
        }
        return rows;

      default:
        return rows;
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

std::shared_ptr<const EponymousTableResolver> CreatePragmaEponymousResolver(
    std::weak_ptr<PragmaVtabSessionHost> host) {
  return std::make_shared<PragmaEponymousResolver>(std::move(host));
}

}  // namespace modern_sqlite::session_detail

namespace modern_sqlite {

session_detail::PragmaExecutionContext WriteSession::State::MakePragmaContext(
    const session_detail::SessionRegistrationSnapshot* reg_snap) noexcept {
  return session_detail::PragmaExecutionContext{
      .database = database,
      .pager = pager,
      .coordinator = &coordinator,
      .temporary_storage = &temporary_storage,
      .catalog = &catalog,
      .catalog_initialized = &catalog_initialized,
      .catalog_generation = &catalog_generation,
      .expired_catalog_generation = &expired_catalog_generation,
      .fk_config_generation = &fk_config_generation,
      .recursive_triggers = &recursive_triggers,
      .foreign_keys = &foreign_keys,
      .defer_foreign_keys = &defer_foreign_keys,
      .reverse_unordered_selects = &reverse_unordered_selects,
      .deferred_fk_violations = &deferred_fk_violations,
      .deferred_imm_fk_violations = &deferred_imm_fk_violations,
      .configured_cache_size = &configured_cache_size,
      .busy_timeout_ms = &busy_timeout_ms,
      .custom_busy_handler = &custom_busy_handler,
      .interrupted = &interrupted,
      .in_memory = in_memory,
      .temp_schema_active = temp_schema_ever_opened,
      .temp_schema_entries = temp_schema_entries,
      .display_path = display_path,
      .registrations = reg_snap,
      .attached_dbs = &attached_dbs,
  };
}

Result<std::vector<std::vector<SqlValue>>> WriteSession::State::ExecutePragmaForVtab(
    BoundPragma pragma, std::optional<std::string_view> schema_name, bool null_arg_empty) {
  if (schema_name.has_value()) {
    pragma.schema_qualified = true;
    if (CatalogNamesEqual(*schema_name, "temp")) {
      pragma.schema_scope = SchemaScope::Temp;
    } else if (CatalogNamesEqual(*schema_name, "main")) {
      pragma.schema_scope = SchemaScope::Main;
    } else if (attached_dbs.FindBySchemaName(*schema_name) != nullptr) {
      pragma.attached_schema_name = std::string{*schema_name};
    } else {
      return std::unexpected(Error::Create(ErrorCode::Generic,
                                           "unknown database '" + std::string{*schema_name} + "'"));
    }
  }
  if (null_arg_empty && !pragma.target_name.has_value()) {
    return std::vector<std::vector<SqlValue>>{};
  }
  const auto reg_snap = registrations.snapshot();
  const session_detail::PragmaExecutionContext ctx = MakePragmaContext(reg_snap.get());
  return session_detail::ExecutePragma(pragma, ctx);
}

}  // namespace modern_sqlite
