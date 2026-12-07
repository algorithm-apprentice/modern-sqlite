#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_

#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_internal.hpp"
#include "write_session_alter.hpp"
#include "write_session_attached.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vacuum.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite::session_detail {

template <typename SessionState>
[[nodiscard]] Status SyncShadowTablesIfCurrentSchema(SessionState& state) {
  if (state.catalog == nullptr || !state.vtab_tx.touched.empty()) {
    return {};
  }
  const std::uint64_t live_data_version = state.pager->data_version();
  if (!state.registrations.NeedsShadowVirtualTableSync(live_data_version)) {
    return {};
  }
  const std::uint32_t live_cookie =
      state.pager->header() != nullptr ? state.pager->header()->schema_cookie() : 0U;
  // Never read old shadow root pages when the schema cookie changed externally; let OP_SchemaGuard
  // or the caller's RefreshCatalog() reload the catalog first and sync with fresh root pages.
  if (live_cookie != state.catalog->version().schema_cookie) {
    return {};
  }
  const std::uint32_t fmt =
      state.pager->header() != nullptr ? state.pager->header()->schema_format() : 4U;
  return state.registrations.SyncConnectedVirtualTables(*state.catalog, state.database, fmt,
                                                        live_data_version, state.vtab_tx.touched);
}

inline void AppendExpandedSqlLiteral(const SqlValue& value, std::string& out) {
  switch (value.type()) {
    case SqlValueType::Null:
      out.append("NULL");
      return;
    case SqlValueType::Integer:
      out.append(std::to_string(value.integer_value().value_or(0)));
      return;
    case SqlValueType::Real: {
      const double d = value.real_value().value_or(0.0);
      if (std::isnan(d)) {
        out.append("NULL");
        return;
      }
      if (std::isinf(d)) {
        out.append(d < 0.0 ? "-9.0e999" : "9.0e999");
        return;
      }
      std::array<char, 64> buf{};
      const int n = std::snprintf(buf.data(), buf.size(), "%.17g", d);
      if (n <= 0) {
        out.append("0.0");
        return;
      }
      const std::string_view text{buf.data(), static_cast<std::size_t>(n)};
      out.append(text);
      if (text.find('.') == std::string_view::npos && text.find('e') == std::string_view::npos &&
          text.find('E') == std::string_view::npos) {
        out.append(".0");
      }
      return;
    }
    case SqlValueType::Text: {
      out.push_back('\'');
      const std::string_view sv = value.text_value().value_or(Utf8View{}).bytes();
      for (const char ch : sv) {
        if (ch == '\'') {
          out.push_back('\'');
        }
        out.push_back(ch);
      }
      out.push_back('\'');
      return;
    }
    case SqlValueType::Blob: {
      static constexpr std::string_view kHex = "0123456789ABCDEF";
      out.append("X'");
      const ByteView bv = value.blob_value().value_or(ByteView{});
      for (const std::byte b : bv) {
        const auto byte = std::to_integer<unsigned int>(b);
        out.push_back(kHex[(byte >> 4U) & 0xFU]);
        out.push_back(kHex[byte & 0xFU]);
      }
      out.push_back('\'');
      return;
    }
  }
}

[[nodiscard]] inline Result<std::string> ExpandStatementSql(
    std::string_view sql, std::span<const std::optional<std::string>> param_names,
    std::span<const SqlValue> bound_values) {
  try {
    std::string out;
    out.reserve(sql.size() + 32U);
    Lexer lexer(Utf8View{sql});
    std::size_t next_index = 1U;
    std::size_t cursor = 0U;
    while (true) {
      const Token tok = lexer.Next();
      if (tok.kind == TokenKind::EndOfInput) {
        break;
      }
      if (tok.kind != TokenKind::Variable) {
        continue;
      }
      const std::size_t begin = tok.span.begin().value();
      const std::size_t end = tok.span.end().value();
      if (begin > cursor) {
        out.append(sql.substr(cursor, begin - cursor));
      }
      const std::string_view text = sql.substr(begin, end - begin);
      std::size_t param_idx = 0U;
      if (text == "?") {
        param_idx = next_index++;
      } else if (text.size() > 1U && text.front() == '?') {
        std::size_t parsed = 0U;
        const auto [ptr, ec] = std::from_chars(text.data() + 1U, text.data() + text.size(), parsed);
        if (ec == std::errc{} && ptr == text.data() + text.size() && parsed >= 1U) {
          param_idx = parsed;
          if (parsed >= next_index) {
            next_index = parsed + 1U;
          }
        }
      } else {
        for (std::size_t i = 0U; i < param_names.size(); ++i) {
          if (const auto& pname = param_names[i]; pname.has_value() && *pname == text) {
            param_idx = i + 1U;
            break;
          }
        }
      }
      if (param_idx >= 1U && param_idx <= bound_values.size()) {
        AppendExpandedSqlLiteral(bound_values[param_idx - 1U], out);
      } else {
        out.append("NULL");
      }
      cursor = end;
    }
    if (cursor < sql.size()) {
      out.append(sql.substr(cursor));
    }
    return out;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

[[nodiscard]] inline int DetectExplainMode(std::string_view sql) noexcept {
  Lexer lexer(Utf8View{sql});
  const auto next_significant = [&]() -> TokenKind {
    while (true) {
      const Token tok = lexer.Next();
      if (!IsTrivia(tok.kind)) {
        return tok.kind;
      }
    }
  };
  if (next_significant() != TokenKind::Explain) {
    return 0;
  }
  if (next_significant() == TokenKind::Query && next_significant() == TokenKind::Plan) {
    return 2;
  }
  return 1;
}

[[nodiscard]] inline Error DdlStepError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] inline Error DdlStepInternal(std::string message) {
  return Error::Create(ErrorCode::Internal, std::move(message));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepAlterTableImpl(Statement& stmt,
                                                   bool already_recompiled = false) try {
  if (!stmt.alter.has_value()) {
    return stmt.Fail(DdlStepInternal("ALTER TABLE execution missing bound command"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
    if (stmt.alter->required_catalog_version != stmt.state->catalog->version()) {
      auto recompiled = stmt.Recompile();
      if (!recompiled.has_value()) {
        return stmt.Fail(std::move(recompiled.error()));
      }
      if (!stmt.alter.has_value()) {
        return stmt.Fail(DdlStepInternal("ALTER TABLE recompile lost bound command"));
      }
      already_recompiled = true;
    }
  }
  const std::uint16_t target_db = stmt.alter->database_index;
  const StatementAccess main_access =
      target_db == kMainDatabaseIndex ? StatementAccess::Write : StatementAccess::Read;
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = main_access,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = target_db == kMainDatabaseIndex,
      .read_only = target_db != kMainDatabaseIndex,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::Busy ? stmt.Fail(std::move(tx.error()))
                                                : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  BtreeDatabase* target_database = stmt.state->database;
  const Pager* target_pager = stmt.state->pager;
  TransactionWriter* writer = stmt.active_statement->writer();
  if (target_db != kMainDatabaseIndex) {
    if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
            target_db, true, StatementRollbackMode::StatementScope, stmt.extra_statements);
        !ex.has_value()) {
      return stmt.FailAndRollback(std::move(ex.error()));
    }
    const AttachedDatabaseSlot* const slot = stmt.state->attached_dbs.FindSlot(target_db);
    if (slot == nullptr) {
      return stmt.FailAndRollback(
          DdlStepError(ErrorCode::Generic, "no such database for ALTER TABLE"));
    }
    target_database = slot->database;
    target_pager = slot->pager;
    writer = stmt.extra_statements.WriterFor(target_db);
  }
  if (writer == nullptr) {
    return stmt.FailAndRollback(
        DdlStepInternal("ALTER TABLE execution requires a transaction writer"));
  }
  if (stmt.state->pager->header() != nullptr &&
      stmt.state->pager->header()->schema_cookie() !=
          stmt.alter->required_catalog_version.schema_cookie) {
    auto rolled = stmt.RollbackActiveStatement();
    if (!rolled.has_value()) {
      return stmt.Fail(std::move(rolled.error()));
    }
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepAlterTableImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      target_pager->header() != nullptr ? target_pager->header()->schema_format() : 4U;
  const auto reg_snap = stmt.state->registrations.snapshot();
  const AlterTableExecutionContext alter_ctx{
      .database = target_database,
      .writer = writer,
      .current_catalog = stmt.state->catalog,
      .catalog_generation = stmt.state->catalog_generation,
      .schema_format = current_schema_format,
      .temporary_storage = &stmt.state->temporary_storage,
      .interrupted = &stmt.state->interrupted,
      .foreign_keys = stmt.state->foreign_keys,
      .registrations = reg_snap.get(),
  };
  const Status executed = ExecuteAlterTable(*stmt.alter, alter_ctx);
  if (!executed.has_value()) {
    const Status rolled = stmt.RollbackActiveStatement(executed.error().code());
    if (!rolled.has_value()) {
      return stmt.Fail(CombineErrors(executed.error(), rolled.error(), "ALTER TABLE rollback"));
    }
    return stmt.Fail(executed.error());
  }
  if (!stmt.extra_statements.empty()) {
    if (auto ex_ok = stmt.extra_statements.Succeed(); !ex_ok.has_value()) {
      [[maybe_unused]] const Status rb = stmt.RollbackActiveStatement(ex_ok.error().code());
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
      stmt.state->catalog_initialized = false;
      return stmt.Fail(std::move(ex_ok.error()));
    }
  }
  if (auto succeeded = stmt.active_statement->Succeed(); !succeeded.has_value()) {
    if (!stmt.active_statement->valid()) {
      stmt.DiscardPendingCompletion();
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    return stmt.Fail(std::move(succeeded.error()));
  }
  stmt.active_statement.reset();
  if (stmt.state->coordinator.autocommit()) {
    stmt.state->ResetTransactionForeignKeyState();
  }
  stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
  stmt.state->catalog_initialized = false;
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepDropObjectImpl(Statement& stmt,
                                                   bool already_recompiled = false) try {
  if (!stmt.drop_object.has_value()) {
    return stmt.Fail(DdlStepInternal("DROP execution missing bound command"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  if (stmt.drop_object->required_catalog_version != stmt.state->catalog->version()) {
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    if (!stmt.drop_object.has_value()) {
      return stmt.Fail(DdlStepInternal("DROP recompile lost bound command"));
    }
    already_recompiled = true;
  }
  const bool no_op = stmt.drop_object->no_op;
  const std::uint16_t target_db = stmt.drop_object->database_index;
  const bool writes_main = !no_op && target_db == kMainDatabaseIndex;
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = writes_main ? StatementAccess::Write : StatementAccess::Read,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = writes_main,
      .read_only = !writes_main,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::Busy ? stmt.Fail(std::move(tx.error()))
                                                : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  BtreeDatabase* target_database = stmt.state->database;
  const Pager* target_pager = stmt.state->pager;
  TransactionWriter* writer = stmt.active_statement->writer();
  if (!no_op && target_db != kMainDatabaseIndex) {
    if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
            target_db, true, StatementRollbackMode::StatementScope, stmt.extra_statements);
        !ex.has_value()) {
      return stmt.FailAndRollback(std::move(ex.error()));
    }
    const AttachedDatabaseSlot* const slot = stmt.state->attached_dbs.FindSlot(target_db);
    if (slot == nullptr) {
      return stmt.FailAndRollback(DdlStepError(ErrorCode::Generic, "no such database for DROP"));
    }
    target_database = slot->database;
    target_pager = slot->pager;
    writer = stmt.extra_statements.WriterFor(target_db);
  }
  if (!no_op && writer == nullptr) {
    return stmt.FailAndRollback(DdlStepInternal("DROP execution requires a transaction writer"));
  }
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.drop_object->required_catalog_version.schema_cookie) {
    auto rolled = stmt.RollbackActiveStatement();
    if (!rolled.has_value()) {
      return stmt.Fail(std::move(rolled.error()));
    }
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepDropObjectImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      target_pager->header() != nullptr ? target_pager->header()->schema_format() : 4U;
  const auto reg_snap = stmt.state->registrations.snapshot();
  const DropExecutionContext drop_ctx{
      .database = target_database,
      .writer = writer,
      .current_catalog = stmt.state->catalog,
      .catalog_generation = stmt.state->catalog_generation,
      .schema_format = current_schema_format,
      .temporary_storage = &stmt.state->temporary_storage,
      .interrupted = &stmt.state->interrupted,
      .recursive_triggers = stmt.state->recursive_triggers,
      .foreign_keys = stmt.state->foreign_keys,
      .defer_foreign_keys = stmt.state->defer_foreign_keys,
      .deferred_fk_violations = stmt.state->deferred_fk_violations,
      .deferred_imm_fk_violations = stmt.state->deferred_imm_fk_violations,
      .registrations = reg_snap.get(),
  };
  auto executed = ExecuteDropObject(*stmt.drop_object, drop_ctx);
  if (!executed.has_value()) {
    const bool was_drop_table =
        stmt.drop_object.has_value() && stmt.drop_object->kind == BoundDropObjectKind::Table;
    const ErrorCode err_code = executed.error().code();
    const Status rolled = stmt.RollbackActiveStatement(err_code);
    if (was_drop_table && stmt.state->foreign_keys &&
        (err_code == ErrorCode::Constraint || err_code == ErrorCode::Interrupted ||
         err_code == ErrorCode::OutOfMemory)) {
      stmt.state->changes = 0;
    }
    if (!rolled.has_value()) {
      return stmt.Fail(CombineErrors(executed.error(), rolled.error(), "DROP rollback"));
    }
    return stmt.Fail(std::move(executed.error()));
  }
  const std::int64_t next_deferred =
      stmt.state->deferred_fk_violations + executed->delta_deferred_fk;
  const std::int64_t next_deferred_imm =
      stmt.state->deferred_imm_fk_violations + executed->delta_deferred_imm_fk;
  if (stmt.state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
    auto rolled =
        stmt.FailAndRollback(DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
    stmt.state->ResetTransactionForeignKeyState(true);
    stmt.state->changes = 0;
    return rolled;
  }
  stmt.pending_changes = executed->fk_delete_changes;
  if (!stmt.state->coordinator.autocommit()) {
    stmt.pending_deferred_fk = next_deferred;
    stmt.pending_deferred_imm_fk = next_deferred_imm;
  }
  const bool was_autocommit = stmt.state->coordinator.autocommit();
  const bool drop_is_table =
      stmt.drop_object.has_value() && stmt.drop_object->kind == BoundDropObjectKind::Table;
  const bool drop_is_vtab = stmt.drop_object.has_value() && stmt.drop_object->is_virtual_table;
  const std::string dropped_name =
      stmt.drop_object.has_value() ? stmt.drop_object->object_name : "";
  const auto dropped_vtab_snap =
      drop_is_vtab ? stmt.state->registrations.FindConnectedVirtualTableSnapshot(dropped_name)
                   : std::nullopt;
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (!no_op) {
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
      stmt.state->catalog_initialized = false;
    }
    return stmt.Fail(std::move(completed.error()));
  }
  if (!no_op) {
    if (drop_is_table) {
      std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
        return entry.object_type == "trigger" && entry.target_scope == SchemaScope::Main &&
               CatalogNamesEqual(entry.target_name, dropped_name);
      });
    }
    if (drop_is_vtab && dropped_vtab_snap.has_value() &&
        dropped_vtab_snap->entry.instance != nullptr) {
      if (was_autocommit) {
        [[maybe_unused]] const Status d = dropped_vtab_snap->entry.instance->Destroy();
        [[maybe_unused]] const Status r =
            stmt.state->registrations.RemoveConnectedVirtualTableIfMatches(
                dropped_name, dropped_vtab_snap->entry.instance.get());
      } else {
        stmt.state->vtab_tx.pending_dropped.push_back(PendingVirtualTableEntry{
            .entry = dropped_vtab_snap->entry,
            .synced_data_version = dropped_vtab_snap->synced_data_version,
            .shadow_root_page = dropped_vtab_snap->shadow_root_page,
        });
      }
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepReindexImpl(Statement& stmt,
                                                bool already_recompiled = false) try {
  if (!stmt.reindex.has_value()) {
    return stmt.Fail(DdlStepInternal("REINDEX execution missing bound command"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  if (stmt.reindex->required_catalog_version != stmt.state->catalog->version()) {
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    if (!stmt.reindex.has_value()) {
      return stmt.Fail(DdlStepInternal("REINDEX recompile lost bound command"));
    }
    already_recompiled = true;
  }
  const bool no_op = stmt.reindex->indexes.empty();
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = no_op ? StatementAccess::Read : StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = !no_op,
      .read_only = no_op,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::Busy ? stmt.Fail(std::move(tx.error()))
                                                : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  TransactionWriter* const writer = stmt.active_statement->writer();
  if (!no_op && writer == nullptr) {
    return stmt.FailAndRollback(DdlStepInternal("REINDEX execution requires a transaction writer"));
  }
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.reindex->required_catalog_version.schema_cookie) {
    auto rolled = stmt.RollbackActiveStatement();
    if (!rolled.has_value()) {
      return stmt.Fail(std::move(rolled.error()));
    }
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepReindexImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
  const auto reg_snap = stmt.state->registrations.snapshot();
  const DropExecutionContext ctx{
      .database = stmt.state->database,
      .writer = writer,
      .current_catalog = stmt.state->catalog,
      .catalog_generation = stmt.state->catalog_generation,
      .schema_format = current_schema_format,
      .temporary_storage = &stmt.state->temporary_storage,
      .interrupted = &stmt.state->interrupted,
      .recursive_triggers = stmt.state->recursive_triggers,
      .foreign_keys = stmt.state->foreign_keys,
      .defer_foreign_keys = stmt.state->defer_foreign_keys,
      .deferred_fk_violations = stmt.state->deferred_fk_violations,
      .deferred_imm_fk_violations = stmt.state->deferred_imm_fk_violations,
      .registrations = reg_snap.get(),
  };
  auto executed = ExecuteReindex(*stmt.reindex, ctx);
  if (!executed.has_value()) {
    const ErrorCode err_code = executed.error().code();
    const Status rolled = stmt.RollbackActiveStatement(err_code);
    if (!rolled.has_value()) {
      return stmt.Fail(CombineErrors(executed.error(), rolled.error(), "REINDEX rollback"));
    }
    return stmt.Fail(std::move(executed.error()));
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepCreateVirtualTableImpl(Statement& stmt,
                                                           bool already_recompiled = false) try {
  if (!stmt.create_vtab.has_value()) {
    return stmt.Fail(DdlStepInternal("CREATE VIRTUAL TABLE step missing bound plan"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    if (auto r = stmt.state->RefreshCatalog(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
  }
  if (stmt.create_vtab->required_catalog_version != stmt.state->catalog->version()) {
    if (auto r = stmt.Recompile(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    if (!stmt.create_vtab.has_value()) {
      return stmt.Fail(DdlStepInternal("CREATE VIRTUAL TABLE recompile lost bound plan"));
    }
    already_recompiled = true;
  }
  const bool no_op = stmt.create_vtab->no_op;
  if (stmt.state->interrupted.load(std::memory_order_acquire)) {
    stmt.state->interrupted.store(false, std::memory_order_release);
    return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "statement execution was interrupted"));
  }
  const bool is_autocommit = stmt.state->coordinator.autocommit();
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!tx.has_value()) {
    return already_recompiled && tx.error().code() == ErrorCode::Busy
               ? stmt.Fail(std::move(tx.error()))
               : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  TransactionWriter* const writer = stmt.active_statement->writer();
  if (writer == nullptr) {
    return stmt.FailAndRollback(
        DdlStepInternal("CREATE VIRTUAL TABLE requires a transaction writer"));
  }
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.create_vtab->required_catalog_version.schema_cookie) {
    if (auto rb = stmt.RollbackActiveStatement(ErrorCode::SchemaChanged); !rb.has_value()) {
      return stmt.Fail(std::move(rb.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    if (auto r = stmt.state->RefreshCatalog(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    if (auto r = stmt.Recompile(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    return StepCreateVirtualTableImpl(stmt, true);
  }
  const std::uint32_t fmt =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
  auto created =
      ExecuteCreateVirtualTable(*stmt.create_vtab, CreateVirtualTableContext{
                                                       .pager = stmt.state->pager,
                                                       .database = stmt.state->database,
                                                       .writer = writer,
                                                       .schema_format = fmt,
                                                       .catalog = stmt.state->catalog,
                                                       .registrations = &stmt.state->registrations,
                                                   });
  if (!created.has_value()) {
    const Status rolled = stmt.RollbackActiveStatement(created.error().code());
    return stmt.Fail(rolled.has_value() ? std::move(created.error())
                                        : CombineErrors(created.error(), rolled.error(),
                                                        "CREATE VIRTUAL TABLE rollback"));
  }
  const std::string created_name = stmt.create_vtab->table_name;
  const std::string created_module = stmt.create_vtab->module_name;
  const std::vector<std::string> created_args = stmt.create_vtab->module_arguments;
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (!no_op && created->instance != nullptr) {
      [[maybe_unused]] const Status d = created->instance->Destroy();
      [[maybe_unused]] const Status r =
          stmt.state->registrations.RemoveConnectedVirtualTableIfMatches(created_name,
                                                                         created->instance.get());
    }
    if (!no_op) {
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
      stmt.state->catalog_initialized = false;
    }
    return stmt.Fail(std::move(completed.error()));
  }
  if (!no_op && !is_autocommit && created->instance != nullptr) {
    stmt.state->vtab_tx.pending_created.push_back(PendingVirtualTableEntry{
        .entry =
            ConnectedVirtualTableEntry{
                .table_name = created_name,
                .module_name = created_module,
                .module_arguments = created_args,
                .instance = created->instance,
            },
        .synced_data_version = created->synced_data_version,
        .shadow_root_page = created->shadow_root_page,
    });
  }
  if (!no_op) {
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepVirtualTableMutationImpl(Statement& stmt,
                                                             bool already_recompiled = false) try {
  if (stmt.vtab_mutation == nullptr) {
    return stmt.Fail(DdlStepInternal("virtual table mutation step missing prepared plan"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    if (auto r = stmt.state->RefreshCatalog(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
  }
  if (stmt.vtab_mutation->required_catalog_version != stmt.state->catalog->version()) {
    if (auto r = stmt.Recompile(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    if (stmt.vtab_mutation == nullptr) {
      return stmt.Fail(DdlStepInternal("virtual table mutation recompile lost prepared plan"));
    }
    already_recompiled = true;
  }
  if (stmt.state->interrupted.load(std::memory_order_acquire)) {
    stmt.state->interrupted.store(false, std::memory_order_release);
    return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "statement execution was interrupted"));
  }
  const bool is_autocommit = stmt.state->coordinator.autocommit();
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::Busy ? stmt.Fail(std::move(tx.error()))
                                                : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.vtab_mutation->required_catalog_version.schema_cookie) {
    if (auto rb = stmt.RollbackActiveStatement(ErrorCode::SchemaChanged); !rb.has_value()) {
      return stmt.Fail(std::move(rb.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    if (auto r = stmt.state->RefreshCatalog(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    if (auto r = stmt.Recompile(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    return StepVirtualTableMutationImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
  if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
    const Status rolled = stmt.RollbackActiveStatement(synced.error().code());
    return stmt.Fail(rolled.has_value()
                         ? std::move(synced.error())
                         : CombineErrors(synced.error(), rolled.error(), "vtab sync rollback"));
  }
  const auto reg_snap = stmt.state->registrations.snapshot();
  const VmLimits vtab_vm_limits{
      .maximum_value_bytes = static_cast<std::size_t>(
          std::max(0, stmt.state->limits.Get(WriteSession::LimitId::Length))),
  };
  VirtualTableMutationResult partial_on_fail{};
  auto executed =
      ExecuteVirtualTableMutation(*stmt.vtab_mutation, stmt.vtab_parameters,
                                  VirtualTableMutationContext{
                                      .database = stmt.state->database,
                                      .writer = stmt.active_statement->writer(),
                                      .schema_format = current_schema_format,
                                      .catalog = stmt.state->catalog,
                                      .catalog_generation = stmt.state->catalog_generation,
                                      .temporary_storage = &stmt.state->temporary_storage,
                                      .interrupted = &stmt.state->interrupted,
                                      .registrations = reg_snap.get(),
                                      .tx_state = &stmt.state->vtab_tx,
                                      .authorizer = &stmt.state->authorizer,
                                      .limits = &stmt.state->limits,
                                      .vm_limits = vtab_vm_limits,
                                  },
                                  &partial_on_fail);
  if (!executed.has_value()) {
    if (stmt.vtab_mutation->conflict_action == ConflictAction::Fail &&
        executed.error().code() == ErrorCode::Constraint && partial_on_fail.changes > 0U) {
      if (is_autocommit) {
        if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx); !synced.has_value()) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
          const Status rolled = stmt.RollbackActiveStatement(synced.error().code());
          return stmt.Fail(rolled.has_value() ? std::move(synced.error())
                                              : CombineErrors(synced.error(), rolled.error(),
                                                              "vtab sync rollback"));
        }
      }
      stmt.pending_changes = partial_on_fail.changes;
      stmt.success_pending = true;
      auto completed = stmt.CompletePendingSuccess();
      if (!completed.has_value()) {
        if (is_autocommit || stmt.state->coordinator.autocommit()) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
        }
        return stmt.Fail(std::move(completed.error()));
      }
      if (partial_on_fail.last_insert_rowid.has_value()) {
        stmt.state->last_insert_rowid = *partial_on_fail.last_insert_rowid;
      }
      if (is_autocommit) {
        CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
      }
      return stmt.Fail(std::move(executed.error()));
    }
    const std::optional<StatementRollbackMode> mode_override =
        (stmt.vtab_mutation->conflict_action == ConflictAction::Rollback &&
         executed.error().code() == ErrorCode::Constraint)
            ? std::optional<StatementRollbackMode>{StatementRollbackMode::TransactionScope}
            : std::nullopt;
    const Status rolled = stmt.RollbackActiveStatement(executed.error().code(), mode_override);
    if (is_autocommit || stmt.state->coordinator.autocommit()) {
      RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
      if (stmt.state->coordinator.autocommit()) {
        stmt.state->ResetTransactionForeignKeyState(true);
      }
    }
    return stmt.Fail(rolled.has_value() ? std::move(executed.error())
                                        : CombineErrors(executed.error(), rolled.error(),
                                                        "virtual table mutation rollback"));
  }
  if (is_autocommit) {
    if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx); !synced.has_value()) {
      RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
      const Status rolled = stmt.RollbackActiveStatement(synced.error().code());
      return stmt.Fail(rolled.has_value()
                           ? std::move(synced.error())
                           : CombineErrors(synced.error(), rolled.error(), "vtab sync rollback"));
    }
  }
  stmt.pending_changes = executed->changes;
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (is_autocommit) {
      RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
    }
    return stmt.Fail(std::move(completed.error()));
  }
  if (executed->last_insert_rowid.has_value()) {
    stmt.state->last_insert_rowid = *executed->last_insert_rowid;
  }
  if (is_autocommit) {
    CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  if (stmt.state != nullptr && stmt.state->coordinator.autocommit()) {
    RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
  }
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  if (stmt.state != nullptr && stmt.state->coordinator.autocommit()) {
    RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
  }
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepCreateTableAsSelectImpl(Statement& stmt,
                                                            bool already_recompiled = false) try {
  if (!stmt.ctas.has_value()) {
    return stmt.Fail(DdlStepInternal("CREATE TABLE AS SELECT execution missing bound command"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  if (stmt.ctas->required_catalog_version != stmt.state->catalog->version()) {
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    if (!stmt.ctas.has_value()) {
      return stmt.Fail(DdlStepInternal("CREATE TABLE AS SELECT recompile lost bound command"));
    }
    already_recompiled = true;
  }
  const bool no_op = stmt.ctas->no_op;
  const std::uint16_t target_db = stmt.ctas->database_index;
  if (!no_op && target_db == kTempDatabaseIndex) {
    if (auto ensured = stmt.state->EnsureTempDatabase(); !ensured.has_value()) {
      return stmt.Fail(std::move(ensured.error()));
    }
  }
  const bool writes_main = !no_op && target_db == kMainDatabaseIndex;
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = writes_main ? StatementAccess::Write : StatementAccess::Read,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = writes_main,
      .read_only = !writes_main,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::Busy ? stmt.Fail(std::move(tx.error()))
                                                : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  BtreeDatabase* target_database = stmt.state->database;
  Pager* target_pager = stmt.state->pager;
  TransactionWriter* writer = stmt.active_statement->writer();
  if (!stmt.state->attached_dbs.empty()) {
    const std::optional<std::uint16_t> extra_write_db =
        (!no_op && target_db != kMainDatabaseIndex) ? std::optional<std::uint16_t>{target_db}
                                                    : std::nullopt;
    if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
            extra_write_db, extra_write_db.has_value(), StatementRollbackMode::StatementScope,
            stmt.extra_statements);
        !ex.has_value()) {
      return stmt.FailAndRollback(std::move(ex.error()));
    }
    if (extra_write_db.has_value()) {
      const AttachedDatabaseSlot* const slot = stmt.state->attached_dbs.FindSlot(*extra_write_db);
      if (slot == nullptr) {
        return stmt.FailAndRollback(
            DdlStepError(ErrorCode::Generic, "no such database for CREATE TABLE AS SELECT"));
      }
      target_database = slot->database;
      target_pager = slot->pager;
      writer = stmt.extra_statements.WriterFor(*extra_write_db);
    }
  }
  if (!no_op && writer == nullptr) {
    return stmt.FailAndRollback(
        DdlStepInternal("CREATE TABLE AS SELECT execution requires a transaction writer"));
  }
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.ctas->required_catalog_version.schema_cookie) {
    auto rolled = stmt.RollbackActiveStatement();
    if (!rolled.has_value()) {
      return stmt.Fail(std::move(rolled.error()));
    }
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepCreateTableAsSelectImpl(stmt, true);
  }
  if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
    return stmt.FailAndRollback(std::move(synced.error()));
  }
  const CtasExecutionContext ctas_ctx{
      .database = target_database,
      .pager = target_pager,
      .writer = writer,
      .query_database = stmt.state->database,
      .extra_databases = stmt.extra_statements.vm_views,
      .catalog_generation = stmt.state->catalog_generation,
      .temporary_storage = &stmt.state->temporary_storage,
      .interrupted = &stmt.state->interrupted,
  };
  const Status executed = ExecuteCreateTableAsSelect(
      *stmt.ctas, stmt.execution != nullptr ? &stmt.execution->vm : nullptr, ctas_ctx);
  if (!executed.has_value()) {
    const Status rolled = stmt.RollbackActiveStatement(executed.error().code());
    if (!rolled.has_value()) {
      return stmt.Fail(
          CombineErrors(executed.error(), rolled.error(), "CREATE TABLE AS SELECT rollback"));
    }
    return stmt.Fail(executed.error());
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (!no_op) {
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
      stmt.state->catalog_initialized = false;
    }
    return stmt.Fail(std::move(completed.error()));
  }
  if (!no_op) {
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepTriggeredImpl(Statement& stmt,
                                                  bool already_recompiled = false) try {
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
    if (stmt.triggered->required_catalog_version != stmt.state->catalog->version()) {
      auto recompiled = stmt.Recompile();
      if (!recompiled.has_value()) {
        return stmt.Fail(std::move(recompiled.error()));
      }
      already_recompiled = true;
      if (stmt.triggered == nullptr) {
        return StepDataStatement(stmt, true);
      }
    }
  }
  auto statement = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!statement.has_value()) {
    if (statement.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(statement.error()));
    }
    return statement.error().code() == ErrorCode::Busy
               ? stmt.Fail(std::move(statement.error()))
               : stmt.FailAndRollback(std::move(statement.error()));
  }
  stmt.active_statement.emplace(std::move(*statement));
  TransactionWriter* const writer = stmt.active_statement->writer();
  if (writer == nullptr) {
    return stmt.FailAndRollback(
        DdlStepInternal("triggered write execution requires a transaction writer"));
  }
  if (stmt.state->pager->header() != nullptr &&
      stmt.state->pager->header()->schema_cookie() !=
          stmt.triggered->required_catalog_version.schema_cookie) {
    auto rolled = stmt.RollbackActiveStatement();
    if (!rolled.has_value()) {
      return stmt.Fail(std::move(rolled.error()));
    }
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    if (stmt.triggered == nullptr) {
      return StepDataStatement(stmt, true);
    }
    return StepTriggeredImpl(stmt, true);
  }
  if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
    return stmt.FailAndRollback(std::move(synced.error()));
  }
  const auto reg_snap = stmt.state->registrations.snapshot();
  const TriggeredExecutionContext exec_ctx{
      .catalog = stmt.state->catalog,
      .catalog_generation = stmt.state->catalog_generation,
      .database = stmt.state->database,
      .writer = writer,
      .temporary_storage = &stmt.state->temporary_storage,
      .interrupted = &stmt.state->interrupted,
      .recursive_triggers = stmt.state->recursive_triggers,
      .foreign_keys = stmt.state->foreign_keys,
      .defer_foreign_keys = stmt.state->defer_foreign_keys,
      .initial_deferred_fk = stmt.state->deferred_fk_violations,
      .initial_deferred_imm_fk = stmt.state->deferred_imm_fk_violations,
      .registrations = reg_snap.get(),
      .authorizer = &stmt.state->authorizer,
      .limits = &stmt.state->limits,
      .vm_limits =
          VmLimits{
              .maximum_value_bytes = static_cast<std::size_t>(
                  std::max(0, stmt.state->limits.Get(WriteSession::LimitId::Length))),
          },
  };
  auto outcome = ExecuteTriggeredMutation(exec_ctx, *stmt.triggered, stmt.triggered_parameters);
  if (!outcome.has_value()) {
    const auto& fail = outcome.error();
    if (fail.last_insert_rowid.has_value()) {
      stmt.state->last_insert_rowid = *fail.last_insert_rowid;
    }
    if (fail.error.code() == ErrorCode::Constraint) {
      if (fail.action == VmFailureAction::Fail) {
        const std::int64_t next_deferred =
            stmt.state->deferred_fk_violations + fail.delta_deferred_fk;
        const std::int64_t next_deferred_imm =
            stmt.state->deferred_imm_fk_violations + fail.delta_deferred_imm_fk;
        if (stmt.state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
          auto rolled = stmt.FailAndRollback(
              DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
          stmt.state->ResetTransactionForeignKeyState(true);
          stmt.state->changes = 0;
          return rolled;
        }
        stmt.pending_changes = fail.partial_changes;
        stmt.success_pending = true;
        auto completed = stmt.CompletePendingSuccess();
        if (!completed.has_value()) {
          return stmt.Fail(
              CombineErrors(fail.error, completed.error(), "OR FAIL statement completion"));
        }
        if (!stmt.state->coordinator.autocommit()) {
          stmt.state->deferred_fk_violations = next_deferred;
          stmt.state->deferred_imm_fk_violations = next_deferred_imm;
        }
        return stmt.Fail(fail.error);
      }
      if (fail.action == VmFailureAction::Rollback) {
        auto rolled = stmt.FailAndRollback(fail.error, StatementRollbackMode::TransactionScope);
        stmt.state->ResetTransactionForeignKeyState(true);
        stmt.state->changes = 0;
        return rolled;
      }
    }
    auto rolled = stmt.FailAndRollback(fail.error);
    stmt.state->changes = 0;
    return rolled;
  }
  const std::int64_t next_deferred =
      stmt.state->deferred_fk_violations + outcome->delta_deferred_fk;
  const std::int64_t next_deferred_imm =
      stmt.state->deferred_imm_fk_violations + outcome->delta_deferred_imm_fk;
  if (stmt.state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
    auto rolled =
        stmt.FailAndRollback(DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
    stmt.state->ResetTransactionForeignKeyState(true);
    stmt.state->changes = 0;
    return rolled;
  }
  if (outcome->last_insert_rowid.has_value()) {
    stmt.state->last_insert_rowid = *outcome->last_insert_rowid;
  }
  stmt.pending_changes = outcome->top_level_changes;
  if (!stmt.state->coordinator.autocommit()) {
    stmt.pending_deferred_fk = next_deferred;
    stmt.pending_deferred_imm_fk = next_deferred_imm;
  }
  stmt.success_pending = true;
  if (!outcome->returning_rows.empty()) {
    stmt.returning_rows = std::move(outcome->returning_rows);
    stmt.returning_row_index = 0U;
    stmt.lifecycle = decltype(stmt.lifecycle)::Row;
    return WriteStep::Row;
  }
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepPragmaHeaderWriteImpl(Statement& stmt) try {
  if (!stmt.pragma.has_value()) {
    return stmt.Fail(DdlStepInternal("PRAGMA header write missing bound command"));
  }
  if (stmt.state->interrupted.load(std::memory_order_acquire)) {
    stmt.state->interrupted.store(false, std::memory_order_release);
    return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
  }
  auto statement = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!statement.has_value()) {
    if (statement.error().code() == ErrorCode::Interrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(statement.error()));
    }
    return statement.error().code() == ErrorCode::Busy
               ? stmt.Fail(std::move(statement.error()))
               : stmt.FailAndRollback(std::move(statement.error()));
  }
  stmt.active_statement.emplace(std::move(*statement));
  TransactionWriter* const writer = stmt.active_statement->writer();
  if (writer == nullptr) {
    return stmt.FailAndRollback(
        DdlStepInternal("PRAGMA header write requires a transaction writer"));
  }
  if (stmt.state->pager->page_count() == 0U) {
    if (auto init = writer->InitializeDatabase(); !init.has_value()) {
      return stmt.FailAndRollback(std::move(init.error()));
    }
  }
  const auto raw_val = static_cast<std::uint32_t>(stmt.pragma->int_value.value_or(0));
  const bool updates_schema = stmt.pragma->kind == BoundPragmaKind::SchemaVersion;
  Status updated;
  if (stmt.pragma->kind == BoundPragmaKind::UserVersion) {
    updated = writer->SetUserVersion(raw_val);
  } else if (updates_schema) {
    updated = writer->SetSchemaCookie(raw_val);
  } else {
    updated = writer->SetApplicationId(raw_val);
  }
  if (!updated.has_value()) {
    return stmt.FailAndRollback(std::move(updated.error()));
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (updates_schema) {
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
  }
  if (!completed.has_value()) {
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepTempSchemaDdlImpl(Statement& stmt,
                                                      bool already_recompiled = false) try {
  if (!stmt.temp_ddl.has_value()) {
    return stmt.Fail(DdlStepInternal("TEMP schema DDL execution missing bound command"));
  }
  if (stmt.state->interrupted.load(std::memory_order_acquire)) {
    stmt.state->interrupted.store(false, std::memory_order_release);
    return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "TEMP schema DDL was interrupted"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  if (stmt.temp_ddl->required_catalog_version != stmt.state->catalog->version()) {
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    if (!stmt.temp_ddl.has_value()) {
      return stmt.Step();
    }
    return StepTempSchemaDdlImpl(stmt, true);
  }
  if (!stmt.temp_ddl->no_op) {
    auto previous_entries = stmt.state->temp_schema_entries;
    const bool previous_opened = stmt.state->temp_schema_ever_opened;
    const BoundSchemaDdl& ddl = *stmt.temp_ddl;
    switch (ddl.kind) {
      case BoundSchemaDdlKind::CreateView:
        stmt.state->temp_schema_entries.push_back(TempSchemaEntry{
            .object_type = "view",
            .object_name = ddl.object_name,
            .target_name = ddl.object_name,
            .target_scope = SchemaScope::Temp,
            .sql = ddl.canonical_sql,
        });
        stmt.state->temp_schema_ever_opened = true;
        break;
      case BoundSchemaDdlKind::CreateTrigger:
        stmt.state->temp_schema_entries.push_back(TempSchemaEntry{
            .object_type = "trigger",
            .object_name = ddl.object_name,
            .target_name = ddl.target_name,
            .target_scope = ddl.target_scope,
            .sql = ddl.canonical_sql,
        });
        stmt.state->temp_schema_ever_opened = true;
        break;
      case BoundSchemaDdlKind::DropView:
        std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
          if (entry.object_type == "view" &&
              CatalogNamesEqual(entry.object_name, ddl.object_name)) {
            return true;
          }
          if (entry.object_type == "trigger" && entry.target_scope == SchemaScope::Temp &&
              CatalogNamesEqual(entry.target_name, ddl.object_name)) {
            return true;
          }
          return false;
        });
        break;
      case BoundSchemaDdlKind::DropTrigger:
        std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
          return entry.object_type == "trigger" &&
                 CatalogNamesEqual(entry.object_name, ddl.object_name);
        });
        break;
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      stmt.state->temp_schema_entries = std::move(previous_entries);
      stmt.state->temp_schema_ever_opened = previous_opened;
      stmt.state->catalog_initialized = false;
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Status ExecuteTransactionCommandImpl(Statement& stmt) {
  if (!stmt.transaction.has_value()) {
    return std::unexpected(DdlStepInternal("transaction command is missing"));
  }
  Status status = std::visit(
      [&](const auto& command) -> Status {
        using T = std::decay_t<decltype(command)>;
        if constexpr (std::is_same_v<T, BoundBeginTransaction>) {
          TransactionMode mode = TransactionMode::Deferred;
          if (command.mode == BeginTransactionMode::Immediate) {
            mode = TransactionMode::Immediate;
          } else if (command.mode == BeginTransactionMode::Exclusive) {
            mode = TransactionMode::Exclusive;
          }
          Status begun = stmt.state->coordinator.Begin(mode);
          if (begun.has_value()) {
            if (auto ex = stmt.state->attached_dbs.BeginTransaction(mode); !ex.has_value()) {
              [[maybe_unused]] const Status rb = stmt.state->coordinator.Rollback();
              return ex;
            }
            stmt.state->explicit_transaction = true;
            stmt.state->deferred_fk_violations = 0;
            stmt.state->deferred_imm_fk_violations = 0;
            stmt.state->savepoint_fk_stack.clear();
            stmt.state->temp_tx_baseline = stmt.state->temp_schema_entries;
          }
          return begun;
        } else if constexpr (std::is_same_v<T, BoundCommitTransaction>) {
          if (!stmt.state->coordinator.autocommit() &&
              (stmt.state->deferred_fk_violations + stmt.state->deferred_imm_fk_violations) != 0) {
            return std::unexpected(
                DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
          }
          if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx); !synced.has_value()) {
            return synced;
          }
          if (!stmt.state->coordinator.autocommit()) {
            if (auto commit_ok = InvokeCommitHookIfSet(stmt.state->tx_hooks);
                !commit_ok.has_value()) {
              RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              [[maybe_unused]] const Status ex_rb = stmt.state->attached_dbs.RollbackTransaction();
              [[maybe_unused]] const Status rb = stmt.state->coordinator.Rollback();
              stmt.state->ResetTransactionForeignKeyState(true);
              ++stmt.state->mutation_generation;
              InvokeRollbackHookIfSet(stmt.state->tx_hooks);
              return commit_ok;
            }
          }
          Status committed = stmt.state->coordinator.Commit();
          if (committed.has_value()) {
            Status ex_committed = stmt.state->attached_dbs.CommitTransaction();
            CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            stmt.state->ResetTransactionForeignKeyState(false);
            ++stmt.state->mutation_generation;
            if (stmt.state->pager->journal_mode() == JournalMode::Wal) {
              InvokeWalHookIfSet(stmt.state->tx_hooks, "main",
                                 static_cast<int>(stmt.state->pager->page_count()));
            }
            if (!ex_committed.has_value()) {
              return ex_committed;
            }
          } else if (stmt.state->coordinator.autocommit()) {
            [[maybe_unused]] const Status ex_rb = stmt.state->attached_dbs.RollbackTransaction();
            RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            stmt.state->ResetTransactionForeignKeyState(true);
            ++stmt.state->mutation_generation;
            InvokeRollbackHookIfSet(stmt.state->tx_hooks);
            if (!stmt.state->attached_dbs.empty()) {
              stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
              stmt.state->catalog_initialized = false;
            }
          }
          return committed;
        } else if constexpr (std::is_same_v<T, BoundRollbackTransaction>) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
          Status ex_rolled = stmt.state->attached_dbs.RollbackTransaction();
          Status rolled = stmt.state->coordinator.Rollback();
          if (rolled.has_value() || stmt.state->coordinator.autocommit()) {
            stmt.state->ResetTransactionForeignKeyState(true);
            ++stmt.state->mutation_generation;
            InvokeRollbackHookIfSet(stmt.state->tx_hooks);
            if (!stmt.state->attached_dbs.empty()) {
              stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
              stmt.state->catalog_initialized = false;
            }
          }
          if (!rolled.has_value()) {
            return rolled;
          }
          return ex_rolled;
        } else if constexpr (std::is_same_v<T, BoundSavepoint>) {
          Status saved = stmt.state->coordinator.Savepoint(Utf8View{command.name});
          if (saved.has_value()) {
            if (auto ex = stmt.state->attached_dbs.Savepoint(Utf8View{command.name});
                !ex.has_value()) {
              [[maybe_unused]] const Status crb =
                  stmt.state->coordinator.RollbackTo(Utf8View{command.name});
              [[maybe_unused]] const Status crel =
                  stmt.state->coordinator.Release(Utf8View{command.name});
              return ex;
            }
            const int vtab_sp_id = static_cast<int>(stmt.state->savepoint_fk_stack.size());
            if (auto vsp = SavepointVirtualTableTransaction(stmt.state->vtab_tx, vtab_sp_id);
                !vsp.has_value()) {
              [[maybe_unused]] const Status erb =
                  stmt.state->attached_dbs.RollbackTo(Utf8View{command.name});
              [[maybe_unused]] const Status erel =
                  stmt.state->attached_dbs.Release(Utf8View{command.name});
              [[maybe_unused]] const Status crb =
                  stmt.state->coordinator.RollbackTo(Utf8View{command.name});
              [[maybe_unused]] const Status crel =
                  stmt.state->coordinator.Release(Utf8View{command.name});
              return vsp;
            }
            if (!stmt.state->explicit_transaction && stmt.state->savepoint_fk_stack.empty()) {
              stmt.state->temp_tx_baseline = stmt.state->temp_schema_entries;
            }
            using Snapshot = typename decltype(stmt.state->savepoint_fk_stack)::value_type;
            stmt.state->savepoint_fk_stack.push_back(Snapshot{
                .name = command.name,
                .deferred_fk = stmt.state->deferred_fk_violations,
                .deferred_imm_fk = stmt.state->deferred_imm_fk_violations,
                .temp_schema_entries = stmt.state->temp_schema_entries,
                .vtab_savepoint_id = vtab_sp_id,
                .vtab_pending_created_count = stmt.state->vtab_tx.pending_created.size(),
                .vtab_pending_dropped_count = stmt.state->vtab_tx.pending_dropped.size(),
            });
          } else if (stmt.state->coordinator.autocommit()) {
            [[maybe_unused]] const Status ex_rb = stmt.state->attached_dbs.RollbackTransaction();
            stmt.state->ResetTransactionForeignKeyState(true);
          }
          return saved;
        } else if constexpr (std::is_same_v<T, BoundReleaseSavepoint>) {
          std::optional<std::size_t> match_index;
          for (std::size_t idx = stmt.state->savepoint_fk_stack.size(); idx > 0U; --idx) {
            if (CatalogNamesEqual(stmt.state->savepoint_fk_stack[idx - 1U].name, command.name)) {
              match_index = idx - 1U;
              break;
            }
          }
          const bool commits_outer =
              match_index.has_value() && *match_index == 0U && !stmt.state->explicit_transaction;
          if (commits_outer &&
              (stmt.state->deferred_fk_violations + stmt.state->deferred_imm_fk_violations) != 0) {
            return std::unexpected(
                DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
          }
          if (commits_outer) {
            if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx);
                !synced.has_value()) {
              return synced;
            }
          }
          Status released = stmt.state->coordinator.Release(Utf8View{command.name});
          Status ex_released{};
          if (released.has_value()) {
            ex_released = stmt.state->attached_dbs.Release(Utf8View{command.name});
            if (match_index.has_value()) {
              const int vtab_sp_id = stmt.state->savepoint_fk_stack[*match_index].vtab_savepoint_id;
              [[maybe_unused]] const Status vrel =
                  ReleaseVirtualTableTransaction(stmt.state->vtab_tx, vtab_sp_id);
              stmt.state->savepoint_fk_stack.resize(*match_index);
            }
          }
          if (stmt.state->coordinator.autocommit()) {
            if (released.has_value()) {
              CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(false);
            } else {
              [[maybe_unused]] const Status ex_rb = stmt.state->attached_dbs.RollbackTransaction();
              RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(true);
            }
          }
          if (!released.has_value()) {
            return released;
          }
          return ex_released;
        } else {
          static_assert(std::is_same_v<T, BoundRollbackToSavepoint>);
          Status rolled = stmt.state->coordinator.RollbackTo(Utf8View{command.name});
          Status ex_rolled{};
          if (rolled.has_value()) {
            ex_rolled = stmt.state->attached_dbs.RollbackTo(Utf8View{command.name});
            if (!stmt.state->attached_dbs.empty()) {
              stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
              stmt.state->catalog_initialized = false;
            }
            for (std::size_t idx = stmt.state->savepoint_fk_stack.size(); idx > 0U; --idx) {
              if (CatalogNamesEqual(stmt.state->savepoint_fk_stack[idx - 1U].name, command.name)) {
                const auto& snap = stmt.state->savepoint_fk_stack[idx - 1U];
                const bool vtab_schema_changed =
                    snap.vtab_pending_created_count < stmt.state->vtab_tx.pending_created.size() ||
                    snap.vtab_pending_dropped_count < stmt.state->vtab_tx.pending_dropped.size();
                stmt.state->deferred_fk_violations = snap.deferred_fk;
                stmt.state->deferred_imm_fk_violations = snap.deferred_imm_fk;
                if (auto vrb = RollbackToVirtualTableTransaction(
                        stmt.state->vtab_tx,
                        VirtualTableSavepointRestore{
                            .savepoint_id = snap.vtab_savepoint_id,
                            .created_watermark = snap.vtab_pending_created_count,
                            .dropped_watermark = snap.vtab_pending_dropped_count,
                        },
                        stmt.state->registrations);
                    !vrb.has_value() && ex_rolled.has_value()) {
                  ex_rolled = std::move(vrb);
                }
                if (vtab_schema_changed) {
                  stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
                  stmt.state->catalog_initialized = false;
                }
                if (stmt.state->temp_schema_entries != snap.temp_schema_entries) {
                  stmt.state->temp_schema_entries = snap.temp_schema_entries;
                  stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
                  stmt.state->catalog_initialized = false;
                }
                stmt.state->savepoint_fk_stack.resize(idx);
                break;
              }
            }
          }
          if (!rolled.has_value()) {
            return rolled;
          }
          return ex_rolled;
        }
      },
      *stmt.transaction);
  if (!status.has_value()) {
    return std::unexpected(stmt.FormatTransactionError(std::move(status.error())));
  }
  return {};
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepAttachDetachImpl(Statement& stmt) try {
  if (!stmt.attach_detach.has_value()) {
    return stmt.Fail(DdlStepInternal("ATTACH/DETACH execution missing command"));
  }
  const AttachDetachCommand& cmd = *stmt.attach_detach;
  if (!stmt.state->coordinator.autocommit()) {
    return stmt.Fail(DdlStepError(ErrorCode::Generic,
                                  cmd.is_attach ? "cannot ATTACH database within transaction"
                                                : "cannot DETACH database within transaction"));
  }
  if (stmt.state->coordinator.statement_active()) {
    return stmt.Fail(DdlStepError(
        ErrorCode::Locked,
        cmd.is_attach ? "database is locked" : ("database " + cmd.schema_name + " is locked")));
  }
  if (cmd.is_attach) {
    std::string file_path;
    if (cmd.literal_path.has_value()) {
      file_path = *cmd.literal_path;
    } else if (stmt.execution != nullptr) {
      auto read_tx = stmt.state->coordinator.BeginStatement(
          TransactionStatementOptions{.access = StatementAccess::Read});
      if (!read_tx.has_value()) {
        return stmt.Fail(std::move(read_tx.error()));
      }
      ExtraStatementGroup extra_reads;
      const bool uses_extra = stmt.execution->program->uses_extra_databases();
      if (uses_extra) {
        if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
                std::nullopt, false, StatementRollbackMode::StatementScope, extra_reads);
            !ex.has_value()) {
          [[maybe_unused]] const Status rb = read_tx->Rollback(ex.error().code());
          return stmt.Fail(std::move(ex.error()));
        }
      }
      const auto generation = stmt.state->catalog_initialized
                                  ? std::optional<std::uint64_t>{stmt.state->catalog_generation}
                                  : std::nullopt;
      VmExecutionContext ctx{*stmt.state->database, generation, stmt.state->temporary_storage,
                             &stmt.state->interrupted};
      if (uses_extra) {
        ctx.WithExtraDatabases(extra_reads.vm_views);
      }
      if (auto attached_vm = stmt.execution->vm.AttachExecutionContext(ctx);
          !attached_vm.has_value()) {
        [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(attached_vm.error().code());
        [[maybe_unused]] const Status rb = read_tx->Rollback(attached_vm.error().code());
        return stmt.Fail(std::move(attached_vm.error()));
      }
      auto stepped = stmt.execution->vm.Step();
      if (!stepped.has_value()) {
        [[maybe_unused]] const Status det = stmt.execution->vm.DetachExecutionContext();
        [[maybe_unused]] const Status rst = stmt.execution->vm.Reset();
        [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(stepped.error().code());
        [[maybe_unused]] const Status rb = read_tx->Rollback(stepped.error().code());
        return stmt.Fail(std::move(stepped.error()));
      }
      if (*stepped == VmStep::Row && !stmt.execution->vm.row().empty()) {
        const SqlValue& val = stmt.execution->vm.row()[0];
        switch (val.type()) {
          case SqlValueType::Null:
            file_path.clear();
            break;
          case SqlValueType::Text:
            if (const auto tv = val.text_value(); tv.has_value()) {
              file_path = std::string{tv->bytes()};
            }
            break;
          case SqlValueType::Integer:
            if (const auto iv = val.integer_value(); iv.has_value()) {
              file_path = std::to_string(*iv);
            }
            break;
          case SqlValueType::Real: {
            if (const auto rv = val.real_value(); rv.has_value()) {
              std::array<char, 64> buf{};
              const int n = std::snprintf(buf.data(), buf.size(), "%.15g", *rv);
              if (n > 0) {
                file_path.assign(buf.data(), static_cast<std::size_t>(n));
              }
            }
            break;
          }
          case SqlValueType::Blob: {
            if (const auto bv = val.blob_value(); bv.has_value()) {
              file_path.assign(reinterpret_cast<const char*>(bv->data()), bv->size());
            }
            break;
          }
        }
      }
      if (stmt.execution->vm.has_execution_context()) {
        [[maybe_unused]] const Status det = stmt.execution->vm.DetachExecutionContext();
      }
      [[maybe_unused]] const Status rst = stmt.execution->vm.Reset();
      [[maybe_unused]] const Status ex_ok = extra_reads.Succeed();
      if (auto closed = read_tx->Succeed(); !closed.has_value()) {
        return stmt.Fail(std::move(closed.error()));
      }
    }
    const int attach_limit = stmt.state->limits.Get(WriteSession::LimitId::Attached);
    if (attach_limit >= 0 &&
        stmt.state->attached_dbs.attached_count() >= static_cast<std::size_t>(attach_limit)) {
      return stmt.Fail(DdlStepError(
          ErrorCode::Generic, "too many attached databases - max " + std::to_string(attach_limit)));
    }
    if (auto attached =
            stmt.state->attached_dbs.Attach(file_path, cmd.schema_name, &stmt.state->interrupted);
        !attached.has_value()) {
      return stmt.Fail(std::move(attached.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    stmt.state->prepared_cache.Clear();
    if (auto refreshed = stmt.state->RefreshCatalog(); !refreshed.has_value()) {
      [[maybe_unused]] const Status det = stmt.state->attached_dbs.Detach(cmd.schema_name);
      stmt.state->catalog_initialized = false;
      return stmt.Fail(std::move(refreshed.error()));
    }
  } else {
    if (auto detached = stmt.state->attached_dbs.Detach(cmd.schema_name); !detached.has_value()) {
      return stmt.Fail(std::move(detached.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    stmt.state->prepared_cache.Clear();
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepVacuumImpl(Statement& stmt) try {
  if (!stmt.vacuum.has_value()) {
    return stmt.Fail(DdlStepInternal("VACUUM execution missing command"));
  }
  const VacuumCommand& cmd = *stmt.vacuum;
  if (!stmt.state->coordinator.autocommit()) {
    return stmt.Fail(DdlStepError(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
  }
  if (stmt.state->coordinator.statement_active()) {
    return stmt.Fail(DdlStepError(ErrorCode::Busy, "cannot VACUUM - SQL statements in progress"));
  }
  std::string into_path;
  if (cmd.has_into) {
    if (cmd.into_literal_path.has_value()) {
      into_path = *cmd.into_literal_path;
    } else if (stmt.execution != nullptr) {
      auto read_tx = stmt.state->coordinator.BeginStatement(
          TransactionStatementOptions{.access = StatementAccess::Read});
      if (!read_tx.has_value()) {
        return stmt.Fail(std::move(read_tx.error()));
      }
      ExtraStatementGroup extra_reads;
      const bool uses_extra = stmt.execution->program->uses_extra_databases();
      if (uses_extra) {
        if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
                std::nullopt, false, StatementRollbackMode::StatementScope, extra_reads);
            !ex.has_value()) {
          [[maybe_unused]] const Status rb = read_tx->Rollback(ex.error().code());
          return stmt.Fail(std::move(ex.error()));
        }
      }
      const auto generation = stmt.state->catalog_initialized
                                  ? std::optional<std::uint64_t>{stmt.state->catalog_generation}
                                  : std::nullopt;
      VmExecutionContext vm_ctx{*stmt.state->database, generation, stmt.state->temporary_storage,
                                &stmt.state->interrupted};
      if (uses_extra) {
        vm_ctx.WithExtraDatabases(extra_reads.vm_views);
      }
      if (auto att = stmt.execution->vm.AttachExecutionContext(vm_ctx); !att.has_value()) {
        [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(att.error().code());
        [[maybe_unused]] const Status rb = read_tx->Rollback(att.error().code());
        return stmt.Fail(std::move(att.error()));
      }
      auto stepped = stmt.execution->vm.Step();
      bool valid_text = false;
      if (stepped.has_value() && *stepped == VmStep::Row && !stmt.execution->vm.row().empty()) {
        const SqlValue& val = stmt.execution->vm.row()[0];
        if (const auto tv = val.text_value(); tv.has_value()) {
          into_path.assign(tv->bytes());
          valid_text = true;
        }
      }
      if (stmt.execution->vm.has_execution_context()) {
        [[maybe_unused]] const Status det = stmt.execution->vm.DetachExecutionContext();
      }
      [[maybe_unused]] const Status rst = stmt.execution->vm.Reset();
      if (!stepped.has_value()) {
        [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(stepped.error().code());
        [[maybe_unused]] const Status rb = read_tx->Rollback(stepped.error().code());
        return stmt.Fail(std::move(stepped.error()));
      }
      [[maybe_unused]] const Status ex_ok = extra_reads.Succeed();
      if (auto closed = read_tx->Succeed(); !closed.has_value()) {
        return stmt.Fail(std::move(closed.error()));
      }
      if (!valid_text) {
        return stmt.Fail(DdlStepError(ErrorCode::Generic, "non-text filename"));
      }
    } else {
      return stmt.Fail(DdlStepError(ErrorCode::Generic, "non-text filename"));
    }
  }

  VacuumExecutionContext vac_ctx{
      .source_database = stmt.state->database,
      .source_pager = stmt.state->pager,
      .source_coordinator = &stmt.state->coordinator,
      .source_read_only = stmt.state->read_only,
      .interrupted = &stmt.state->interrupted,
  };
  if (cmd.database_index != kMainDatabaseIndex) {
    AttachedDatabaseSlot* const slot = stmt.state->attached_dbs.FindSlot(cmd.database_index);
    if (slot == nullptr) {
      if (cmd.database_index == kTempDatabaseIndex) {
        vac_ctx.source_database = nullptr;
        vac_ctx.source_pager = nullptr;
        vac_ctx.source_coordinator = nullptr;
        vac_ctx.source_read_only = false;
      } else {
        return stmt.Fail(DdlStepError(ErrorCode::Generic, "unknown database " + cmd.schema_name));
      }
    } else {
      vac_ctx.source_database = slot->database;
      vac_ctx.source_pager = slot->pager;
      vac_ctx.source_coordinator = &slot->coordinator;
      vac_ctx.source_read_only = slot->read_only;
    }
  }
  if (vac_ctx.source_coordinator != nullptr) {
    if (!vac_ctx.source_coordinator->autocommit()) {
      return stmt.Fail(DdlStepError(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
    }
    if (vac_ctx.source_coordinator->statement_active()) {
      return stmt.Fail(DdlStepError(ErrorCode::Busy, "cannot VACUUM - SQL statements in progress"));
    }
  }

  if (auto st = ExecuteVacuum(vac_ctx, cmd.has_into, into_path); !st.has_value()) {
    return stmt.Fail(std::move(st.error()));
  }
  if (!cmd.has_into) {
    ++stmt.state->catalog_generation;
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    ++stmt.state->mutation_generation;
    stmt.state->catalog_initialized = false;
    stmt.state->prepared_cache.Clear();
    if (cmd.database_index == kMainDatabaseIndex) {
      if (auto cleared = stmt.state->registrations.ClearConnectedVirtualTables();
          !cleared.has_value()) {
        return stmt.Fail(std::move(cleared.error()));
      }
    }
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> FinishSteppedExecutionImpl(Statement& stmt,
                                                           Result<VmStep> stepped) try {
  using State = decltype(stmt.lifecycle);
  if (!stepped.has_value()) {
    if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
      stmt.state->last_insert_rowid = *event;
    }
    const VmFailureAction failure_action = stmt.execution->vm.failure_action();
    Error error = ReconcileSchemaGuardFailure(*stmt.state, stmt.execution->vm.schema_expired(),
                                              std::move(stepped.error()));
    if (!stmt.execution->vm.schema_expired() && error.code() == ErrorCode::Constraint) {
      if (failure_action == VmFailureAction::Fail) {
        return stmt.FailPreservingPriorWork(std::move(error));
      }
      if (failure_action == VmFailureAction::Rollback) {
        return stmt.FailAndRollback(std::move(error), StatementRollbackMode::TransactionScope);
      }
    }
    return stmt.FailAndRollback(std::move(error));
  }
  if (*stepped == VmStep::Row) {
    stmt.lifecycle = State::Row;
    return WriteStep::Row;
  }
  if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
    stmt.state->last_insert_rowid = *event;
  }
  if (stmt.execution->vm.has_execution_context() &&
      !stmt.execution->vm.TryDetachExecutionContextFast()) {
    auto detached = stmt.execution->vm.DetachExecutionContext();
    if (!detached.has_value()) {
      return stmt.FailAndRollback(std::move(detached.error()));
    }
  }
  if (!stmt.refreshes_catalog && stmt.extra_statements.empty() &&
      stmt.active_fast_statement.has_value() && !stmt.pending_deferred_fk.has_value() &&
      !stmt.pending_deferred_imm_fk.has_value() &&
      !stmt.state->coordinator.pending_completion().has_value() &&
      stmt.state->coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
    if (stmt.execution->program->mutation_result().publishes_changes) {
      const std::uint64_t ch = stmt.execution->vm.change_count();
      stmt.state->changes = ch;
      stmt.state->total_changes += ch;
    }
    stmt.active_fast_statement.reset();
    stmt.lifecycle = State::Done;
    return WriteStep::Done;
  }
  if (stmt.refreshes_catalog) {
    if (!stmt.candidate_generation.has_value()) {
      return stmt.FailAndRollback(DdlStepInternal("schema candidate generation is missing"));
    }
    if (stmt.dropped_main_view_name.has_value()) {
      std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
        return entry.object_type == "trigger" && entry.target_scope == SchemaScope::Main &&
               CatalogNamesEqual(entry.target_name, *stmt.dropped_main_view_name);
      });
    }
    if (stmt.execution->program->uses_extra_databases()) {
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    }
    stmt.state->catalog_initialized = false;
    std::vector<AttachedCatalogDatabase> attached_sources;
    BtreeDatabase* temp_db_ptr = nullptr;
    if (!stmt.state->attached_dbs.empty()) {
      temp_db_ptr = stmt.state->attached_dbs.temp_database();
      stmt.state->attached_dbs.FillCatalogSources(attached_sources);
    }
    auto loaded =
        LoadCatalog(*stmt.state->database, CatalogLoadOptions{
                                               .generation = *stmt.candidate_generation,
                                               .temp_entries = stmt.state->temp_schema_entries,
                                               .temp_database = temp_db_ptr,
                                               .attached_databases = attached_sources,
                                           });
    if (!loaded.has_value()) {
      return stmt.FailAndRollback(std::move(loaded.error()));
    }
    stmt.state->catalog = std::move(*loaded);
    stmt.state->catalog_generation = *stmt.candidate_generation;
    stmt.state->catalog_initialized = true;
    stmt.state->attached_dbs.RecordLoadedCatalogCookies();
    stmt.state->prepared_cache.Clear();
  }
  if (stmt.execution->program->mutation_result().publishes_changes) {
    stmt.pending_changes = stmt.execution->vm.change_count();
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = State::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepExecutionImpl(Statement& stmt) try {
  using State = decltype(stmt.lifecycle);
  if (stmt.triggered != nullptr) {
    return stmt.StepTriggered(true);
  }
  if (stmt.lifecycle == State::Ready) {
    if (stmt.refreshes_catalog) {
      const auto next = NextCatalogGeneration(stmt.state->catalog_generation);
      if (!next.has_value()) {
        return stmt.Fail(DdlStepError(ErrorCode::TooLarge, "catalog generation is exhausted"));
      }
      stmt.candidate_generation = *next;
    }
    const BytecodeProgram& program = *stmt.execution->program;
    const bool uses_extra = program.uses_extra_databases();
    const std::optional<std::uint16_t> extra_write_db =
        uses_extra ? program.extra_write_database_index() : std::nullopt;
    if (extra_write_db == kTempDatabaseIndex) {
      if (auto ensured = stmt.state->EnsureTempDatabase(); !ensured.has_value()) {
        return stmt.Fail(std::move(ensured.error()));
      }
    }
    const StatementAccess access =
        uses_extra
            ? (program.writes_main_database() ? StatementAccess::Write : StatementAccess::Read)
            : ToStatementAccess(program.transaction_access());
    const bool needs_extra_snapshot =
        uses_extra || (stmt.refreshes_catalog && !stmt.state->attached_dbs.empty());
    const bool needs_shadow_sync =
        stmt.state->registrations.has_shadow_tables() && stmt.state->vtab_tx.touched.empty();
    if (program.requires_database_snapshot() || access == StatementAccess::Write ||
        needs_extra_snapshot || needs_shadow_sync ||
        stmt.state->coordinator.pending_completion().has_value()) {
      const TransactionStatementOptions stmt_options{
          .access = access,
          .rollback = access == StatementAccess::Read ? StatementRollbackMode::StatementScope
                                                      : ToRollbackMode(program.rollback_mode()),
          .uses_statement_journal =
              access == StatementAccess::Write && program.uses_statement_journal(),
          .read_only = access == StatementAccess::Read && program.read_only(),
      };
      TransactionCoordinator::FastStatementToken fast_token{};
      if (!needs_extra_snapshot &&
          stmt.state->coordinator.TryBeginStatementFast(stmt_options, fast_token)) {
        stmt.active_fast_statement = fast_token;
      } else {
        auto statement = stmt.state->coordinator.BeginStatement(stmt_options);
        if (!statement.has_value()) {
          if (statement.error().code() == ErrorCode::Interrupted) {
            stmt.state->interrupted.store(false, std::memory_order_release);
            return stmt.Fail(std::move(statement.error()));
          }
          return statement.error().code() == ErrorCode::Busy
                     ? stmt.Fail(std::move(statement.error()))
                     : stmt.FailAndRollback(std::move(statement.error()));
        }
        stmt.active_statement.emplace(std::move(*statement));
      }
      // Reload shadow-backed virtual tables (e.g. FTS5) if an external connection modified the DB
      // since our last sync (only when schema cookie matches and this connection has no
      // uncommitted virtual-table writes).
      if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
        return stmt.FailAndRollback(std::move(synced.error()));
      }
    }
    if (needs_extra_snapshot) {
      if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
              extra_write_db, program.uses_statement_journal(),
              ToRollbackMode(program.rollback_mode()), stmt.extra_statements);
          !ex.has_value()) {
        return stmt.FailAndRollback(std::move(ex.error()));
      }
      if (extra_write_db.has_value() &&
          stmt.extra_statements.WriterFor(*extra_write_db) == nullptr) {
        return stmt.FailAndRollback(
            DdlStepError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
      }
    }
    const auto generation = stmt.state->catalog_initialized
                                ? std::optional<std::uint64_t>{stmt.state->catalog_generation}
                                : std::nullopt;
    bool attached_fast = false;
    Status attached;
    if (access == StatementAccess::Write) {
      TransactionWriter* writer = nullptr;
      if (stmt.active_fast_statement.has_value()) {
        writer = stmt.active_fast_statement->writer;
      } else if (stmt.active_statement.has_value()) {
        writer = stmt.active_statement->writer();
      } else {
        return stmt.FailAndRollback(
            DdlStepInternal("write execution requires an active transaction"));
      }
      if (writer == nullptr) {
        return stmt.FailAndRollback(
            DdlStepInternal("write execution requires a transaction writer"));
      }
      VmExecutionContext ctx{*writer, generation, stmt.state->temporary_storage,
                             &stmt.state->interrupted};
      ctx.WithProgressHandler(&stmt.state->progress_handler);
      if (!stmt.extra_statements.vm_views.empty()) {
        ctx.WithExtraDatabases(stmt.extra_statements.vm_views);
      }
      attached_fast = !uses_extra && stmt.execution->vm.TryAttachExecutionContextFast(ctx);
      if (!attached_fast) {
        attached = stmt.execution->vm.AttachExecutionContext(ctx);
      }
    } else {
      VmExecutionContext ctx{*stmt.state->database, generation, stmt.state->temporary_storage,
                             &stmt.state->interrupted};
      ctx.WithProgressHandler(&stmt.state->progress_handler);
      if (!stmt.extra_statements.vm_views.empty()) {
        ctx.WithExtraDatabases(stmt.extra_statements.vm_views);
      }
      attached_fast = !uses_extra && stmt.execution->vm.TryAttachExecutionContextFast(ctx);
      if (!attached_fast) {
        attached = stmt.execution->vm.AttachExecutionContext(ctx);
      }
    }
    if (!attached_fast && !attached.has_value()) {
      Error error = ReconcileSchemaGuardFailure(*stmt.state, stmt.execution->vm.schema_expired(),
                                                std::move(attached.error()));
      if (error.code() == ErrorCode::OutOfMemory) {
        return std::unexpected(stmt.FailForOutOfMemory(true));
      }
      return stmt.FailAndRollback(std::move(error));
    }
  }
  auto stepped = stmt.execution->vm.Step();
  return FinishSteppedExecutionImpl(stmt, std::move(stepped));
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
}

template <typename Statement>
[[nodiscard]] bool TryStepFastImpl(Statement& stmt, WriteStep& out) noexcept {
  using State = decltype(stmt.lifecycle);
  if (!stmt.fast_step_eligible || stmt.deferred_done_after_fast_step ||
      stmt.pending_deferred_fk.has_value() || stmt.pending_deferred_imm_fk.has_value() ||
      stmt.execution->vm.has_pending_fast_error()) {
    return false;
  }
  auto& state = *stmt.state;
  if (state.progress_handler.callback != nullptr || state.tx_hooks.has_any_tx_hook()) {
    return false;
  }
  const BytecodeProgram& program = *stmt.execution->program;
  if (stmt.lifecycle == State::Row) {
    VmStep vm_step = VmStep::Done;
    if (!stmt.execution->vm.TryStepFast(vm_step)) {
      return false;
    }
    if (vm_step == VmStep::Row) {
      out = WriteStep::Row;
      return true;
    }
    if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
      state.last_insert_rowid = *event;
    }
    if (!stmt.execution->vm.TryDetachExecutionContextFast()) {
      stmt.deferred_done_after_fast_step = true;
      return false;
    }
    if (!stmt.active_fast_statement.has_value() ||
        (!state.coordinator.pending_completion().has_value() &&
         state.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token))) {
      if (program.mutation_result().publishes_changes) {
        const std::uint64_t ch = stmt.execution->vm.change_count();
        state.changes = ch;
        state.total_changes += ch;
        ++state.mutation_generation;
      }
      stmt.active_fast_statement.reset();
      stmt.lifecycle = State::Done;
      out = WriteStep::Done;
      return true;
    }
    stmt.deferred_done_after_fast_step = true;
    return false;
  }
  if (stmt.lifecycle != State::Ready) {
    return false;
  }
  if (state.prepare_read.active()) {
    return false;
  }
  if (state.coordinator.TakeSchemaResetRequest()) {
    state.expired_catalog_generation = state.catalog_generation;
    state.catalog_initialized = false;
  }
  if (stmt.execution->vm.schema_expired() ||
      program.schema_version().generation <= state.expired_catalog_generation ||
      stmt.compiled_fk_config_generation != state.fk_config_generation ||
      stmt.compiled_registration_generation != state.registrations.generation() ||
      state.coordinator.pending_completion().has_value() || !state.catalog_initialized) {
    return false;
  }
  const StatementAccess access = program.transaction_access() == ProgramTransactionAccess::Write
                                     ? StatementAccess::Write
                                     : StatementAccess::Read;
  const bool needs_txn = program.requires_database_snapshot() || access == StatementAccess::Write;
  if (state.registrations.has_shadow_tables()) {
    return false;
  }
  TransactionCoordinator::FastStatementToken fast_token{};
  if (needs_txn) {
    const StatementRollbackMode rollback_mode =
        (access == StatementAccess::Read ||
         program.rollback_mode() == ProgramRollbackMode::StatementScope)
            ? StatementRollbackMode::StatementScope
            : StatementRollbackMode::TransactionScope;
    const TransactionStatementOptions stmt_options{
        .access = access,
        .rollback = rollback_mode,
        .uses_statement_journal = program.uses_statement_journal(),
        .read_only = program.read_only(),
    };
    if (!state.coordinator.TryBeginStatementFast(stmt_options, fast_token)) {
      return false;
    }
    stmt.active_fast_statement = fast_token;
  }
  const std::optional<std::uint64_t> generation{state.catalog_generation};
  bool attached_fast = false;
  if (access == StatementAccess::Write) {
    if (!stmt.active_fast_statement.has_value() || stmt.active_fast_statement->writer == nullptr) {
      return false;
    }
    const VmExecutionContext ctx{*stmt.active_fast_statement->writer, generation,
                                 state.temporary_storage, &state.interrupted};
    attached_fast = stmt.execution->vm.TryAttachExecutionContextFast(ctx);
  } else {
    const VmExecutionContext ctx{*state.database, generation, state.temporary_storage,
                                 &state.interrupted};
    attached_fast = stmt.execution->vm.TryAttachExecutionContextFast(ctx);
  }
  if (!attached_fast) {
    if (stmt.active_fast_statement.has_value() &&
        state.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
      stmt.active_fast_statement.reset();
    }
    return false;
  }
  VmStep vm_step = VmStep::Done;
  if (!stmt.execution->vm.TryStepFast(vm_step)) {
    return false;
  }
  if (vm_step == VmStep::Row) {
    stmt.lifecycle = State::Row;
    out = WriteStep::Row;
    return true;
  }
  if (const auto event = stmt.execution->vm.last_insert_rowid_event(); event.has_value()) {
    state.last_insert_rowid = *event;
  }
  if (!stmt.execution->vm.TryDetachExecutionContextFast()) {
    stmt.deferred_done_after_fast_step = true;
    return false;
  }
  if (!stmt.active_fast_statement.has_value() ||
      state.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
    if (program.mutation_result().publishes_changes) {
      const std::uint64_t ch = stmt.execution->vm.change_count();
      state.changes = ch;
      state.total_changes += ch;
      ++state.mutation_generation;
    }
    stmt.active_fast_statement.reset();
    stmt.lifecycle = State::Done;
    out = WriteStep::Done;
    return true;
  }
  stmt.deferred_done_after_fast_step = true;
  return false;
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_
