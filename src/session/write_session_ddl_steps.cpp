#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_internal.hpp"
#include "write_session_alter.hpp"
#include "write_session_attached.hpp"
#include "write_session_ddl_helpers.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_ext.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"
#include "write_statement_impl.hpp"

namespace modern_sqlite {

using namespace session_detail;

Result<WriteStep> WriteStatement::Impl::StepAlterTable(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled, VersionedDdlAcquireOptions{.label = "ALTER TABLE"},
        +[](const Impl& s) {
          return s.cold != nullptr && s.cold->alter.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->alter->required_catalog_version,
                           .target_db = s.cold->alter->database_index,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    const std::uint32_t current_schema_format =
        acquired->target_pager->header() != nullptr
            ? acquired->target_pager->header()->schema_format()
            : 4U;
    const auto reg_snap = stmt.state->registrations.snapshot();
    const AlterTableExecutionContext alter_ctx{
        .database = acquired->target_database,
        .writer = acquired->writer,
        .current_catalog = stmt.state->catalog,
        .catalog_generation = stmt.state->catalog_generation,
        .schema_format = current_schema_format,
        .temporary_storage = &stmt.state->temporary_storage,
        .interrupted = &stmt.state->interrupted,
        .foreign_keys = stmt.state->foreign_keys,
        .registrations = reg_snap.get(),
    };
    const Status executed = ExecuteAlterTable(*stmt.cold->alter, alter_ctx);
    if (!executed.has_value()) {
      return FailRollbackCombined(stmt, executed.error(), "ALTER TABLE rollback");
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    InvalidateCatalog(*stmt.state);
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepDropObject(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold != nullptr && stmt.cold->drop_object.has_value() &&
        !stmt.cold->drop_object->no_op && stmt.state->catalog != nullptr &&
        stmt.cold->drop_object->required_catalog_version == stmt.state->catalog->version() &&
        (stmt.cold->drop_object->kind == BoundDropObjectKind::Table ||
         stmt.cold->drop_object->kind == BoundDropObjectKind::Index) &&
        (stmt.state->coordinator.statement_active() ||
         stmt.state->attached_dbs.HasAnyActiveStatement())) {
      return stmt.Fail(Error::Create(ErrorCode::Locked, "database table is locked"));
    }
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "DROP",
            .begin_extra_when_any_attached = stmt.state->foreign_keys,
            .write_all_extra_writable = stmt.state->foreign_keys,
            .sync_shadow_tables = stmt.state->foreign_keys,
        },
        +[](const Impl& s) {
          return s.cold != nullptr && s.cold->drop_object.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->drop_object->required_catalog_version,
                           .target_db = s.cold->drop_object->database_index,
                           .no_op = s.cold->drop_object->no_op,
                           .always_write_main = s.state->foreign_keys && !s.state->read_only,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    if (stmt.cold != nullptr && stmt.cold->drop_object.has_value() && !acquired->no_op &&
        (stmt.cold->drop_object->kind == BoundDropObjectKind::Table ||
         stmt.cold->drop_object->kind == BoundDropObjectKind::Index)) {
      const std::size_t own_extra_count = stmt.extra_statements.statements.size();
      if (stmt.state->coordinator.active_statement_count() > 1U ||
          stmt.state->attached_dbs.TotalActiveStatementCount() > own_extra_count) {
        return FailRollbackCombined(
            stmt, Error::Create(ErrorCode::Locked, "database table is locked"), "DROP rollback");
      }
    }
    const std::uint32_t current_schema_format =
        acquired->target_pager->header() != nullptr
            ? acquired->target_pager->header()->schema_format()
            : 4U;
    const auto reg_snap = stmt.state->registrations.snapshot();
    const DropExecutionContext drop_ctx = BuildDropExecutionContext(
        *stmt.state, acquired->target_database, acquired->writer, current_schema_format,
        reg_snap.get(), stmt.extra_statements.vm_views,
        stmt.active_statement.has_value() ? stmt.active_statement->writer() : nullptr);
    StatementVtabSavepointGuard drop_vtab_sp{
        .state = stmt.state.get(),
        .savepoint_id = kStatementTriggerVtabSavepointId,
        .created_watermark = stmt.state->vtab_tx.pending_created.size(),
        .dropped_watermark = stmt.state->vtab_tx.pending_dropped.size(),
        .armed = false,
    };
    if (stmt.state->foreign_keys &&
        (!acquired->was_autocommit || stmt.HasOtherActiveWriteStatements())) {
      if (auto vsp =
              SavepointVirtualTableTransaction(stmt.state->vtab_tx, drop_vtab_sp.savepoint_id);
          !vsp.has_value()) {
        return FailRollbackCombined(stmt, std::move(vsp.error()),
                                    "DROP virtual table savepoint rollback");
      }
      drop_vtab_sp.armed = true;
    }
    auto executed = ExecuteDropObject(*stmt.cold->drop_object, drop_ctx);
    if (!executed.has_value()) {
      const bool was_drop_table = stmt.cold != nullptr && stmt.cold->drop_object.has_value() &&
                                  stmt.cold->drop_object->kind == BoundDropObjectKind::Table;
      const ErrorCode err_code = executed.error().code();
      const Status rolled = stmt.RollbackActiveStatement(err_code);
      drop_vtab_sp.RollbackAndRelease();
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
      drop_vtab_sp.Disarm();
      auto rolled = stmt.FailAndRollback(
          Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
      stmt.state->ResetTransactionForeignKeyState(true);
      stmt.state->changes = 0;
      return rolled;
    }
    stmt.pending_changes = executed->fk_delete_changes;
    stmt.pending_deferred_fk = executed->delta_deferred_fk;
    stmt.pending_deferred_imm_fk = executed->delta_deferred_imm_fk;
    const bool drop_is_table = stmt.cold != nullptr && stmt.cold->drop_object.has_value() &&
                               stmt.cold->drop_object->kind == BoundDropObjectKind::Table;
    const bool drop_is_vtab = stmt.cold != nullptr && stmt.cold->drop_object.has_value() &&
                              stmt.cold->drop_object->is_virtual_table;
    const std::string dropped_name = (stmt.cold != nullptr && stmt.cold->drop_object.has_value())
                                         ? stmt.cold->drop_object->object_name
                                         : "";
    const auto dropped_vtab_snap =
        drop_is_vtab ? stmt.state->registrations.FindConnectedVirtualTableSnapshot(dropped_name)
                     : std::nullopt;
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!completed.has_value()) {
      drop_vtab_sp.RollbackAndRelease();
      if (!acquired->no_op) {
        InvalidateCatalog(*stmt.state);
      }
      return stmt.Fail(std::move(completed.error()));
    }
    drop_vtab_sp.Release();
    if (!acquired->no_op) {
      if (drop_is_table) {
        std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
          return entry.object_type == "trigger" && entry.target_scope == SchemaScope::Main &&
                 CatalogNamesEqual(entry.target_name, dropped_name);
        });
      }
      if (drop_is_vtab && dropped_vtab_snap.has_value() &&
          dropped_vtab_snap->entry.instance != nullptr) {
        if (acquired->was_autocommit) {
          InvalidateCatalog(*stmt.state);
          [[maybe_unused]] const Status d = dropped_vtab_snap->entry.instance->Destroy();
          [[maybe_unused]] const Status r =
              stmt.state->registrations.RemoveConnectedVirtualTableIfMatches(
                  dropped_name, dropped_vtab_snap->entry.instance.get());
        } else {
          stmt.state->vtab_tx.pending_dropped.push_back(PendingVirtualTableEntry{
              .entry = dropped_vtab_snap->entry,
              .synced_data_version = dropped_vtab_snap->synced_data_version,
              .synced_mutation_generation = dropped_vtab_snap->synced_mutation_generation,
              .shadow_root_page = dropped_vtab_snap->shadow_root_page,
              .shadow_root_pages = dropped_vtab_snap->shadow_root_pages,
          });
        }
      }
      InvalidateCatalog(*stmt.state);
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepReindex(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "REINDEX",
            .begin_extra_when_any_attached = true,
            .write_all_extra_writable = true,
        },
        +[](const Impl& s) {
          return s.cold != nullptr && s.cold->reindex.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->reindex->required_catalog_version,
                           .no_op = s.cold->reindex->indexes.empty(),
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    const std::uint32_t current_schema_format =
        stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
    const auto reg_snap = stmt.state->registrations.snapshot();
    const DropExecutionContext ctx = BuildDropExecutionContext(
        *stmt.state, stmt.state->database, acquired->writer, current_schema_format, reg_snap.get(),
        stmt.extra_statements.vm_views,
        stmt.active_statement.has_value() ? stmt.active_statement->writer() : nullptr);
    auto executed = ExecuteReindex(*stmt.cold->reindex, ctx);
    if (!executed.has_value()) {
      return FailRollbackCombined(stmt, std::move(executed.error()), "REINDEX rollback");
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepCreateVirtualTable(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "CREATE VIRTUAL TABLE",
            .check_interrupted_before_tx = true,
        },
        +[](const Impl& s) {
          return s.cold != nullptr && s.cold->create_vtab.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->create_vtab->required_catalog_version,
                           .no_op = s.cold->create_vtab->no_op,
                           .always_write_main = true,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    const std::uint32_t fmt =
        stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format() : 4U;
    auto created = ExecuteCreateVirtualTable(
        *stmt.cold->create_vtab,
        CreateVirtualTableContext{
            .pager = stmt.state->pager,
            .database = stmt.state->database,
            .writer = acquired->writer,
            .schema_format = fmt,
            .mutation_generation = stmt.state->shadow_vtab_mutation_generation,
            .catalog = stmt.state->catalog,
            .registrations = &stmt.state->registrations,
        });
    if (!created.has_value()) {
      return FailRollbackCombined(stmt, std::move(created.error()),
                                  "CREATE VIRTUAL TABLE rollback");
    }
    const std::string created_name = stmt.cold->create_vtab->table_name;
    const std::string created_module = stmt.cold->create_vtab->module_name;
    const std::vector<std::string> created_args = stmt.cold->create_vtab->module_arguments;
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!completed.has_value()) {
      if (!acquired->no_op && created->instance != nullptr) {
        [[maybe_unused]] const Status d = created->instance->Destroy();
        [[maybe_unused]] const Status r =
            stmt.state->registrations.RemoveConnectedVirtualTableIfMatches(created_name,
                                                                           created->instance.get());
      }
      if (!acquired->no_op) {
        InvalidateCatalog(*stmt.state);
      }
      return stmt.Fail(std::move(completed.error()));
    }
    if (!acquired->no_op && !acquired->was_autocommit && created->instance != nullptr) {
      stmt.state->vtab_tx.pending_created.push_back(PendingVirtualTableEntry{
          .entry =
              ConnectedVirtualTableEntry{
                  .table_name = created_name,
                  .module_name = created_module,
                  .module_arguments = created_args,
                  .instance = created->instance,
              },
          .synced_data_version = created->synced_data_version,
          .synced_mutation_generation = created->synced_mutation_generation,
          .shadow_root_page = created->shadow_root_page,
          .shadow_root_pages = created->shadow_root_pages,
      });
    }
    if (!acquired->no_op) {
      InvalidateCatalog(*stmt.state);
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepVirtualTableMutation(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(
      stmt,
      [&]() -> Result<WriteStep> {
        auto acquired = AcquireVersionedDdlTransaction(
            stmt, already_recompiled,
            VersionedDdlAcquireOptions{
                .label = "virtual table mutation",
                .check_interrupted_before_tx = true,
                .begin_extra_when_any_attached = true,
                .sync_shadow_tables = true,
            },
            +[](const Impl& s) {
              return s.cold != nullptr && s.cold->vtab_mutation != nullptr
                         ? VersionedDdlDescriptor{
                               .present = true,
                               .required_version =
                                   s.cold->vtab_mutation->required_catalog_version,
                               .always_write_main = true,
                           }
                         : VersionedDdlDescriptor{};
            });
        if (!acquired.has_value()) {
          return std::unexpected(std::move(acquired.error()));
        }
        const bool is_autocommit = acquired->was_autocommit;
        const std::uint32_t current_schema_format =
            stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_format()
                                                   : 4U;
        const auto reg_snap = stmt.state->registrations.snapshot();
        VirtualTableMutationResult partial_on_fail{};
        auto executed = ExecuteVirtualTableMutation(
            *stmt.cold->vtab_mutation, stmt.cold->vtab_parameters,
            VirtualTableMutationContext{
                .database = stmt.state->database,
                .writer = acquired->writer,
                .schema_format = current_schema_format,
                .catalog = stmt.state->catalog,
                .catalog_generation = stmt.state->catalog_generation,
                .temporary_storage = &stmt.state->temporary_storage,
                .interrupted = &stmt.state->interrupted,
                .registrations = reg_snap.get(),
                .registrations_owner = reg_snap,
                .internal_sql_cache = &stmt.state->internal_sql_cache,
                .extra_databases = stmt.extra_statements.vm_views,
                .tx_state = &stmt.state->vtab_tx,
                .authorizer = &stmt.state->authorizer,
                .limits = &stmt.state->limits,
                .vm_limits = stmt.state->limits.vm_limits(),
                .reverse_unordered_selects = stmt.state->reverse_unordered_selects,
            },
            &partial_on_fail);
        if (!executed.has_value()) {
          if (stmt.cold->vtab_mutation->conflict_action == ConflictAction::Fail &&
              executed.error().code() == ErrorCode::Constraint && partial_on_fail.changes > 0U) {
            if (is_autocommit) {
              if (auto synced =
                      SyncVirtualTableTransaction(stmt.state->vtab_tx,
                                                  VirtualTableShadowFlushContext{
                                                      .database = stmt.state->database,
                                                      .writer = acquired->writer,
                                                      .schema_format = current_schema_format,
                                                      .catalog = stmt.state->catalog,
                                                      .registrations = reg_snap.get(),
                                                  });
                  !synced.has_value()) {
                RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
                return FailRollbackCombined(stmt, std::move(synced.error()), "vtab sync rollback");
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
              stmt.state->registrations.StampShadowVirtualTableSynced(
                  SessionRegistrationTable::ShadowSyncStamp{
                      .data_version = stmt.state->pager->data_version(),
                      .mutation_generation = stmt.state->shadow_vtab_mutation_generation,
                  },
                  stmt.state->vtab_tx.touched);
              CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            }
            return stmt.Fail(std::move(executed.error()));
          }
          const std::optional<StatementRollbackMode> mode_override =
              (stmt.cold->vtab_mutation->conflict_action == ConflictAction::Rollback &&
               executed.error().code() == ErrorCode::Constraint)
                  ? std::optional<StatementRollbackMode>{StatementRollbackMode::TransactionScope}
                  : std::nullopt;
          const Status rolled =
              stmt.RollbackActiveStatement(executed.error().code(), mode_override);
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
          if (auto synced = SyncVirtualTableTransaction(stmt.state->vtab_tx,
                                                        VirtualTableShadowFlushContext{
                                                            .database = stmt.state->database,
                                                            .writer = acquired->writer,
                                                            .schema_format = current_schema_format,
                                                            .catalog = stmt.state->catalog,
                                                            .registrations = reg_snap.get(),
                                                        });
              !synced.has_value()) {
            RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            return FailRollbackCombined(stmt, std::move(synced.error()), "vtab sync rollback");
          }
        }
        stmt.pending_changes = executed->changes;
        stmt.success_pending = true;
        auto completed = stmt.CompletePendingSuccess();
        if (!completed.has_value()) {
          if (is_autocommit || stmt.state->coordinator.autocommit()) {
            RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
          }
          return stmt.Fail(std::move(completed.error()));
        }
        if (executed->last_insert_rowid.has_value()) {
          stmt.state->last_insert_rowid = *executed->last_insert_rowid;
        }
        if (is_autocommit) {
          stmt.state->registrations.StampShadowVirtualTableSynced(
              SessionRegistrationTable::ShadowSyncStamp{
                  .data_version = stmt.state->pager->data_version(),
                  .mutation_generation = stmt.state->shadow_vtab_mutation_generation,
              },
              stmt.state->vtab_tx.touched);
          CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
        }
        stmt.lifecycle = StatementState::Done;
        return WriteStep::Done;
      },
      [&]() noexcept {
        if (stmt.state != nullptr && stmt.state->coordinator.autocommit()) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
        }
      });
}

Result<WriteStep> WriteStatement::Impl::StepCreateTableAsSelect(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "CREATE TABLE AS SELECT",
            .ensure_temp_database = true,
            .begin_extra_when_any_attached = true,
            .sync_shadow_tables = true,
        },
        +[](const Impl& s) {
          return s.cold != nullptr && s.cold->ctas.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->ctas->required_catalog_version,
                           .target_db = s.cold->ctas->database_index,
                           .no_op = s.cold->ctas->no_op,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    const CtasExecutionContext ctas_ctx{
        .database = acquired->target_database,
        .pager = acquired->target_pager,
        .writer = acquired->writer,
        .query_database = stmt.state->database,
        .extra_databases = stmt.extra_statements.vm_views,
        .catalog_generation = stmt.state->catalog_generation,
        .temporary_storage = &stmt.state->temporary_storage,
        .interrupted = &stmt.state->interrupted,
    };
    const Status executed = ExecuteCreateTableAsSelect(
        *stmt.cold->ctas, stmt.execution != nullptr ? &stmt.execution->vm : nullptr, ctas_ctx);
    if (!executed.has_value()) {
      return FailRollbackCombined(stmt, executed.error(), "CREATE TABLE AS SELECT rollback");
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!acquired->no_op) {
      InvalidateCatalog(*stmt.state);
    }
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepTriggered(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "triggered write",
            .begin_extra_when_any_attached = true,
            .sync_shadow_tables = true,
            .allow_downgrade_to_data_statement = true,
        },
        +[](const Impl& s) {
          const bool trig_active =
              s.state->catalog != nullptr && !s.state->catalog->triggers().empty();
          return s.cold != nullptr && s.cold->triggered != nullptr
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = s.cold->triggered->required_catalog_version,
                           .target_db = s.cold->triggered->target_database_index,
                           .always_write_main =
                               s.cold->triggered->target_database_index == kMainDatabaseIndex ||
                               (trig_active && !s.state->read_only),
                           .write_all_extra_writable = trig_active,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    if (acquired->downgraded_to_data_statement) {
      return StepDataStatement(stmt, true);
    }
    const std::uint32_t current_schema_format =
        stmt.state->pager != nullptr && stmt.state->pager->header() != nullptr
            ? stmt.state->pager->header()->schema_format()
            : 4U;
    const auto reg_snap = stmt.state->registrations.snapshot();
    const TriggeredExecutionContext exec_ctx{
        .catalog = stmt.state->catalog,
        .catalog_generation = stmt.state->catalog_generation,
        .database = stmt.state->database,
        .writer = stmt.active_statement.has_value() ? stmt.active_statement->writer() : nullptr,
        .extra_databases = stmt.extra_statements.vm_views,
        .schema_format = current_schema_format,
        .temporary_storage = &stmt.state->temporary_storage,
        .interrupted = &stmt.state->interrupted,
        .recursive_triggers = stmt.state->recursive_triggers,
        .foreign_keys = stmt.state->foreign_keys,
        .defer_foreign_keys = stmt.state->defer_foreign_keys,
        .reverse_unordered_selects = stmt.state->reverse_unordered_selects,
        .initial_deferred_fk = stmt.state->deferred_fk_violations,
        .initial_deferred_imm_fk = stmt.state->deferred_imm_fk_violations,
        .registrations = reg_snap.get(),
        .registrations_owner = reg_snap,
        .internal_sql_cache = &stmt.state->internal_sql_cache,
        .authorizer = &stmt.state->authorizer,
        .limits = &stmt.state->limits,
        .update_hook = &stmt.state->tx_hooks.update_hook,
        .vm_limits = stmt.state->limits.vm_limits(),
        .vtab_tx_state = &stmt.state->vtab_tx,
    };
    StatementVtabSavepointGuard stmt_vtab_sp{
        .state = stmt.state.get(),
        .savepoint_id = kStatementTriggerVtabSavepointId,
        .created_watermark = stmt.state->vtab_tx.pending_created.size(),
        .dropped_watermark = stmt.state->vtab_tx.pending_dropped.size(),
        .armed = false,
    };
    if (!stmt.state->coordinator.autocommit() || stmt.HasOtherActiveWriteStatements()) {
      if (auto vsp =
              SavepointVirtualTableTransaction(stmt.state->vtab_tx, stmt_vtab_sp.savepoint_id);
          !vsp.has_value()) {
        return FailRollbackCombined(stmt, std::move(vsp.error()),
                                    "triggered virtual table savepoint rollback");
      }
      stmt_vtab_sp.armed = true;
    }
    auto outcome =
        ExecuteTriggeredMutation(exec_ctx, *stmt.cold->triggered, stmt.cold->triggered_parameters);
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
          if (stmt.state->coordinator.autocommit() && !stmt.HasOtherActiveWriteStatements() &&
              (next_deferred + next_deferred_imm) != 0) {
            stmt_vtab_sp.Disarm();
            auto rolled = stmt.FailAndRollback(
                Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
            stmt.state->ResetTransactionForeignKeyState(true);
            stmt.state->changes = 0;
            return rolled;
          }
          stmt.pending_changes = fail.partial_changes;
          stmt.pending_deferred_fk = fail.delta_deferred_fk;
          stmt.pending_deferred_imm_fk = fail.delta_deferred_imm_fk;
          stmt.success_pending = true;
          auto completed = stmt.CompletePendingSuccess();
          if (!completed.has_value()) {
            stmt_vtab_sp.RollbackAndRelease();
            return stmt.Fail(
                CombineErrors(fail.error, completed.error(), "OR FAIL statement completion"));
          }
          stmt_vtab_sp.Release();
          return stmt.Fail(fail.error);
        }
        if (fail.action == VmFailureAction::Rollback) {
          stmt_vtab_sp.Disarm();
          auto rolled = stmt.FailAndRollback(fail.error, StatementRollbackMode::TransactionScope);
          stmt.state->ResetTransactionForeignKeyState(true);
          stmt.state->changes = 0;
          return rolled;
        }
      }
      auto rolled = stmt.FailAndRollback(fail.error);
      stmt_vtab_sp.RollbackAndRelease();
      stmt.state->changes = 0;
      return rolled;
    }
    const std::int64_t next_deferred =
        stmt.state->deferred_fk_violations + outcome->delta_deferred_fk;
    const std::int64_t next_deferred_imm =
        stmt.state->deferred_imm_fk_violations + outcome->delta_deferred_imm_fk;
    if (stmt.state->coordinator.autocommit() && !stmt.HasOtherActiveWriteStatements() &&
        (next_deferred + next_deferred_imm) != 0) {
      stmt_vtab_sp.Disarm();
      auto rolled = stmt.FailAndRollback(
          Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
      stmt.state->ResetTransactionForeignKeyState(true);
      stmt.state->changes = 0;
      return rolled;
    }
    if (outcome->last_insert_rowid.has_value()) {
      stmt.state->last_insert_rowid = *outcome->last_insert_rowid;
    }
    stmt.pending_changes = outcome->top_level_changes;
    stmt.pending_deferred_fk = outcome->delta_deferred_fk;
    stmt.pending_deferred_imm_fk = outcome->delta_deferred_imm_fk;
    const bool may_touch_shadow = outcome->executed_nested_dml ||
                                  !stmt.cold->triggered->target_table_root_page.has_value() ||
                                  stmt.state->registrations.MayTouchShadowTableRoot(
                                      stmt.cold->triggered->target_database_index,
                                      *stmt.cold->triggered->target_table_root_page);
    if (!outcome->returning_rows.empty()) {
      Status sp_released{};
      if (stmt.active_fast_statement.has_value()) {
        sp_released = stmt.state->coordinator.ReleaseFastStatementSavepoint(
            stmt.active_fast_statement->token);
      } else if (stmt.active_statement.has_value()) {
        sp_released = stmt.active_statement->ReleaseStatementSavepoint();
      }
      if (!sp_released.has_value()) {
        auto rolled = stmt.FailAndRollback(std::move(sp_released.error()));
        stmt_vtab_sp.RollbackAndRelease();
        return rolled;
      }
      if (!stmt.extra_statements.empty()) {
        auto ex_sp = stmt.extra_statements.ReleaseStatementSavepoints();
        if (!ex_sp.has_value()) {
          auto rolled = stmt.FailAndRollback(std::move(ex_sp.error()));
          stmt_vtab_sp.RollbackAndRelease();
          return rolled;
        }
      }
      stmt_vtab_sp.Release();
      ++stmt.state->mutation_generation;
      if (may_touch_shadow) {
        ++stmt.state->shadow_vtab_mutation_generation;
      }
      stmt.success_pending = true;
      stmt.cold->returning_rows = std::move(outcome->returning_rows);
      stmt.cold->returning_row_index = 0U;
      stmt.cold->returning_may_touch_shadow = may_touch_shadow;
      stmt.lifecycle = StatementState::Row;
      return WriteStep::Row;
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess(may_touch_shadow);
    if (!completed.has_value()) {
      stmt_vtab_sp.RollbackAndRelease();
      return stmt.Fail(std::move(completed.error()));
    }
    stmt_vtab_sp.Release();
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepPragmaHeaderWrite() {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold == nullptr || !stmt.cold->pragma.has_value()) {
      return stmt.Fail(Error::Internal("PRAGMA header write missing bound command"));
    }
    if (stmt.state->interrupted.load(std::memory_order_acquire)) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
      return stmt.Fail(Error::Create(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
    }
    if (auto begun = BeginStatementOrFail(stmt,
                                          TransactionStatementOptions{
                                              .access = StatementAccess::Write,
                                              .rollback = StatementRollbackMode::StatementScope,
                                              .uses_statement_journal = true,
                                              .read_only = false,
                                          });
        !begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    TransactionWriter* const writer = stmt.active_statement->writer();
    if (writer == nullptr) {
      return stmt.FailAndRollback(
          Error::Internal("PRAGMA header write requires a transaction writer"));
    }
    if (stmt.state->pager->page_count() == 0U) {
      if (auto init = writer->InitializeDatabase(); !init.has_value()) {
        return stmt.FailAndRollback(std::move(init.error()));
      }
    }
    const auto raw_val = static_cast<std::uint32_t>(stmt.cold->pragma->int_value.value_or(0));
    const bool updates_schema = stmt.cold->pragma->kind == BoundPragmaKind::SchemaVersion;
    Status updated;
    if (stmt.cold->pragma->kind == BoundPragmaKind::UserVersion) {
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
      InvalidateCatalog(*stmt.state);
    }
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepTempSchemaDdl(bool already_recompiled) {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold == nullptr || !stmt.cold->temp_ddl.has_value()) {
      return stmt.Fail(Error::Internal("TEMP schema DDL execution missing bound command"));
    }
    if (stmt.state->interrupted.load(std::memory_order_acquire)) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
      return stmt.Fail(Error::Create(ErrorCode::Interrupted, "TEMP schema DDL was interrupted"));
    }
    if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
      auto refreshed = stmt.state->RefreshCatalog();
      if (!refreshed.has_value()) {
        return stmt.Fail(std::move(refreshed.error()));
      }
    }
    if (stmt.cold->temp_ddl->required_catalog_version != stmt.state->catalog->version()) {
      if (already_recompiled) {
        return stmt.Fail(Error::Create(ErrorCode::SchemaChanged, "database schema has changed"));
      }
      auto recompiled = stmt.Recompile();
      if (!recompiled.has_value()) {
        return stmt.Fail(std::move(recompiled.error()));
      }
      if (stmt.cold == nullptr || !stmt.cold->temp_ddl.has_value()) {
        return stmt.Step();
      }
      return StepTempSchemaDdl(true);
    }
    if (!stmt.cold->temp_ddl->no_op) {
      auto previous_entries = stmt.state->temp_schema_entries;
      const bool previous_opened = stmt.state->temp_schema_ever_opened;
      const BoundSchemaDdl& ddl = *stmt.cold->temp_ddl;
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
      InvalidateCatalog(*stmt.state);
      auto refreshed = stmt.state->RefreshCatalog();
      if (!refreshed.has_value()) {
        stmt.state->temp_schema_entries = std::move(previous_entries);
        stmt.state->temp_schema_ever_opened = previous_opened;
        stmt.state->catalog_initialized = false;
        return stmt.Fail(std::move(refreshed.error()));
      }
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

}  // namespace modern_sqlite
