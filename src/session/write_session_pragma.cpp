#include "write_session_pragma.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_triggers.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail {
namespace {

using trigger_internal::SliceSpan;

[[nodiscard]] Error PragmaError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Status CheckInterrupted(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(PragmaError(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
  }
  return {};
}

[[nodiscard]] bool IsSchemaTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_schema") || CatalogNamesEqual(name, "sqlite_master");
}

[[nodiscard]] std::string TrimAsciiWhitespace(std::string_view text) {
  return std::string{TrimAsciiSpace(text)};
}

[[nodiscard]] std::string FormatDefaultExpression(const CatalogSnapshot& catalog,
                                                  const SchemaExpression& expr_ref) {
  const SyntaxTree& tree = catalog.definition(expr_ref.definition);
  ExpressionId target_id = expr_ref.expression;
  const Expression& expr = tree.expression(target_id);
  if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
    target_id = paren->inner;
  }
  return TrimAsciiWhitespace(SliceSpan(tree, tree.expression(target_id).span));
}

[[nodiscard]] std::string ViewColumnTypeText(const BoundResultColumn& col) {
  if (col.declared_type.has_value()) {
    return std::string{*col.declared_type};
  }
  switch (col.affinity) {
    case TypeAffinity::Integer:
      return "INT";
    case TypeAffinity::Real:
      return "REAL";
    case TypeAffinity::Text:
      return "TEXT";
    case TypeAffinity::Numeric:
      return "NUM";
    case TypeAffinity::Blob:
      return "BLOB";
    case TypeAffinity::None:
      return {};
  }
  return {};
}

[[nodiscard]] Result<BoundSelect> BindViewSelect(const CatalogSnapshotPtr& catalog,
                                                 const CatalogView& view,
                                                 const SessionRegistrationSnapshot* registrations) {
  const std::string sql = "SELECT * FROM " + trigger_internal::QualifiedViewSql(*catalog, view);
  auto parsed = ParseOne(Utf8View{sql});
  if (!parsed.has_value() || !parsed->tree.has_value()) {
    return std::unexpected(
        PragmaError(ErrorCode::Internal, "unable to parse view introspection query"));
  }
  auto bound = BindSelectStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations));
  if (!bound.has_value()) {
    return std::unexpected(
        PragmaError(bound.error().base_error_code(), std::string{bound.error().detail}));
  }
  return std::move(*bound);
}

// ============================================================================
// Introspection Builders
// ============================================================================

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> BuildTableInfoRows(
    const CatalogSnapshotPtr& catalog, std::string_view target_name, bool xinfo,
    const SessionRegistrationSnapshot* registrations,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto emit_view_rows = [&](ViewId vid) -> Result<std::vector<std::vector<SqlValue>>> {
    std::vector<std::vector<SqlValue>> out;
    const CatalogView& view = catalog->view(vid);
    auto bound_view = BindViewSelect(catalog, view, registrations);
    if (!bound_view.has_value()) {
      return std::unexpected(std::move(bound_view.error()));
    }
    const auto bound_cols = bound_view->result_columns();
    for (std::size_t i = 0U; i < bound_cols.size(); ++i) {
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
      row.push_back(SqlValue::Text(Utf8View{bound_cols[i].name}));
      row.push_back(SqlValue::Text(ViewColumnTypeText(bound_cols[i])));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(0));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  const auto emit_schema_table_rows = [&]() -> std::vector<std::vector<SqlValue>> {
    std::vector<std::vector<SqlValue>> out;
    struct SchemaColDef {
      std::string_view name;
      std::string_view type;
    };
    constexpr std::array<SchemaColDef, 5U> kCols = {{
        {.name = "type", .type = "TEXT"},
        {.name = "name", .type = "TEXT"},
        {.name = "tbl_name", .type = "TEXT"},
        {.name = "rootpage", .type = "INT"},
        {.name = "sql", .type = "TEXT"},
    }};
    for (std::size_t i = 0U; i < kCols.size(); ++i) {
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
      row.push_back(SqlValue::Text(std::string{kCols[i].name}));
      row.push_back(SqlValue::Text(std::string{kCols[i].type}));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(0));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  const auto emit_table_rows = [&](TableId tid) -> std::vector<std::vector<SqlValue>> {
    std::vector<std::vector<SqlValue>> out;
    const CatalogTable& tbl = catalog->table(tid);
    std::vector<std::int64_t> pk_positions(tbl.columns.size(), 0);
    if (tbl.rowid_alias.has_value() && tbl.rowid_alias->value < pk_positions.size()) {
      pk_positions[tbl.rowid_alias->value] = 1;
    } else if (const auto pk_idx_id = catalog->primary_key_index(tid); pk_idx_id.has_value()) {
      const CatalogIndex& pk_idx = catalog->index(*pk_idx_id);
      for (std::size_t t = 0U; t < pk_idx.key_term_count; ++t) {
        if (const auto* col_id = std::get_if<ColumnId>(&pk_idx.terms[t].target);
            col_id != nullptr && col_id->value < pk_positions.size() &&
            pk_positions[col_id->value] == 0) {
          pk_positions[col_id->value] = static_cast<std::int64_t>(t) + 1;
        }
      }
    }
    std::int64_t cid = 0;
    for (std::size_t i = 0U; i < tbl.columns.size(); ++i) {
      const CatalogColumn& col = tbl.columns[i];
      if (!xinfo && col.is_generated()) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(cid++));
      row.push_back(SqlValue::Text(col.name));
      row.push_back(SqlValue::Text(col.declared_type.value_or("")));
      row.push_back(SqlValue::Integer(col.effective_not_null_conflict.has_value() ? 1 : 0));
      if (col.default_expression.has_value()) {
        row.push_back(SqlValue::Text(FormatDefaultExpression(*catalog, *col.default_expression)));
      } else {
        row.emplace_back();
      }
      row.push_back(SqlValue::Integer(pk_positions[i]));
      if (xinfo) {
        const std::int64_t hidden = col.is_virtual() ? 2 : col.is_stored() ? 3 : 0;
        row.push_back(SqlValue::Integer(hidden));
      }
      out.push_back(std::move(row));
    }
    return out;
  };
  if (attached_schema_name.has_value()) {
    const auto db_idx = catalog->FindSchemaDatabaseIndex(*attached_schema_name);
    if (!db_idx.has_value()) {
      return rows;
    }
    if (IsSchemaTableName(target_name)) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, *db_idx); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    return rows;
  }
  if (schema_scope == SchemaScope::Temp) {
    if (IsSchemaTableName(target_name) || CatalogNamesEqual(target_name, "sqlite_temp_schema") ||
        CatalogNamesEqual(target_name, "sqlite_temp_master")) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, kTempDatabaseIndex); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    if (const auto vid = catalog->FindView(target_name, SchemaScope::Temp); vid.has_value()) {
      return emit_view_rows(*vid);
    }
    return rows;
  }
  if (!schema_scope.has_value()) {
    if (CatalogNamesEqual(target_name, "sqlite_temp_schema") ||
        CatalogNamesEqual(target_name, "sqlite_temp_master")) {
      return emit_schema_table_rows();
    }
    if (const auto tid = catalog->FindTable(target_name, kTempDatabaseIndex); tid.has_value()) {
      return emit_table_rows(*tid);
    }
    if (const auto vid = catalog->FindView(target_name, SchemaScope::Temp); vid.has_value()) {
      return emit_view_rows(*vid);
    }
  }
  if (IsSchemaTableName(target_name)) {
    return emit_schema_table_rows();
  }

  const std::optional<TableId> tid = schema_scope == SchemaScope::Main
                                         ? catalog->FindTable(target_name, kMainDatabaseIndex)
                                         : catalog->FindTable(target_name);
  if (tid.has_value()) {
    return emit_table_rows(*tid);
  }

  if (const auto vid = catalog->FindView(target_name, SchemaScope::Main); vid.has_value()) {
    return emit_view_rows(*vid);
  }

  const VirtualTableRegistry* vreg = registrations != nullptr
                                         ? registrations->virtual_table_registry()
                                         : &CoreVirtualTableRegistry();
  std::shared_ptr<VirtualTable> vtab_inst;
  if (const auto vtid = catalog->FindVirtualTable(target_name); vtid.has_value()) {
    vtab_inst = vreg->FindConnectedTable(catalog->virtual_table(*vtid).name);
  } else {
    vtab_inst = vreg->FindEponymousTable(target_name);
  }
  if (vtab_inst != nullptr) {
    const auto& vcols = vtab_inst->schema().columns;
    std::int64_t cid = 0;
    for (const VirtualTableColumnSpec& col : vcols) {
      if (col.hidden && !xinfo) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(xinfo ? 7U : 6U);
      row.push_back(SqlValue::Integer(cid++));
      row.push_back(SqlValue::Text(col.name));
      row.push_back(SqlValue::Text(col.declared_type.value_or(std::string{})));
      row.push_back(SqlValue::Integer(0));
      row.emplace_back();
      row.push_back(SqlValue::Integer(0));
      if (xinfo) {
        row.push_back(SqlValue::Integer(col.hidden ? 1 : 0));
      }
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> BuildTableListRows(
    const CatalogSnapshotPtr& catalog, const std::optional<std::string>& filter,
    const SessionRegistrationSnapshot* registrations, bool temp_schema_active,
    std::optional<SchemaScope> schema_scope = std::nullopt,
    const std::optional<std::string>& attached_schema_name = std::nullopt) {
  std::vector<std::vector<SqlValue>> rows;
  const auto matches = [&](std::string_view name) {
    return !filter.has_value() || CatalogNamesEqual(name, *filter);
  };
  const bool filter_attached = attached_schema_name.has_value();
  const bool include_main =
      !filter_attached && (!schema_scope.has_value() || *schema_scope == SchemaScope::Main);
  const bool include_temp =
      !filter_attached &&
      ((!schema_scope.has_value() && (temp_schema_active || catalog->has_temp_objects())) ||
       schema_scope == SchemaScope::Temp);
  if (include_main) {
    for (const CatalogTable& tbl : catalog->tables()) {
      if (tbl.database_index != kMainDatabaseIndex || !matches(tbl.name)) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(tbl.name));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
      row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
      row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
      rows.push_back(std::move(row));
    }
    for (const CatalogView& view : catalog->views()) {
      if (view.scope != SchemaScope::Main || !matches(view.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      if (auto bv = BindViewSelect(catalog, view, registrations); bv.has_value()) {
        ncol = static_cast<std::int64_t>(bv->result_columns().size());
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(view.name));
      row.push_back(SqlValue::Text("view"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    const VirtualTableRegistry* vreg = registrations != nullptr
                                           ? registrations->virtual_table_registry()
                                           : &CoreVirtualTableRegistry();
    for (const CatalogVirtualTable& cvtab : catalog->virtual_tables()) {
      if (!matches(cvtab.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      std::int64_t wr = 0;
      if (const auto inst = vreg->FindConnectedTable(cvtab.name); inst != nullptr) {
        for (const VirtualTableColumnSpec& col : inst->schema().columns) {
          if (!col.hidden) {
            ++ncol;
          }
        }
        wr = inst->schema().without_rowid ? 1 : 0;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text(cvtab.name));
      row.push_back(SqlValue::Text("virtual"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(wr));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    if (matches("sqlite_schema") ||
        (filter.has_value() && CatalogNamesEqual(*filter, "sqlite_master"))) {
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("main"));
      row.push_back(SqlValue::Text("sqlite_schema"));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(5));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
  }
  if (include_temp) {
    for (const CatalogTable& tbl : catalog->tables()) {
      if (tbl.database_index != kTempDatabaseIndex || !matches(tbl.name)) {
        continue;
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text(tbl.name));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
      row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
      row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
      rows.push_back(std::move(row));
    }
    for (const CatalogView& view : catalog->views()) {
      if (view.scope != SchemaScope::Temp || !matches(view.name)) {
        continue;
      }
      std::int64_t ncol = 0;
      if (auto bv = BindViewSelect(catalog, view, registrations); bv.has_value()) {
        ncol = static_cast<std::int64_t>(bv->result_columns().size());
      }
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text(view.name));
      row.push_back(SqlValue::Text("view"));
      row.push_back(SqlValue::Integer(ncol));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
    if (matches("sqlite_temp_schema") ||
        (filter.has_value() &&
         (CatalogNamesEqual(*filter, "sqlite_temp_master") ||
          (schema_scope == SchemaScope::Temp && (CatalogNamesEqual(*filter, "sqlite_schema") ||
                                                 CatalogNamesEqual(*filter, "sqlite_master")))))) {
      std::vector<SqlValue> row;
      row.reserve(6U);
      row.push_back(SqlValue::Text("temp"));
      row.push_back(SqlValue::Text("sqlite_temp_schema"));
      row.push_back(SqlValue::Text("table"));
      row.push_back(SqlValue::Integer(5));
      row.push_back(SqlValue::Integer(0));
      row.push_back(SqlValue::Integer(0));
      rows.push_back(std::move(row));
    }
  }
  if (!schema_scope.has_value()) {
    for (const CatalogAttachedSchema& attached : catalog->attached_schemas()) {
      if (attached.database_index == kTempDatabaseIndex) {
        continue;
      }
      if (filter_attached && !CatalogNamesEqual(attached.schema_name, *attached_schema_name)) {
        continue;
      }
      for (const CatalogTable& tbl : catalog->tables()) {
        if (tbl.database_index != attached.database_index || !matches(tbl.name)) {
          continue;
        }
        std::vector<SqlValue> row;
        row.reserve(6U);
        row.push_back(SqlValue::Text(attached.schema_name));
        row.push_back(SqlValue::Text(tbl.name));
        row.push_back(SqlValue::Text("table"));
        row.push_back(SqlValue::Integer(static_cast<std::int64_t>(tbl.columns.size())));
        row.push_back(SqlValue::Integer(tbl.without_rowid ? 1 : 0));
        row.push_back(SqlValue::Integer(tbl.strict ? 1 : 0));
        rows.push_back(std::move(row));
      }
      if (matches("sqlite_schema") ||
          (filter.has_value() && CatalogNamesEqual(*filter, "sqlite_master"))) {
        std::vector<SqlValue> row;
        row.reserve(6U);
        row.push_back(SqlValue::Text(attached.schema_name));
        row.push_back(SqlValue::Text("sqlite_schema"));
        row.push_back(SqlValue::Text("table"));
        row.push_back(SqlValue::Integer(5));
        row.push_back(SqlValue::Integer(0));
        row.push_back(SqlValue::Integer(0));
        rows.push_back(std::move(row));
      }
    }
  }
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> SingleScalarRow(SqlValue value) {
  std::vector<std::vector<SqlValue>> rows;
  std::vector<SqlValue> row;
  row.push_back(std::move(value));
  rows.push_back(std::move(row));
  return rows;
}

// Matches SQLite getSafetyLevel + `(iLevel + 1) & 0x07` (with 0 clamped to 1 -> level 0).
[[nodiscard]] std::uint8_t ParseSynchronousLevel(const std::optional<std::string>& text,
                                                 const std::optional<std::int64_t>& int_val) {
  if (text.has_value() && !text->empty()) {
    const auto first = static_cast<unsigned char>(text->front());
    if (first >= '0' && first <= '9' && int_val.has_value()) {
      auto safety = static_cast<std::uint8_t>((static_cast<std::uint64_t>(*int_val) + 1U) & 0x07U);
      if (safety == 0U) {
        safety = 1U;
      }
      return static_cast<std::uint8_t>(safety - 1U);
    }
    const std::string_view sv = *text;
    if (CatalogNamesEqual(sv, "off") || CatalogNamesEqual(sv, "no") ||
        CatalogNamesEqual(sv, "false")) {
      return 0U;
    }
    if (CatalogNamesEqual(sv, "full")) {
      return 2U;
    }
    if (CatalogNamesEqual(sv, "extra")) {
      return 3U;
    }
    // ON, YES, TRUE, NORMAL, negative numbers, and unrecognized strings default to NORMAL (1).
    return 1U;
  }
  return 1U;
}

struct PragmaTargetDb {
  Pager* pager = nullptr;
  TransactionCoordinator* coordinator = nullptr;
  std::int64_t* configured_cache_size = nullptr;
  bool in_memory = false;
  bool is_temp = false;
  bool temp_unopened = false;
};

[[nodiscard]] Result<PragmaTargetDb> ResolvePragmaTargetDb(const BoundPragma& pragma,
                                                           const PragmaExecutionContext& ctx) {
  if (!pragma.schema_qualified ||
      (pragma.schema_scope == SchemaScope::Main && !pragma.attached_schema_name.has_value())) {
    return PragmaTargetDb{
        .pager = ctx.pager,
        .coordinator = ctx.coordinator,
        .configured_cache_size = ctx.configured_cache_size,
        .in_memory = ctx.in_memory,
    };
  }
  if (pragma.schema_scope == SchemaScope::Temp) {
    AttachedDatabaseSlot* const slot =
        ctx.attached_dbs != nullptr ? ctx.attached_dbs->FindSlot(kTempDatabaseIndex) : nullptr;
    if (slot == nullptr) {
      return PragmaTargetDb{.in_memory = true, .is_temp = true, .temp_unopened = true};
    }
    return PragmaTargetDb{
        .pager = slot->pager,
        .coordinator = &slot->coordinator,
        .configured_cache_size = &slot->configured_cache_size,
        .in_memory = slot->in_memory,
        .is_temp = true,
    };
  }
  if (pragma.attached_schema_name.has_value() && ctx.attached_dbs != nullptr) {
    if (AttachedDatabaseSlot* const slot =
            ctx.attached_dbs->FindBySchemaName(*pragma.attached_schema_name);
        slot != nullptr) {
      return PragmaTargetDb{
          .pager = slot->pager,
          .coordinator = &slot->coordinator,
          .configured_cache_size = &slot->configured_cache_size,
          .in_memory = slot->in_memory,
      };
    }
  }
  return std::unexpected(PragmaError(
      ErrorCode::Generic,
      "unknown database '" + pragma.attached_schema_name.value_or(std::string{}) + "'"));
}

template <typename Fn>
[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> RunPragmaWithReadSnapshot(
    const PragmaExecutionContext& ctx, Fn&& fn) {
  const bool reuse_main = ctx.coordinator->statement_active();
  std::optional<TransactionStatement> owned_read;
  ExtraStatementGroup extra_reads;
  struct SnapshotGuard final {
    std::optional<TransactionStatement>& owned_read_ref;
    ExtraStatementGroup& extra_reads_ref;
    bool active = true;
    SnapshotGuard(std::optional<TransactionStatement>& owned, ExtraStatementGroup& extra) noexcept
        : owned_read_ref(owned), extra_reads_ref(extra) {}
    SnapshotGuard(const SnapshotGuard&) = delete;
    SnapshotGuard& operator=(const SnapshotGuard&) = delete;
    SnapshotGuard(SnapshotGuard&&) = delete;
    SnapshotGuard& operator=(SnapshotGuard&&) = delete;
    ~SnapshotGuard() noexcept {
      if (!active) {
        return;
      }
      try {
        [[maybe_unused]] const Status ex_rb = extra_reads_ref.Rollback(ErrorCode::OutOfMemory);
        if (owned_read_ref.has_value()) {
          [[maybe_unused]] const Status rb = owned_read_ref->Rollback(ErrorCode::OutOfMemory);
        }
      } catch (const std::bad_alloc&) {
        return;
      }
    }
  };
  SnapshotGuard guard{owned_read, extra_reads};
  if (!reuse_main) {
    auto read_stmt = ctx.coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!read_stmt.has_value()) {
      guard.active = false;
      return std::unexpected(std::move(read_stmt.error()));
    }
    owned_read.emplace(std::move(*read_stmt));
  }
  if (ctx.attached_dbs != nullptr && !ctx.attached_dbs->empty()) {
    if (auto ex = ctx.attached_dbs->BeginMissingReadStatements(extra_reads); !ex.has_value()) {
      guard.active = false;
      if (owned_read.has_value()) {
        auto rolled = owned_read->Rollback(ex.error().code());
        if (!rolled.has_value()) {
          return std::unexpected(CombineErrors(ex.error(), rolled.error(), "PRAGMA rollback"));
        }
      }
      return std::unexpected(std::move(ex.error()));
    }
  }
  std::vector<AttachedCatalogDatabase> attached_sources;
  BtreeDatabase* temp_db_ptr = nullptr;
  if (ctx.attached_dbs != nullptr && !ctx.attached_dbs->empty()) {
    if (ctx.attached_dbs->NeedsCatalogReload()) {
      *ctx.catalog_initialized = false;
    }
    temp_db_ptr = ctx.attached_dbs->temp_database();
    ctx.attached_dbs->FillCatalogSources(attached_sources);
  }
  auto refreshed = RefreshCatalogSnapshot(*ctx.database, *ctx.catalog, *ctx.catalog_initialized,
                                          *ctx.catalog_generation, ctx.temp_schema_entries,
                                          temp_db_ptr, attached_sources);
  if (!refreshed.has_value()) {
    guard.active = false;
    [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(refreshed.error().code());
    if (owned_read.has_value()) {
      auto rolled = owned_read->Rollback(refreshed.error().code());
      if (!rolled.has_value()) {
        return std::unexpected(
            CombineErrors(refreshed.error(), rolled.error(), "PRAGMA catalog refresh rollback"));
      }
    }
    return std::unexpected(std::move(refreshed.error()));
  }
  if (ctx.attached_dbs != nullptr) {
    ctx.attached_dbs->RecordLoadedCatalogCookies();
  }
  auto result = [&]() {
    if constexpr (std::invocable<Fn&, std::span<const VmAttachedDatabase>>) {
      return fn(std::span<const VmAttachedDatabase>{extra_reads.vm_views});
    } else {
      return fn();
    }
  }();
  guard.active = false;
  if (!result.has_value()) {
    [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(result.error().code());
    if (owned_read.has_value()) {
      auto rolled = owned_read->Rollback(result.error().code());
      if (!rolled.has_value()) {
        return std::unexpected(CombineErrors(result.error(), rolled.error(), "PRAGMA rollback"));
      }
    }
    return std::unexpected(std::move(result.error()));
  }
  if (auto ex_closed = extra_reads.Succeed(); !ex_closed.has_value()) {
    if (owned_read.has_value()) {
      [[maybe_unused]] const Status rb = owned_read->Rollback(ex_closed.error().code());
    }
    return std::unexpected(std::move(ex_closed.error()));
  }
  if (owned_read.has_value()) {
    if (auto closed = owned_read->Succeed(); !closed.has_value()) {
      return std::unexpected(std::move(closed.error()));
    }
  }
  return result;
}

[[nodiscard]] std::optional<JournalMode> ParseJournalMode(std::string_view req) noexcept {
  if (CatalogNamesEqual(req, "delete")) {
    return JournalMode::Delete;
  }
  if (CatalogNamesEqual(req, "truncate")) {
    return JournalMode::Truncate;
  }
  if (CatalogNamesEqual(req, "persist")) {
    return JournalMode::Persist;
  }
  if (CatalogNamesEqual(req, "memory")) {
    return JournalMode::Memory;
  }
  if (CatalogNamesEqual(req, "off")) {
    return JournalMode::Off;
  }
  if (CatalogNamesEqual(req, "wal")) {
    return JournalMode::Wal;
  }
  return std::nullopt;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteForeignKeyCheckPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  return RunPragmaWithReadSnapshot(
      ctx,
      [&](std::span<const VmAttachedDatabase> active_extra_reads)
          -> Result<std::vector<std::vector<SqlValue>>> {
        std::optional<std::uint16_t> target_db_index;
        if (pragma.schema_qualified) {
          target_db_index = ResolvePragmaDatabaseIndex(**ctx.catalog, pragma.schema_scope,
                                                       pragma.attached_schema_name);
          if (!target_db_index.has_value() && pragma.attached_schema_name.has_value()) {
            return std::unexpected(PragmaError(
                ErrorCode::Generic, "unknown database '" + *pragma.attached_schema_name + "'"));
          }
        }
        auto checked =
            ExecuteForeignKeyCheck(*ctx.catalog, *ctx.catalog_generation, *ctx.database,
                                   ctx.temporary_storage, ctx.interrupted, pragma.target_name,
                                   ctx.registrations, active_extra_reads, target_db_index);
        if (!checked.has_value()) {
          return std::unexpected(std::move(checked.error()));
        }
        std::vector<std::vector<SqlValue>> rows;
        rows.reserve(checked->size());
        for (const auto& v : *checked) {
          std::vector<SqlValue> row;
          row.reserve(4U);
          row.push_back(SqlValue::Text(v.table));
          if (v.rowid.has_value()) {
            row.push_back(SqlValue::Integer(*v.rowid));
          } else {
            row.emplace_back();
          }
          row.push_back(SqlValue::Text(v.parent));
          row.push_back(SqlValue::Integer(v.fkid));
          rows.push_back(std::move(row));
        }
        return rows;
      });
}

[[nodiscard]] std::vector<std::vector<SqlValue>> ExecuteDatabaseListPragma(
    const PragmaExecutionContext& ctx) {
  std::vector<std::vector<SqlValue>> rows;
  std::vector<SqlValue> row;
  row.reserve(3U);
  row.push_back(SqlValue::Integer(0));
  row.push_back(SqlValue::Text("main"));
  row.push_back(SqlValue::Text(std::string{ctx.display_path}));
  rows.push_back(std::move(row));
  if (ctx.attached_dbs != nullptr) {
    ctx.attached_dbs->FillDatabaseListRows(
        rows, ctx.temp_schema_active || !ctx.temp_schema_entries.empty());
  } else if (ctx.temp_schema_active || !ctx.temp_schema_entries.empty()) {
    std::vector<SqlValue> temp_row;
    temp_row.reserve(3U);
    temp_row.push_back(SqlValue::Integer(1));
    temp_row.push_back(SqlValue::Text("temp"));
    temp_row.push_back(SqlValue::Text(""));
    rows.push_back(std::move(temp_row));
  }
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteIntegrityCheckPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
    // SQLite treats PRAGMA integrity_check(0) or negative values as default 100.
    const std::int64_t raw_max = pragma.int_value.value_or(100);
    const std::size_t max_errors =
        raw_max <= 0 ? 100U : static_cast<std::size_t>(std::min<std::int64_t>(raw_max, 10000));
    Pager* check_pager = ctx.pager;
    BtreeDatabase* check_db = ctx.database;
    std::uint16_t check_db_index = kMainDatabaseIndex;
    if (const auto db_idx = ResolvePragmaDatabaseIndex(**ctx.catalog, pragma.schema_scope,
                                                       pragma.attached_schema_name);
        db_idx.has_value() && *db_idx != kMainDatabaseIndex) {
      const AttachedDatabaseSlot* slot =
          ctx.attached_dbs != nullptr ? ctx.attached_dbs->FindSlot(*db_idx) : nullptr;
      if (slot == nullptr) {
        return SingleScalarRow(SqlValue::Text("ok"));
      }
      check_pager = slot->pager;
      check_db = slot->database;
      check_db_index = *db_idx;
    }
    auto messages = RunLiveIntegrityCheck(
        *check_pager, *check_db, *ctx.catalog, *ctx.catalog_generation, ctx.temporary_storage,
        ctx.interrupted, max_errors, pragma.kind == BoundPragmaKind::IntegrityCheck,
        pragma.target_name, ctx.registrations, check_db_index, ctx.database);
    if (!messages.has_value()) {
      return std::unexpected(std::move(messages.error()));
    }
    std::vector<std::vector<SqlValue>> rows;
    rows.reserve(messages->size());
    for (std::string& msg : *messages) {
      std::vector<SqlValue> row;
      row.push_back(SqlValue::Text(std::move(msg)));
      rows.push_back(std::move(row));
    }
    return rows;
  });
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteJournalModePragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  auto target = ResolvePragmaTargetDb(pragma, ctx);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  const auto mode_name = [](JournalMode mode) -> std::string {
    return std::string{JournalModeName(mode)};
  };
  if (target->is_temp && target->temp_unopened) {
    return SingleScalarRow(SqlValue::Text("delete"));
  }
  if (!pragma.has_argument || !pragma.text_value.has_value()) {
    return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
      return SingleScalarRow(SqlValue::Text(mode_name(target->coordinator->journal_mode())));
    });
  }
  const std::optional<JournalMode> requested = ParseJournalMode(*pragma.text_value);
  const PagerState pstate = target->pager->state();
  if (!requested.has_value() || pstate == PagerState::WriterCacheModified ||
      pstate == PagerState::WriterDatabaseModified || pstate == PagerState::WriterFinished) {
    return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
      return SingleScalarRow(SqlValue::Text(mode_name(target->coordinator->journal_mode())));
    });
  }
  if (target->in_memory && !target->is_temp) {
    if (*requested != JournalMode::Memory && *requested != JournalMode::Off) {
      return SingleScalarRow(SqlValue::Text(mode_name(target->coordinator->journal_mode())));
    }
    auto switched = target->coordinator->SetJournalMode(*requested);
    if (!switched.has_value()) {
      return std::unexpected(std::move(switched.error()));
    }
    return SingleScalarRow(SqlValue::Text(mode_name(*switched)));
  }
  if (target->is_temp && *requested == JournalMode::Wal) {
    return SingleScalarRow(SqlValue::Text(mode_name(target->coordinator->journal_mode())));
  }
  if (!target->coordinator->autocommit()) {
    // Probe live mode under the existing transaction before checking whether it differs.
    auto probe =
        RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(SqlValue::Text(mode_name(target->coordinator->journal_mode())));
        });
    if (!probe.has_value()) {
      return std::unexpected(std::move(probe.error()));
    }
    const JournalMode current_mode = target->coordinator->journal_mode();
    if (current_mode == *requested) {
      return probe;
    }
    if (*requested == JournalMode::Wal || current_mode == JournalMode::Wal) {
      return std::unexpected(
          PragmaError(ErrorCode::Generic, std::string{"cannot change "} +
                                              (*requested == JournalMode::Wal ? "into" : "out of") +
                                              " wal mode from within a transaction"));
    }
  }
  auto switched = target->coordinator->SetJournalMode(*requested);
  if (!switched.has_value()) {
    return std::unexpected(std::move(switched.error()));
  }
  return SingleScalarRow(SqlValue::Text(mode_name(*switched)));
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteWalCheckpointPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  if (ctx.pager->state() != PagerState::Open) {
    return std::unexpected(PragmaError(ErrorCode::Locked, "database table is locked"));
  }
  if (ctx.in_memory) {
    std::vector<std::vector<SqlValue>> rows;
    std::vector<SqlValue> row;
    row.reserve(3U);
    row.push_back(SqlValue::Integer(0));
    row.push_back(SqlValue::Integer(-1));
    row.push_back(SqlValue::Integer(-1));
    rows.push_back(std::move(row));
    return rows;
  }
  WalCheckpointMode mode = WalCheckpointMode::Passive;
  if (const std::optional<std::string>& text_value = pragma.text_value; text_value.has_value()) {
    if (CatalogNamesEqual(*text_value, "full")) {
      mode = WalCheckpointMode::Full;
    } else if (CatalogNamesEqual(*text_value, "restart")) {
      mode = WalCheckpointMode::Restart;
    } else if (CatalogNamesEqual(*text_value, "truncate")) {
      mode = WalCheckpointMode::Truncate;
    } else if (CatalogNamesEqual(*text_value, "noop")) {
      mode = WalCheckpointMode::NoOp;
    }
  }
  auto ckpt = ctx.coordinator->CheckpointWal(mode);
  if (!ckpt.has_value()) {
    return std::unexpected(std::move(ckpt.error()));
  }
  std::vector<std::vector<SqlValue>> rows;
  std::vector<SqlValue> row;
  row.reserve(3U);
  if (ctx.coordinator->journal_mode() != JournalMode::Wal) {
    row.push_back(SqlValue::Integer(0));
    row.push_back(SqlValue::Integer(-1));
    row.push_back(SqlValue::Integer(-1));
  } else {
    row.push_back(SqlValue::Integer(ckpt->busy ? 1 : 0));
    row.push_back(SqlValue::Integer(static_cast<std::int64_t>(ckpt->log_frames)));
    row.push_back(SqlValue::Integer(static_cast<std::int64_t>(ckpt->checkpointed_frames)));
  }
  rows.push_back(std::move(row));
  return rows;
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteCacheSizePragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  auto target = ResolvePragmaTargetDb(pragma, ctx);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (!pragma.has_argument) {
    const std::int64_t sz = target->temp_unopened ? 0 : *target->configured_cache_size;
    return SingleScalarRow(SqlValue::Integer(sz));
  }
  if (target->temp_unopened) {
    return std::vector<std::vector<SqlValue>>{};
  }
  const std::int64_t requested = pragma.int_value.value_or(0);
  *target->configured_cache_size = requested;
  const std::size_t page_bytes = std::max<std::size_t>(512U, target->pager->page_size().value());
  std::size_t pages = 1U;
  if (requested < 0) {
    const std::uint64_t kib = static_cast<std::uint64_t>(-(requested + 1)) + 1U;
    const std::uint64_t bytes =
        kib > ((std::numeric_limits<std::uint64_t>::max)() / 1024U) ? 0U : kib * 1024U;
    pages = bytes == 0U ? 1U
                        : static_cast<std::size_t>(std::max<std::uint64_t>(1U, bytes / page_bytes));
  } else if (requested > 0) {
    pages = static_cast<std::size_t>(std::min<std::int64_t>(
        requested, static_cast<std::int64_t>((std::numeric_limits<std::uint32_t>::max)())));
  }
  target->coordinator->SetCacheCapacityPages(pages);
  return std::vector<std::vector<SqlValue>>{};
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteFreelistCountPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  auto target = ResolvePragmaTargetDb(pragma, ctx);
  if (!target.has_value()) {
    return std::unexpected(std::move(target.error()));
  }
  if (target->temp_unopened) {
    return SingleScalarRow(SqlValue::Integer(0));
  }
  return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
    if (target->pager->page_count() == 0U) {
      return SingleScalarRow(SqlValue::Integer(0));
    }
    auto p1 = target->pager->ReadPage(PageNumber{1U});
    if (!p1.has_value()) {
      return std::unexpected(std::move(p1.error()));
    }
    const ByteView bytes = p1->frame().bytes();
    const std::uint32_t count =
        bytes.size() >= 40U
            ? LoadBigEndian<std::uint32_t>(std::span<const std::byte, 4U>{bytes.data() + 36U, 4U})
            : 0U;
    return SingleScalarRow(SqlValue::Integer(static_cast<std::int64_t>(count)));
  });
}

[[nodiscard]] Result<std::vector<std::vector<SqlValue>>> ExecuteEncodingPragma(
    const BoundPragma& pragma, const PragmaExecutionContext& ctx) {
  if (!pragma.has_argument) {
    return SingleScalarRow(SqlValue::Text("UTF-8"));
  }
  // On an uninitialized database, reject unsupported or invalid encodings (matching SQLite).
  bool db_empty = false;
  auto probed = RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
    db_empty = (ctx.pager->page_count() == 0U);
    return std::vector<std::vector<SqlValue>>{};
  });
  if (!probed.has_value()) {
    return std::unexpected(std::move(probed.error()));
  }
  if (const std::optional<std::string>& text_value = pragma.text_value; text_value.has_value()) {
    const std::string_view enc = *text_value;
    const bool is_utf8 = CatalogNamesEqual(enc, "UTF-8") || CatalogNamesEqual(enc, "UTF8");
    const bool is_utf16 = CatalogNamesEqual(enc, "UTF-16") || CatalogNamesEqual(enc, "UTF16") ||
                          CatalogNamesEqual(enc, "UTF-16le") ||
                          CatalogNamesEqual(enc, "UTF-16be") || CatalogNamesEqual(enc, "UTF16le") ||
                          CatalogNamesEqual(enc, "UTF16be");
    if (!is_utf8 && !is_utf16) {
      return std::unexpected(
          PragmaError(ErrorCode::Generic, "unsupported encoding: " + *text_value));
    }
    if (db_empty && is_utf16) {
      return std::unexpected(PragmaError(ErrorCode::Protocol, "UTF-16 encoding is not supported"));
    }
  }
  return std::vector<std::vector<SqlValue>>{};
}

}  // namespace

Result<std::vector<std::vector<SqlValue>>> ExecutePragma(const BoundPragma& pragma,
                                                         const PragmaExecutionContext& ctx) {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return std::unexpected(std::move(ok.error()));
  }

  switch (pragma.kind) {
    case BoundPragmaKind::NoOp:
      return std::vector<std::vector<SqlValue>>{};

    case BoundPragmaKind::RecursiveTriggers:
      if (pragma.bool_value.has_value()) {
        *ctx.recursive_triggers = *pragma.bool_value;
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.recursive_triggers ? 1 : 0));

    case BoundPragmaKind::ForeignKeys:
      if (pragma.bool_value.has_value()) {
        // SQLite rule: toggling PRAGMA foreign_keys inside an active transaction is a no-op.
        if (ctx.coordinator->autocommit() && *ctx.foreign_keys != *pragma.bool_value) {
          *ctx.foreign_keys = *pragma.bool_value;
          ++(*ctx.fk_config_generation);
        }
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.foreign_keys ? 1 : 0));

    case BoundPragmaKind::DeferForeignKeys:
      if (pragma.bool_value.has_value()) {
        *ctx.defer_foreign_keys = *pragma.bool_value;
        if (!(*pragma.bool_value)) {
          *ctx.deferred_fk_violations = 0;
          *ctx.deferred_imm_fk_violations = 0;
        }
        ++(*ctx.fk_config_generation);
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.defer_foreign_keys ? 1 : 0));

    case BoundPragmaKind::ReverseUnorderedSelects:
      if (pragma.bool_value.has_value()) {
        if (*ctx.reverse_unordered_selects != *pragma.bool_value) {
          *ctx.reverse_unordered_selects = *pragma.bool_value;
          ++(*ctx.fk_config_generation);
        }
        return std::vector<std::vector<SqlValue>>{};
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.reverse_unordered_selects ? 1 : 0));

    case BoundPragmaKind::ForeignKeyCheck:
      return ExecuteForeignKeyCheckPragma(pragma, ctx);

    case BoundPragmaKind::TableInfo:
    case BoundPragmaKind::TableXInfo: {
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      const std::string& target_name = *pragma.target_name;
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildTableInfoRows(*ctx.catalog, target_name,
                                  pragma.kind == BoundPragmaKind::TableXInfo, ctx.registrations,
                                  pragma.schema_scope, pragma.attached_schema_name);
      });
    }

    case BoundPragmaKind::IndexList: {
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      const std::string& target_name = *pragma.target_name;
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildIndexListRows(**ctx.catalog, target_name, pragma.schema_scope,
                                  pragma.attached_schema_name);
      });
    }

    case BoundPragmaKind::IndexInfo:
    case BoundPragmaKind::IndexXInfo: {
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      const std::string& target_name = *pragma.target_name;
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildIndexInfoRows(**ctx.catalog, target_name,
                                  pragma.kind == BoundPragmaKind::IndexXInfo, pragma.schema_scope,
                                  pragma.attached_schema_name);
      });
    }

    case BoundPragmaKind::ForeignKeyList: {
      if (!pragma.target_name.has_value()) {
        return std::vector<std::vector<SqlValue>>{};
      }
      const std::string& target_name = *pragma.target_name;
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildForeignKeyListRows(**ctx.catalog, target_name, pragma.schema_scope,
                                       pragma.attached_schema_name);
      });
    }

    case BoundPragmaKind::TableList:
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return BuildTableListRows(*ctx.catalog, pragma.target_name, ctx.registrations,
                                  ctx.temp_schema_active || (ctx.attached_dbs != nullptr &&
                                                             ctx.attached_dbs->has_temp_database()),
                                  pragma.schema_scope, pragma.attached_schema_name);
      });

    case BoundPragmaKind::DatabaseList:
      return ExecuteDatabaseListPragma(ctx);

    case BoundPragmaKind::IntegrityCheck:
    case BoundPragmaKind::QuickCheck:
      return ExecuteIntegrityCheckPragma(pragma, ctx);

    case BoundPragmaKind::JournalMode:
      return ExecuteJournalModePragma(pragma, ctx);

    case BoundPragmaKind::WalCheckpoint:
      return ExecuteWalCheckpointPragma(pragma, ctx);

    case BoundPragmaKind::WalAutoCheckpoint: {
      if (pragma.has_argument) {
        const std::int64_t raw = pragma.int_value.value_or(0);
        const std::uint32_t threshold =
            raw <= 0
                ? 0U
                : static_cast<std::uint32_t>(std::min<std::int64_t>(
                      raw, static_cast<std::int64_t>((std::numeric_limits<std::uint32_t>::max)())));
        ctx.coordinator->SetWalAutoCheckpoint(threshold);
      }
      return SingleScalarRow(
          SqlValue::Integer(static_cast<std::int64_t>(ctx.coordinator->wal_auto_checkpoint())));
    }

    case BoundPragmaKind::Synchronous: {
      auto target = ResolvePragmaTargetDb(pragma, ctx);
      if (!target.has_value()) {
        return std::unexpected(std::move(target.error()));
      }
      if (!pragma.has_argument) {
        const std::uint8_t level =
            target->temp_unopened ? 0U : target->coordinator->synchronous_level();
        return SingleScalarRow(SqlValue::Integer(static_cast<std::int64_t>(level)));
      }
      if (target->temp_unopened) {
        return std::vector<std::vector<SqlValue>>{};
      }
      if (!target->coordinator->autocommit()) {
        return std::unexpected(PragmaError(ErrorCode::Generic,
                                           "Safety level may not be changed inside a transaction"));
      }
      target->coordinator->SetSynchronousLevel(
          ParseSynchronousLevel(pragma.text_value, pragma.int_value));
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::PageSize: {
      auto target = ResolvePragmaTargetDb(pragma, ctx);
      if (!target.has_value()) {
        return std::unexpected(std::move(target.error()));
      }
      if (!pragma.has_argument) {
        if (target->temp_unopened) {
          return SingleScalarRow(SqlValue::Integer(4096));
        }
        return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
          return SingleScalarRow(
              SqlValue::Integer(static_cast<std::int64_t>(target->pager->page_size().value())));
        });
      }
      if (const std::optional<std::int64_t> iv = pragma.int_value;
          !target->temp_unopened && iv.has_value() && *iv >= 512 && *iv <= 65536) {
        const auto sz = static_cast<std::size_t>(*iv);
        if (std::has_single_bit(sz)) {
          if (auto st = target->coordinator->SetEmptyDatabasePageSize(ByteCount{sz});
              !st.has_value()) {
            return std::unexpected(std::move(st.error()));
          }
        }
      }
      return std::vector<std::vector<SqlValue>>{};
    }

    case BoundPragmaKind::CacheSize:
      return ExecuteCacheSizePragma(pragma, ctx);

    case BoundPragmaKind::PageCount: {
      auto target = ResolvePragmaTargetDb(pragma, ctx);
      if (!target.has_value()) {
        return std::unexpected(std::move(target.error()));
      }
      if (target->temp_unopened) {
        return SingleScalarRow(SqlValue::Integer(0));
      }
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return SingleScalarRow(
            SqlValue::Integer(static_cast<std::int64_t>(target->pager->page_count())));
      });
    }

    case BoundPragmaKind::FreelistCount:
      return ExecuteFreelistCountPragma(pragma, ctx);

    case BoundPragmaKind::AutoVacuum: {
      auto target = ResolvePragmaTargetDb(pragma, ctx);
      if (!target.has_value()) {
        return std::unexpected(std::move(target.error()));
      }
      if (target->temp_unopened) {
        return SingleScalarRow(SqlValue::Integer(0));
      }
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        return SingleScalarRow(SqlValue::Integer(
            static_cast<std::int64_t>(target->coordinator->effective_auto_vacuum_mode())));
      });
    }

    case BoundPragmaKind::IncrementalVacuum:
    case BoundPragmaKind::Optimize:
      return std::vector<std::vector<SqlValue>>{};

    case BoundPragmaKind::UserVersion:
    case BoundPragmaKind::SchemaVersion:
    case BoundPragmaKind::ApplicationId:
      // Header write mutations are handled in WriteStatement::Impl::StepPragmaHeaderWrite so
      // active_statement retention and CompletePendingSuccess() work uniformly.
      return RunPragmaWithReadSnapshot(ctx, [&]() -> Result<std::vector<std::vector<SqlValue>>> {
        std::uint32_t raw = 0U;
        if (ctx.pager->header() != nullptr) {
          if (pragma.kind == BoundPragmaKind::UserVersion) {
            raw = ctx.pager->header()->user_version();
          } else if (pragma.kind == BoundPragmaKind::SchemaVersion) {
            raw = ctx.pager->header()->schema_cookie();
          } else {
            raw = ctx.pager->header()->application_id();
          }
        }
        return SingleScalarRow(
            SqlValue::Integer(static_cast<std::int64_t>(static_cast<std::int32_t>(raw))));
      });

    case BoundPragmaKind::Encoding:
      return ExecuteEncodingPragma(pragma, ctx);

    case BoundPragmaKind::BusyTimeout: {
      if (pragma.has_argument) {
        const std::int64_t ms = std::max<std::int64_t>(0, pragma.int_value.value_or(0));
        *ctx.busy_timeout_ms = ms;
        if (ctx.custom_busy_handler != nullptr) {
          *ctx.custom_busy_handler = {};
        }
        ctx.coordinator->SetBusyTimeout(std::chrono::milliseconds{ms});
      }
      return SingleScalarRow(SqlValue::Integer(*ctx.busy_timeout_ms));
    }

    case BoundPragmaKind::CompileOptions:
    case BoundPragmaKind::CollationList:
    case BoundPragmaKind::FunctionList:
    case BoundPragmaKind::ModuleList:
    case BoundPragmaKind::PragmaList:
      return ExecuteIntrospectionPragma(pragma, ctx);
  }
  return std::vector<std::vector<SqlValue>>{};
}

}  // namespace modern_sqlite::session_detail
