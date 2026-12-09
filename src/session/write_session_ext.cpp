#include "write_session_ext.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/text/text.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite {
namespace {

constexpr int kAuthOk = 0;
constexpr int kAuthIgnore = 2;

constexpr int kAuthCreateIndex = 1;
constexpr int kAuthCreateTable = 2;
constexpr int kAuthCreateTempIndex = 3;
constexpr int kAuthCreateTempTable = 4;
constexpr int kAuthCreateTempTrigger = 5;
constexpr int kAuthCreateTempView = 6;
constexpr int kAuthCreateTrigger = 7;
constexpr int kAuthCreateView = 8;
constexpr int kAuthDelete = 9;
constexpr int kAuthDropIndex = 10;
constexpr int kAuthDropTable = 11;
constexpr int kAuthDropTempIndex = 12;
constexpr int kAuthDropTempTable = 13;
constexpr int kAuthDropTempTrigger = 14;
constexpr int kAuthDropTempView = 15;
constexpr int kAuthDropTrigger = 16;
constexpr int kAuthDropView = 17;
constexpr int kAuthInsert = 18;
constexpr int kAuthPragma = 19;
constexpr int kAuthRead = 20;
constexpr int kAuthSelect = 21;
constexpr int kAuthTransaction = 22;
constexpr int kAuthUpdate = 23;
constexpr int kAuthAttach = 24;
constexpr int kAuthDetach = 25;
constexpr int kAuthAlterTable = 26;
constexpr int kAuthReindex = 27;
constexpr int kAuthAnalyze = 28;
constexpr int kAuthCreateVtable = 29;
constexpr int kAuthDropVtable = 30;
constexpr int kAuthFunction = 31;
constexpr int kAuthSavepoint = 32;

[[nodiscard]] Error ExtError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] std::string SchemaNameForDatabaseIndex(const CatalogSnapshot& catalog,
                                                     std::uint16_t db_index) {
  if (db_index == kMainDatabaseIndex) {
    return "main";
  }
  if (db_index == kTempDatabaseIndex) {
    return "temp";
  }
  if (const auto attached = catalog.SchemaNameForDatabase(db_index);
      attached.has_value() && !attached->empty()) {
    return std::string{*attached};
  }
  return "main";
}

[[nodiscard]] const CatalogTable* FindTableById(const CatalogSnapshot& catalog,
                                                TableId id) noexcept {
  if (id.value >= catalog.tables().size()) {
    return nullptr;
  }
  return &catalog.table(id);
}

[[nodiscard]] int CallAuthorizer(const session_detail::SessionAuthorizerState& authorizer,
                                 int action, const char* arg1, const char* arg2,
                                 const char* db_name, const char* trigger_or_view) noexcept {
  const auto cb = authorizer.callback;
  void* const ud = authorizer.user_data;
  if (cb == nullptr) {
    return kAuthOk;
  }
  return cb(ud, action, arg1, arg2, db_name, trigger_or_view);
}

[[nodiscard]] Result<int> AuthorizeFunctions(
    const session_detail::SessionAuthorizerState& authorizer,
    std::span<const BoundScalarFunction> scalar_fns,
    std::span<const BoundAggregateFunction> agg_fns, const char* trigger_or_view = nullptr) {
  for (const BoundScalarFunction& fn : scalar_fns) {
    const int rc = CallAuthorizer(authorizer, kAuthFunction, nullptr, fn.name.c_str(), nullptr,
                                  trigger_or_view);
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::Authorization, "not authorized"));
    }
  }
  for (const BoundAggregateFunction& fn : agg_fns) {
    const int rc = CallAuthorizer(authorizer, kAuthFunction, nullptr, fn.name.c_str(), nullptr,
                                  trigger_or_view);
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::Authorization, "not authorized"));
    }
  }
  return kAuthOk;
}

[[nodiscard]] Result<session_detail::AuthorizationOutcome> AuthorizeSelect(
    const session_detail::SessionAuthorizerState& authorizer, BoundSelect& select,
    const CatalogSnapshot& catalog, const session_detail::AuthorizeSelectOptions& opts) {
  if (opts.emit_select_action) {
    const int rc =
        CallAuthorizer(authorizer, kAuthSelect, nullptr, nullptr, nullptr, opts.trigger_or_view);
    if (rc == kAuthIgnore) {
      return session_detail::AuthorizationOutcome::IgnoreStatement;
    }
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::Authorization, "not authorized"));
    }
  }
  if (auto fn_ok = AuthorizeFunctions(authorizer, select.functions(), select.aggregate_functions(),
                                      opts.trigger_or_view);
      !fn_ok.has_value()) {
    return std::unexpected(std::move(fn_ok.error()));
  }

  const auto cores = select.query_cores();
  const auto cols = select.source_columns();
  const auto exprs = select.expressions();

  // Collect every BoundTableSource across ALL query cores (subqueries, EXISTS, IN, CTEs, UNION
  // branches, derived tables) indexed by BoundSourceId so table-level and rowid/vtab reads can
  // never bypass authorization.
  struct IndexedTableSource {
    const BoundTableSource* source = nullptr;
    bool is_skipped_root_source = false;
  };
  const BoundQuery& rq = select.root_query();
  std::size_t max_source_id = 0U;
  std::vector<IndexedTableSource> all_sources;
  for (std::size_t core_idx = 0U; core_idx < cores.size(); ++core_idx) {
    const auto* sc = std::get_if<BoundSelectCore>(&cores[core_idx]);
    if (sc == nullptr) {
      continue;
    }
    const bool is_root_first = rq.core_count > 0U && core_idx == rq.core_begin;
    for (std::size_t si = 0U; si < sc->table_sources.size(); ++si) {
      const BoundTableSource& src = sc->table_sources[si];
      max_source_id = std::max(max_source_id, static_cast<std::size_t>(src.id.value()) + 1U);
      const bool skip_root = is_root_first && (opts.skip_last_root_source_table_only_read
                                                   ? (si + 1U == sc->table_sources.size())
                                                   : (si == 0U));
      all_sources.push_back(
          IndexedTableSource{.source = &src, .is_skipped_root_source = skip_root});
    }
  }
  std::vector<const BoundTableSource*> source_by_id(max_source_id, nullptr);
  for (const IndexedTableSource& entry : all_sources) {
    source_by_id[entry.source->id.value()] = entry.source;
  }

  const auto resolve_table_source =
      [&](const BoundTableSource& src) -> std::optional<std::pair<std::string, std::string>> {
    if (src.table.has_value()) {
      if (const CatalogTable* tbl = FindTableById(catalog, *src.table); tbl != nullptr) {
        return std::make_pair(std::string{tbl->name},
                              SchemaNameForDatabaseIndex(catalog, tbl->database_index));
      }
    }
    if (!src.virtual_table_name.empty()) {
      return std::make_pair(std::string{src.virtual_table_name}, std::string{"main"});
    }
    return std::nullopt;
  };

  const auto resolve_source_id =
      [&](BoundSourceId sid) -> std::optional<std::pair<std::string, std::string>> {
    const std::size_t idx = sid.value();
    if (idx < source_by_id.size() && source_by_id[idx] != nullptr) {
      return resolve_table_source(*source_by_id[idx]);
    }
    return std::nullopt;
  };

  // Mark synthesized leading projection expressions (e.g. internal _rowid_ / untouched-column
  // copies for virtual table UPDATE/DELETE) and optionally synthesized root WHERE predicates
  // (e.g. internal WHERE <rowid_ref> = <rid> probes) so they are neither authorized nor masked.
  std::vector<bool> skip_expr(exprs.size(), false);
  if (opts.skip_leading_projection_exprs > 0U ||
      opts.skip_projection_exprs_from < select.result_columns().size()) {
    const auto res_cols = select.result_columns();
    const std::size_t skip_n = std::min(opts.skip_leading_projection_exprs, res_cols.size());
    for (std::size_t i = 0U; i < res_cols.size(); ++i) {
      if (i >= skip_n && i < opts.skip_projection_exprs_from) {
        continue;
      }
      const std::size_t eid = res_cols[i].expression.value();
      if (eid < skip_expr.size()) {
        skip_expr[eid] = true;
      }
    }
  }
  if (opts.skip_root_where_expr && rq.core_count > 0U && rq.core_begin < cores.size()) {
    if (const auto* root_sc = std::get_if<BoundSelectCore>(&cores[rq.core_begin]);
        root_sc != nullptr && root_sc->where.has_value()) {
      std::vector<BoundExpressionId> work{*root_sc->where};
      while (!work.empty()) {
        const BoundExpressionId cur = work.back();
        work.pop_back();
        const std::size_t eid = cur.value();
        if (eid >= exprs.size() || skip_expr[eid]) {
          continue;
        }
        skip_expr[eid] = true;
        const auto& payload = exprs[eid].payload;
        if (const auto* cmp = std::get_if<BoundComparisonExpression>(&payload); cmp != nullptr) {
          work.push_back(cmp->left);
          work.push_back(cmp->right);
        } else if (const auto* bin = std::get_if<BoundBinaryExpression>(&payload); bin != nullptr) {
          work.push_back(bin->left);
          work.push_back(bin->right);
        } else if (const auto* un = std::get_if<BoundUnaryExpression>(&payload); un != nullptr) {
          work.push_back(un->operand);
        } else if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
          work.push_back(cast->operand);
        } else if (const auto* truth = std::get_if<BoundTruthTestExpression>(&payload);
                   truth != nullptr) {
          work.push_back(truth->operand);
        }
      }
    }
  }

  std::vector<int> col_decisions(cols.size(), -1);
  std::vector<bool> source_read_checked(max_source_id, false);
  for (std::size_t expr_idx = 0U; expr_idx < exprs.size(); ++expr_idx) {
    if (skip_expr[expr_idx]) {
      continue;
    }
    const BoundExpression& expr = exprs[expr_idx];
    if (const auto* col_expr = std::get_if<BoundColumnExpression>(&expr.payload);
        col_expr != nullptr) {
      const std::size_t col_idx = col_expr->column.value();
      if (col_idx >= cols.size()) {
        continue;
      }
      const BoundSourceColumn& sc = cols[col_idx];
      if (sc.source.value() < source_read_checked.size()) {
        source_read_checked[sc.source.value()] = true;
      }
      int decision = col_decisions[col_idx];
      if (decision == -1) {
        std::optional<std::pair<std::string, std::string>> resolved;
        if (sc.catalog_table.has_value()) {
          if (const CatalogTable* tbl = FindTableById(catalog, *sc.catalog_table); tbl != nullptr) {
            resolved = std::make_pair(std::string{tbl->name},
                                      SchemaNameForDatabaseIndex(catalog, tbl->database_index));
          }
        }
        if (!resolved.has_value()) {
          resolved = resolve_source_id(sc.source);
        }
        if (resolved.has_value()) {
          const std::string col_name{sc.name};
          decision =
              CallAuthorizer(authorizer, kAuthRead, resolved->first.c_str(), col_name.c_str(),
                             resolved->second.c_str(), opts.trigger_or_view);
          col_decisions[col_idx] = decision;
          if (decision != kAuthOk && decision != kAuthIgnore) {
            return std::unexpected(
                ExtError(ErrorCode::Authorization,
                         "access to " + resolved->first + "." + col_name + " is prohibited"));
          }
        } else {
          col_decisions[col_idx] = kAuthOk;
          decision = kAuthOk;
        }
      }
      if (decision == kAuthIgnore) {
        select.MaskColumnExpressionToNull(BoundExpressionId{static_cast<std::uint32_t>(expr_idx)});
      }
    } else if (const auto* rowid_expr = std::get_if<BoundRowIdExpression>(&expr.payload);
               rowid_expr != nullptr) {
      if (rowid_expr->source.value() < source_read_checked.size()) {
        source_read_checked[rowid_expr->source.value()] = true;
      }
      if (const auto resolved = resolve_source_id(rowid_expr->source); resolved.has_value()) {
        const int rc = CallAuthorizer(authorizer, kAuthRead, resolved->first.c_str(), "rowid",
                                      resolved->second.c_str(), opts.trigger_or_view);
        if (rc == kAuthIgnore) {
          select.MaskColumnExpressionToNull(
              BoundExpressionId{static_cast<std::uint32_t>(expr_idx)});
        } else if (rc != kAuthOk) {
          return std::unexpected(ExtError(ErrorCode::Authorization,
                                          "access to " + resolved->first + ".rowid is prohibited"));
        }
      }
    }
  }
  // Authorize table-level reads when any core (root, subquery, EXISTS, CTE, UNION) references a
  // table without reading a specific column or rowid (e.g. SELECT count(*) FROM secret;).
  for (const IndexedTableSource& entry : all_sources) {
    if (opts.skip_table_only_read_check && entry.is_skipped_root_source) {
      continue;
    }
    const std::size_t sid = entry.source->id.value();
    if (sid < source_read_checked.size() && source_read_checked[sid]) {
      continue;
    }
    if (const auto resolved = resolve_table_source(*entry.source); resolved.has_value()) {
      const int rc = CallAuthorizer(authorizer, kAuthRead, resolved->first.c_str(), "",
                                    resolved->second.c_str(), opts.trigger_or_view);
      if (rc != kAuthOk && rc != kAuthIgnore) {
        return std::unexpected(
            ExtError(ErrorCode::Authorization, "access to " + resolved->first + " is prohibited"));
      }
    }
  }
  return session_detail::AuthorizationOutcome::Allow;
}

[[nodiscard]] const char* PragmaNameForKind(BoundPragmaKind kind) noexcept {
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
  }
  return "pragma";
}

[[nodiscard]] bool ColumnIsIndexed(const CatalogSnapshot& catalog, TableId table_id,
                                   ColumnId col_id) noexcept {
  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    for (const CatalogIndexTerm& term : idx.terms) {
      if (const auto* col = std::get_if<ColumnId>(&term.target); col != nullptr && *col == col_id) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] std::string_view SqlValueTypeName(SqlValueType type) noexcept {
  switch (type) {
    case SqlValueType::Null:
      return "null";
    case SqlValueType::Integer:
      return "integer";
    case SqlValueType::Real:
      return "real";
    case SqlValueType::Text:
      return "text";
    case SqlValueType::Blob:
      return "blob";
  }
  return "unknown";
}

[[nodiscard]] Result<RecordCodecOptions> RecordCodecOptionsForDatabase(const Pager& pager) {
  RecordCodecOptions opts;
  if (const auto* const header = pager.header(); header != nullptr) {
    auto normalized = NormalizeSchemaFormat(header->schema_format());
    if (normalized.has_value()) {
      opts.schema_format = static_cast<RecordSchemaFormat>(*normalized);
    }
  }
  return opts;
}

}  // namespace

namespace session_detail {

Result<AuthorizationOutcome> AuthorizeBoundStatement(const SessionAuthorizerState& authorizer,
                                                     BoundStatement& statement,
                                                     const CatalogSnapshot& catalog,
                                                     const AuthorizeSelectOptions& select_opts) {
  if (authorizer.callback == nullptr) {
    return AuthorizationOutcome::Allow;
  }
  const auto check_action = [&](int action, const char* arg1, const char* arg2,
                                const char* db_name) -> Result<AuthorizationOutcome> {
    const int rc =
        CallAuthorizer(authorizer, action, arg1, arg2, db_name, select_opts.trigger_or_view);
    if (rc == kAuthOk) {
      return AuthorizationOutcome::Allow;
    }
    if (rc == kAuthIgnore) {
      return AuthorizationOutcome::IgnoreStatement;
    }
    return std::unexpected(ExtError(ErrorCode::Authorization, "not authorized"));
  };

  if (auto* sel = std::get_if<BoundSelect>(&statement); sel != nullptr) {
    return AuthorizeSelect(authorizer, *sel, catalog, select_opts);
  }
  if (const auto* ins = std::get_if<BoundInsert>(&statement); ins != nullptr) {
    const std::string tbl{ins->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, ins->target().database_index);
    auto top = check_action(kAuthInsert, tbl.c_str(), nullptr, db.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (auto fn_ok =
            AuthorizeFunctions(authorizer, ins->functions(), {}, select_opts.trigger_or_view);
        !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (ins->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(ins->query_owner());
      const AuthorizeSelectOptions sub_opts{
          .emit_select_action = ins->source_query().has_value(),
          .skip_leading_projection_exprs = 0U,
          .skip_table_only_read_check = false,
          .trigger_or_view = select_opts.trigger_or_view,
      };
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, sub_opts);
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (auto* upd = std::get_if<BoundUpdate>(&statement); upd != nullptr) {
    const std::string tbl{upd->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, upd->target().database_index);
    const auto assigns = upd->assignments();
    bool all_ignored = !assigns.empty();
    for (std::size_t assign_idx = 0U; assign_idx < assigns.size(); ++assign_idx) {
      const BoundUpdateAssignment& assign = assigns[assign_idx];
      std::string col_name = "rowid";
      if (const std::optional<ColumnId> target_col = assign.target.column; target_col.has_value()) {
        for (const BoundMutationColumn& mc : upd->target().columns) {
          if (mc.column == *target_col) {
            col_name = std::string{mc.name};
            break;
          }
        }
      }
      auto rc = check_action(kAuthUpdate, tbl.c_str(), col_name.c_str(), db.c_str());
      if (!rc.has_value()) {
        return rc;
      }
      if (*rc == AuthorizationOutcome::IgnoreStatement) {
        upd->IgnoreAssignment(assign_idx);
      } else {
        all_ignored = false;
      }
    }
    if (all_ignored) {
      return AuthorizationOutcome::IgnoreStatement;
    }
    if (auto fn_ok =
            AuthorizeFunctions(authorizer, upd->functions(), {}, select_opts.trigger_or_view);
        !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (upd->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(upd->query_owner());
      const AuthorizeSelectOptions sub_opts{
          .emit_select_action = false,
          .skip_leading_projection_exprs = 0U,
          .skip_table_only_read_check = false,
          .trigger_or_view = select_opts.trigger_or_view,
      };
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, sub_opts);
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* del = std::get_if<BoundDelete>(&statement); del != nullptr) {
    const std::string tbl{del->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, del->target().database_index);
    auto top = check_action(kAuthDelete, tbl.c_str(), nullptr, db.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (auto fn_ok =
            AuthorizeFunctions(authorizer, del->functions(), {}, select_opts.trigger_or_view);
        !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (del->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(del->query_owner());
      const AuthorizeSelectOptions sub_opts{
          .emit_select_action = false,
          .skip_leading_projection_exprs = 0U,
          .skip_table_only_read_check = false,
          .trigger_or_view = select_opts.trigger_or_view,
      };
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, sub_opts);
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* ct = std::get_if<BoundCreateTable>(&statement); ct != nullptr) {
    const bool is_temp = ct->database_index() == kTempDatabaseIndex;
    const std::string tbl{ct->table_name()};
    const std::string db{ct->schema_name()};
    return check_action(is_temp ? kAuthCreateTempTable : kAuthCreateTable, tbl.c_str(), nullptr,
                        db.c_str());
  }
  if (auto* ctas = std::get_if<BoundCreateTableAsSelect>(&statement); ctas != nullptr) {
    const bool is_temp = ctas->database_index == kTempDatabaseIndex;
    auto top = check_action(is_temp ? kAuthCreateTempTable : kAuthCreateTable,
                            ctas->table_name.c_str(), nullptr, ctas->schema_name.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (ctas->query.has_value()) {
      return AuthorizeSelect(
          authorizer, *ctas->query, catalog,
          AuthorizeSelectOptions{.emit_select_action = true,
                                 .trigger_or_view = select_opts.trigger_or_view});
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* ci = std::get_if<BoundCreateIndex>(&statement); ci != nullptr) {
    const bool is_temp = ci->database_index() == kTempDatabaseIndex;
    const std::string idx{ci->index_name()};
    const std::string tbl{ci->table_name()};
    const std::string db{ci->schema_name()};
    return check_action(is_temp ? kAuthCreateTempIndex : kAuthCreateIndex, idx.c_str(), tbl.c_str(),
                        db.c_str());
  }
  if (const auto* ddl = std::get_if<BoundSchemaDdl>(&statement); ddl != nullptr) {
    const bool is_temp = ddl->scope == SchemaScope::Temp;
    const char* db = is_temp ? "temp" : "main";
    switch (ddl->kind) {
      case BoundSchemaDdlKind::CreateView:
        return check_action(is_temp ? kAuthCreateTempView : kAuthCreateView,
                            ddl->object_name.c_str(), nullptr, db);
      case BoundSchemaDdlKind::DropView:
        return check_action(is_temp ? kAuthDropTempView : kAuthDropView, ddl->object_name.c_str(),
                            nullptr, db);
      case BoundSchemaDdlKind::CreateTrigger:
        return check_action(is_temp ? kAuthCreateTempTrigger : kAuthCreateTrigger,
                            ddl->object_name.c_str(), ddl->target_name.c_str(), db);
      case BoundSchemaDdlKind::DropTrigger:
        return check_action(is_temp ? kAuthDropTempTrigger : kAuthDropTrigger,
                            ddl->object_name.c_str(), ddl->target_name.c_str(), db);
    }
  }
  if (const auto* drop = std::get_if<BoundDropObject>(&statement); drop != nullptr) {
    const bool is_temp = drop->database_index == kTempDatabaseIndex;
    if (drop->is_virtual_table) {
      return check_action(kAuthDropVtable, drop->object_name.c_str(), nullptr,
                          drop->schema_name.c_str());
    }
    if (drop->kind == BoundDropObjectKind::Table) {
      return check_action(is_temp ? kAuthDropTempTable : kAuthDropTable, drop->object_name.c_str(),
                          nullptr, drop->schema_name.c_str());
    }
    return check_action(is_temp ? kAuthDropTempIndex : kAuthDropIndex, drop->object_name.c_str(),
                        nullptr, drop->schema_name.c_str());
  }
  if (const auto* cvt = std::get_if<BoundCreateVirtualTable>(&statement); cvt != nullptr) {
    return check_action(kAuthCreateVtable, cvt->table_name.c_str(), cvt->module_name.c_str(),
                        "main");
  }
  if (const auto* alt = std::get_if<BoundAlterTable>(&statement); alt != nullptr) {
    return check_action(kAuthAlterTable, alt->schema_name.c_str(), alt->table_name.c_str(),
                        alt->schema_name.c_str());
  }
  if (const auto* pr = std::get_if<BoundPragma>(&statement); pr != nullptr) {
    const char* const name = PragmaNameForKind(pr->kind);
    const char* arg2 = pr->text_value.has_value()
                           ? pr->text_value->c_str()
                           : (pr->target_name.has_value() ? pr->target_name->c_str() : nullptr);
    const char* db =
        pr->attached_schema_name.has_value()
            ? pr->attached_schema_name->c_str()
            : (pr->schema_scope.has_value() && *pr->schema_scope == SchemaScope::Temp ? "temp"
                                                                                      : "main");
    return check_action(kAuthPragma, name, arg2, db);
  }
  if (std::holds_alternative<BoundBeginTransaction>(statement)) {
    return check_action(kAuthTransaction, "BEGIN", nullptr, nullptr);
  }
  if (std::holds_alternative<BoundCommitTransaction>(statement)) {
    return check_action(kAuthTransaction, "COMMIT", nullptr, nullptr);
  }
  if (std::holds_alternative<BoundRollbackTransaction>(statement)) {
    return check_action(kAuthTransaction, "ROLLBACK", nullptr, nullptr);
  }
  if (const auto* sp = std::get_if<BoundSavepoint>(&statement); sp != nullptr) {
    return check_action(kAuthSavepoint, "BEGIN", sp->name.c_str(), nullptr);
  }
  if (const auto* rel = std::get_if<BoundReleaseSavepoint>(&statement); rel != nullptr) {
    return check_action(kAuthSavepoint, "RELEASE", rel->name.c_str(), nullptr);
  }
  if (const auto* rb = std::get_if<BoundRollbackToSavepoint>(&statement); rb != nullptr) {
    return check_action(kAuthSavepoint, "ROLLBACK", rb->name.c_str(), nullptr);
  }
  if (auto* att = std::get_if<BoundAttachDatabase>(&statement); att != nullptr) {
    const char* path = att->literal_path.has_value() ? att->literal_path->c_str() : "";
    auto top = check_action(kAuthAttach, path, nullptr, nullptr);
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (att->path_query.has_value()) {
      auto sub =
          AuthorizeSelect(authorizer, *att->path_query, catalog,
                          AuthorizeSelectOptions{.emit_select_action = false,
                                                 .trigger_or_view = select_opts.trigger_or_view});
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* det = std::get_if<BoundDetachDatabase>(&statement); det != nullptr) {
    return check_action(kAuthDetach, det->schema_name.c_str(), nullptr, nullptr);
  }
  if (std::holds_alternative<BoundReindex>(statement)) {
    return check_action(kAuthReindex, nullptr, nullptr, "main");
  }
  if (const auto* an = std::get_if<BoundAnalyze>(&statement); an != nullptr) {
    const std::string target{an->scope_name()};
    return check_action(kAuthAnalyze, target.empty() ? nullptr : target.c_str(), nullptr, "main");
  }
  if (auto* vac = std::get_if<BoundVacuum>(&statement); vac != nullptr) {
    const char* path = vac->into_literal_path.has_value() ? vac->into_literal_path->c_str() : "";
    auto top = check_action(kAuthAttach, path, nullptr, nullptr);
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (vac->into_path_query.has_value()) {
      auto sub =
          AuthorizeSelect(authorizer, *vac->into_path_query, catalog,
                          AuthorizeSelectOptions{.emit_select_action = false,
                                                 .trigger_or_view = select_opts.trigger_or_view});
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  return AuthorizationOutcome::Allow;
}

Result<AuthorizationOutcome> AuthorizeSyntaxDmlStatement(
    const SessionAuthorizerState& authorizer, const SyntaxTree& tree,
    const CatalogSnapshotPtr& catalog, const SessionRegistrationSnapshot* registrations,
    const SessionLimitsState* limits, bool probe_subclauses, const char* trigger_or_view) {
  const bool has_auth = authorizer.callback != nullptr;
  const bool has_strict_limits =
      limits != nullptr && (limits->Get(WriteSession::LimitId::FunctionArg) <
                                SessionLimitsState::kDefaults[static_cast<std::size_t>(
                                    WriteSession::LimitId::FunctionArg)] ||
                            limits->Get(WriteSession::LimitId::VariableNumber) <
                                SessionLimitsState::kDefaults[static_cast<std::size_t>(
                                    WriteSession::LimitId::VariableNumber)]);
  if (!has_auth && (!probe_subclauses || !has_strict_limits)) {
    return AuthorizationOutcome::Allow;
  }
  if (catalog == nullptr) {
    return AuthorizationOutcome::Allow;
  }

  const auto slice_span = [&](SourceSpan span) -> std::string_view {
    const std::string_view bytes = tree.source().bytes();
    const std::size_t begin = std::min(span.begin().value(), bytes.size());
    const std::size_t length = std::min(span.length().value(), bytes.size() - begin);
    return bytes.substr(begin, length);
  };
  const auto quote_ident = [](std::string_view name) -> std::string {
    std::string out;
    out.reserve(name.size() + 2U);
    out.push_back('"');
    for (const char ch : name) {
      if (ch == '"') {
        out.push_back('"');
      }
      out.push_back(ch);
    }
    out.push_back('"');
    return out;
  };
  const auto unquote = [&](SourceSpan span) -> std::string {
    const std::string_view raw = slice_span(span);
    if (raw.size() >= 2U &&
        ((raw.front() == '"' && raw.back() == '"') || (raw.front() == '`' && raw.back() == '`') ||
         (raw.front() == '\'' && raw.back() == '\''))) {
      const char q = raw.front();
      std::string out;
      out.reserve(raw.size() - 2U);
      for (std::size_t i = 1U; i + 1U < raw.size(); ++i) {
        if (raw[i] == q && i + 2U < raw.size() && raw[i + 1U] == q) {
          out.push_back(q);
          ++i;
        } else {
          out.push_back(raw[i]);
        }
      }
      return out;
    }
    if (raw.size() >= 2U && raw.front() == '[' && raw.back() == ']') {
      return std::string{raw.substr(1U, raw.size() - 2U)};
    }
    return std::string{raw};
  };

  struct ResolvedDmlTarget {
    std::string table_name{};
    std::string db_name{"main"};
    const CatalogTable* catalog_table = nullptr;
    std::shared_ptr<VirtualTable> vtab{};
    bool qualified_schema = false;
  };

  const auto resolve_target = [&](const QualifiedName& qname) -> ResolvedDmlTarget {
    ResolvedDmlTarget res{};
    if (qname.parts.empty()) {
      return res;
    }
    const std::string raw_tbl = unquote(qname.parts.back());
    res.table_name = raw_tbl;
    const VirtualTableRegistry* vreg = registrations != nullptr
                                           ? registrations->virtual_table_registry()
                                           : &CoreVirtualTableRegistry();

    if (qname.parts.size() == 2U) {
      res.qualified_schema = true;
      const std::string raw_db = unquote(qname.parts[0]);
      res.db_name = raw_db;
      if (const auto db_idx = catalog->FindSchemaDatabaseIndex(raw_db); db_idx.has_value()) {
        res.db_name = SchemaNameForDatabaseIndex(*catalog, *db_idx);
        if (const auto tid = catalog->FindTable(raw_tbl, *db_idx); tid.has_value()) {
          res.catalog_table = &catalog->table(*tid);
          res.table_name = res.catalog_table->name;
          return res;
        }
        if (*db_idx == kTempDatabaseIndex) {
          if (const auto vid = catalog->FindView(raw_tbl, SchemaScope::Temp); vid.has_value()) {
            res.table_name = catalog->view(*vid).name;
            return res;
          }
        } else if (*db_idx == kMainDatabaseIndex) {
          if (const auto vid = catalog->FindView(raw_tbl, SchemaScope::Main); vid.has_value()) {
            res.table_name = catalog->view(*vid).name;
            return res;
          }
          if (const auto vtid = catalog->FindVirtualTable(raw_tbl); vtid.has_value()) {
            res.table_name = catalog->virtual_table(*vtid).name;
            res.vtab = vreg->FindConnectedTable(res.table_name);
            return res;
          }
        }
      }
      return res;
    }

    // Unqualified target: resolve canonical catalog name in SQLite lookup order
    // (temp -> main -> attached databases).
    if (const auto tid = catalog->FindTable(raw_tbl, kTempDatabaseIndex); tid.has_value()) {
      res.catalog_table = &catalog->table(*tid);
      res.table_name = res.catalog_table->name;
      res.db_name = "temp";
      return res;
    }
    if (const auto vid = catalog->FindView(raw_tbl, SchemaScope::Temp); vid.has_value()) {
      res.table_name = catalog->view(*vid).name;
      res.db_name = "temp";
      return res;
    }
    if (const auto tid = catalog->FindTable(raw_tbl, kMainDatabaseIndex); tid.has_value()) {
      res.catalog_table = &catalog->table(*tid);
      res.table_name = res.catalog_table->name;
      res.db_name = "main";
      return res;
    }
    if (const auto vid = catalog->FindView(raw_tbl, SchemaScope::Main); vid.has_value()) {
      res.table_name = catalog->view(*vid).name;
      res.db_name = "main";
      return res;
    }
    if (const auto vtid = catalog->FindVirtualTable(raw_tbl); vtid.has_value()) {
      res.table_name = catalog->virtual_table(*vtid).name;
      res.db_name = "main";
      res.vtab = vreg->FindConnectedTable(res.table_name);
      return res;
    }
    if (const auto tid = catalog->FindTable(raw_tbl); tid.has_value()) {
      res.catalog_table = &catalog->table(*tid);
      res.table_name = res.catalog_table->name;
      res.db_name = SchemaNameForDatabaseIndex(*catalog, res.catalog_table->database_index);
      return res;
    }
    return res;
  };

  const auto canonical_column_name = [&](const ResolvedDmlTarget& target,
                                         std::string_view raw_col) -> std::string {
    if (target.catalog_table != nullptr) {
      for (const CatalogColumn& col : target.catalog_table->columns) {
        if (CatalogNamesEqual(col.name, raw_col)) {
          return col.name;
        }
      }
      if (!target.catalog_table->without_rowid &&
          (CatalogNamesEqual(raw_col, "rowid") || CatalogNamesEqual(raw_col, "_rowid_") ||
           CatalogNamesEqual(raw_col, "oid"))) {
        if (target.catalog_table->rowid_alias.has_value()) {
          return target.catalog_table->columns[target.catalog_table->rowid_alias->value].name;
        }
        return "rowid";
      }
    } else if (target.vtab != nullptr) {
      const VirtualTableSchema& schema = target.vtab->schema();
      for (const auto& col : schema.columns) {
        if (CatalogNamesEqual(col.name, raw_col)) {
          return col.name;
        }
      }
      if (!schema.without_rowid &&
          (CatalogNamesEqual(raw_col, "rowid") || CatalogNamesEqual(raw_col, "_rowid_") ||
           CatalogNamesEqual(raw_col, "oid"))) {
        return "rowid";
      }
    }
    return std::string{raw_col};
  };

  const auto check_action = [&](int action, const char* arg1, const char* arg2,
                                const char* db_name) -> Result<AuthorizationOutcome> {
    if (!has_auth) {
      return AuthorizationOutcome::Allow;
    }
    const int rc = CallAuthorizer(authorizer, action, arg1, arg2, db_name, trigger_or_view);
    if (rc == kAuthOk) {
      return AuthorizationOutcome::Allow;
    }
    if (rc == kAuthIgnore) {
      return AuthorizationOutcome::IgnoreStatement;
    }
    return std::unexpected(ExtError(ErrorCode::Authorization, "not authorized"));
  };

  const auto qualified_from = [&](const ResolvedDmlTarget& target) -> std::string {
    if (!target.db_name.empty()) {
      return quote_ident(target.db_name) + "." + quote_ident(target.table_name);
    }
    return quote_ident(target.table_name);
  };

  // Compile-only probe for user-authored subclauses (VALUES, SELECT, WHERE, SET, UPSERT,
  // RETURNING) so authorizer & FunctionArg limits are enforced at Prepare() time even for 0-row /
  // non-conflicting statements or when the authorizer is cleared before Step().
  const auto probe_select_sql = [&](std::string_view probe_sql, const AuthorizeSelectOptions& opts,
                                    const TriggerBindContext* trig_ctx =
                                        nullptr) -> Result<AuthorizationOutcome> {
    if (!probe_subclauses) {
      return AuthorizationOutcome::Allow;
    }
    auto parsed = ParseOne(Utf8View{probe_sql});
    if (!parsed.has_value() || !parsed->tree.has_value()) {
      return AuthorizationOutcome::Allow;
    }
    auto bound = BindStatement(std::move(*parsed->tree), catalog, BindEnvOrCore(registrations),
                               BindOptions{}, trig_ctx);
    if (!bound.has_value()) {
      return AuthorizationOutcome::Allow;
    }
    if (limits != nullptr) {
      if (auto lim = ValidateStatementLimits(*limits, *bound); !lim.has_value()) {
        return std::unexpected(std::move(lim.error()));
      }
    }
    if (has_auth) {
      return AuthorizeBoundStatement(authorizer, *bound, *catalog, opts);
    }
    return AuthorizationOutcome::Allow;
  };

  const auto probe_returning =
      [&](const std::optional<WithClause>& with_clause, std::span<const ResultColumn> returning,
          const ResolvedDmlTarget& target) -> Result<AuthorizationOutcome> {
    if (!probe_subclauses || returning.empty()) {
      return AuthorizationOutcome::Allow;
    }
    std::string sql;
    if (with_clause.has_value()) {
      sql.append(slice_span(with_clause->span));
      sql.push_back(' ');
    }
    sql.append("SELECT ");
    for (std::size_t i = 0U; i < returning.size(); ++i) {
      if (i > 0U) {
        sql.append(", ");
      }
      sql.append(slice_span(returning[i].span));
    }
    sql.append(" FROM ");
    sql.append(qualified_from(target));
    return probe_select_sql(sql, AuthorizeSelectOptions{.emit_select_action = false,
                                                        .skip_table_only_read_check = true,
                                                        .trigger_or_view = trigger_or_view});
  };

  const auto append_update_assign_exprs = [&](std::string& sql,
                                              std::span<const UpdateAssignment> assigns) {
    bool first = true;
    const auto push_e = [&](std::string_view text) {
      if (!first) {
        sql.append(", ");
      }
      first = false;
      sql.push_back('(');
      sql.append(text);
      sql.push_back(')');
    };
    for (const UpdateAssignment& a : assigns) {
      if (!a.tuple_expressions.empty()) {
        for (const ExpressionId eid : a.tuple_expressions) {
          push_e(slice_span(tree.expression(eid).span));
        }
      } else if (a.is_column_list() && a.columns.size() > 1U) {
        ExpressionId cur = a.expression;
        while (const auto* p =
                   std::get_if<ParenthesizedExpression>(&tree.expression(cur).payload)) {
          cur = p->inner;
        }
        if (const auto* sq = std::get_if<SubqueryExpression>(&tree.expression(cur).payload)) {
          push_e("EXISTS (" + std::string{slice_span(tree.select_query(sq->query).span)} + ")");
        } else {
          push_e(slice_span(tree.expression(a.expression).span));
        }
      } else {
        push_e(slice_span(tree.expression(a.expression).span));
      }
    }
  };
  if (const auto* ins = std::get_if<InsertStatement>(&tree.statement()); ins != nullptr) {
    const ResolvedDmlTarget target = resolve_target(ins->table);
    auto top =
        check_action(kAuthInsert, target.table_name.c_str(), nullptr, target.db_name.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    for (const UpsertClause& upsert : ins->upserts) {
      if (!upsert.is_do_update) {
        continue;
      }
      for (const UpdateAssignment& assign : upsert.update_assignments) {
        for (std::size_t ci = 0U; ci < assign.column_count(); ++ci) {
          const std::string col_name =
              canonical_column_name(target, unquote(assign.column_span(ci)));
          auto rc = check_action(kAuthUpdate, target.table_name.c_str(), col_name.c_str(),
                                 target.db_name.c_str());
          if (!rc.has_value()) {
            return rc;
          }
        }
      }
    }
    if (probe_subclauses) {
      if (const auto* vals = std::get_if<InsertValuesSource>(&ins->source); vals != nullptr) {
        std::string sql;
        if (ins->with_clause.has_value()) {
          sql.append(slice_span(ins->with_clause->span));
          sql.push_back(' ');
        }
        sql.append(slice_span(vals->span));
        auto sub =
            probe_select_sql(sql, AuthorizeSelectOptions{.emit_select_action = false,
                                                         .trigger_or_view = trigger_or_view});
        if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
          return sub;
        }
      } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins->source); sel != nullptr) {
        std::string sql;
        if (ins->with_clause.has_value()) {
          sql.append(slice_span(ins->with_clause->span));
          sql.push_back(' ');
        }
        sql.append(slice_span(tree.select_query(sel->query).span));
        auto sub = probe_select_sql(
            sql,
            AuthorizeSelectOptions{.emit_select_action = true, .trigger_or_view = trigger_or_view});
        if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
          return sub;
        }
      }
      for (const UpsertClause& upsert : ins->upserts) {
        if (!upsert.is_do_update || upsert.update_assignments.empty()) {
          continue;
        }
        TriggerRowValues dummy_excl{};
        if (target.catalog_table != nullptr) {
          dummy_excl.has_rowid = !target.catalog_table->without_rowid;
          dummy_excl.column_names.reserve(target.catalog_table->columns.size());
          for (const CatalogColumn& c : target.catalog_table->columns) {
            dummy_excl.column_names.push_back(c.name);
          }
          dummy_excl.values.resize(dummy_excl.column_names.size());
        }
        const TriggerBindContext excl_ctx{
            .excluded_row = target.catalog_table != nullptr ? &dummy_excl : nullptr,
        };
        std::string sql;
        if (ins->with_clause.has_value()) {
          sql.append(slice_span(ins->with_clause->span)).push_back(' ');
        }
        sql.append("SELECT ");
        append_update_assign_exprs(sql, upsert.update_assignments);
        sql.append(" FROM ").append(qualified_from(target));
        if (ins->alias.has_value()) {
          sql.append(" AS ").append(quote_ident(unquote(*ins->alias)));
        }
        if (const auto update_where = upsert.update_where; update_where.has_value()) {
          sql.append(" WHERE ").append(slice_span(tree.expression(*update_where).span));
        }
        auto sub = probe_select_sql(sql,
                                    AuthorizeSelectOptions{.emit_select_action = false,
                                                           .skip_table_only_read_check = true,
                                                           .trigger_or_view = trigger_or_view},
                                    &excl_ctx);
        if (!sub.has_value()) {
          return sub;
        }
      }
      if (auto ret = probe_returning(ins->with_clause, ins->returning, target); !ret.has_value()) {
        return ret;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* del = std::get_if<DeleteStatement>(&tree.statement()); del != nullptr) {
    const ResolvedDmlTarget target = resolve_target(del->table);
    auto top =
        check_action(kAuthDelete, target.table_name.c_str(), nullptr, target.db_name.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::IgnoreStatement) {
      return top;
    }
    if (probe_subclauses) {
      if (del->where.has_value() || del->with_clause.has_value()) {
        std::string sql;
        if (del->with_clause.has_value()) {
          sql.append(slice_span(del->with_clause->span)).push_back(' ');
        }
        sql.append("SELECT 1 FROM ").append(qualified_from(target));
        if (del->alias.has_value()) {
          sql.append(" AS ").append(quote_ident(unquote(*del->alias)));
        }
        if (del->where.has_value()) {
          sql.append(" WHERE ").append(slice_span(tree.expression(*del->where).span));
        }
        auto sub =
            probe_select_sql(sql, AuthorizeSelectOptions{.emit_select_action = false,
                                                         .skip_table_only_read_check = true,
                                                         .trigger_or_view = trigger_or_view});
        if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
          return sub;
        }
      }
      if (auto ret = probe_returning(del->with_clause, del->returning, target); !ret.has_value()) {
        return ret;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  if (const auto* upd = std::get_if<UpdateStatement>(&tree.statement()); upd != nullptr) {
    const ResolvedDmlTarget target = resolve_target(upd->table);
    bool all_ignored = !upd->assignments.empty();
    for (const UpdateAssignment& assign : upd->assignments) {
      for (std::size_t ci = 0U; ci < assign.column_count(); ++ci) {
        const std::string col_name = canonical_column_name(target, unquote(assign.column_span(ci)));
        auto rc = check_action(kAuthUpdate, target.table_name.c_str(), col_name.c_str(),
                               target.db_name.c_str());
        if (!rc.has_value()) {
          return rc;
        }
        if (*rc != AuthorizationOutcome::IgnoreStatement) {
          all_ignored = false;
        }
      }
    }
    if (all_ignored) {
      return AuthorizationOutcome::IgnoreStatement;
    }
    if (probe_subclauses) {
      std::string sql;
      if (upd->with_clause.has_value()) {
        sql.append(slice_span(upd->with_clause->span));
        sql.push_back(' ');
      }
      sql.append("SELECT ");
      append_update_assign_exprs(sql, upd->assignments);
      std::string target_from = qualified_from(target);
      if (upd->alias.has_value()) {
        target_from.append(" AS ").append(quote_ident(unquote(*upd->alias)));
      }
      sql.append(" FROM ");
      const bool target_last = upd->from.size() > 1U && upd->from_span.has_value();
      if (target_last) {
        sql.append(slice_span(*upd->from_span)).append(", ").append(target_from);
      } else {
        sql.append(target_from);
        if (!upd->from.empty() && upd->from_span.has_value()) {
          sql.append(", ").append(slice_span(*upd->from_span));
        }
      }
      if (upd->where.has_value()) {
        sql.append(" WHERE ").append(slice_span(tree.expression(*upd->where).span));
      }
      auto sub = probe_select_sql(
          sql, AuthorizeSelectOptions{.emit_select_action = false,
                                      .skip_table_only_read_check = true,
                                      .skip_last_root_source_table_only_read = target_last,
                                      .trigger_or_view = trigger_or_view});
      if (!sub.has_value() || *sub == AuthorizationOutcome::IgnoreStatement) {
        return sub;
      }
      if (auto ret = probe_returning(upd->with_clause, upd->returning, target); !ret.has_value()) {
        return ret;
      }
    }
    return AuthorizationOutcome::Allow;
  }
  return AuthorizationOutcome::Allow;
}

Status ValidateParameterCountLimit(const SessionLimitsState& limits, std::size_t parameter_count) {
  const int var_limit = limits.Get(WriteSession::LimitId::VariableNumber);
  if (var_limit >= 0 && std::cmp_greater(parameter_count, var_limit)) {
    return std::unexpected(ExtError(ErrorCode::Generic, "too many SQL variables"));
  }
  return {};
}

Status ValidateStatementLimits(const SessionLimitsState& limits, const BoundStatement& statement) {
  const int var_limit = limits.Get(WriteSession::LimitId::VariableNumber);
  const int fn_arg_limit = limits.Get(WriteSession::LimitId::FunctionArg);
  const auto check_exprs = [&](std::span<const BoundExpression> exprs,
                               std::span<const BoundScalarFunction> fns) -> Status {
    if (fn_arg_limit < 0) {
      return {};
    }
    const auto max_args = static_cast<std::size_t>(fn_arg_limit);
    for (const BoundExpression& expr : exprs) {
      if (const auto* call = std::get_if<BoundScalarCallExpression>(&expr.payload);
          call != nullptr && call->arguments.size() > max_args) {
        const std::string name = call->function.value() < fns.size()
                                     ? fns[call->function.value()].name
                                     : std::string{"function"};
        return std::unexpected(
            ExtError(ErrorCode::Generic, "too many arguments on function " + name));
      }
      if (const auto* coal = std::get_if<BoundCoalesceExpression>(&expr.payload);
          coal != nullptr && coal->arguments.size() > max_args) {
        return std::unexpected(
            ExtError(ErrorCode::Generic, "too many arguments on function coalesce"));
      }
      if (const auto* cond = std::get_if<BoundConditionalExpression>(&expr.payload);
          cond != nullptr && cond->arguments.size() > max_args) {
        return std::unexpected(ExtError(ErrorCode::Generic, "too many arguments on function iif"));
      }
    }
    return {};
  };
  const auto check_select = [&](const BoundSelect& sel) -> Status {
    if (var_limit >= 0 && sel.parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::Generic, "too many SQL variables"));
    }
    if (auto st = check_exprs(sel.expressions(), sel.functions()); !st.has_value()) {
      return st;
    }
    if (fn_arg_limit >= 0) {
      const auto max_args = static_cast<std::size_t>(fn_arg_limit);
      const auto agg_fns = sel.aggregate_functions();
      for (const BoundAggregateInvocation& inv : sel.aggregate_invocations()) {
        if (inv.arguments.size() > max_args) {
          const std::string name = inv.function.value() < agg_fns.size()
                                       ? agg_fns[inv.function.value()].name
                                       : std::string{"aggregate"};
          return std::unexpected(
              ExtError(ErrorCode::Generic, "too many arguments on function " + name));
        }
      }
    }
    return {};
  };
  if (const auto* sel = std::get_if<BoundSelect>(&statement); sel != nullptr) {
    return check_select(*sel);
  }
  if (const auto* ins = std::get_if<BoundInsert>(&statement); ins != nullptr) {
    if (var_limit >= 0 && ins->parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::Generic, "too many SQL variables"));
    }
    if (auto st = check_exprs(ins->expressions(), ins->functions()); !st.has_value()) {
      return st;
    }
    if (ins->query_owner() != nullptr) {
      return check_select(*ins->query_owner());
    }
  } else if (const auto* upd = std::get_if<BoundUpdate>(&statement); upd != nullptr) {
    if (var_limit >= 0 && upd->parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::Generic, "too many SQL variables"));
    }
    if (auto st = check_exprs(upd->expressions(), upd->functions()); !st.has_value()) {
      return st;
    }
    if (upd->query_owner() != nullptr) {
      return check_select(*upd->query_owner());
    }
  } else if (const auto* del = std::get_if<BoundDelete>(&statement); del != nullptr) {
    if (var_limit >= 0 && del->parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::Generic, "too many SQL variables"));
    }
    if (auto st = check_exprs(del->expressions(), del->functions()); !st.has_value()) {
      return st;
    }
    if (del->query_owner() != nullptr) {
      return check_select(*del->query_owner());
    }
  } else if (const auto* ctas = std::get_if<BoundCreateTableAsSelect>(&statement);
             ctas != nullptr && ctas->query.has_value()) {
    return check_select(*ctas->query);
  } else if (const auto* att = std::get_if<BoundAttachDatabase>(&statement);
             att != nullptr && att->path_query.has_value()) {
    return check_select(*att->path_query);
  } else if (const auto* vac = std::get_if<BoundVacuum>(&statement);
             vac != nullptr && vac->into_path_query.has_value()) {
    return check_select(*vac->into_path_query);
  }
  return {};
}

Status CheckNonVmProgressHook(const VmProgressHandler& handler) {
  const auto cb = handler.callback;
  void* const ud = handler.user_data;
  if (cb != nullptr && handler.interval > 0U) {
    if (cb(ud) != 0) {
      return std::unexpected(ExtError(ErrorCode::Interrupted, "interrupted"));
    }
  }
  return {};
}

Status InvokeCommitHookIfSet(const SessionTransactionHooks& hooks) {
  const auto cb = hooks.commit_callback;
  void* const ud = hooks.commit_user_data;
  if (cb != nullptr && cb(ud) != 0) {
    return std::unexpected(ExtError(ErrorCode::Constraint, "constraint failed"));
  }
  return {};
}

void InvokeRollbackHookIfSet(const SessionTransactionHooks& hooks) noexcept {
  const auto cb = hooks.rollback_callback;
  void* const ud = hooks.rollback_user_data;
  if (cb != nullptr) {
    cb(ud);
  }
}

void InvokeWalHookIfSet(const SessionTransactionHooks& hooks, const char* schema,
                        int page_count) noexcept {
  const auto cb = hooks.wal_callback;
  void* const ud = hooks.wal_user_data;
  if (cb != nullptr) {
    [[maybe_unused]] const int rc = cb(ud, schema != nullptr ? schema : "main", page_count);
  }
}

}  // namespace session_detail

int WriteSession::Limit(LimitId id, int new_value) noexcept {
  if (!valid()) {
    return -1;
  }
  const auto idx = static_cast<int>(id);
  if (idx < 0 || std::cmp_greater_equal(idx, session_detail::SessionLimitsState::kCount)) {
    return -1;
  }
  const auto slot = static_cast<std::size_t>(idx);
  const int old_value = state_->limits.values[slot];
  if (new_value >= 0) {
    const int clamped = std::min(new_value, session_detail::SessionLimitsState::kMaximums[slot]);
    state_->limits.values[slot] = clamped;
    if (id == LimitId::Length || id == LimitId::SqlLength || id == LimitId::VariableNumber ||
        id == LimitId::FunctionArg) {
      state_->prepared_cache.Clear();
    }
  }
  return old_value;
}

void WriteSession::SetProgressHandler(std::uint32_t interval, ProgressCallback callback,
                                      void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  if (interval == 0U || callback == nullptr) {
    state_->progress_handler = VmProgressHandler{};
  } else {
    state_->progress_handler = VmProgressHandler{
        .callback = callback,
        .user_data = user_data,
        .interval = interval,
    };
  }
}

void WriteSession::SetAuthorizer(AuthorizerCallback callback, void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->authorizer = session_detail::SessionAuthorizerState{
      .callback = callback,
      .user_data = callback != nullptr ? user_data : nullptr,
  };
  state_->prepared_cache.Clear();
}

void WriteSession::SetCommitHook(CommitHookCallback callback, void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->tx_hooks.commit_callback = callback;
  state_->tx_hooks.commit_user_data = callback != nullptr ? user_data : nullptr;
}

void WriteSession::SetRollbackHook(RollbackHookCallback callback, void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->tx_hooks.rollback_callback = callback;
  state_->tx_hooks.rollback_user_data = callback != nullptr ? user_data : nullptr;
}

void WriteSession::SetUpdateHook(UpdateHookCallback callback, void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->tx_hooks.update_hook.callback = callback;
  state_->tx_hooks.update_hook.user_data = callback != nullptr ? user_data : nullptr;
}

void WriteSession::SetWalHook(WalHookCallback callback, void* user_data) noexcept {
  if (!valid()) {
    return;
  }
  state_->tx_hooks.wal_callback = callback;
  state_->tx_hooks.wal_user_data = callback != nullptr ? user_data : nullptr;
}

bool WriteSession::HasSchema(std::string_view schema) const noexcept {
  if (!valid()) {
    return false;
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main") || CatalogNamesEqual(schema, "temp")) {
    return true;
  }
  return state_->attached_dbs.FindBySchemaName(schema) != nullptr;
}

std::optional<const char*> WriteSession::SchemaFilePath(std::string_view schema) const noexcept {
  if (!valid()) {
    return std::nullopt;
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return state_->in_memory ? "" : state_->display_path.c_str();
  }
  if (CatalogNamesEqual(schema, "temp")) {
    return "";
  }
  if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return slot->in_memory ? "" : slot->file_path.c_str();
  }
  return std::nullopt;
}

int WriteSession::SchemaReadOnly(std::string_view schema) const noexcept {
  if (!valid()) {
    return -1;
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return state_->read_only ? 1 : 0;
  }
  if (CatalogNamesEqual(schema, "temp")) {
    return 0;
  }
  if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return slot->read_only ? 1 : 0;
  }
  return -1;
}

WriteSession::DatabaseVersionStamp WriteSession::DatabaseChangeStamp(
    std::string_view schema) const noexcept {
  if (!valid()) {
    return {};
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return DatabaseVersionStamp{
        .mutation_generation = state_->mutation_generation,
        .data_version = state_->pager != nullptr ? state_->pager->data_version() : 0U,
    };
  }
  if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return DatabaseVersionStamp{
        .mutation_generation = state_->mutation_generation,
        .data_version = slot->pager != nullptr ? slot->pager->data_version() : 0U,
    };
  }
  return DatabaseVersionStamp{.mutation_generation = state_->mutation_generation};
}

std::optional<WriteSession::State::TargetDatabaseHandle> WriteSession::State::ResolveTargetSchema(
    std::string_view schema) {
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return TargetDatabaseHandle{
        .database = database,
        .pager = pager,
        .coordinator = &coordinator,
        .database_index = kMainDatabaseIndex,
        .read_only = read_only,
        .is_main = true,
    };
  }
  if (CatalogNamesEqual(schema, "temp")) {
    if (!attached_dbs.has_temp_database()) {
      if (const auto st = EnsureTempDatabase(); !st.has_value()) {
        return std::nullopt;
      }
    }
    if (auto* slot = attached_dbs.FindSlot(kTempDatabaseIndex); slot != nullptr) {
      return TargetDatabaseHandle{
          .database = slot->database,
          .pager = slot->pager,
          .coordinator = &slot->coordinator,
          .database_index = kTempDatabaseIndex,
          .read_only = slot->read_only,
          .is_main = false,
      };
    }
    return std::nullopt;
  }
  if (auto* slot = attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return TargetDatabaseHandle{
        .database = slot->database,
        .pager = slot->pager,
        .coordinator = &slot->coordinator,
        .database_index = slot->database_index,
        .read_only = slot->read_only,
        .is_main = false,
    };
  }
  return std::nullopt;
}

Result<WriteSession::CapturedDatabaseImage> WriteSession::SerializeDatabase(
    std::string_view schema) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    const std::uint32_t page_count = target->pager->page_count();
    const auto page_size = static_cast<std::uint32_t>(target->pager->page_size().value());
    CapturedDatabaseImage result{
        .bytes = {},
        .page_size = page_size,
        .page_count = page_count,
    };
    if (page_count == 0U) {
      if (auto ok = stmt->Succeed(); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      return result;
    }
    const std::uint64_t total_bytes_u64 =
        static_cast<std::uint64_t>(page_count) * static_cast<std::uint64_t>(page_size);
    if (total_bytes_u64 > std::numeric_limits<std::size_t>::max()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::TooLarge);
      return std::unexpected(ExtError(ErrorCode::TooLarge, "serialized database is too large"));
    }
    ByteBuffer out{ByteCount{static_cast<std::size_t>(total_bytes_u64)}};
    for (std::uint32_t p = 1U; p <= page_count; ++p) {
      auto pin = target->pager->ReadPage(PageNumber{p});
      if (!pin.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
        return std::unexpected(std::move(pin.error()));
      }
      const ByteView view = pin->frame().bytes();
      if (view.size() != page_size) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Corruption);
        return std::unexpected(ExtError(ErrorCode::Corruption, "short page during serialize"));
      }
      const std::size_t offset = static_cast<std::size_t>(p - 1U) * page_size;
      std::memcpy(out.mutable_view().data() + offset, view.data(), page_size);
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    result.bytes = std::move(out);
    return result;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::DeserializeDatabase(std::string_view schema, ByteView image, bool read_only,
                                         std::optional<std::uint64_t> max_bytes) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!schema.empty() && !CatalogNamesEqual(schema, "main")) {
      return std::unexpected(
          ExtError(ErrorCode::Generic, "deserialize is only supported for the main database"));
    }
    if (state_->coordinator.statement_active() || !state_->coordinator.autocommit()) {
      return std::unexpected(ExtError(
          ErrorCode::Busy, "cannot deserialize while a transaction or statement is active"));
    }

    static constexpr std::array<char, 16> kSqliteHeaderMagic = {
        'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f', 'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};
    const bool obviously_corrupt =
        !image.empty() &&
        (image.size() < 100U ||
         std::memcmp(image.data(), kSqliteHeaderMagic.data(), kSqliteHeaderMagic.size()) != 0);

    auto new_vfs = std::make_unique<MemoryVfs>();
    {
      auto file = new_vfs->Open(":memory:", FileOpenOptions{
                                                .kind = FileKind::MainDatabase,
                                                .access = FileAccessMode::ReadWrite,
                                                .create = true,
                                            });
      if (!file.has_value()) {
        return std::unexpected(std::move(file.error()));
      }
      if (!image.empty() && !obviously_corrupt) {
        if (auto written = file->file->WriteAt(image, FileOffset{0U}); !written.has_value()) {
          return std::unexpected(std::move(written.error()));
        }
      }
    }

    std::optional<Error> deferred_corrupt_error;
    if (obviously_corrupt) {
      deferred_corrupt_error = ExtError(ErrorCode::NotDatabase, "file is not a database");
    }
    Result<std::unique_ptr<BtreeDatabase>> new_db =
        std::unexpected(ExtError(ErrorCode::Internal, "uninitialized"));
    const auto open_memory_db = [&](MemoryVfs& vfs_ref,
                                    bool ro) -> Result<std::unique_ptr<BtreeDatabase>> {
      if (ro) {
        return BtreeDatabase::Open(vfs_ref, ":memory:", PagerOptions{.exclusive_in_memory = true});
      }
      RollbackJournalOptions journal_options;
      journal_options.statement_journal_spill_threshold = std::nullopt;
      return BtreeDatabase::OpenWritable(vfs_ref, ":memory:",
                                         WritablePagerOptions{
                                             .pager = {.exclusive_in_memory = true},
                                             .journal = journal_options,
                                             .create_if_missing = true,
                                         });
    };

    new_db = open_memory_db(*new_vfs, read_only);
    if (!new_db.has_value()) {
      if (new_db.error().code() == ErrorCode::NotDatabase ||
          new_db.error().code() == ErrorCode::Corruption ||
          new_db.error().code() == ErrorCode::Format) {
        // Defer corrupt-image detection during deserialize until the first SQL query.
        deferred_corrupt_error = ExtError(ErrorCode::NotDatabase, "file is not a database");
        new_vfs = std::make_unique<MemoryVfs>();
        {
          auto file = new_vfs->Open(":memory:", FileOpenOptions{
                                                    .kind = FileKind::MainDatabase,
                                                    .access = FileAccessMode::ReadWrite,
                                                    .create = true,
                                                });
          if (!file.has_value()) {
            return std::unexpected(std::move(file.error()));
          }
        }
        new_db = open_memory_db(*new_vfs, read_only);
      }
      if (!new_db.has_value()) {
        return std::unexpected(std::move(new_db.error()));
      }
    }

    BtreeDatabase* const db_identity = new_db->get();
    TemporaryStorageOptions temp_opts;
    temp_opts.mode = TemporaryStoreMode::Memory;
    auto new_temp_storage =
        TemporaryStorageFactory::Create(*new_vfs, db_identity->pager(), temp_opts);
    if (!new_temp_storage.has_value()) {
      return std::unexpected(std::move(new_temp_storage.error()));
    }
    auto new_coord = read_only ? TransactionCoordinator::OpenReadOnly(std::move(*new_db))
                               : TransactionCoordinator::Open(std::move(*new_db));
    if (!new_coord.has_value()) {
      return std::unexpected(std::move(new_coord.error()));
    }

    if (!read_only && max_bytes.has_value()) {
      new_vfs->SetMainDatabaseMaxBytes(max_bytes);
    }

    // Swap out coordinator and temporary storage before replacing VFS so old handles close first.
    const std::uint32_t prev_auto_checkpoint = state_->coordinator.wal_auto_checkpoint();
    state_->prepared_cache.Clear();
    [[maybe_unused]] const Status cleaned = state_->CleanupPreparation();
    [[maybe_unused]] const Status cleared_vtabs =
        state_->registrations.ClearConnectedVirtualTables();
    state_->catalog.reset();
    state_->catalog_initialized = false;
    state_->coordinator.SetInterruptFlag(nullptr);
    state_->coordinator = std::move(*new_coord);
    state_->temporary_storage = std::move(*new_temp_storage);
    state_->vfs = std::move(new_vfs);
    state_->database = db_identity;
    state_->pager = &db_identity->pager();
    state_->coordinator.SetInterruptFlag(&state_->interrupted);
    if (state_->custom_busy_handler) {
      state_->coordinator.SetBusyHandler(state_->custom_busy_handler);
    } else if (state_->busy_timeout_ms > 0) {
      state_->coordinator.SetBusyTimeout(std::chrono::milliseconds{state_->busy_timeout_ms});
    }
    state_->coordinator.SetWalAutoCheckpoint(prev_auto_checkpoint);
    state_->in_memory = true;
    state_->read_only = read_only;
    state_->display_path.clear();
    state_->pending_deserialized_error = std::move(deferred_corrupt_error);
    ++state_->catalog_generation;
    state_->expired_catalog_generation = state_->catalog_generation;
    ++state_->mutation_generation;
    ++state_->blob_invalidation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::pair<std::uint32_t, std::uint32_t>> WriteSession::DatabasePageGeometry(
    std::string_view schema) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    const auto page_size = static_cast<std::uint32_t>(target->pager->page_size().value());
    const std::uint32_t page_count = target->pager->page_count();
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    return std::make_pair(page_size, page_count);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ByteBuffer> WriteSession::ReadDatabasePage(std::string_view schema,
                                                  std::uint32_t page_number) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (page_number == 0U) {
      return std::unexpected(ExtError(ErrorCode::OutOfRange, "page number must be >= 1"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    ByteBuffer copy{};
    {
      auto pin = target->pager->ReadPage(PageNumber{page_number});
      if (!pin.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
        return std::unexpected(std::move(pin.error()));
      }
      copy = ByteBuffer::CopyOf(pin->frame().bytes());
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    return copy;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::ReplaceDatabaseFromPages(std::string_view schema,
                                              std::span<const ByteView> pages,
                                              std::uint32_t page_size) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::Generic, "unknown database"));
    }
    if (target->read_only) {
      return std::unexpected(ExtError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }
    if (!target->coordinator->autocommit() || target->coordinator->statement_active()) {
      return std::unexpected(
          ExtError(ErrorCode::Generic, "cannot backup into a database with an open transaction"));
    }
    if (pages.empty() && target->is_main && state_->in_memory) {
      return DeserializeDatabase("main", ByteView{}, false);
    }

    // If the target is empty with a different page size, configure its empty page size first.
    if (!pages.empty() && target->pager->page_size().value() != page_size) {
      if (target->is_main && state_->in_memory) {
        ByteBuffer flat{ByteCount{pages.size() * page_size}};
        for (std::size_t i = 0U; i < pages.size(); ++i) {
          if (pages[i].size() != page_size) {
            return std::unexpected(ExtError(ErrorCode::Misuse, "mismatched page buffer size"));
          }
          std::memcpy(flat.mutable_view().data() + (i * page_size), pages[i].data(), page_size);
        }
        return DeserializeDatabase("main", flat.view(), false);
      }
      if (auto set_ps = target->pager->SetEmptyDatabasePageSize(ByteCount{page_size});
          !set_ps.has_value()) {
        return std::unexpected(std::move(set_ps.error()));
      }
    }

    auto stmt = target->coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Write,
        .rollback = StatementRollbackMode::TransactionScope,
        .uses_statement_journal = false,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Internal);
      return std::unexpected(ExtError(ErrorCode::Internal, "backup requires a transaction writer"));
    }
    std::vector<ByteBuffer> owned_empty_page;
    std::vector<ByteView> empty_page_views;
    if (pages.empty()) {
      if (target->pager->page_count() == 0U) {
        if (auto committed = stmt->Succeed(); !committed.has_value()) {
          return std::unexpected(std::move(committed.error()));
        }
        return {};
      }
      // Replace non-empty on-disk/attached destination with a valid 1-page empty SQLite database
      // of the target's page size so previous destination tables are cleared cleanly.
      const auto target_ps = static_cast<std::uint32_t>(target->pager->page_size().value());
      MemoryVfs scratch_vfs;
      RollbackJournalOptions j_opts;
      j_opts.statement_journal_spill_threshold = std::nullopt;
      auto scratch_db = BtreeDatabase::OpenWritable(scratch_vfs, ":memory:",
                                                    WritablePagerOptions{
                                                        .pager = {.exclusive_in_memory = true},
                                                        .journal = j_opts,
                                                        .create_if_missing = true,
                                                    });
      if (!scratch_db.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(scratch_db.error().code());
        return std::unexpected(std::move(scratch_db.error()));
      }
      BtreeDatabase* const scratch_db_ptr = scratch_db->get();
      if (auto set_ps = scratch_db_ptr->pager().SetEmptyDatabasePageSize(ByteCount{target_ps});
          !set_ps.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(set_ps.error().code());
        return std::unexpected(std::move(set_ps.error()));
      }
      auto scratch_coord = TransactionCoordinator::Open(std::move(*scratch_db));
      if (!scratch_coord.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(scratch_coord.error().code());
        return std::unexpected(std::move(scratch_coord.error()));
      }
      {
        auto init_stmt = scratch_coord->BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::TransactionScope,
            .uses_statement_journal = false,
            .read_only = false,
        });
        if (!init_stmt.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(init_stmt.error().code());
          return std::unexpected(std::move(init_stmt.error()));
        }
        if (auto init = init_stmt->writer()->InitializeDatabase(); !init.has_value()) {
          [[maybe_unused]] const Status srb = init_stmt->Rollback(init.error().code());
          [[maybe_unused]] const Status rb = stmt->Rollback(init.error().code());
          return std::unexpected(std::move(init.error()));
        }
        if (auto ok = init_stmt->Succeed(); !ok.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(ok.error().code());
          return std::unexpected(std::move(ok.error()));
        }
      }
      {
        auto read_stmt = scratch_coord->BeginStatement(
            TransactionStatementOptions{.access = StatementAccess::Read});
        if (!read_stmt.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(read_stmt.error().code());
          return std::unexpected(std::move(read_stmt.error()));
        }
        {
          auto pin = scratch_db_ptr->pager().ReadPage(PageNumber{1U});
          if (!pin.has_value()) {
            [[maybe_unused]] const Status srb = read_stmt->Rollback(pin.error().code());
            [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
            return std::unexpected(std::move(pin.error()));
          }
          owned_empty_page.push_back(ByteBuffer::CopyOf(pin->frame().bytes()));
          empty_page_views.push_back(owned_empty_page.back().view());
        }
        if (auto ok = read_stmt->Succeed(); !ok.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(ok.error().code());
          return std::unexpected(std::move(ok.error()));
        }
      }
      pages = empty_page_views;
    }
    if (auto replaced = writer->ReplaceDatabasePages(pages); !replaced.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(replaced.error().code());
      return std::unexpected(std::move(replaced.error()));
    }
    if (auto committed = stmt->Succeed(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    state_->prepared_cache.Clear();
    state_->catalog_initialized = false;
    state_->pending_deserialized_error.reset();
    if (target->is_main) {
      [[maybe_unused]] const Status cleared_vtabs =
          state_->registrations.ClearConnectedVirtualTables();
    }
    ++state_->catalog_generation;
    state_->expired_catalog_generation = state_->catalog_generation;
    ++state_->mutation_generation;
    ++state_->blob_invalidation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
Result<WriteSession::BlobHandleState> WriteSession::OpenBlob(std::string_view schema,
                                                             std::string_view table,
                                                             std::string_view column,
                                                             std::int64_t rowid, bool writable) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    if (auto refreshed = state_->RefreshCatalog(); !refreshed.has_value()) {
      return std::unexpected(std::move(refreshed.error()));
    }
    if (state_->catalog == nullptr) {
      return std::unexpected(ExtError(ErrorCode::Internal, "catalog unavailable"));
    }
    const std::string_view eff_schema = schema.empty() ? "main" : schema;
    const auto target = state_->ResolveTargetSchema(eff_schema);
    if (!target.has_value()) {
      return std::unexpected(
          ExtError(ErrorCode::Generic,
                   "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    if (writable && target->read_only) {
      return std::unexpected(ExtError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }

    const auto found_table_id = state_->catalog->FindTable(table, target->database_index);
    if (!found_table_id.has_value()) {
      return std::unexpected(
          ExtError(ErrorCode::Generic,
                   "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    const CatalogTable& found_table = state_->catalog->table(*found_table_id);
    if (found_table.without_rowid) {
      return std::unexpected(
          ExtError(ErrorCode::Generic, "cannot open table without rowid: " + found_table.name));
    }

    std::optional<std::size_t> stored_slot;
    std::size_t stored_cursor = 0U;
    std::optional<ColumnId> found_col_id;
    const CatalogColumn* found_col = nullptr;
    for (std::size_t col_idx = 0U; col_idx < found_table.columns.size(); ++col_idx) {
      const CatalogColumn& col = found_table.columns[col_idx];
      const bool is_stored = !col.is_virtual();
      if (CatalogNamesEqual(col.name, column)) {
        if (col.is_generated()) {
          return std::unexpected(
              ExtError(ErrorCode::Generic, "cannot open generated column for incremental I/O"));
        }
        found_col = &col;
        found_col_id = ColumnId{static_cast<std::uint32_t>(col_idx)};
        stored_slot = stored_cursor;
        break;
      }
      if (is_stored) {
        ++stored_cursor;
      }
    }
    if (found_col == nullptr || !found_col_id.has_value() || !stored_slot.has_value()) {
      return std::unexpected(
          ExtError(ErrorCode::Generic, "no such column: \"" + std::string{column} + "\""));
    }
    if (writable && ColumnIsIndexed(*state_->catalog, *found_table_id, *found_col_id)) {
      return std::unexpected(
          ExtError(ErrorCode::Generic, "cannot open indexed column for writing"));
    }

    BlobHandleState handle{
        .schema = std::string{eff_schema},
        .table = found_table.name,
        .column = found_col->name,
        .database_index = target->database_index,
        .stored_slot = *stored_slot,
        .rowid = rowid,
        .table_root_page = found_table.root_page.value,
        .catalog_generation = state_->catalog_generation,
        .mutation_generation = state_->mutation_generation,
        .invalidation_generation = state_->blob_invalidation_generation,
        .data = {},
        .is_text = false,
        .writable = writable,
        .expired = false,
    };
    if (auto opened = ReopenBlob(handle, rowid); !opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    return handle;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool WriteSession::IsBlobValid(const BlobHandleState& blob) const noexcept {
  if (!valid() || blob.expired || blob.table_root_page < 2U) {
    return false;
  }
  if (!state_->catalog_initialized || blob.catalog_generation != state_->catalog_generation ||
      blob.catalog_generation <= state_->expired_catalog_generation ||
      blob.invalidation_generation != state_->blob_invalidation_generation ||
      state_->pending_deserialized_error.has_value()) {
    return false;
  }
  return true;
}

Status WriteSession::ReopenBlob(BlobHandleState& blob, std::int64_t rowid) {
  try {
    if (!valid()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!state_->catalog_initialized || blob.catalog_generation != state_->catalog_generation ||
        blob.catalog_generation <= state_->expired_catalog_generation ||
        blob.invalidation_generation != state_->blob_invalidation_generation ||
        state_->pending_deserialized_error.has_value()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value() || blob.table_root_page < 2U) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "blob handle expired"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(stmt.error()));
    }
    ByteBuffer payload_copy{};
    {
      auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
      if (!cursor.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
        blob.expired = true;
        return std::unexpected(std::move(cursor.error()));
      }
      auto found = cursor->Seek(rowid, BtreeSeekMode::Equal);
      if (!found.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(found.error().code());
        blob.expired = true;
        return std::unexpected(std::move(found.error()));
      }
      if (!*found) {
        cursor->Close();
        [[maybe_unused]] const Status ok = stmt->Succeed();
        blob.expired = true;
        return std::unexpected(
            ExtError(ErrorCode::Generic, "no such rowid: " + std::to_string(rowid)));
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
        blob.expired = true;
        return std::unexpected(std::move(payload.error()));
      }
      payload_copy = std::move(*payload);
    }
    auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
    if (!rec_opts.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
      blob.expired = true;
      return std::unexpected(std::move(rec_opts.error()));
    }
    auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
      blob.expired = true;
      return std::unexpected(std::move(decoded.error()));
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(ok.error()));
    }
    if (blob.stored_slot >= decoded->size()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Generic, "cannot open value of type null"));
    }
    const SqlValue& cell = (*decoded)[blob.stored_slot];
    if (cell.type() == SqlValueType::Blob) {
      const auto bv = cell.blob_value();
      blob.data = bv.has_value() ? ByteBuffer::CopyOf(*bv) : ByteBuffer{};
      blob.is_text = false;
    } else if (cell.type() == SqlValueType::Text) {
      const auto tv = cell.text_value();
      if (tv.has_value() && !tv->empty()) {
        blob.data = ByteBuffer::CopyOf(
            ByteView{reinterpret_cast<const std::byte*>(tv->bytes().data()), tv->bytes().size()});
      } else {
        blob.data = ByteBuffer{};
      }
      blob.is_text = true;
    } else {
      blob.expired = true;
      return std::unexpected(
          ExtError(ErrorCode::Generic,
                   "cannot open value of type " + std::string{SqlValueTypeName(cell.type())}));
    }
    blob.rowid = rowid;
    blob.mutation_generation = state_->mutation_generation;
    blob.invalidation_generation = state_->blob_invalidation_generation;
    blob.expired = false;
    return {};
  } catch (const std::bad_alloc&) {
    blob.expired = true;
    return std::unexpected(Error::OutOfMemory());
  }
}

namespace {

[[nodiscard]] bool IsTransientBlobError(ErrorCode code) noexcept {
  return code == ErrorCode::OutOfMemory || code == ErrorCode::Busy || code == ErrorCode::Locked ||
         code == ErrorCode::Io || code == ErrorCode::Interrupted;
}

template <typename SessionState>
[[nodiscard]] Status RefreshLiveBlobRow(SessionState& state, WriteSession::BlobHandleState& blob,
                                        std::size_t expected_len) {
  if (auto cleaned = state.CleanupPreparation(); !cleaned.has_value()) {
    return cleaned;
  }
  const auto target = state.ResolveTargetSchema(blob.schema);
  if (!target.has_value()) {
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "blob handle expired"));
  }
  auto stmt = target->coordinator->BeginStatement(
      TransactionStatementOptions{.access = StatementAccess::Read});
  if (!stmt.has_value()) {
    if (IsTransientBlobError(stmt.error().code())) {
      return std::unexpected(std::move(stmt.error()));
    }
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  ByteBuffer payload_copy{};
  {
    auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
    if (!cursor.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
      if (IsTransientBlobError(cursor.error().code())) {
        return std::unexpected(std::move(cursor.error()));
      }
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    auto found = cursor->Seek(blob.rowid, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(found.error().code());
      if (IsTransientBlobError(found.error().code())) {
        return std::unexpected(std::move(found.error()));
      }
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (!*found) {
      cursor->Close();
      [[maybe_unused]] const Status ok = stmt->Succeed();
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      cursor->Close();
      [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
      if (IsTransientBlobError(payload.error().code())) {
        return std::unexpected(std::move(payload.error()));
      }
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    payload_copy = std::move(*payload);
  }
  auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
  if (!rec_opts.has_value()) {
    [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
    if (IsTransientBlobError(rec_opts.error().code())) {
      return std::unexpected(std::move(rec_opts.error()));
    }
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
  if (!decoded.has_value()) {
    [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
    if (IsTransientBlobError(decoded.error().code())) {
      return std::unexpected(std::move(decoded.error()));
    }
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  if (auto ok = stmt->Succeed(); !ok.has_value()) {
    if (IsTransientBlobError(ok.error().code())) {
      return std::unexpected(std::move(ok.error()));
    }
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  if (blob.stored_slot >= decoded->size()) {
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  const SqlValue& cell = (*decoded)[blob.stored_slot];
  if (blob.is_text) {
    const auto tv = cell.text_value();
    if (!tv.has_value() || tv->bytes().size() != expected_len) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (expected_len > 0U) {
      std::memcpy(blob.data.mutable_view().data(), tv->bytes().data(), expected_len);
    }
  } else {
    const auto bv = cell.blob_value();
    if (!bv.has_value() || bv->size() != expected_len) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (expected_len > 0U) {
      std::memcpy(blob.data.mutable_view().data(), bv->data(), expected_len);
    }
  }
  blob.mutation_generation = state.mutation_generation;
  return {};
}

}  // namespace

Status WriteSession::ReadBlob(BlobHandleState& blob, std::size_t offset, MutableByteView dst) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!IsBlobValid(blob)) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    const std::size_t blob_len = blob.data.size().value();
    if (offset > blob_len || dst.size() > blob_len - offset) {
      return std::unexpected(ExtError(ErrorCode::Generic, "invalid offset or length"));
    }
    // Always refresh against live B-tree storage so external-connection writes, concurrent blob
    // handles, and SQL updates/deletes are observed accurately without stale cached reads.
    if (auto refreshed = RefreshLiveBlobRow(*state_, blob, blob_len); !refreshed.has_value()) {
      return refreshed;
    }
    if (!dst.empty()) {
      std::memcpy(dst.data(), blob.data.view().data() + offset, dst.size());
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::WriteBlob(BlobHandleState& blob, std::size_t offset, ByteView src) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!blob.writable) {
      return std::unexpected(ExtError(ErrorCode::ReadOnly, "readonly blob handle"));
    }
    if (!IsBlobValid(blob)) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    const std::size_t blob_len = blob.data.size().value();
    if (offset > blob_len || src.size() > blob_len - offset) {
      return std::unexpected(ExtError(ErrorCode::Generic, "invalid offset or length"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "blob handle expired"));
    }
    if (target->read_only) {
      return std::unexpected(ExtError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }
    if (src.empty()) {
      // Still validate row existence & length against live storage on zero-length writes.
      return RefreshLiveBlobRow(*state_, blob, blob_len);
    }
    auto stmt = target->coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Write,
        .rollback = StatementRollbackMode::StatementScope,
        .uses_statement_journal = true,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Internal);
      return std::unexpected(ExtError(ErrorCode::Internal, "blob write requires a writer"));
    }
    ByteBuffer payload_copy{};
    {
      auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
      if (!cursor.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
        blob.expired = true;
        return std::unexpected(std::move(cursor.error()));
      }
      auto found = cursor->Seek(blob.rowid, BtreeSeekMode::Equal);
      if (!found.has_value() || !*found) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
        return std::unexpected(std::move(payload.error()));
      }
      payload_copy = std::move(*payload);
    }
    auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
    if (!rec_opts.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
      return std::unexpected(std::move(rec_opts.error()));
    }
    auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
      return std::unexpected(std::move(decoded.error()));
    }
    if (blob.stored_slot >= decoded->size()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    // Copy from the live decoded column bytes (not stale cached blob.data) so concurrent writes
    // via another blob handle or same-length SQL UPDATE are preserved cleanly.
    const SqlValue& live = (*decoded)[blob.stored_slot];
    ByteBuffer updated{};
    if (blob.is_text) {
      const auto tv = live.text_value();
      if (!tv.has_value() || tv->bytes().size() != blob_len) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      updated = ByteBuffer::CopyOf(
          ByteView{reinterpret_cast<const std::byte*>(tv->bytes().data()), tv->bytes().size()});
    } else {
      const auto bv = live.blob_value();
      if (!bv.has_value() || bv->size() != blob_len) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      updated = ByteBuffer::CopyOf(*bv);
    }
    if (!src.empty()) {
      std::memcpy(updated.mutable_view().data() + offset, src.data(), src.size());
    }
    if (blob.is_text) {
      std::string text(reinterpret_cast<const char*>(updated.view().data()),
                       updated.size().value());
      (*decoded)[blob.stored_slot] = SqlValue::Text(std::move(text));
    } else {
      (*decoded)[blob.stored_slot] = SqlValue::Blob(ByteBuffer::CopyOf(updated.view()));
    }
    auto encoded = EncodeRecord(*decoded, *rec_opts);
    if (!encoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(encoded.error().code());
      return std::unexpected(std::move(encoded.error()));
    }
    {
      auto table_writer = writer->OpenTableBtree(PageNumber{blob.table_root_page});
      if (!table_writer.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(table_writer.error().code());
        return std::unexpected(std::move(table_writer.error()));
      }
      auto updated_row = table_writer->UpdateExisting(blob.rowid, encoded->view());
      if (!updated_row.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(updated_row.error().code());
        return std::unexpected(std::move(updated_row.error()));
      }
      if (!*updated_row) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    blob.data = std::move(updated);
    ++state_->mutation_generation;
    blob.mutation_generation = state_->mutation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
