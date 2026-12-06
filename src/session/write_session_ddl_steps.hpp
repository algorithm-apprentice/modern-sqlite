#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_

#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_internal.hpp"
#include "write_session_alter.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite::session_detail {

[[nodiscard]] inline Error DdlStepError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] inline Error DdlStepInternal(std::string message) {
  return Error::Create(ErrorCode::kInternal, std::move(message));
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
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::kBusy ? stmt.Fail(std::move(tx.error()))
                                                 : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  TransactionWriter* const writer = stmt.active_statement->writer();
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
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepAlterTableImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
  const auto reg_snap = stmt.state->registrations.snapshot();
  const AlterTableExecutionContext alter_ctx{
      .database = stmt.state->database,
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = no_op ? StatementAccess::kRead : StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = !no_op,
      .read_only = no_op,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::kBusy ? stmt.Fail(std::move(tx.error()))
                                                 : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  TransactionWriter* const writer = stmt.active_statement->writer();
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
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepDropObjectImpl(stmt, true);
  }
  const std::uint32_t current_schema_format =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
  const auto reg_snap = stmt.state->registrations.snapshot();
  const DropExecutionContext drop_ctx{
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
  auto executed = ExecuteDropObject(*stmt.drop_object, drop_ctx);
  if (!executed.has_value()) {
    const bool was_drop_table =
        stmt.drop_object.has_value() && stmt.drop_object->kind == BoundDropObjectKind::kTable;
    const ErrorCode err_code = executed.error().code();
    const Status rolled = stmt.RollbackActiveStatement(err_code);
    if (was_drop_table && stmt.state->foreign_keys &&
        (err_code == ErrorCode::kConstraint || err_code == ErrorCode::kInterrupted ||
         err_code == ErrorCode::kOutOfMemory)) {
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
        stmt.FailAndRollback(DdlStepError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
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
      stmt.drop_object.has_value() && stmt.drop_object->kind == BoundDropObjectKind::kTable;
  const bool drop_is_vtab = stmt.drop_object.has_value() && stmt.drop_object->is_virtual_table;
  const std::string dropped_name =
      stmt.drop_object.has_value() ? stmt.drop_object->object_name : "";
  const auto dropped_vtab =
      drop_is_vtab ? stmt.state->registrations.FindConnectedVirtualTable(dropped_name) : nullptr;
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
        return entry.object_type == "trigger" && entry.target_scope == SchemaScope::kMain &&
               CatalogNamesEqual(entry.target_name, dropped_name);
      });
    }
    if (drop_is_vtab && dropped_vtab != nullptr) {
      if (was_autocommit) {
        [[maybe_unused]] const Status d = dropped_vtab->Destroy();
        [[maybe_unused]] const Status r =
            stmt.state->registrations.RemoveConnectedVirtualTable(dropped_name);
      } else {
        stmt.state->vtab_tx.pending_dropped.emplace_back(dropped_name, dropped_vtab);
      }
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
      .access = no_op ? StatementAccess::kRead : StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = !no_op,
      .read_only = no_op,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::kBusy ? stmt.Fail(std::move(tx.error()))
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
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
    return stmt.Fail(DdlStepError(ErrorCode::kInterrupted, "statement execution was interrupted"));
  }
  const bool is_autocommit = stmt.state->coordinator.autocommit();
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!tx.has_value()) {
    return already_recompiled && tx.error().code() == ErrorCode::kBusy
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
    if (auto rb = stmt.RollbackActiveStatement(ErrorCode::kSchemaChanged); !rb.has_value()) {
      return stmt.Fail(std::move(rb.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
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
                                                       .registrations = &stmt.state->registrations,
                                                   });
  if (!created.has_value()) {
    const Status rolled = stmt.RollbackActiveStatement(created.error().code());
    return stmt.Fail(rolled.has_value() ? std::move(created.error())
                                        : CombineErrors(created.error(), rolled.error(),
                                                        "CREATE VIRTUAL TABLE rollback"));
  }
  const std::string created_name = stmt.create_vtab->table_name;
  if (!no_op && !is_autocommit && *created != nullptr) {
    stmt.state->vtab_tx.pending_created.emplace_back(created_name, *created);
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (!no_op && is_autocommit && *created != nullptr) {
      [[maybe_unused]] const Status d = (*created)->Destroy();
      [[maybe_unused]] const Status r =
          stmt.state->registrations.RemoveConnectedVirtualTable(created_name);
    }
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
    return stmt.Fail(DdlStepError(ErrorCode::kInterrupted, "statement execution was interrupted"));
  }
  const bool is_autocommit = stmt.state->coordinator.autocommit();
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!tx.has_value()) {
    return already_recompiled && tx.error().code() == ErrorCode::kBusy
               ? stmt.Fail(std::move(tx.error()))
               : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  const std::uint32_t live_cookie =
      stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
  if (live_cookie != stmt.vtab_mutation->required_catalog_version.schema_cookie) {
    if (auto rb = stmt.RollbackActiveStatement(ErrorCode::kSchemaChanged); !rb.has_value()) {
      return stmt.Fail(std::move(rb.error()));
    }
    stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    stmt.state->catalog_initialized = false;
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
    }
    if (auto r = stmt.state->RefreshCatalog(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    if (auto r = stmt.Recompile(); !r.has_value()) {
      return stmt.Fail(std::move(r.error()));
    }
    return StepVirtualTableMutationImpl(stmt, true);
  }
  const auto reg_snap = stmt.state->registrations.snapshot();
  auto executed =
      ExecuteVirtualTableMutation(*stmt.vtab_mutation, stmt.vtab_parameters,
                                  VirtualTableMutationContext{
                                      .database = stmt.state->database,
                                      .catalog = stmt.state->catalog,
                                      .catalog_generation = stmt.state->catalog_generation,
                                      .temporary_storage = &stmt.state->temporary_storage,
                                      .interrupted = &stmt.state->interrupted,
                                      .registrations = reg_snap.get(),
                                      .tx_state = &stmt.state->vtab_tx,
                                  });
  if (!executed.has_value()) {
    if (is_autocommit) {
      RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
    }
    const Status rolled = stmt.RollbackActiveStatement(executed.error().code());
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
  auto tx = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = no_op ? StatementAccess::kRead : StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = !no_op,
      .read_only = no_op,
  });
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(tx.error()));
    }
    return tx.error().code() == ErrorCode::kBusy ? stmt.Fail(std::move(tx.error()))
                                                 : stmt.FailAndRollback(std::move(tx.error()));
  }
  stmt.active_statement.emplace(std::move(*tx));
  TransactionWriter* const writer = stmt.active_statement->writer();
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
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
    }
    auto recompiled = stmt.Recompile();
    if (!recompiled.has_value()) {
      return stmt.Fail(std::move(recompiled.error()));
    }
    return StepCreateTableAsSelectImpl(stmt, true);
  }
  const CtasExecutionContext ctas_ctx{
      .database = stmt.state->database,
      .pager = stmt.state->pager,
      .writer = writer,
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
      .access = StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!statement.has_value()) {
    if (statement.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(statement.error()));
    }
    return statement.error().code() == ErrorCode::kBusy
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
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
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
  };
  auto outcome = ExecuteTriggeredMutation(exec_ctx, *stmt.triggered, stmt.triggered_parameters);
  if (!outcome.has_value()) {
    const auto& fail = outcome.error();
    if (fail.last_insert_rowid.has_value()) {
      stmt.state->last_insert_rowid = *fail.last_insert_rowid;
    }
    if (fail.error.code() == ErrorCode::kConstraint) {
      if (fail.action == VmFailureAction::kFail) {
        const std::int64_t next_deferred =
            stmt.state->deferred_fk_violations + fail.delta_deferred_fk;
        const std::int64_t next_deferred_imm =
            stmt.state->deferred_imm_fk_violations + fail.delta_deferred_imm_fk;
        if (stmt.state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
          auto rolled = stmt.FailAndRollback(
              DdlStepError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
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
      if (fail.action == VmFailureAction::kRollback) {
        auto rolled = stmt.FailAndRollback(fail.error, StatementRollbackMode::kTransaction);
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
        stmt.FailAndRollback(DdlStepError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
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
    stmt.lifecycle = decltype(stmt.lifecycle)::kRow;
    return WriteStep::kRow;
  }
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
    return stmt.Fail(DdlStepError(ErrorCode::kInterrupted, "PRAGMA execution was interrupted"));
  }
  auto statement = stmt.state->coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::kWrite,
      .rollback = StatementRollbackMode::kStatement,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!statement.has_value()) {
    if (statement.error().code() == ErrorCode::kInterrupted) {
      stmt.state->interrupted.store(false, std::memory_order_release);
      return stmt.Fail(std::move(statement.error()));
    }
    return statement.error().code() == ErrorCode::kBusy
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
  const bool updates_schema = stmt.pragma->kind == BoundPragmaKind::kSchemaVersion;
  Status updated;
  if (stmt.pragma->kind == BoundPragmaKind::kUserVersion) {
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
    return stmt.Fail(DdlStepError(ErrorCode::kInterrupted, "TEMP schema DDL was interrupted"));
  }
  if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
    auto refreshed = stmt.state->RefreshCatalog();
    if (!refreshed.has_value()) {
      return stmt.Fail(std::move(refreshed.error()));
    }
  }
  if (stmt.temp_ddl->required_catalog_version != stmt.state->catalog->version()) {
    if (already_recompiled) {
      return stmt.Fail(DdlStepError(ErrorCode::kSchemaChanged, "database schema has changed"));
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
      case BoundSchemaDdlKind::kCreateView:
        stmt.state->temp_schema_entries.push_back(TempSchemaEntry{
            .object_type = "view",
            .object_name = ddl.object_name,
            .target_name = ddl.object_name,
            .target_scope = SchemaScope::kTemp,
            .sql = ddl.canonical_sql,
        });
        stmt.state->temp_schema_ever_opened = true;
        break;
      case BoundSchemaDdlKind::kCreateTrigger:
        stmt.state->temp_schema_entries.push_back(TempSchemaEntry{
            .object_type = "trigger",
            .object_name = ddl.object_name,
            .target_name = ddl.target_name,
            .target_scope = ddl.target_scope,
            .sql = ddl.canonical_sql,
        });
        stmt.state->temp_schema_ever_opened = true;
        break;
      case BoundSchemaDdlKind::kDropView:
        std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
          if (entry.object_type == "view" &&
              CatalogNamesEqual(entry.object_name, ddl.object_name)) {
            return true;
          }
          if (entry.object_type == "trigger" && entry.target_scope == SchemaScope::kTemp &&
              CatalogNamesEqual(entry.target_name, ddl.object_name)) {
            return true;
          }
          return false;
        });
        break;
      case BoundSchemaDdlKind::kDropTrigger:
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
  stmt.lifecycle = decltype(stmt.lifecycle)::kDone;
  return WriteStep::kDone;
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
          TransactionMode mode = TransactionMode::kDeferred;
          if (command.mode == BeginTransactionMode::kImmediate) {
            mode = TransactionMode::kImmediate;
          } else if (command.mode == BeginTransactionMode::kExclusive) {
            mode = TransactionMode::kExclusive;
          }
          Status begun = stmt.state->coordinator.Begin(mode);
          if (begun.has_value()) {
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
                DdlStepError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
          }
          if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx); !synced.has_value()) {
            return synced;
          }
          Status committed = stmt.state->coordinator.Commit();
          if (committed.has_value()) {
            CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            stmt.state->ResetTransactionForeignKeyState(false);
          } else if (stmt.state->coordinator.autocommit()) {
            RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            stmt.state->ResetTransactionForeignKeyState(true);
          }
          return committed;
        } else if constexpr (std::is_same_v<T, BoundRollbackTransaction>) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
          Status rolled = stmt.state->coordinator.Rollback();
          if (rolled.has_value() || stmt.state->coordinator.autocommit()) {
            stmt.state->ResetTransactionForeignKeyState(true);
          }
          return rolled;
        } else if constexpr (std::is_same_v<T, BoundSavepoint>) {
          Status saved = stmt.state->coordinator.Savepoint(Utf8View{command.name});
          if (saved.has_value()) {
            if (!stmt.state->explicit_transaction && stmt.state->savepoint_fk_stack.empty()) {
              stmt.state->temp_tx_baseline = stmt.state->temp_schema_entries;
            }
            using Snapshot = typename decltype(stmt.state->savepoint_fk_stack)::value_type;
            stmt.state->savepoint_fk_stack.push_back(Snapshot{
                .name = command.name,
                .deferred_fk = stmt.state->deferred_fk_violations,
                .deferred_imm_fk = stmt.state->deferred_imm_fk_violations,
                .temp_schema_entries = stmt.state->temp_schema_entries,
            });
          } else if (stmt.state->coordinator.autocommit()) {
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
                DdlStepError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
          }
          if (commits_outer) {
            if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx);
                !synced.has_value()) {
              return synced;
            }
          }
          Status released = stmt.state->coordinator.Release(Utf8View{command.name});
          if (released.has_value() && match_index.has_value()) {
            stmt.state->savepoint_fk_stack.resize(*match_index);
          }
          if (stmt.state->coordinator.autocommit()) {
            if (released.has_value()) {
              CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(false);
            } else {
              RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(true);
            }
          }
          return released;
        } else {
          static_assert(std::is_same_v<T, BoundRollbackToSavepoint>);
          Status rolled = stmt.state->coordinator.RollbackTo(Utf8View{command.name});
          if (rolled.has_value()) {
            for (std::size_t idx = stmt.state->savepoint_fk_stack.size(); idx > 0U; --idx) {
              if (CatalogNamesEqual(stmt.state->savepoint_fk_stack[idx - 1U].name, command.name)) {
                stmt.state->deferred_fk_violations =
                    stmt.state->savepoint_fk_stack[idx - 1U].deferred_fk;
                stmt.state->deferred_imm_fk_violations =
                    stmt.state->savepoint_fk_stack[idx - 1U].deferred_imm_fk;
                if (stmt.state->temp_schema_entries !=
                    stmt.state->savepoint_fk_stack[idx - 1U].temp_schema_entries) {
                  stmt.state->temp_schema_entries =
                      stmt.state->savepoint_fk_stack[idx - 1U].temp_schema_entries;
                  stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
                  stmt.state->catalog_initialized = false;
                }
                stmt.state->savepoint_fk_stack.resize(idx);
                break;
              }
            }
          }
          return rolled;
        }
      },
      *stmt.transaction);
  if (!status.has_value()) {
    return std::unexpected(stmt.FormatTransactionError(std::move(status.error())));
  }
  return {};
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_STEPS_HPP_
