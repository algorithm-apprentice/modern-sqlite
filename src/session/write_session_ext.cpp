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
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/text/text.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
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
    std::span<const BoundAggregateFunction> agg_fns) {
  for (const BoundScalarFunction& fn : scalar_fns) {
    const int rc =
        CallAuthorizer(authorizer, kAuthFunction, nullptr, fn.name.c_str(), nullptr, nullptr);
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::kAuthorization, "not authorized"));
    }
  }
  for (const BoundAggregateFunction& fn : agg_fns) {
    const int rc =
        CallAuthorizer(authorizer, kAuthFunction, nullptr, fn.name.c_str(), nullptr, nullptr);
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::kAuthorization, "not authorized"));
    }
  }
  return kAuthOk;
}

[[nodiscard]] Result<session_detail::AuthorizationOutcome> AuthorizeSelect(
    const session_detail::SessionAuthorizerState& authorizer, BoundSelect& select,
    const CatalogSnapshot& catalog, bool emit_select_action) {
  if (emit_select_action) {
    const int rc = CallAuthorizer(authorizer, kAuthSelect, nullptr, nullptr, nullptr, nullptr);
    if (rc == kAuthIgnore) {
      return session_detail::AuthorizationOutcome::kIgnoreStatement;
    }
    if (rc != kAuthOk) {
      return std::unexpected(ExtError(ErrorCode::kAuthorization, "not authorized"));
    }
  }
  if (auto fn_ok = AuthorizeFunctions(authorizer, select.functions(), select.aggregate_functions());
      !fn_ok.has_value()) {
    return std::unexpected(std::move(fn_ok.error()));
  }

  const auto sources = select.table_sources();
  const auto cols = select.source_columns();
  const auto exprs = select.expressions();

  // Map BoundSourceId -> (table_name, schema_name) for catalog and virtual table sources.
  const auto resolve_source =
      [&](BoundSourceId sid) -> std::optional<std::pair<std::string, std::string>> {
    for (const BoundTableSource& src : sources) {
      if (src.id != sid) {
        continue;
      }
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
    }
    return std::nullopt;
  };

  std::vector<int> col_decisions(cols.size(), -1);
  for (std::size_t expr_idx = 0U; expr_idx < exprs.size(); ++expr_idx) {
    const BoundExpression& expr = exprs[expr_idx];
    if (const auto* col_expr = std::get_if<BoundColumnExpression>(&expr.payload);
        col_expr != nullptr) {
      const std::size_t col_idx = col_expr->column.value();
      if (col_idx >= cols.size()) {
        continue;
      }
      const BoundSourceColumn& sc = cols[col_idx];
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
          resolved = resolve_source(sc.source);
        }
        if (resolved.has_value()) {
          const std::string col_name{sc.name};
          decision = CallAuthorizer(authorizer, kAuthRead, resolved->first.c_str(),
                                    col_name.c_str(), resolved->second.c_str(), nullptr);
          col_decisions[col_idx] = decision;
          if (decision != kAuthOk && decision != kAuthIgnore) {
            return std::unexpected(
                ExtError(ErrorCode::kAuthorization,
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
      if (const auto resolved = resolve_source(rowid_expr->source); resolved.has_value()) {
        const int rc = CallAuthorizer(authorizer, kAuthRead, resolved->first.c_str(), "rowid",
                                      resolved->second.c_str(), nullptr);
        if (rc == kAuthIgnore) {
          select.MaskColumnExpressionToNull(
              BoundExpressionId{static_cast<std::uint32_t>(expr_idx)});
        } else if (rc != kAuthOk) {
          return std::unexpected(ExtError(ErrorCode::kAuthorization,
                                          "access to " + resolved->first + ".rowid is prohibited"));
        }
      }
    }
  }
  return session_detail::AuthorizationOutcome::kAllow;
}

[[nodiscard]] const char* PragmaNameForKind(BoundPragmaKind kind) noexcept {
  switch (kind) {
    case BoundPragmaKind::kNoOp:
      return "pragma";
    case BoundPragmaKind::kRecursiveTriggers:
      return "recursive_triggers";
    case BoundPragmaKind::kForeignKeys:
      return "foreign_keys";
    case BoundPragmaKind::kDeferForeignKeys:
      return "defer_foreign_keys";
    case BoundPragmaKind::kForeignKeyCheck:
      return "foreign_key_check";
    case BoundPragmaKind::kForeignKeyList:
      return "foreign_key_list";
    case BoundPragmaKind::kTableInfo:
      return "table_info";
    case BoundPragmaKind::kTableXInfo:
      return "table_xinfo";
    case BoundPragmaKind::kIndexList:
      return "index_list";
    case BoundPragmaKind::kIndexInfo:
      return "index_info";
    case BoundPragmaKind::kIndexXInfo:
      return "index_xinfo";
    case BoundPragmaKind::kTableList:
      return "table_list";
    case BoundPragmaKind::kDatabaseList:
      return "database_list";
    case BoundPragmaKind::kIntegrityCheck:
      return "integrity_check";
    case BoundPragmaKind::kQuickCheck:
      return "quick_check";
    case BoundPragmaKind::kJournalMode:
      return "journal_mode";
    case BoundPragmaKind::kWalCheckpoint:
      return "wal_checkpoint";
    case BoundPragmaKind::kWalAutoCheckpoint:
      return "wal_autocheckpoint";
    case BoundPragmaKind::kSynchronous:
      return "synchronous";
    case BoundPragmaKind::kPageSize:
      return "page_size";
    case BoundPragmaKind::kCacheSize:
      return "cache_size";
    case BoundPragmaKind::kPageCount:
      return "page_count";
    case BoundPragmaKind::kFreelistCount:
      return "freelist_count";
    case BoundPragmaKind::kUserVersion:
      return "user_version";
    case BoundPragmaKind::kSchemaVersion:
      return "schema_version";
    case BoundPragmaKind::kApplicationId:
      return "application_id";
    case BoundPragmaKind::kEncoding:
      return "encoding";
    case BoundPragmaKind::kBusyTimeout:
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
    case SqlValueType::kNull:
      return "null";
    case SqlValueType::kInteger:
      return "integer";
    case SqlValueType::kReal:
      return "real";
    case SqlValueType::kText:
      return "text";
    case SqlValueType::kBlob:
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
                                                     const CatalogSnapshot& catalog) {
  if (authorizer.callback == nullptr) {
    return AuthorizationOutcome::kAllow;
  }
  const auto check_action = [&](int action, const char* arg1, const char* arg2,
                                const char* db_name) -> Result<AuthorizationOutcome> {
    const int rc = CallAuthorizer(authorizer, action, arg1, arg2, db_name, nullptr);
    if (rc == kAuthOk) {
      return AuthorizationOutcome::kAllow;
    }
    if (rc == kAuthIgnore) {
      return AuthorizationOutcome::kIgnoreStatement;
    }
    return std::unexpected(ExtError(ErrorCode::kAuthorization, "not authorized"));
  };

  if (auto* sel = std::get_if<BoundSelect>(&statement); sel != nullptr) {
    return AuthorizeSelect(authorizer, *sel, catalog, true);
  }
  if (const auto* ins = std::get_if<BoundInsert>(&statement); ins != nullptr) {
    const std::string tbl{ins->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, ins->target().database_index);
    auto top = check_action(kAuthInsert, tbl.c_str(), nullptr, db.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::kIgnoreStatement) {
      return top;
    }
    if (auto fn_ok = AuthorizeFunctions(authorizer, ins->functions(), {}); !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (ins->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(ins->query_owner());
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, true);
      if (!sub.has_value()) {
        return sub;
      }
    }
    return AuthorizationOutcome::kAllow;
  }
  if (const auto* upd = std::get_if<BoundUpdate>(&statement); upd != nullptr) {
    const std::string tbl{upd->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, upd->target().database_index);
    bool all_ignored = !upd->assignments().empty();
    for (const BoundUpdateAssignment& assign : upd->assignments()) {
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
      if (*rc != AuthorizationOutcome::kIgnoreStatement) {
        all_ignored = false;
      }
    }
    if (all_ignored) {
      return AuthorizationOutcome::kIgnoreStatement;
    }
    if (auto fn_ok = AuthorizeFunctions(authorizer, upd->functions(), {}); !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (upd->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(upd->query_owner());
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, false);
      if (!sub.has_value()) {
        return sub;
      }
    }
    return AuthorizationOutcome::kAllow;
  }
  if (const auto* del = std::get_if<BoundDelete>(&statement); del != nullptr) {
    const std::string tbl{del->target().table_name};
    const std::string db = SchemaNameForDatabaseIndex(catalog, del->target().database_index);
    auto top = check_action(kAuthDelete, tbl.c_str(), nullptr, db.c_str());
    if (!top.has_value() || *top == AuthorizationOutcome::kIgnoreStatement) {
      return top;
    }
    if (auto fn_ok = AuthorizeFunctions(authorizer, del->functions(), {}); !fn_ok.has_value()) {
      return std::unexpected(std::move(fn_ok.error()));
    }
    if (del->query_owner() != nullptr) {
      auto* mut_sel = const_cast<BoundSelect*>(del->query_owner());
      auto sub = AuthorizeSelect(authorizer, *mut_sel, catalog, false);
      if (!sub.has_value()) {
        return sub;
      }
    }
    return AuthorizationOutcome::kAllow;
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
    if (!top.has_value() || *top == AuthorizationOutcome::kIgnoreStatement) {
      return top;
    }
    if (ctas->query.has_value()) {
      return AuthorizeSelect(authorizer, *ctas->query, catalog, true);
    }
    return AuthorizationOutcome::kAllow;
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
    const bool is_temp = ddl->scope == SchemaScope::kTemp;
    const char* db = is_temp ? "temp" : "main";
    switch (ddl->kind) {
      case BoundSchemaDdlKind::kCreateView:
        return check_action(is_temp ? kAuthCreateTempView : kAuthCreateView,
                            ddl->object_name.c_str(), nullptr, db);
      case BoundSchemaDdlKind::kDropView:
        return check_action(is_temp ? kAuthDropTempView : kAuthDropView, ddl->object_name.c_str(),
                            nullptr, db);
      case BoundSchemaDdlKind::kCreateTrigger:
        return check_action(is_temp ? kAuthCreateTempTrigger : kAuthCreateTrigger,
                            ddl->object_name.c_str(), ddl->target_name.c_str(), db);
      case BoundSchemaDdlKind::kDropTrigger:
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
    if (drop->kind == BoundDropObjectKind::kTable) {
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
            : (pr->schema_scope.has_value() && *pr->schema_scope == SchemaScope::kTemp ? "temp"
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
  if (const auto* att = std::get_if<BoundAttachDatabase>(&statement); att != nullptr) {
    const char* path = att->literal_path.has_value() ? att->literal_path->c_str() : "";
    return check_action(kAuthAttach, path, nullptr, nullptr);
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
  return AuthorizationOutcome::kAllow;
}

Status ValidateStatementLimits(const SessionLimitsState& limits, const BoundStatement& statement) {
  const int var_limit = limits.Get(WriteSession::LimitId::kVariableNumber);
  const int fn_arg_limit = limits.Get(WriteSession::LimitId::kFunctionArg);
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
            ExtError(ErrorCode::kGeneric, "too many arguments on function " + name));
      }
      if (const auto* coal = std::get_if<BoundCoalesceExpression>(&expr.payload);
          coal != nullptr && coal->arguments.size() > max_args) {
        return std::unexpected(
            ExtError(ErrorCode::kGeneric, "too many arguments on function coalesce"));
      }
      if (const auto* cond = std::get_if<BoundConditionalExpression>(&expr.payload);
          cond != nullptr && cond->arguments.size() > max_args) {
        return std::unexpected(ExtError(ErrorCode::kGeneric, "too many arguments on function iif"));
      }
    }
    return {};
  };
  const auto check_select = [&](const BoundSelect& sel) -> Status {
    if (var_limit >= 0 && sel.parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "too many SQL variables"));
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
              ExtError(ErrorCode::kGeneric, "too many arguments on function " + name));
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
      return std::unexpected(ExtError(ErrorCode::kGeneric, "too many SQL variables"));
    }
    if (auto st = check_exprs(ins->expressions(), ins->functions()); !st.has_value()) {
      return st;
    }
    if (ins->query_owner() != nullptr) {
      return check_select(*ins->query_owner());
    }
  } else if (const auto* upd = std::get_if<BoundUpdate>(&statement); upd != nullptr) {
    if (var_limit >= 0 && upd->parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "too many SQL variables"));
    }
    if (auto st = check_exprs(upd->expressions(), upd->functions()); !st.has_value()) {
      return st;
    }
    if (upd->query_owner() != nullptr) {
      return check_select(*upd->query_owner());
    }
  } else if (const auto* del = std::get_if<BoundDelete>(&statement); del != nullptr) {
    if (var_limit >= 0 && del->parameters().size() > static_cast<std::size_t>(var_limit)) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "too many SQL variables"));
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
  }
  return {};
}

Status CheckNonVmProgressHook(const VmProgressHandler& handler) {
  const auto cb = handler.callback;
  void* const ud = handler.user_data;
  if (cb != nullptr && handler.interval > 0U) {
    if (cb(ud) != 0) {
      return std::unexpected(ExtError(ErrorCode::kInterrupted, "interrupted"));
    }
  }
  return {};
}

Status InvokeCommitHookIfSet(const SessionTransactionHooks& hooks) {
  const auto cb = hooks.commit_callback;
  void* const ud = hooks.commit_user_data;
  if (cb != nullptr && cb(ud) != 0) {
    return std::unexpected(ExtError(ErrorCode::kConstraint, "constraint failed"));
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

void InvokeWalHookIfSet(const SessionTransactionHooks& hooks, std::string_view schema,
                        int page_count) noexcept {
  const auto cb = hooks.wal_callback;
  void* const ud = hooks.wal_user_data;
  if (cb != nullptr) {
    const std::string db_name{schema};
    [[maybe_unused]] const int rc = cb(ud, db_name.c_str(), page_count);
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
    if (id == LimitId::kLength || id == LimitId::kSqlLength || id == LimitId::kVariableNumber ||
        id == LimitId::kFunctionArg) {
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
  state_->tx_hooks.update_callback = callback;
  state_->tx_hooks.update_user_data = callback != nullptr ? user_data : nullptr;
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

std::optional<std::string_view> WriteSession::SchemaFilePath(
    std::string_view schema) const noexcept {
  if (!valid()) {
    return std::nullopt;
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return state_->in_memory ? std::string_view{} : std::string_view{state_->display_path};
  }
  if (CatalogNamesEqual(schema, "temp")) {
    return std::string_view{};
  }
  if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return slot->in_memory ? std::string_view{} : std::string_view{slot->file_path};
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

std::uint64_t WriteSession::DatabaseChangeGeneration(std::string_view schema) const noexcept {
  if (!valid()) {
    return 0U;
  }
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return state_->mutation_generation ^ state_->pager->data_version();
  }
  if (const auto* slot = state_->attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return state_->mutation_generation ^ slot->pager->data_version();
  }
  return state_->mutation_generation;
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
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "unknown database"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::kRead});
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
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kTooLarge);
      return std::unexpected(ExtError(ErrorCode::kTooLarge, "serialized database is too large"));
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
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kCorruption);
        return std::unexpected(ExtError(ErrorCode::kCorruption, "short page during serialize"));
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

Status WriteSession::DeserializeDatabase(std::string_view schema, ByteView image, bool read_only) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (!schema.empty() && !CatalogNamesEqual(schema, "main")) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric, "deserialize is only supported for the main database"));
    }
    if (state_->coordinator.statement_active() || !state_->coordinator.autocommit()) {
      return std::unexpected(ExtError(
          ErrorCode::kBusy, "cannot deserialize while a transaction or statement is active"));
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
                                                .kind = FileKind::kMainDatabase,
                                                .access = FileAccessMode::kReadWrite,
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
      deferred_corrupt_error = ExtError(ErrorCode::kNotDatabase, "file is not a database");
    }
    Result<std::unique_ptr<BtreeDatabase>> new_db =
        std::unexpected(ExtError(ErrorCode::kInternal, "uninitialized"));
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
      if (new_db.error().code() == ErrorCode::kNotDatabase ||
          new_db.error().code() == ErrorCode::kCorruption ||
          new_db.error().code() == ErrorCode::kFormat) {
        // Defer corrupt-image detection during deserialize until the first SQL query.
        deferred_corrupt_error = ExtError(ErrorCode::kNotDatabase, "file is not a database");
        new_vfs = std::make_unique<MemoryVfs>();
        {
          auto file = new_vfs->Open(":memory:", FileOpenOptions{
                                                    .kind = FileKind::kMainDatabase,
                                                    .access = FileAccessMode::kReadWrite,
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
    temp_opts.mode = TemporaryStoreMode::kMemory;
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

    // Swap out coordinator and temporary storage before replacing VFS so old handles close first.
    state_->prepared_cache.Clear();
    [[maybe_unused]] const Status cleaned = state_->CleanupPreparation();
    state_->catalog.reset();
    state_->catalog_initialized = false;
    state_->coordinator.SetInterruptFlag(nullptr);
    state_->coordinator = std::move(*new_coord);
    state_->temporary_storage = std::move(*new_temp_storage);
    state_->vfs = std::move(new_vfs);
    state_->database = db_identity;
    state_->pager = &db_identity->pager();
    state_->coordinator.SetInterruptFlag(&state_->interrupted);
    state_->in_memory = true;
    state_->read_only = read_only;
    state_->display_path.clear();
    state_->pending_deserialized_error = std::move(deferred_corrupt_error);
    ++state_->catalog_generation;
    ++state_->mutation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::pair<std::uint32_t, std::uint32_t>> WriteSession::DatabasePageGeometry(
    std::string_view schema) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "unknown database"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::kRead});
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
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (page_number == 0U) {
      return std::unexpected(ExtError(ErrorCode::kOutOfRange, "page number must be >= 1"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "unknown database"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::kRead});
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
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "unknown database"));
    }
    if (target->read_only) {
      return std::unexpected(
          ExtError(ErrorCode::kReadOnly, "attempt to write a readonly database"));
    }
    if (!target->coordinator->autocommit() || target->coordinator->statement_active()) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric, "cannot backup into a database with an open transaction"));
    }
    if (pages.empty()) {
      if (target->is_main && state_->in_memory) {
        return DeserializeDatabase("main", ByteView{}, false);
      }
      return {};
    }

    // If the target is empty with a different page size, configure its empty page size first.
    if (target->pager->page_size().value() != page_size) {
      if (target->is_main && state_->in_memory) {
        ByteBuffer flat{ByteCount{pages.size() * page_size}};
        for (std::size_t i = 0U; i < pages.size(); ++i) {
          if (pages[i].size() != page_size) {
            return std::unexpected(ExtError(ErrorCode::kMisuse, "mismatched page buffer size"));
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
        .access = StatementAccess::kWrite,
        .rollback = StatementRollbackMode::kTransaction,
        .uses_statement_journal = false,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kInternal);
      return std::unexpected(
          ExtError(ErrorCode::kInternal, "backup requires a transaction writer"));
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
    ++state_->catalog_generation;
    ++state_->mutation_generation;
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
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    if (auto refreshed = state_->RefreshCatalog(); !refreshed.has_value()) {
      return std::unexpected(std::move(refreshed.error()));
    }
    if (state_->catalog == nullptr) {
      return std::unexpected(ExtError(ErrorCode::kInternal, "catalog unavailable"));
    }
    const std::string_view eff_schema = schema.empty() ? "main" : schema;
    const auto target = state_->ResolveTargetSchema(eff_schema);
    if (!target.has_value()) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric,
                   "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    if (writable && target->read_only) {
      return std::unexpected(
          ExtError(ErrorCode::kReadOnly, "attempt to write a readonly database"));
    }

    const auto found_table_id = state_->catalog->FindTable(table, target->database_index);
    if (!found_table_id.has_value()) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric,
                   "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    const CatalogTable& found_table = state_->catalog->table(*found_table_id);
    if (found_table.without_rowid) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric, "cannot open table without rowid: " + found_table.name));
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
              ExtError(ErrorCode::kGeneric, "cannot open generated column for incremental I/O"));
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
          ExtError(ErrorCode::kGeneric, "no such column: \"" + std::string{column} + "\""));
    }
    if (writable && ColumnIsIndexed(*state_->catalog, *found_table_id, *found_col_id)) {
      return std::unexpected(
          ExtError(ErrorCode::kGeneric, "cannot open indexed column for writing"));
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

Status WriteSession::ReopenBlob(BlobHandleState& blob, std::int64_t rowid) {
  try {
    if (!valid()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value() || blob.table_root_page < 2U) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "blob handle expired"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::kRead});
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
      auto found = cursor->Seek(rowid, BtreeSeekMode::kEqual);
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
            ExtError(ErrorCode::kGeneric, "no such rowid: " + std::to_string(rowid)));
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
      return std::unexpected(ExtError(ErrorCode::kGeneric, "cannot open value of type null"));
    }
    const SqlValue& cell = (*decoded)[blob.stored_slot];
    if (cell.type() == SqlValueType::kBlob) {
      const auto bv = cell.blob_value();
      blob.data = bv.has_value() ? ByteBuffer::CopyOf(*bv) : ByteBuffer{};
      blob.is_text = false;
    } else if (cell.type() == SqlValueType::kText) {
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
          ExtError(ErrorCode::kGeneric,
                   "cannot open value of type " + std::string{SqlValueTypeName(cell.type())}));
    }
    blob.rowid = rowid;
    blob.mutation_generation = state_->mutation_generation;
    blob.expired = false;
    return {};
  } catch (const std::bad_alloc&) {
    blob.expired = true;
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::ReadBlob(BlobHandleState& blob, std::size_t offset, MutableByteView dst) {
  if (!valid()) {
    return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
  }
  if (blob.expired || blob.catalog_generation != state_->catalog_generation) {
    blob.expired = true;
    return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
  }
  const std::size_t blob_len = blob.data.size().value();
  if (offset > blob_len || dst.size() > blob_len - offset) {
    return std::unexpected(ExtError(ErrorCode::kGeneric, "invalid offset or length"));
  }
  if (blob.mutation_generation != state_->mutation_generation) {
    // Re-validate row existence and length against the live table in case SQL updated/deleted it.
    const std::size_t expected_len = blob_len;
    const bool expected_text = blob.is_text;
    BlobHandleState probe{
        .schema = blob.schema,
        .table = blob.table,
        .column = blob.column,
        .database_index = blob.database_index,
        .stored_slot = blob.stored_slot,
        .rowid = blob.rowid,
        .table_root_page = blob.table_root_page,
        .catalog_generation = blob.catalog_generation,
        .mutation_generation = blob.mutation_generation,
        .data = {},
        .is_text = blob.is_text,
        .writable = blob.writable,
        .expired = false,
    };
    const auto refreshed = ReopenBlob(probe, blob.rowid);
    if (!refreshed.has_value() || probe.data.size().value() != expected_len ||
        probe.is_text != expected_text) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
    }
    blob.data = std::move(probe.data);
    blob.mutation_generation = state_->mutation_generation;
  }
  if (!dst.empty()) {
    std::memcpy(dst.data(), blob.data.view().data() + offset, dst.size());
  }
  return {};
}

Status WriteSession::WriteBlob(BlobHandleState& blob, std::size_t offset, ByteView src) {
  try {
    if (!valid()) {
      return std::unexpected(ExtError(ErrorCode::kMisuse, "write session is invalid"));
    }
    if (!blob.writable) {
      return std::unexpected(ExtError(ErrorCode::kReadOnly, "readonly blob handle"));
    }
    if (blob.expired || blob.catalog_generation != state_->catalog_generation) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
    }
    const std::size_t blob_len = blob.data.size().value();
    if (offset > blob_len || src.size() > blob_len - offset) {
      return std::unexpected(ExtError(ErrorCode::kGeneric, "invalid offset or length"));
    }
    if (src.empty()) {
      return {};
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value()) {
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "blob handle expired"));
    }
    if (target->read_only) {
      return std::unexpected(
          ExtError(ErrorCode::kReadOnly, "attempt to write a readonly database"));
    }
    auto stmt = target->coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::kWrite,
        .rollback = StatementRollbackMode::kStatement,
        .uses_statement_journal = true,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kInternal);
      return std::unexpected(ExtError(ErrorCode::kInternal, "blob write requires a writer"));
    }
    ByteBuffer payload_copy{};
    {
      auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
      if (!cursor.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
        blob.expired = true;
        return std::unexpected(std::move(cursor.error()));
      }
      auto found = cursor->Seek(blob.rowid, BtreeSeekMode::kEqual);
      if (!found.has_value() || !*found) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kAborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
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
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kAborted);
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
    }
    const SqlValue& live = (*decoded)[blob.stored_slot];
    const bool live_ok =
        (blob.is_text && live.type() == SqlValueType::kText && live.text_value().has_value() &&
         live.text_value()->bytes().size() == blob_len) ||
        (!blob.is_text && live.type() == SqlValueType::kBlob && live.blob_value().has_value() &&
         live.blob_value()->size() == blob_len);
    if (!live_ok) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kAborted);
      blob.expired = true;
      return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
    }

    ByteBuffer updated = ByteBuffer::CopyOf(blob.data.view());
    std::memcpy(updated.mutable_view().data() + offset, src.data(), src.size());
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
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::kAborted);
        blob.expired = true;
        return std::unexpected(ExtError(ErrorCode::kAborted, "abort due to ROLLBACK"));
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
