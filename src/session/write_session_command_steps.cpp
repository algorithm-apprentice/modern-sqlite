#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_internal.hpp"
#include "write_session_attached.hpp"
#include "write_session_ddl_helpers.hpp"
#include "write_session_ext.hpp"
#include "write_session_vacuum.hpp"
#include "write_session_vtab.hpp"
#include "write_statement_impl.hpp"

namespace modern_sqlite {

using namespace session_detail;

Status WriteStatement::Impl::EvaluateScalarExpressionVm(Impl& stmt, void* ctx,
                                                        void (*visit_value)(void*,
                                                                            const SqlValue&)) {
  auto read_tx = stmt.state->coordinator.BeginStatement(
      TransactionStatementOptions{.access = StatementAccess::Read});
  if (!read_tx.has_value()) {
    return std::unexpected(std::move(read_tx.error()));
  }
  ExtraStatementGroup extra_reads;
  // RAII cleanup guarantees read_tx, extra_reads, and VM state are always reset/rolled back even
  // if visit_value or an internal allocation throws std::bad_alloc / std::length_error.
  struct ScalarVmGuard final {
    Vm* vm = nullptr;
    ExtraStatementGroup* extra = nullptr;
    TransactionStatement* tx = nullptr;
    bool armed = true;
    ~ScalarVmGuard() noexcept {
      if (!armed) {
        return;
      }
      try {
        if (vm != nullptr) {
          [[maybe_unused]] const Status rst = vm->Reset();
        }
        if (extra != nullptr) {
          [[maybe_unused]] const Status ex_rb = extra->Rollback(ErrorCode::OutOfMemory);
        }
        if (tx != nullptr) {
          [[maybe_unused]] const Status rb = tx->Rollback(ErrorCode::OutOfMemory);
        }
      } catch (...) {
        armed = false;
      }
    }
  };
  ScalarVmGuard guard{.vm = &stmt.execution->vm, .extra = &extra_reads, .tx = &*read_tx};
  const bool uses_extra = stmt.execution->program->uses_extra_databases();
  if (uses_extra) {
    if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
            std::nullopt, false, StatementRollbackMode::StatementScope, extra_reads);
        !ex.has_value()) {
      guard.armed = false;
      [[maybe_unused]] const Status rb = read_tx->Rollback(ex.error().code());
      return std::unexpected(std::move(ex.error()));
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
  if (auto attached_vm = stmt.execution->vm.AttachExecutionContext(vm_ctx);
      !attached_vm.has_value()) {
    guard.armed = false;
    [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(attached_vm.error().code());
    [[maybe_unused]] const Status rb = read_tx->Rollback(attached_vm.error().code());
    return std::unexpected(std::move(attached_vm.error()));
  }
  auto stepped = stmt.execution->vm.Step();
  if (stepped.has_value() && *stepped == VmStep::Row && !stmt.execution->vm.row().empty()) {
    visit_value(ctx, stmt.execution->vm.row()[0]);
  }
  [[maybe_unused]] const Status rst = stmt.execution->vm.Reset();
  guard.armed = false;
  if (!stepped.has_value()) {
    [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(stepped.error().code());
    [[maybe_unused]] const Status rb = read_tx->Rollback(stepped.error().code());
    return std::unexpected(std::move(stepped.error()));
  }
  [[maybe_unused]] const Status ex_ok = extra_reads.Succeed();
  if (auto closed = read_tx->Succeed(); !closed.has_value()) {
    return std::unexpected(std::move(closed.error()));
  }
  return {};
}

Status WriteStatement::Impl::ExecuteTransactionCommand() {
  Impl& stmt = *this;
  if (stmt.cold == nullptr || !stmt.cold->transaction.has_value()) {
    return std::unexpected(Error::Internal("transaction command is missing"));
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
          } else if (command.mode == BeginTransactionMode::Concurrent) {
            mode = TransactionMode::Concurrent;
          }
          Status begun = stmt.state->coordinator.Begin(mode);
          if (begun.has_value()) {
            if (auto ex = stmt.state->attached_dbs.BeginTransaction(mode); !ex.has_value()) {
              [[maybe_unused]] const Status rb = stmt.state->coordinator.Rollback();
              return ex;
            }
            stmt.state->explicit_transaction = true;
            if (stmt.state->coordinator.active_write_statement_count() == 0U &&
                !stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
              stmt.state->deferred_fk_violations = 0;
              stmt.state->deferred_imm_fk_violations = 0;
            }
            stmt.state->savepoint_fk_stack.clear();
            stmt.state->temp_tx_baseline = stmt.state->temp_schema_entries;
          }
          return begun;
        } else if constexpr (std::is_same_v<T, BoundCommitTransaction>) {
          if (stmt.state->coordinator.pending_completion() != TransactionCompletionKind::Commit &&
              (stmt.state->coordinator.active_write_statement_count() > 0U ||
               stmt.state->attached_dbs.HasAnyActiveWriteStatement())) {
            return std::unexpected(Error::Create(
                ErrorCode::Busy, "cannot commit transaction - SQL statements in progress"));
          }
          if (!stmt.state->coordinator.autocommit() &&
              (stmt.state->deferred_fk_violations + stmt.state->deferred_imm_fk_violations) != 0) {
            return std::unexpected(
                Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
          }
          if (auto synced = SyncVirtualTablesBeforeCommit(*stmt.state); !synced.has_value()) {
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
              ++stmt.state->shadow_vtab_mutation_generation;
              ++stmt.state->blob_invalidation_generation;
              InvokeRollbackHookIfSet(stmt.state->tx_hooks);
              return commit_ok;
            }
          }
          Status committed = stmt.state->coordinator.Commit();
          if (committed.has_value()) {
            Status ex_committed = stmt.state->attached_dbs.CommitTransaction();
            if (!stmt.state->vtab_tx.touched.empty()) {
              ++stmt.state->shadow_vtab_mutation_generation;
            }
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
            ++stmt.state->shadow_vtab_mutation_generation;
            ++stmt.state->blob_invalidation_generation;
            InvokeRollbackHookIfSet(stmt.state->tx_hooks);
            if (!stmt.state->attached_dbs.empty()) {
              stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
              stmt.state->catalog_initialized = false;
            }
          }
          return committed;
        } else if constexpr (std::is_same_v<T, BoundRollbackTransaction>) {
          const bool had_main_tx = !stmt.state->coordinator.autocommit() ||
                                   stmt.state->coordinator.active_write_statement_count() > 0U ||
                                   stmt.state->coordinator.pending_completion().has_value();
          const bool had_attached_tx = stmt.state->attached_dbs.HasAnyTransactionOrActiveWrite();
          if (had_main_tx || had_attached_tx) {
            RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
          }
          Status ex_rolled = stmt.state->attached_dbs.RollbackTransaction();
          Status rolled =
              (had_main_tx || !had_attached_tx) ? stmt.state->coordinator.Rollback() : Status{};
          if (had_main_tx || had_attached_tx) {
            if (rolled.has_value() || stmt.state->coordinator.autocommit()) {
              stmt.state->ResetTransactionForeignKeyState(true);
              ++stmt.state->mutation_generation;
              ++stmt.state->shadow_vtab_mutation_generation;
              ++stmt.state->blob_invalidation_generation;
              InvokeRollbackHookIfSet(stmt.state->tx_hooks);
              if (!stmt.state->attached_dbs.empty()) {
                stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
                stmt.state->catalog_initialized = false;
              }
            }
          }
          if (!rolled.has_value()) {
            return rolled;
          }
          return ex_rolled;
        } else if constexpr (std::is_same_v<T, BoundSavepoint>) {
          if (stmt.state->coordinator.active_write_statement_count() > 0U ||
              stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
            return std::unexpected(Error::Create(
                ErrorCode::Busy, "cannot open savepoint - SQL statements in progress"));
          }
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
            using Snapshot = WriteSession::State::SavepointFkSnapshot;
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
          if (stmt.state->coordinator.active_write_statement_count() > 0U ||
              stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
            return std::unexpected(Error::Create(
                ErrorCode::Busy, "cannot release savepoint - SQL statements in progress"));
          }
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
                Error::Create(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
          }
          if (commits_outer) {
            if (auto synced = SyncVirtualTablesBeforeCommit(*stmt.state); !synced.has_value()) {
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
              if (!stmt.state->vtab_tx.touched.empty()) {
                ++stmt.state->shadow_vtab_mutation_generation;
              }
              CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(false);
            } else {
              [[maybe_unused]] const Status ex_rb = stmt.state->attached_dbs.RollbackTransaction();
              RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
              stmt.state->ResetTransactionForeignKeyState(true);
              ++stmt.state->shadow_vtab_mutation_generation;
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
            ++stmt.state->mutation_generation;
            ++stmt.state->shadow_vtab_mutation_generation;
            ++stmt.state->blob_invalidation_generation;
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
      *stmt.cold->transaction);
  if (!status.has_value()) {
    return std::unexpected(stmt.FormatTransactionError(std::move(status.error())));
  }
  return {};
}

Result<WriteStep> WriteStatement::Impl::StepAttachDetach() {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold == nullptr || !stmt.cold->attach_detach.has_value()) {
      return stmt.Fail(Error::Internal("ATTACH/DETACH execution missing command"));
    }
    const AttachDetachCommand& cmd = *stmt.cold->attach_detach;
    if (!stmt.state->coordinator.autocommit()) {
      return stmt.Fail(Error::Create(ErrorCode::Generic,
                                     cmd.is_attach ? "cannot ATTACH database within transaction"
                                                   : "cannot DETACH database within transaction"));
    }
    if (cmd.is_attach) {
      if (stmt.state->coordinator.active_write_statement_count() > 0U ||
          stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
        return stmt.Fail(Error::Create(ErrorCode::Locked, "database is locked"));
      }
    } else if (stmt.state->coordinator.statement_active() ||
               stmt.state->attached_dbs.HasAnyActiveStatement()) {
      return stmt.Fail(
          Error::Create(ErrorCode::Locked, "database " + cmd.schema_name + " is locked"));
    }
    if (cmd.is_attach) {
      std::string file_path;
      if (cmd.literal_path.has_value()) {
        file_path = *cmd.literal_path;
      } else if (stmt.execution != nullptr) {
        auto evaluated = EvaluateScalarExpressionVm(
            stmt, &file_path, +[](void* ctx, const SqlValue& val) {
              std::string& out_path = *static_cast<std::string*>(ctx);
              switch (val.type()) {
                case SqlValueType::Null:
                  out_path.clear();
                  break;
                case SqlValueType::Text:
                  if (const auto tv = val.text_value(); tv.has_value()) {
                    out_path = std::string{tv->bytes()};
                  }
                  break;
                case SqlValueType::Integer:
                  if (const auto iv = val.integer_value(); iv.has_value()) {
                    out_path = std::to_string(*iv);
                  }
                  break;
                case SqlValueType::Real: {
                  if (const auto rv = val.real_value(); rv.has_value()) {
                    std::array<char, 64> buf{};
                    const int n = std::snprintf(buf.data(), buf.size(), "%.15g", *rv);
                    if (n > 0) {
                      out_path.assign(buf.data(), static_cast<std::size_t>(n));
                    }
                  }
                  break;
                }
                case SqlValueType::Blob: {
                  if (const auto bv = val.blob_value(); bv.has_value()) {
                    out_path.assign(reinterpret_cast<const char*>(bv->data()), bv->size());
                  }
                  break;
                }
              }
            });
        if (!evaluated.has_value()) {
          return stmt.Fail(std::move(evaluated.error()));
        }
        if (!stmt.state->coordinator.autocommit()) {
          return stmt.Fail(
              Error::Create(ErrorCode::Generic, "cannot ATTACH database within transaction"));
        }
        if (stmt.state->coordinator.active_write_statement_count() > 0U ||
            stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
          return stmt.Fail(Error::Create(ErrorCode::Locked, "database is locked"));
        }
      }
      const int attach_limit = stmt.state->limits.Get(WriteSession::LimitId::Attached);
      if (attach_limit >= 0 &&
          stmt.state->attached_dbs.attached_count() >= static_cast<std::size_t>(attach_limit)) {
        return stmt.Fail(Error::Create(ErrorCode::Generic, "too many attached databases - max " +
                                                               std::to_string(attach_limit)));
      }
      if (auto attached =
              stmt.state->attached_dbs.Attach(file_path, cmd.schema_name, &stmt.state->interrupted);
          !attached.has_value()) {
        return stmt.Fail(std::move(attached.error()));
      }
      InvalidateCatalog(*stmt.state);
      stmt.state->ClearStatementCaches();
      if (auto refreshed = stmt.state->RefreshCatalog(); !refreshed.has_value()) {
        [[maybe_unused]] const Status det = stmt.state->attached_dbs.Detach(cmd.schema_name);
        stmt.state->catalog_initialized = false;
        return stmt.Fail(std::move(refreshed.error()));
      }
    } else {
      if (auto detached = stmt.state->attached_dbs.Detach(cmd.schema_name); !detached.has_value()) {
        return stmt.Fail(std::move(detached.error()));
      }
      InvalidateCatalog(*stmt.state);
      stmt.state->ClearStatementCaches();
      stmt.state->ClearRecycledPools();
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::StepVacuum() {
  Impl& stmt = *this;
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold == nullptr || !stmt.cold->vacuum.has_value()) {
      return stmt.Fail(Error::Internal("VACUUM execution missing command"));
    }
    const VacuumCommand& cmd = *stmt.cold->vacuum;
    if (!stmt.state->coordinator.autocommit()) {
      return stmt.Fail(
          Error::Create(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
    }
    if (stmt.state->coordinator.statement_active() ||
        stmt.state->attached_dbs.HasAnyActiveStatement()) {
      return stmt.Fail(
          Error::Create(ErrorCode::Generic, "cannot VACUUM - SQL statements in progress"));
    }
    std::string into_path;
    if (cmd.has_into) {
      if (cmd.into_literal_path.has_value()) {
        into_path = *cmd.into_literal_path;
      } else if (stmt.execution != nullptr) {
        struct VacuumPathCapture {
          std::string* into_path = nullptr;
          bool valid_text = false;
        };
        VacuumPathCapture capture{.into_path = &into_path};
        auto evaluated = EvaluateScalarExpressionVm(
            stmt, &capture, +[](void* ctx, const SqlValue& val) {
              auto* const cap = static_cast<VacuumPathCapture*>(ctx);
              if (const auto tv = val.text_value(); tv.has_value()) {
                cap->into_path->assign(tv->bytes());
                cap->valid_text = true;
              }
            });
        const bool valid_text = capture.valid_text;
        if (!evaluated.has_value()) {
          return stmt.Fail(std::move(evaluated.error()));
        }
        if (!valid_text) {
          return stmt.Fail(Error::Create(ErrorCode::Generic, "non-text filename"));
        }
      } else {
        return stmt.Fail(Error::Create(ErrorCode::Generic, "non-text filename"));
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
          return stmt.Fail(
              Error::Create(ErrorCode::Generic, "unknown database " + cmd.schema_name));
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
        return stmt.Fail(
            Error::Create(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
      }
      if (vac_ctx.source_coordinator->statement_active()) {
        return stmt.Fail(
            Error::Create(ErrorCode::Generic, "cannot VACUUM - SQL statements in progress"));
      }
    }

    if (auto st = ExecuteVacuum(vac_ctx, cmd.has_into, into_path); !st.has_value()) {
      return stmt.Fail(std::move(st.error()));
    }
    if (!cmd.has_into) {
      ++stmt.state->catalog_generation;
      InvalidateCatalog(*stmt.state);
      ++stmt.state->mutation_generation;
      ++stmt.state->shadow_vtab_mutation_generation;
      stmt.state->ClearStatementCaches();
      if (cmd.database_index == kMainDatabaseIndex) {
        if (auto cleared = stmt.state->registrations.ClearConnectedVirtualTables();
            !cleared.has_value()) {
          return stmt.Fail(std::move(cleared.error()));
        }
      }
    }
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  });
}

Result<WriteStep> WriteStatement::Impl::FinishSteppedExecution(Result<VmStep> stepped) try {
  Impl& stmt = *this;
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
    stmt.lifecycle = StatementState::Row;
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
      !stmt.state->tx_hooks.has_any_tx_hook() && stmt.active_fast_statement.has_value() &&
      !stmt.pending_deferred_fk.has_value() && !stmt.pending_deferred_imm_fk.has_value() &&
      !stmt.state->coordinator.pending_completion().has_value() &&
      stmt.state->coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
    if (stmt.execution->program->mutation_result().publishes_changes) {
      const std::uint64_t ch = stmt.execution->vm.change_count();
      stmt.state->changes = ch;
      stmt.state->total_changes += ch;
    }
    if (stmt.execution->program->transaction_access() == ProgramTransactionAccess::Write) {
      ++stmt.state->mutation_generation;
      if (stmt.state->foreign_keys ||
          stmt.state->registrations.MayTouchShadowTables(*stmt.execution->program)) {
        ++stmt.state->shadow_vtab_mutation_generation;
      }
    }
    stmt.active_fast_statement.reset();
    stmt.lifecycle = StatementState::Done;
    return WriteStep::Done;
  }
  if (stmt.refreshes_catalog) {
    if (!stmt.candidate_generation.has_value()) {
      return stmt.FailAndRollback(Error::Internal("schema candidate generation is missing"));
    }
    if (stmt.cold != nullptr && stmt.cold->dropped_main_view_name.has_value()) {
      std::erase_if(stmt.state->temp_schema_entries, [&](const TempSchemaEntry& entry) {
        return entry.object_type == "trigger" && entry.target_scope == SchemaScope::Main &&
               CatalogNamesEqual(entry.target_name, *stmt.cold->dropped_main_view_name);
      });
    }
    if (stmt.execution->program->uses_extra_databases()) {
      stmt.state->expired_catalog_generation = stmt.state->catalog_generation;
    }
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
    stmt.state->ClearStatementCaches();
  }
  if (stmt.execution->program->mutation_result().publishes_changes) {
    stmt.pending_changes = stmt.execution->vm.change_count();
  }
  stmt.success_pending = true;
  auto completed = stmt.CompletePendingSuccess();
  if (!completed.has_value()) {
    if (stmt.refreshes_catalog &&
        stmt.state->coordinator.pending_completion() != TransactionCompletionKind::Commit) {
      InvalidateCatalog(*stmt.state);
    }
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = StatementState::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(FailForOutOfMemory(true));
}

Result<WriteStep> WriteStatement::Impl::StepExecution() try {
  Impl& stmt = *this;
  if (stmt.cold != nullptr && stmt.cold->triggered != nullptr) {
    return stmt.StepTriggered(true);
  }
  if (stmt.lifecycle == StatementState::Ready) {
    if (stmt.refreshes_catalog) {
      const auto next = NextCatalogGeneration(stmt.state->catalog_generation);
      if (!next.has_value()) {
        return stmt.Fail(Error::Create(ErrorCode::TooLarge, "catalog generation is exhausted"));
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
    const bool needs_shadow_sync = stmt.state->registrations.has_shadow_tables();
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
        if (auto begun = BeginStatementOrFail(stmt, stmt_options); !begun.has_value()) {
          return std::unexpected(std::move(begun.error()));
        }
      }
      // Reload shadow-backed virtual tables (e.g. FTS5) only when this statement accesses a
      // virtual table, avoiding O(shadow-table-size) reload overhead on unrelated table writes.
      if (stmt.execution->uses_virtual_tables) {
        if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
          return stmt.FailAndRollback(std::move(synced.error()));
        }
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
            Error::Create(ErrorCode::ReadOnly, "attempt to write a readonly database"));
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
            Error::Internal("write execution requires an active transaction"));
      }
      if (writer == nullptr) {
        return stmt.FailAndRollback(
            Error::Internal("write execution requires a transaction writer"));
      }
      VmExecutionContext ctx{*writer, generation, stmt.state->temporary_storage,
                             &stmt.state->interrupted};
      ctx.WithProgressHandler(&stmt.state->progress_handler);
      if (stmt.state->tx_hooks.update_hook.callback != nullptr) {
        ctx.WithUpdateHook(&stmt.state->tx_hooks.update_hook);
      }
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
      if (stmt.state->tx_hooks.update_hook.callback != nullptr) {
        ctx.WithUpdateHook(&stmt.state->tx_hooks.update_hook);
      }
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
  return FinishSteppedExecution(std::move(stepped));
} catch (const std::bad_alloc&) {
  return std::unexpected(FailForOutOfMemory(true));
} catch (const std::length_error&) {
  return std::unexpected(FailForOutOfMemory(true));
}

}  // namespace modern_sqlite
