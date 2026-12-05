#include "modern_sqlite/session/write_session.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_alter.hpp"
#include "write_session_ddl_steps.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_pragma.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite {
namespace {

using session_detail::CombineErrors;
using session_detail::ParseFailure;

enum class StatementState : std::uint8_t {
  kReady,
  kRow,
  kDone,
  kError,
  kFinalized,
};

[[nodiscard]] Error SessionError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Error Misuse(std::string message) {
  return SessionError(ErrorCode::kMisuse, std::move(message));
}

[[nodiscard]] Error Internal(std::string message) {
  return SessionError(ErrorCode::kInternal, std::move(message));
}

[[nodiscard]] Error TooLarge(std::string message) {
  return SessionError(ErrorCode::kTooLarge, std::move(message));
}

[[nodiscard]] Error BindFailure(const BindError& error) {
  std::string message{"bind failed with "};
  message.append(BindErrorCodeName(error.code));
  message.append(" at byte ");
  message.append(std::to_string(error.span.begin().value()));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error LogicalFailure(const LogicalPlanError& error) {
  std::string message{"logical planning failed with "};
  message.append(LogicalPlanErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error OptimizerFailure(const OptimizerError& error) {
  std::string message{"physical optimization failed with "};
  message.append(OptimizerErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

[[nodiscard]] Error LoweringFailure(const PlanLoweringError& error) {
  std::string message{"plan lowering failed with "};
  message.append(PlanLoweringErrorCodeName(error.code));
  if (!error.detail.empty()) {
    message.append(": ");
    message.append(error.detail);
  }
  return SessionError(error.base_error_code(), std::move(message));
}

using TransactionCommand =
    std::variant<BoundBeginTransaction, BoundCommitTransaction, BoundRollbackTransaction,
                 BoundSavepoint, BoundReleaseSavepoint, BoundRollbackToSavepoint>;

struct StatementExecution {
  StatementExecution(
      std::shared_ptr<const session_detail::SessionRegistrationSnapshot> owned_registrations,
      std::unique_ptr<BytecodeProgram> owned_program, Vm owned_vm) noexcept
      : registrations(std::move(owned_registrations)),
        program(std::move(owned_program)),
        vm(std::move(owned_vm)) {}

  // registrations is declared before vm so VM aggregate states release before snapshot drops.
  std::shared_ptr<const session_detail::SessionRegistrationSnapshot> registrations;
  std::unique_ptr<BytecodeProgram> program;
  Vm vm;
};

struct CompiledStatement {
  std::unique_ptr<StatementExecution> execution;
  std::unique_ptr<session_detail::TriggeredMutation> triggered;
  std::vector<SqlValue> triggered_parameters;
  std::unique_ptr<session_detail::PreparedVirtualTableMutation> vtab_mutation;
  std::vector<SqlValue> vtab_parameters;
  std::vector<SqlValue> ctas_parameters;
  std::optional<BoundPragma> pragma;
  std::vector<ResultColumnMetadata> pragma_columns;
  std::optional<BoundAlterTable> alter;
  std::optional<BoundCreateVirtualTable> create_vtab;
  std::optional<BoundDropObject> drop_object;
  std::optional<BoundReindex> reindex;
  std::optional<session_detail::CtasExecutionSpec> ctas;
  std::optional<TransactionCommand> transaction;
  std::vector<std::optional<std::string>> parameter_names;
  bool refreshes_catalog = false;
};

template <typename Statement>
void CopyParameterNames(const Statement& statement,
                        std::vector<std::optional<std::string>>& output) {
  output.reserve(statement.parameters().size());
  for (const BoundParameter& parameter : statement.parameters()) {
    output.push_back(parameter.name);
  }
}

[[nodiscard]] std::vector<std::optional<std::string>> ParameterNames(
    const BoundStatement& statement) {
  std::vector<std::optional<std::string>> result;
  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, BoundSelect> || std::is_same_v<T, BoundInsert> ||
                      std::is_same_v<T, BoundUpdate> || std::is_same_v<T, BoundDelete>) {
          CopyParameterNames(value, result);
        } else if constexpr (std::is_same_v<T, BoundCreateTableAsSelect>) {
          result = value.parameter_names;
        }
      },
      statement);
  return result;
}

[[nodiscard]] StatementAccess ToStatementAccess(ProgramTransactionAccess access) noexcept {
  return access == ProgramTransactionAccess::kWrite ? StatementAccess::kWrite
                                                    : StatementAccess::kRead;
}

[[nodiscard]] StatementRollbackMode ToRollbackMode(ProgramRollbackMode mode) noexcept {
  return mode == ProgramRollbackMode::kStatement ? StatementRollbackMode::kStatement
                                                 : StatementRollbackMode::kTransaction;
}

[[nodiscard]] Error SqlTransactionError(Error error) {
  if (error.code() != ErrorCode::kMisuse) {
    return error;
  }
  return SessionError(ErrorCode::kGeneric, std::string{error.message()});
}

}  // namespace

struct WriteSession::State final {
  State(std::unique_ptr<Vfs> owned_vfs, BtreeDatabase& owned_database,
        TransactionCoordinator owned_coordinator,
        TemporaryStorageFactory owned_temporary_storage) noexcept
      : vfs(std::move(owned_vfs)),
        database(&owned_database),
        pager(&owned_database.pager()),
        coordinator(std::move(owned_coordinator)),
        temporary_storage(std::move(owned_temporary_storage)) {
    coordinator.SetInterruptFlag(&interrupted);
  }

  ~State() {
    if (coordinator.valid()) {
      coordinator.SetInterruptFlag(nullptr);
    }
    if (coordinator.valid() && (!coordinator.autocommit() || coordinator.statement_active())) {
      session_detail::RollbackVirtualTableTransaction(vtab_tx, registrations);
      try {
        [[maybe_unused]] const Status rolled_back = coordinator.Rollback();
      } catch (const std::bad_alloc&) {
        return;
      } catch (const std::length_error&) {
        return;
      }
    }
  }

  [[nodiscard]] Status CleanupPreparation() {
    if (coordinator.TakeSchemaResetRequest()) {
      expired_catalog_generation = catalog_generation;
      catalog_initialized = false;
    }
    return prepare_read.Finish(*pager);
  }

  [[nodiscard]] Status InitializePrepareCatalog() {
    if (coordinator.pending_completion().has_value() && !coordinator.statement_active()) {
      return RefreshCatalog();
    }
    if (catalog_initialized) {
      return {};
    }
    if (coordinator.statement_active()) {
      return std::unexpected(
          SessionError(ErrorCode::kBusy, "catalog load is blocked by an active statement"));
    }
    auto begun = prepare_read.Begin(*pager);
    if (!begun.has_value()) {
      return begun;
    }
    auto refreshed = session_detail::RefreshCatalogSnapshot(*database, catalog, catalog_initialized,
                                                            catalog_generation);
    if (!refreshed.has_value()) {
      return refreshed;
    }
    if (catalog != nullptr) {
      if (auto synced = registrations.SyncConnectedVirtualTables(*catalog); !synced.has_value()) {
        return synced;
      }
    }
    return {};
  }

  [[nodiscard]] Status RefreshCatalog() {
    auto cleaned = CleanupPreparation();
    if (!cleaned.has_value()) {
      return cleaned;
    }
    if (coordinator.statement_active()) {
      return catalog_initialized && catalog != nullptr
                 ? Status{}
                 : Status{std::unexpected(SessionError(
                       ErrorCode::kBusy, "catalog load is blocked by an active statement"))};
    }
    auto statement =
        coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::kRead});
    if (!statement.has_value()) {
      return std::unexpected(std::move(statement.error()));
    }

    auto refreshed = session_detail::RefreshCatalogSnapshot(*database, catalog, catalog_initialized,
                                                            catalog_generation);
    if (!refreshed.has_value()) {
      auto rolled_back = statement->Rollback(refreshed.error().code());
      return !rolled_back.has_value()
                 ? Status{std::unexpected(CombineErrors(refreshed.error(), rolled_back.error(),
                                                        "catalog load rollback"))}
                 : Status{std::unexpected(std::move(refreshed.error()))};
    }
    if (catalog != nullptr) {
      if (auto synced = registrations.SyncConnectedVirtualTables(*catalog); !synced.has_value()) {
        [[maybe_unused]] const Status rb = statement->Rollback(synced.error().code());
        return synced;
      }
    }
    return statement->Succeed();
  }

  [[nodiscard]] Result<CompiledStatement> Compile(SyntaxTree tree, bool* schema_check = nullptr) {
    if (schema_check != nullptr) {
      *schema_check = false;
    }
    if (catalog == nullptr) {
      return std::unexpected(Internal("statement compilation requires a catalog"));
    }
    if (!compile_allow_virtual_tables &&
        std::holds_alternative<CreateVirtualTableStatement>(tree.statement())) {
      return std::unexpected(SessionError(ErrorCode::kGeneric, "unsafe use of virtual table"));
    }
    if (auto synced = registrations.SyncConnectedVirtualTables(*catalog); !synced.has_value()) {
      return std::unexpected(std::move(synced.error()));
    }
    auto reg_snap = registrations.snapshot();
    auto maybe_vtab_mut =
        session_detail::MaybePrepareVirtualTableMutation(tree, catalog, reg_snap.get());
    if (!maybe_vtab_mut.has_value()) {
      return std::unexpected(std::move(maybe_vtab_mut.error()));
    }
    if (*maybe_vtab_mut != nullptr) {
      if (!compile_allow_virtual_tables) {
        return std::unexpected(SessionError(ErrorCode::kGeneric, "unsafe use of virtual table"));
      }
      std::vector<std::optional<std::string>> vparams = (*maybe_vtab_mut)->parameter_names;
      std::vector<SqlValue> vvals(vparams.size());
      return CompiledStatement{
          .execution = nullptr,
          .triggered = nullptr,
          .triggered_parameters = {},
          .vtab_mutation = std::move(*maybe_vtab_mut),
          .vtab_parameters = std::move(vvals),
          .ctas_parameters = {},
          .pragma = std::nullopt,
          .pragma_columns = {},
          .alter = std::nullopt,
          .create_vtab = std::nullopt,
          .drop_object = std::nullopt,
          .reindex = std::nullopt,
          .ctas = std::nullopt,
          .transaction = std::nullopt,
          .parameter_names = std::move(vparams),
          .refreshes_catalog = false,
      };
    }
    auto maybe_triggered =
        session_detail::MaybePrepareTriggeredMutation(tree, catalog,
                                                      session_detail::TriggerPrepareOptions{
                                                          .recursive_triggers = recursive_triggers,
                                                          .foreign_keys = foreign_keys,
                                                          .registrations = reg_snap.get(),
                                                      },
                                                      schema_check);
    if (!maybe_triggered.has_value()) {
      return std::unexpected(std::move(maybe_triggered.error()));
    }
    if (*maybe_triggered != nullptr) {
      std::vector<std::optional<std::string>> trig_params = (*maybe_triggered)->parameter_names;
      std::vector<SqlValue> trig_values(trig_params.size());
      return CompiledStatement{
          .execution = nullptr,
          .triggered = std::move(*maybe_triggered),
          .triggered_parameters = std::move(trig_values),
          .vtab_mutation = nullptr,
          .vtab_parameters = {},
          .ctas_parameters = {},
          .pragma = std::nullopt,
          .pragma_columns = {},
          .alter = std::nullopt,
          .create_vtab = std::nullopt,
          .drop_object = std::nullopt,
          .reindex = std::nullopt,
          .ctas = std::nullopt,
          .transaction = std::nullopt,
          .parameter_names = std::move(trig_params),
          .refreshes_catalog = false,
      };
    }
    auto bound = BindStatement(
        std::move(tree), catalog,
        reg_snap->bind_environment().WithAllowVirtualTables(compile_allow_virtual_tables));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(BindFailure(bound.error()));
    }
    std::vector<std::optional<std::string>> parameter_names = ParameterNames(*bound);
    auto logical = BuildLogicalStatementPlan(std::move(*bound));
    if (!logical.has_value()) {
      return std::unexpected(LogicalFailure(logical.error()));
    }
    auto physical = OptimizeLogicalStatementPlan(
        std::move(*logical),
        OptimizerOptions{
            .allow_file_backed_automatic_indexes = temporary_storage.file_spill_enabled(),
            .virtual_tables = reg_snap->virtual_table_registry(),
        });
    if (!physical.has_value()) {
      return std::unexpected(OptimizerFailure(physical.error()));
    }

    CompiledStatement output{
        .execution = nullptr,
        .triggered = nullptr,
        .triggered_parameters = {},
        .vtab_mutation = nullptr,
        .vtab_parameters = {},
        .ctas_parameters = {},
        .pragma = std::nullopt,
        .pragma_columns = {},
        .alter = std::nullopt,
        .create_vtab = std::nullopt,
        .drop_object = std::nullopt,
        .reindex = std::nullopt,
        .ctas = std::nullopt,
        .transaction = std::nullopt,
        .parameter_names = std::move(parameter_names),
        .refreshes_catalog = false,
    };
    if (const auto* read = std::get_if<PhysicalPlan>(&*physical); read != nullptr) {
      auto lowered = LowerPlan(*read);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
      auto vm = Vm::Create(*program, reg_snap->vm_environment());
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = std::make_unique<StatementExecution>(std::move(reg_snap),
                                                              std::move(program), std::move(*vm));
      return output;
    }
    if (const auto* mutation = std::get_if<PhysicalMutationPlan>(&*physical); mutation != nullptr) {
      if (const auto* create = std::get_if<PhysicalCreateTableMutation>(&mutation->payload());
          create != nullptr) {
        output.refreshes_catalog = !create->no_op;
      } else if (const auto* create_index =
                     std::get_if<PhysicalCreateIndexMutation>(&mutation->payload());
                 create_index != nullptr) {
        output.refreshes_catalog = !create_index->no_op;
      } else if (const auto* schema_ddl =
                     std::get_if<PhysicalSchemaDdlMutation>(&mutation->payload());
                 schema_ddl != nullptr) {
        output.refreshes_catalog = !schema_ddl->no_op;
      } else if (std::holds_alternative<PhysicalAnalyzeMutation>(mutation->payload())) {
        output.refreshes_catalog = true;
      }
      auto lowered = LowerPlan(*mutation);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
      auto vm = Vm::Create(*program, reg_snap->vm_environment());
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = std::make_unique<StatementExecution>(std::move(reg_snap),
                                                              std::move(program), std::move(*vm));
      return output;
    }
    if (const auto* pragma = std::get_if<BoundPragma>(&*physical); pragma != nullptr) {
      output.pragma = *pragma;
      output.pragma_columns = session_detail::PragmaResultColumns(*pragma);
      return output;
    }
    if (const auto* alter_stmt = std::get_if<BoundAlterTable>(&*physical); alter_stmt != nullptr) {
      output.alter = *alter_stmt;
      output.refreshes_catalog = true;
      return output;
    }
    if (const auto* create_vtab_stmt = std::get_if<BoundCreateVirtualTable>(&*physical);
        create_vtab_stmt != nullptr) {
      output.create_vtab = *create_vtab_stmt;
      output.refreshes_catalog = !create_vtab_stmt->no_op;
      return output;
    }
    if (const auto* drop_stmt = std::get_if<BoundDropObject>(&*physical); drop_stmt != nullptr) {
      output.drop_object = *drop_stmt;
      output.refreshes_catalog = !drop_stmt->no_op;
      return output;
    }
    if (const auto* reindex_stmt = std::get_if<BoundReindex>(&*physical); reindex_stmt != nullptr) {
      output.reindex = *reindex_stmt;
      return output;
    }
    if (auto* ctas_plan = std::get_if<PhysicalCreateTableAsSelectPlan>(&*physical);
        ctas_plan != nullptr) {
      if (ctas_plan->query_plan.has_value()) {
        auto lowered = LowerPlan(*ctas_plan->query_plan);
        if (!lowered.has_value()) {
          return std::unexpected(LoweringFailure(lowered.error()));
        }
        auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
        auto vm = Vm::Create(*program, reg_snap->vm_environment());
        if (!vm.has_value()) {
          return std::unexpected(std::move(vm.error()));
        }
        output.execution = std::make_unique<StatementExecution>(std::move(reg_snap),
                                                                std::move(program), std::move(*vm));
      }
      output.ctas_parameters.resize(output.parameter_names.size());
      output.ctas = session_detail::CtasExecutionSpec{
          .required_catalog_version = ctas_plan->required_catalog_version,
          .table_name = std::move(ctas_plan->table_name),
          .canonical_sql = std::move(ctas_plan->canonical_sql),
          .columns = std::move(ctas_plan->columns),
          .no_op = ctas_plan->no_op,
      };
      output.refreshes_catalog = !output.ctas->no_op;
      return output;
    }
    std::visit(
        [&](auto&& command) {
          using T = std::decay_t<decltype(command)>;
          if constexpr (!std::is_same_v<T, PhysicalPlan> &&
                        !std::is_same_v<T, PhysicalMutationPlan> &&
                        !std::is_same_v<T, PhysicalCreateTableAsSelectPlan> &&
                        !std::is_same_v<T, BoundCreateVirtualTable> &&
                        !std::is_same_v<T, BoundDropObject> && !std::is_same_v<T, BoundReindex> &&
                        !std::is_same_v<T, BoundPragma> && !std::is_same_v<T, BoundAlterTable>) {
            output.transaction.emplace(std::forward<decltype(command)>(command));
          }
        },
        std::move(*physical));
    if (!output.transaction.has_value()) {
      return std::unexpected(Internal("physical statement plan has no executable payload"));
    }
    return output;
  }

  struct SavepointFkSnapshot {
    std::string name{};
    std::int64_t deferred_fk = 0;
    std::int64_t deferred_imm_fk = 0;
  };

  void ResetTransactionForeignKeyState() noexcept {
    explicit_transaction = false;
    deferred_fk_violations = 0;
    deferred_imm_fk_violations = 0;
    defer_foreign_keys = false;
    savepoint_fk_stack.clear();
  }

  std::unique_ptr<Vfs> vfs;
  BtreeDatabase* database;
  Pager* pager;
  TransactionCoordinator coordinator;
  TemporaryStorageFactory temporary_storage;
  session_detail::PrepareReadScope prepare_read;
  CatalogSnapshotPtr catalog;
  bool catalog_initialized = false;
  std::uint64_t catalog_generation = 0;
  std::uint64_t expired_catalog_generation = 0;
  std::uint64_t fk_config_generation = 0;
  std::uint64_t changes = 0;
  std::uint64_t total_changes = 0;
  std::int64_t last_insert_rowid = 0;
  bool in_memory = false;
  bool read_only = false;
  std::string display_path{};
  session_detail::SessionRegistrationTable registrations{};
  session_detail::VirtualTableTransactionState vtab_tx{};
  bool recursive_triggers = false;
  bool foreign_keys = false;
  bool defer_foreign_keys = false;
  bool explicit_transaction = false;
  bool compile_allow_virtual_tables = true;
  std::int64_t deferred_fk_violations = 0;
  std::int64_t deferred_imm_fk_violations = 0;
  std::int64_t configured_cache_size = -2000;
  std::int64_t busy_timeout_ms = 0;
  std::vector<SavepointFkSnapshot> savepoint_fk_stack{};
  std::atomic<bool> interrupted{false};
};

struct WriteStatement::Impl final {
  Impl(std::shared_ptr<WriteSession::State> shared_state, std::string retained_sql,
       CompiledStatement compiled, bool allow_vtabs = true) noexcept
      : state(std::move(shared_state)),
        sql(std::move(retained_sql)),
        parameter_names(std::move(compiled.parameter_names)),
        triggered_parameters(std::move(compiled.triggered_parameters)),
        vtab_parameters(std::move(compiled.vtab_parameters)),
        ctas_parameters(std::move(compiled.ctas_parameters)),
        execution(std::move(compiled.execution)),
        triggered(std::move(compiled.triggered)),
        vtab_mutation(std::move(compiled.vtab_mutation)),
        pragma(std::move(compiled.pragma)),
        pragma_columns(std::move(compiled.pragma_columns)),
        alter(std::move(compiled.alter)),
        create_vtab(std::move(compiled.create_vtab)),
        drop_object(std::move(compiled.drop_object)),
        reindex(std::move(compiled.reindex)),
        ctas(std::move(compiled.ctas)),
        transaction(std::move(compiled.transaction)),
        compiled_fk_config_generation(state != nullptr ? state->fk_config_generation : 0U),
        compiled_registration_generation(state != nullptr ? state->registrations.generation() : 0U),
        allow_virtual_tables(allow_vtabs),
        refreshes_catalog(compiled.refreshes_catalog) {}

  ~Impl() { FinalizeNoThrow(); }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != StatementState::kFinalized &&
           (execution != nullptr || triggered != nullptr || vtab_mutation != nullptr ||
            pragma.has_value() || alter.has_value() || create_vtab.has_value() ||
            drop_object.has_value() || reindex.has_value() || ctas.has_value() ||
            transaction.has_value());
  }

  [[nodiscard]] Result<void> Recompile() {
    ParseResult parsed = ParseOne(Utf8View{sql});
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value() || parsed->next_offset.value() != sql.size()) {
      return std::unexpected(Internal("retained writable statement did not reparse exactly"));
    }
    struct CompileVtabScope final {
      bool& flag;
      bool prev;
      CompileVtabScope(bool& target, bool value) noexcept : flag(target), prev(target) {
        flag = value;
      }
      ~CompileVtabScope() { flag = prev; }
    };
    const CompileVtabScope vtab_scope{state->compile_allow_virtual_tables, allow_virtual_tables};
    auto compiled =
        session_detail::CompilePreparedStatement(*state, std::move(*parsed->tree), Utf8View{sql});
    if (!compiled.has_value()) {
      return std::unexpected(std::move(compiled.error()));
    }
    if (compiled->parameter_names != parameter_names ||
        pragma.has_value() != compiled->pragma.has_value() ||
        alter.has_value() != compiled->alter.has_value() ||
        create_vtab.has_value() != compiled->create_vtab.has_value() ||
        drop_object.has_value() != compiled->drop_object.has_value() ||
        reindex.has_value() != compiled->reindex.has_value() ||
        ctas.has_value() != compiled->ctas.has_value() ||
        (vtab_mutation != nullptr) != (compiled->vtab_mutation != nullptr) ||
        transaction.has_value() != compiled->transaction.has_value()) {
      return std::unexpected(Internal("automatic reprepare changed statement metadata"));
    }
    if (ctas.has_value()) {
      if (compiled->execution != nullptr) {
        for (std::size_t idx = 0; idx < ctas_parameters.size(); ++idx) {
          auto bound = compiled->execution->vm.Bind(ParameterId{static_cast<std::uint32_t>(idx)},
                                                    ctas_parameters[idx]);
          if (!bound.has_value()) {
            return std::unexpected(std::move(bound.error()));
          }
        }
      }
    } else if (execution != nullptr && compiled->execution != nullptr) {
      auto transferred = compiled->execution->vm.TransferBindingsFrom(execution->vm);
      if (!transferred.has_value()) {
        return std::unexpected(std::move(transferred.error()));
      }
      triggered_parameters.clear();
    } else if (triggered != nullptr && compiled->execution != nullptr) {
      for (std::size_t idx = 0; idx < triggered_parameters.size(); ++idx) {
        auto bound = compiled->execution->vm.Bind(ParameterId{static_cast<std::uint32_t>(idx)},
                                                  triggered_parameters[idx]);
        if (!bound.has_value()) {
          return std::unexpected(std::move(bound.error()));
        }
      }
      triggered_parameters.clear();
    } else if (execution != nullptr && compiled->triggered != nullptr) {
      const std::span<const SqlValue> prev_bindings = execution->vm.bindings();
      std::vector<SqlValue> copied;
      copied.reserve(prev_bindings.size());
      for (const SqlValue& val : prev_bindings) {
        copied.push_back(val.Clone());
      }
      triggered_parameters = std::move(copied);
    }
    execution = std::move(compiled->execution);
    triggered = std::move(compiled->triggered);
    vtab_mutation = std::move(compiled->vtab_mutation);
    pragma = std::move(compiled->pragma);
    pragma_columns = std::move(compiled->pragma_columns);
    alter = std::move(compiled->alter);
    create_vtab = std::move(compiled->create_vtab);
    drop_object = std::move(compiled->drop_object);
    reindex = std::move(compiled->reindex);
    ctas = std::move(compiled->ctas);
    transaction = std::move(compiled->transaction);
    compiled_fk_config_generation = state->fk_config_generation;
    compiled_registration_generation = state->registrations.generation();
    refreshes_catalog = compiled->refreshes_catalog;
    ++metadata_version;
    return {};
  }

  [[nodiscard]] Result<WriteStep> Fail(Error error) {
    if (error.code() == ErrorCode::kInterrupted && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    last_error = error;
    lifecycle = StatementState::kError;
    return std::unexpected(std::move(error));
  }

  void DiscardPendingCompletion() noexcept {
    active_statement.reset();
    success_pending = false;
    pending_changes.reset();
    pending_deferred_fk.reset();
    pending_deferred_imm_fk.reset();
  }

  [[nodiscard]] Status RollbackActiveStatement(
      std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt) {
    if (!active_statement.has_value()) {
      if (!transaction.has_value() ||
          (cause != ErrorCode::kOutOfMemory && cause != ErrorCode::kFull &&
           cause != ErrorCode::kIo && cause != ErrorCode::kInterrupted)) {
        return {};
      }
      const auto completion = state->coordinator.pending_completion();
      const auto pager_state = state->coordinator.pager_state();
      if (completion == TransactionCompletionKind::Rollback ||
          (completion == TransactionCompletionKind::Commit &&
           (pager_state == PagerState::kWriterFinished || pager_state == PagerState::kReader ||
            pager_state == PagerState::kOpen))) {
        return {};
      }
      if (!completion.has_value() && state->coordinator.autocommit() &&
          !state->coordinator.statement_active() && pager_state == PagerState::kOpen) {
        return {};
      }
      Status rolled = state->coordinator.Rollback();
      if (state->coordinator.autocommit()) {
        session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
        state->ResetTransactionForeignKeyState();
      }
      return rolled;
    }
    Status rolled_back = active_statement->Rollback(cause, mode_override);
    if (!active_statement->valid()) {
      if (pending_changes.has_value()) {
        state->changes = 0;
      }
      DiscardPendingCompletion();
    }
    if (state->coordinator.autocommit()) {
      session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
    }
    if (state->coordinator.autocommit() &&
        (state->explicit_transaction || !state->savepoint_fk_stack.empty() ||
         state->deferred_fk_violations != 0 || state->deferred_imm_fk_violations != 0 ||
         mode_override == StatementRollbackMode::kTransaction ||
         (execution != nullptr && !execution->program->read_only()) || triggered != nullptr ||
         vtab_mutation != nullptr || alter.has_value() || create_vtab.has_value() ||
         drop_object.has_value() || reindex.has_value() || ctas.has_value() ||
         (pragma.has_value() && pragma->has_argument))) {
      state->ResetTransactionForeignKeyState();
    }
    return rolled_back;
  }

  [[nodiscard]] Result<WriteStep> FailAndRollback(
      Error error, std::optional<StatementRollbackMode> mode_override = std::nullopt) {
    if (execution != nullptr && execution->vm.has_execution_context()) {
      auto detached = execution->vm.DetachExecutionContext();
      if (!detached.has_value()) {
        error = CombineErrors(error, detached.error(), "VM execution-context cleanup");
      }
    }
    auto rolled_back = RollbackActiveStatement(error.code(), mode_override);
    if (!rolled_back.has_value()) {
      error = CombineErrors(error, rolled_back.error(), "statement rollback");
    }
    if (execution != nullptr && execution->program->mutation_result().publishes_changes &&
        !execution->vm.schema_expired()) {
      state->changes = 0;
    }
    return Fail(std::move(error));
  }

  [[nodiscard]] Result<WriteStep> FailPreservingPriorWork(Error error) {
    if (execution != nullptr && execution->vm.has_execution_context()) {
      auto detached = execution->vm.DetachExecutionContext();
      if (!detached.has_value()) {
        error = CombineErrors(error, detached.error(), "VM execution-context cleanup");
        return FailAndRollback(std::move(error));
      }
    }
    if (execution != nullptr && execution->program->mutation_result().publishes_changes) {
      pending_changes = execution->vm.change_count();
    }
    success_pending = true;
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      error = CombineErrors(error, completed.error(), "OR FAIL statement completion");
    }
    return Fail(std::move(error));
  }

  [[nodiscard]] Status CompletePendingSuccess() {
    if (!success_pending) {
      return {};
    }
    if (!active_statement.has_value()) {
      if (execution == nullptr || execution->program->requires_database_snapshot() ||
          pending_changes.has_value()) {
        return std::unexpected(Internal("database statement completion requires a transaction"));
      }
      DiscardPendingCompletion();
      return {};
    }
    if (state->coordinator.pending_completion() == TransactionCompletionKind::Rollback) {
      return RollbackActiveStatement();
    }
    auto succeeded = active_statement->Succeed();
    if (!succeeded.has_value()) {
      if (!active_statement->valid()) {
        if (pending_changes.has_value()) {
          state->changes = 0;
        }
        DiscardPendingCompletion();
      }
      return succeeded;
    }
    const bool is_write_commit = pending_changes.has_value() || refreshes_catalog ||
                                 triggered != nullptr ||
                                 (pragma.has_value() && pragma->has_argument) ||
                                 (execution != nullptr && !execution->program->read_only());
    if (pending_changes.has_value()) {
      state->changes = *pending_changes;
      state->total_changes += *pending_changes;
    }
    if (!state->coordinator.autocommit()) {
      if (pending_deferred_fk.has_value()) {
        state->deferred_fk_violations = *pending_deferred_fk;
      }
      if (pending_deferred_imm_fk.has_value()) {
        state->deferred_imm_fk_violations = *pending_deferred_imm_fk;
      }
    }
    if (is_write_commit && state->coordinator.autocommit()) {
      state->ResetTransactionForeignKeyState();
    }
    DiscardPendingCompletion();
    return {};
  }

  [[nodiscard]] Status ExecuteTransactionCommand() {
    if (!transaction.has_value()) {
      return std::unexpected(Internal("transaction command is missing"));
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
            Status begun = state->coordinator.Begin(mode);
            if (begun.has_value()) {
              state->explicit_transaction = true;
              state->deferred_fk_violations = 0;
              state->deferred_imm_fk_violations = 0;
              state->savepoint_fk_stack.clear();
            }
            return begun;
          } else if constexpr (std::is_same_v<T, BoundCommitTransaction>) {
            if (!state->coordinator.autocommit() &&
                (state->deferred_fk_violations + state->deferred_imm_fk_violations) != 0) {
              return std::unexpected(
                  SessionError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
            }
            if (auto synced = session_detail::SyncVirtualTableTransaction(state->vtab_tx);
                !synced.has_value()) {
              return synced;
            }
            Status committed = state->coordinator.Commit();
            if (committed.has_value()) {
              session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
              state->ResetTransactionForeignKeyState();
            } else if (state->coordinator.autocommit()) {
              session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
              state->ResetTransactionForeignKeyState();
            }
            return committed;
          } else if constexpr (std::is_same_v<T, BoundRollbackTransaction>) {
            session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
            Status rolled = state->coordinator.Rollback();
            if (rolled.has_value() || state->coordinator.autocommit()) {
              state->ResetTransactionForeignKeyState();
            }
            return rolled;
          } else if constexpr (std::is_same_v<T, BoundSavepoint>) {
            Status saved = state->coordinator.Savepoint(Utf8View{command.name});
            if (saved.has_value()) {
              state->savepoint_fk_stack.push_back(WriteSession::State::SavepointFkSnapshot{
                  .name = command.name,
                  .deferred_fk = state->deferred_fk_violations,
                  .deferred_imm_fk = state->deferred_imm_fk_violations,
              });
            } else if (state->coordinator.autocommit()) {
              state->ResetTransactionForeignKeyState();
            }
            return saved;
          } else if constexpr (std::is_same_v<T, BoundReleaseSavepoint>) {
            std::optional<std::size_t> match_index;
            for (std::size_t idx = state->savepoint_fk_stack.size(); idx > 0U; --idx) {
              if (CatalogNamesEqual(state->savepoint_fk_stack[idx - 1U].name, command.name)) {
                match_index = idx - 1U;
                break;
              }
            }
            const bool commits_outer =
                match_index.has_value() && *match_index == 0U && !state->explicit_transaction;
            if (commits_outer &&
                (state->deferred_fk_violations + state->deferred_imm_fk_violations) != 0) {
              return std::unexpected(
                  SessionError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
            }
            if (commits_outer) {
              if (auto synced = session_detail::SyncVirtualTableTransaction(state->vtab_tx);
                  !synced.has_value()) {
                return synced;
              }
            }
            Status released = state->coordinator.Release(Utf8View{command.name});
            if (released.has_value()) {
              if (match_index.has_value()) {
                state->savepoint_fk_stack.resize(*match_index);
              }
            }
            if (state->coordinator.autocommit()) {
              if (released.has_value()) {
                session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
              } else {
                session_detail::RollbackVirtualTableTransaction(state->vtab_tx,
                                                                state->registrations);
              }
              state->ResetTransactionForeignKeyState();
            }
            return released;
          } else {
            static_assert(std::is_same_v<T, BoundRollbackToSavepoint>);
            Status rolled = state->coordinator.RollbackTo(Utf8View{command.name});
            if (rolled.has_value()) {
              for (std::size_t idx = state->savepoint_fk_stack.size(); idx > 0U; --idx) {
                if (CatalogNamesEqual(state->savepoint_fk_stack[idx - 1U].name, command.name)) {
                  state->deferred_fk_violations = state->savepoint_fk_stack[idx - 1U].deferred_fk;
                  state->deferred_imm_fk_violations =
                      state->savepoint_fk_stack[idx - 1U].deferred_imm_fk;
                  state->savepoint_fk_stack.resize(idx);
                  break;
                }
              }
            }
            return rolled;
          }
        },
        *transaction);
    if (!status.has_value()) {
      return std::unexpected(SqlTransactionError(std::move(status.error())));
    }
    return {};
  }

  [[nodiscard]] Result<WriteStep> ContinueFailedRollback() {
    auto continued =
        active_statement.has_value() ? RollbackActiveStatement() : state->coordinator.Rollback();
    if (state != nullptr && state->coordinator.autocommit()) {
      state->ResetTransactionForeignKeyState();
    }
    if (!continued.has_value()) {
      return last_error.has_value()
                 ? Result<WriteStep>{std::unexpected(CombineErrors(*last_error, continued.error(),
                                                                   "transaction rollback cleanup"))}
                 : Result<WriteStep>{std::unexpected(std::move(continued.error()))};
    }
    return std::unexpected(last_error.has_value() ? *last_error : Error::OutOfMemory());
  }

  [[nodiscard]] Result<WriteStep> Step() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot step a finalized writable statement"));
    }
    if (lifecycle == StatementState::kRow && execution != nullptr && !pragma.has_value() &&
        triggered == nullptr && !alter.has_value() && !create_vtab.has_value() &&
        vtab_mutation == nullptr && !drop_object.has_value() && !reindex.has_value() &&
        !ctas.has_value()) {
      return session_detail::StepDataStatement(*this, false);
    }
    if (lifecycle == StatementState::kReady && execution != nullptr && !pragma.has_value() &&
        !transaction.has_value() && triggered == nullptr && !alter.has_value() &&
        !create_vtab.has_value() && vtab_mutation == nullptr && !drop_object.has_value() &&
        !reindex.has_value() && !ctas.has_value()) {
      auto cleaned = state->CleanupPreparation();
      if (!cleaned.has_value()) {
        return Fail(std::move(cleaned.error()));
      }
      bool prepared_fast = false;
      if (execution->vm.schema_expired() ||
          execution->program->schema_version().generation <= state->expired_catalog_generation ||
          compiled_fk_config_generation != state->fk_config_generation ||
          compiled_registration_generation != state->registrations.generation()) {
        if (!state->coordinator.pending_completion().has_value()) {
          auto recompiled = Recompile();
          if (!recompiled.has_value()) {
            return Fail(std::move(recompiled.error()));
          }
          prepared_fast = true;
        }
      }
      return session_detail::StepDataStatement(*this, prepared_fast);
    }
    bool retrying_transaction_cleanup = false;
    bool prepared_before_entry = false;
    if (lifecycle != StatementState::kRow &&
        (lifecycle == StatementState::kDone || lifecycle == StatementState::kError)) {
      const auto completion = state->coordinator.pending_completion();
      if (lifecycle == StatementState::kError &&
          completion == TransactionCompletionKind::Rollback &&
          (!transaction.has_value() ||
           !std::holds_alternative<BoundRollbackTransaction>(*transaction))) {
        return ContinueFailedRollback();
      }
      if (lifecycle == StatementState::kError && transaction.has_value() &&
          completion.has_value()) {
        last_error.reset();
        lifecycle = StatementState::kReady;
        retrying_transaction_cleanup = true;
      } else {
        auto reset = ResetForReexecution(false);
        if (!reset.has_value()) {
          return Fail(std::move(reset.error()));
        }
      }
    }
    if (lifecycle == StatementState::kReady) {
      if (!retrying_transaction_cleanup) {
        auto cleaned = state->CleanupPreparation();
        if (!cleaned.has_value()) {
          return Fail(std::move(cleaned.error()));
        }
        if (execution != nullptr) {
          if (!state->coordinator.pending_completion().has_value() &&
              (execution->vm.schema_expired() ||
               execution->program->schema_version().generation <=
                   state->expired_catalog_generation ||
               compiled_fk_config_generation != state->fk_config_generation ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (triggered != nullptr) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               triggered->required_catalog_version != state->catalog->version() ||
               compiled_fk_config_generation != state->fk_config_generation ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (alter.has_value()) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               alter->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (create_vtab.has_value()) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               create_vtab->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (vtab_mutation != nullptr) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               vtab_mutation->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (drop_object.has_value()) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               drop_object->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (reindex.has_value()) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               reindex->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        } else if (ctas.has_value()) {
          if (!state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               ctas->required_catalog_version != state->catalog->version() ||
               compiled_registration_generation != state->registrations.generation())) {
            auto recompiled = Recompile();
            if (!recompiled.has_value()) {
              return Fail(std::move(recompiled.error()));
            }
            prepared_before_entry = true;
          }
        }
        const auto pending = state->coordinator.pending_completion();
        const bool completes_transaction =
            transaction.has_value() &&
            (std::holds_alternative<BoundCommitTransaction>(*transaction) ||
             std::holds_alternative<BoundRollbackTransaction>(*transaction) ||
             std::holds_alternative<BoundReleaseSavepoint>(*transaction) ||
             (pending == TransactionCompletionKind::Commit &&
              std::holds_alternative<BoundRollbackToSavepoint>(*transaction)));
        if (transaction.has_value() && !completes_transaction && pending.has_value()) {
          auto refreshed = state->RefreshCatalog();
          if (!refreshed.has_value()) {
            return Fail(std::move(refreshed.error()));
          }
        }
      }
      if (pragma.has_value()) {
        pragma_rows.clear();
        pragma_row_index = 0U;
        if (pragma->has_argument && (pragma->kind == BoundPragmaKind::kUserVersion ||
                                     pragma->kind == BoundPragmaKind::kSchemaVersion ||
                                     pragma->kind == BoundPragmaKind::kApplicationId)) {
          return StepPragmaHeaderWrite();
        }
        const auto reg_snap = state->registrations.snapshot();
        const session_detail::PragmaExecutionContext pragma_ctx{
            .database = state->database,
            .pager = state->pager,
            .coordinator = &state->coordinator,
            .temporary_storage = &state->temporary_storage,
            .catalog = &state->catalog,
            .catalog_initialized = &state->catalog_initialized,
            .catalog_generation = &state->catalog_generation,
            .expired_catalog_generation = &state->expired_catalog_generation,
            .fk_config_generation = &state->fk_config_generation,
            .recursive_triggers = &state->recursive_triggers,
            .foreign_keys = &state->foreign_keys,
            .defer_foreign_keys = &state->defer_foreign_keys,
            .deferred_fk_violations = &state->deferred_fk_violations,
            .deferred_imm_fk_violations = &state->deferred_imm_fk_violations,
            .configured_cache_size = &state->configured_cache_size,
            .busy_timeout_ms = &state->busy_timeout_ms,
            .interrupted = &state->interrupted,
            .in_memory = state->in_memory,
            .display_path = state->display_path,
            .registrations = reg_snap.get(),
        };
        auto executed = session_detail::ExecutePragma(*pragma, pragma_ctx);
        if (!executed.has_value()) {
          return Fail(std::move(executed.error()));
        }
        pragma_rows = std::move(*executed);
        if (pragma_rows.empty()) {
          lifecycle = StatementState::kDone;
          return WriteStep::kDone;
        }
        lifecycle = StatementState::kRow;
        return WriteStep::kRow;
      }
      if (transaction.has_value()) {
        const bool is_rollback = std::holds_alternative<BoundRollbackTransaction>(*transaction);
        if (!is_rollback && state->interrupted.load(std::memory_order_acquire)) {
          return Fail(SessionError(ErrorCode::kInterrupted, "transaction command was interrupted"));
        }
        auto executed = ExecuteTransactionCommand();
        if (!executed.has_value()) {
          return FailAndRollback(std::move(executed.error()));
        }
        if (is_rollback) {
          state->interrupted.store(false, std::memory_order_release);
        }
        lifecycle = StatementState::kDone;
        return WriteStep::kDone;
      }
    }

    if (pragma.has_value() && lifecycle == StatementState::kRow) {
      ++pragma_row_index;
      if (pragma_row_index < pragma_rows.size()) {
        return WriteStep::kRow;
      }
      lifecycle = StatementState::kDone;
      return WriteStep::kDone;
    }
    if (triggered != nullptr) {
      if (lifecycle == StatementState::kRow) {
        ++returning_row_index;
        if (returning_row_index < returning_rows.size()) {
          return WriteStep::kRow;
        }
        if (success_pending) {
          auto completed = CompletePendingSuccess();
          if (!completed.has_value()) {
            return Fail(std::move(completed.error()));
          }
        }
        lifecycle = StatementState::kDone;
        return WriteStep::kDone;
      }
      return StepTriggered(prepared_before_entry);
    }
    if (alter.has_value()) {
      return StepAlterTable(prepared_before_entry);
    }
    if (create_vtab.has_value()) {
      return StepCreateVirtualTable(prepared_before_entry);
    }
    if (vtab_mutation != nullptr) {
      return StepVirtualTableMutation(prepared_before_entry);
    }
    if (drop_object.has_value()) {
      return StepDropObject(prepared_before_entry);
    }
    if (reindex.has_value()) {
      return StepReindex(prepared_before_entry);
    }
    if (ctas.has_value()) {
      return StepCreateTableAsSelect(prepared_before_entry);
    }

    return session_detail::StepDataStatement(*this, prepared_before_entry);
  }

  [[nodiscard]] Result<WriteStep> StepPragmaHeaderWrite() try {
    if (!pragma.has_value()) {
      return Fail(Internal("PRAGMA header write missing bound command"));
    }
    if (state->interrupted.load(std::memory_order_acquire)) {
      state->interrupted.store(false, std::memory_order_release);
      return Fail(SessionError(ErrorCode::kInterrupted, "PRAGMA execution was interrupted"));
    }
    auto statement = state->coordinator.BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::kWrite,
        .rollback = StatementRollbackMode::kStatement,
        .uses_statement_journal = true,
        .read_only = false,
    });
    if (!statement.has_value()) {
      if (statement.error().code() == ErrorCode::kInterrupted) {
        state->interrupted.store(false, std::memory_order_release);
        return Fail(std::move(statement.error()));
      }
      return statement.error().code() == ErrorCode::kBusy
                 ? Fail(std::move(statement.error()))
                 : FailAndRollback(std::move(statement.error()));
    }
    active_statement.emplace(std::move(*statement));
    TransactionWriter* const writer = active_statement->writer();
    if (writer == nullptr) {
      return FailAndRollback(Internal("PRAGMA header write requires a transaction writer"));
    }
    if (state->pager->page_count() == 0U) {
      if (auto init = writer->InitializeDatabase(); !init.has_value()) {
        return FailAndRollback(std::move(init.error()));
      }
    }
    const auto raw_val = static_cast<std::uint32_t>(pragma->int_value.value_or(0));
    const bool updates_schema = pragma->kind == BoundPragmaKind::kSchemaVersion;
    Status updated;
    if (pragma->kind == BoundPragmaKind::kUserVersion) {
      updated = writer->SetUserVersion(raw_val);
    } else if (updates_schema) {
      updated = writer->SetSchemaCookie(raw_val);
    } else {
      updated = writer->SetApplicationId(raw_val);
    }
    if (!updated.has_value()) {
      return FailAndRollback(std::move(updated.error()));
    }
    success_pending = true;
    auto completed = CompletePendingSuccess();
    if (updates_schema) {
      state->expired_catalog_generation = state->catalog_generation;
      state->catalog_initialized = false;
    }
    if (!completed.has_value()) {
      return Fail(std::move(completed.error()));
    }
    lifecycle = StatementState::kDone;
    return WriteStep::kDone;
  } catch (const std::bad_alloc&) {
    return std::unexpected(FailForOutOfMemory(true));
  } catch (const std::length_error&) {
    return std::unexpected(FailForOutOfMemory(true));
  }

  [[nodiscard]] Result<WriteStep> StepAlterTable(bool already_recompiled = false) {
    return session_detail::StepAlterTableImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepDropObject(bool already_recompiled = false) {
    return session_detail::StepDropObjectImpl(*this, already_recompiled);
  }

  [[nodiscard]] Result<WriteStep> StepReindex(bool already_recompiled = false) {
    return session_detail::StepReindexImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepCreateVirtualTable(bool already_recompiled = false) {
    return session_detail::StepCreateVirtualTableImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepVirtualTableMutation(bool already_recompiled = false) {
    return session_detail::StepVirtualTableMutationImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepCreateTableAsSelect(bool already_recompiled = false) {
    return session_detail::StepCreateTableAsSelectImpl(*this, already_recompiled);
  }

  [[nodiscard]] Result<WriteStep> StepTriggered(bool already_recompiled = false) try {
    if (!state->catalog_initialized || state->catalog == nullptr) {
      auto refreshed = state->RefreshCatalog();
      if (!refreshed.has_value()) {
        return Fail(std::move(refreshed.error()));
      }
      if (triggered->required_catalog_version != state->catalog->version()) {
        auto recompiled = Recompile();
        if (!recompiled.has_value()) {
          return Fail(std::move(recompiled.error()));
        }
        already_recompiled = true;
        if (triggered == nullptr) {
          return session_detail::StepDataStatement(*this, true);
        }
      }
    }
    auto statement = state->coordinator.BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::kWrite,
        .rollback = StatementRollbackMode::kStatement,
        .uses_statement_journal = true,
        .read_only = false,
    });
    if (!statement.has_value()) {
      if (statement.error().code() == ErrorCode::kInterrupted) {
        state->interrupted.store(false, std::memory_order_release);
        return Fail(std::move(statement.error()));
      }
      return statement.error().code() == ErrorCode::kBusy
                 ? Fail(std::move(statement.error()))
                 : FailAndRollback(std::move(statement.error()));
    }
    active_statement.emplace(std::move(*statement));
    TransactionWriter* const writer = active_statement->writer();
    if (writer == nullptr) {
      return FailAndRollback(Internal("triggered write execution requires a transaction writer"));
    }
    // Check live schema cookie against catalog version; if stale, rollback & recompile at most
    // once.
    if (state->pager->header() != nullptr &&
        state->pager->header()->schema_cookie() !=
            triggered->required_catalog_version.schema_cookie) {
      auto rolled = RollbackActiveStatement();
      if (!rolled.has_value()) {
        return Fail(std::move(rolled.error()));
      }
      state->catalog_initialized = false;
      if (already_recompiled) {
        return Fail(SessionError(ErrorCode::kSchemaChanged, "database schema has changed"));
      }
      auto recompiled = Recompile();
      if (!recompiled.has_value()) {
        return Fail(std::move(recompiled.error()));
      }
      if (triggered == nullptr) {
        return session_detail::StepDataStatement(*this, true);
      }
      return StepTriggered(true);
    }
    const auto reg_snap = state->registrations.snapshot();
    const session_detail::TriggeredExecutionContext exec_ctx{
        .catalog = state->catalog,
        .catalog_generation = state->catalog_generation,
        .database = state->database,
        .writer = writer,
        .temporary_storage = &state->temporary_storage,
        .interrupted = &state->interrupted,
        .recursive_triggers = state->recursive_triggers,
        .foreign_keys = state->foreign_keys,
        .defer_foreign_keys = state->defer_foreign_keys,
        .initial_deferred_fk = state->deferred_fk_violations,
        .initial_deferred_imm_fk = state->deferred_imm_fk_violations,
        .registrations = reg_snap.get(),
    };
    auto outcome =
        session_detail::ExecuteTriggeredMutation(exec_ctx, *triggered, triggered_parameters);
    if (!outcome.has_value()) {
      const auto& fail = outcome.error();
      if (fail.last_insert_rowid.has_value()) {
        state->last_insert_rowid = *fail.last_insert_rowid;
      }
      if (fail.error.code() == ErrorCode::kConstraint) {
        if (fail.action == VmFailureAction::kFail) {
          const std::int64_t next_deferred = state->deferred_fk_violations + fail.delta_deferred_fk;
          const std::int64_t next_deferred_imm =
              state->deferred_imm_fk_violations + fail.delta_deferred_imm_fk;
          if (state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
            auto rolled = FailAndRollback(
                SessionError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
            state->ResetTransactionForeignKeyState();
            state->changes = 0;
            return rolled;
          }
          pending_changes = fail.partial_changes;
          success_pending = true;
          auto completed = CompletePendingSuccess();
          if (!completed.has_value()) {
            return Fail(
                CombineErrors(fail.error, completed.error(), "OR FAIL statement completion"));
          }
          if (!state->coordinator.autocommit()) {
            state->deferred_fk_violations = next_deferred;
            state->deferred_imm_fk_violations = next_deferred_imm;
          }
          return Fail(fail.error);
        }
        if (fail.action == VmFailureAction::kRollback) {
          auto rolled = FailAndRollback(fail.error, StatementRollbackMode::kTransaction);
          state->ResetTransactionForeignKeyState();
          state->changes = 0;
          return rolled;
        }
      }
      auto rolled = FailAndRollback(fail.error);
      state->changes = 0;
      return rolled;
    }
    const std::int64_t next_deferred = state->deferred_fk_violations + outcome->delta_deferred_fk;
    const std::int64_t next_deferred_imm =
        state->deferred_imm_fk_violations + outcome->delta_deferred_imm_fk;
    if (state->coordinator.autocommit() && (next_deferred + next_deferred_imm) != 0) {
      auto rolled =
          FailAndRollback(SessionError(ErrorCode::kConstraint, "FOREIGN KEY constraint failed"));
      state->ResetTransactionForeignKeyState();
      state->changes = 0;
      return rolled;
    }
    if (outcome->last_insert_rowid.has_value()) {
      state->last_insert_rowid = *outcome->last_insert_rowid;
    }
    pending_changes = outcome->top_level_changes;
    if (!state->coordinator.autocommit()) {
      pending_deferred_fk = next_deferred;
      pending_deferred_imm_fk = next_deferred_imm;
    }
    success_pending = true;
    if (!outcome->returning_rows.empty()) {
      returning_rows = std::move(outcome->returning_rows);
      returning_row_index = 0U;
      lifecycle = StatementState::kRow;
      return WriteStep::kRow;
    }
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      return Fail(std::move(completed.error()));
    }
    lifecycle = StatementState::kDone;
    return WriteStep::kDone;
  } catch (const std::bad_alloc&) {
    return std::unexpected(FailForOutOfMemory(true));
  }

  [[nodiscard]] Status ReprepareAfterSchemaError(const Error& primary) {
    if (active_statement.has_value() || state->coordinator.pending_completion().has_value()) {
      return std::unexpected(primary);
    }
    auto reset = ResetForReexecution(false);
    if (!reset.has_value()) {
      return std::unexpected(CombineErrors(primary, reset.error(), "runtime execution reset"));
    }
    auto cleanup = state->CleanupPreparation();
    if (!cleanup.has_value()) {
      return std::unexpected(
          CombineErrors(primary, cleanup.error(), "runtime preparation cleanup"));
    }
    return Recompile();
  }

  [[nodiscard]] Result<WriteStep> StepExecution() try {
    if (triggered != nullptr) {
      return StepTriggered(true);
    }
    if (lifecycle == StatementState::kReady) {
      if (refreshes_catalog) {
        const auto next = session_detail::NextCatalogGeneration(state->catalog_generation);
        if (!next.has_value()) {
          return Fail(TooLarge("catalog generation is exhausted"));
        }
        candidate_generation = *next;
      }
      const BytecodeProgram& program = *execution->program;
      const StatementAccess access = ToStatementAccess(program.transaction_access());
      if (program.requires_database_snapshot() || access == StatementAccess::kWrite ||
          state->coordinator.pending_completion().has_value()) {
        auto statement = state->coordinator.BeginStatement(TransactionStatementOptions{
            .access = access,
            .rollback = access == StatementAccess::kRead ? StatementRollbackMode::kStatement
                                                         : ToRollbackMode(program.rollback_mode()),
            .uses_statement_journal = program.uses_statement_journal(),
            .read_only = program.read_only(),
        });
        if (!statement.has_value()) {
          if (statement.error().code() == ErrorCode::kInterrupted) {
            state->interrupted.store(false, std::memory_order_release);
            return Fail(std::move(statement.error()));
          }
          return statement.error().code() == ErrorCode::kBusy
                     ? Fail(std::move(statement.error()))
                     : FailAndRollback(std::move(statement.error()));
        }
        active_statement.emplace(std::move(*statement));
      }
      const auto generation = state->catalog_initialized
                                  ? std::optional<std::uint64_t>{state->catalog_generation}
                                  : std::nullopt;
      Status attached;
      if (access == StatementAccess::kWrite) {
        if (!active_statement.has_value()) {
          return FailAndRollback(Internal("write execution requires an active transaction"));
        }
        TransactionWriter* const writer = active_statement->writer();
        if (writer == nullptr) {
          return FailAndRollback(Internal("write execution requires a transaction writer"));
        }
        attached = execution->vm.AttachExecutionContext(
            VmExecutionContext{*writer, generation, state->temporary_storage, &state->interrupted});
      } else {
        attached = execution->vm.AttachExecutionContext(VmExecutionContext{
            *state->database, generation, state->temporary_storage, &state->interrupted});
      }
      if (!attached.has_value()) {
        Error error = session_detail::ReconcileSchemaGuardFailure(
            *state, execution->vm.schema_expired(), std::move(attached.error()));
        if (error.code() == ErrorCode::kOutOfMemory) {
          return std::unexpected(FailForOutOfMemory(true));
        }
        return FailAndRollback(std::move(error));
      }
    }

    auto stepped = execution->vm.Step();
    if (!stepped.has_value()) {
      if (const auto event = execution->vm.last_insert_rowid_event(); event.has_value()) {
        state->last_insert_rowid = *event;
      }
      const VmFailureAction failure_action = execution->vm.failure_action();
      Error error = session_detail::ReconcileSchemaGuardFailure(
          *state, execution->vm.schema_expired(), std::move(stepped.error()));
      if (!execution->vm.schema_expired() && error.code() == ErrorCode::kConstraint) {
        if (failure_action == VmFailureAction::kFail) {
          return FailPreservingPriorWork(std::move(error));
        }
        if (failure_action == VmFailureAction::kRollback) {
          return FailAndRollback(std::move(error), StatementRollbackMode::kTransaction);
        }
      }
      return FailAndRollback(std::move(error));
    }
    if (*stepped == VmStep::kRow) {
      lifecycle = StatementState::kRow;
      return WriteStep::kRow;
    }

    if (const auto event = execution->vm.last_insert_rowid_event(); event.has_value()) {
      state->last_insert_rowid = *event;
    }
    auto detached = execution->vm.DetachExecutionContext();
    if (!detached.has_value()) {
      return FailAndRollback(std::move(detached.error()));
    }
    if (refreshes_catalog) {
      if (!candidate_generation.has_value()) {
        return FailAndRollback(Internal("schema candidate generation is missing"));
      }
      state->catalog_initialized = false;
      auto loaded =
          LoadCatalog(*state->database, CatalogLoadOptions{.generation = *candidate_generation});
      if (!loaded.has_value()) {
        return FailAndRollback(std::move(loaded.error()));
      }
      state->catalog = std::move(*loaded);
      state->catalog_generation = *candidate_generation;
      state->catalog_initialized = true;
    }
    if (execution->program->mutation_result().publishes_changes) {
      pending_changes = execution->vm.change_count();
    }
    success_pending = true;
    auto completed = CompletePendingSuccess();
    if (!completed.has_value()) {
      return Fail(std::move(completed.error()));
    }
    lifecycle = StatementState::kDone;
    return WriteStep::kDone;
  } catch (const std::bad_alloc&) {
    return std::unexpected(FailForOutOfMemory(true));
  }

  [[nodiscard]] Status ResetForReexecution(bool report_previous_error) {
    if (lifecycle == StatementState::kDone && !active_statement.has_value() && !success_pending &&
        execution != nullptr && pragma_rows.empty() && returning_rows.empty()) {
      auto reset = execution->vm.Reset();
      if (!reset.has_value()) {
        return reset;
      }
      lifecycle = StatementState::kReady;
      candidate_generation.reset();
      return {};
    }
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    std::optional<Error> previous;
    if (lifecycle == StatementState::kError && last_error.has_value()) {
      previous = std::move(last_error);
      last_error.reset();
    }
    if (execution != nullptr) {
      auto reset = execution->vm.Reset();
      if (!reset.has_value()) {
        return previous.has_value()
                   ? Status{std::unexpected(CombineErrors(*previous, reset.error(), "VM reset"))}
                   : reset;
      }
    }
    if (success_pending) {
      auto completed = CompletePendingSuccess();
      if (!completed.has_value()) {
        return previous.has_value()
                   ? Status{std::unexpected(
                         CombineErrors(*previous, completed.error(), "statement completion retry"))}
                   : completed;
      }
    } else {
      auto rolled_back = RollbackActiveStatement();
      if (!rolled_back.has_value()) {
        return previous.has_value()
                   ? Status{std::unexpected(
                         CombineErrors(*previous, rolled_back.error(), "statement reset rollback"))}
                   : rolled_back;
      }
    }
    if (had_active && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    lifecycle = StatementState::kReady;
    candidate_generation.reset();
    pragma_rows.clear();
    pragma_row_index = 0U;
    returning_rows.clear();
    returning_row_index = 0U;
    if (report_previous_error && previous.has_value()) {
      return std::unexpected(std::move(*previous));
    }
    return {};
  }

  [[nodiscard]] Status Reset() {
    if (!valid()) {
      return std::unexpected(Misuse("cannot reset a finalized writable statement"));
    }
    return ResetForReexecution(true);
  }

  [[nodiscard]] Status Finalize() {
    if (lifecycle == StatementState::kFinalized) {
      return {};
    }
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    std::optional<Error> error;
    if (lifecycle == StatementState::kError && last_error.has_value()) {
      error = std::move(last_error);
      last_error.reset();
    }
    if (execution != nullptr) {
      auto reset = execution->vm.Reset();
      if (!reset.has_value()) {
        error = error.has_value()
                    ? std::optional<Error>{CombineErrors(*error, reset.error(), "VM reset")}
                    : std::optional<Error>{std::move(reset.error())};
      }
    }
    if (success_pending) {
      auto completed = CompletePendingSuccess();
      if (!completed.has_value()) {
        error = error.has_value() ? std::optional<Error>{CombineErrors(
                                        *error, completed.error(), "statement completion retry")}
                                  : std::optional<Error>{std::move(completed.error())};
      }
    } else {
      auto rolled_back = RollbackActiveStatement();
      if (!rolled_back.has_value()) {
        error = error.has_value() ? std::optional<Error>{CombineErrors(*error, rolled_back.error(),
                                                                       "finalize rollback")}
                                  : std::optional<Error>{std::move(rolled_back.error())};
      }
    }
    if (had_active && state != nullptr && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    execution.reset();
    triggered.reset();
    vtab_mutation.reset();
    pragma.reset();
    alter.reset();
    create_vtab.reset();
    drop_object.reset();
    reindex.reset();
    ctas.reset();
    pragma_columns.clear();
    pragma_rows.clear();
    pragma_row_index = 0U;
    returning_rows.clear();
    returning_row_index = 0U;
    transaction.reset();
    parameter_names.clear();
    triggered_parameters.clear();
    vtab_parameters.clear();
    ctas_parameters.clear();
    sql.clear();
    lifecycle = StatementState::kFinalized;
    state.reset();
    if (error.has_value()) {
      return std::unexpected(std::move(*error));
    }
    return {};
  }

  [[nodiscard]] Error FailForOutOfMemory(bool executing_statement) noexcept {
    Error error = Error::OutOfMemory();
    if (executing_statement &&
        ((execution != nullptr && execution->program->mutation_result().publishes_changes &&
          !execution->vm.schema_expired()) ||
         triggered != nullptr)) {
      state->changes = 0;
    }
    if (state != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state);
    }
    try {
      if (execution != nullptr) {
        [[maybe_unused]] const Status reset = execution->vm.Reset();
      }
      if (active_statement.has_value() || (executing_statement && transaction.has_value())) {
        const Status rolled_back = RollbackActiveStatement(ErrorCode::kOutOfMemory);
        if (!rolled_back.has_value()) {
          error = CombineErrors(error, rolled_back.error(), "statement rollback");
        }
        active_statement.reset();
      }
      last_error = error;
    } catch (const std::bad_alloc&) {
      error = Error::OutOfMemory();
      last_error = Error::OutOfMemory();
    } catch (const std::length_error&) {
      error = Error::OutOfMemory();
      last_error = Error::OutOfMemory();
    }
    returning_rows.clear();
    returning_row_index = 0U;
    lifecycle = StatementState::kError;
    return error;
  }

  void FinalizeNoThrow() noexcept {
    if (lifecycle == StatementState::kFinalized) {
      return;
    }
    const bool had_active = active_statement.has_value() || lifecycle == StatementState::kRow;
    try {
      if (execution != nullptr) {
        [[maybe_unused]] const Status reset = execution->vm.Reset();
      }
      if (success_pending) {
        [[maybe_unused]] const Status completed = CompletePendingSuccess();
      } else if (active_statement.has_value()) {
        [[maybe_unused]] const Status rolled_back = active_statement->Rollback();
      }
    } catch (const std::bad_alloc&) {
      return;
    } catch (const std::length_error&) {
      return;
    }
    if (had_active && state != nullptr && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    active_statement.reset();
    execution.reset();
    triggered.reset();
    vtab_mutation.reset();
    pragma.reset();
    alter.reset();
    create_vtab.reset();
    drop_object.reset();
    reindex.reset();
    ctas.reset();
    pragma_columns.clear();
    pragma_rows.clear();
    pragma_row_index = 0U;
    returning_rows.clear();
    returning_row_index = 0U;
    transaction.reset();
    parameter_names.clear();
    triggered_parameters.clear();
    vtab_parameters.clear();
    ctas_parameters.clear();
    sql.clear();
    last_error.reset();
    lifecycle = StatementState::kFinalized;
    state.reset();
  }

  std::shared_ptr<WriteSession::State> state;
  std::string sql;
  std::vector<std::optional<std::string>> parameter_names;
  std::vector<SqlValue> triggered_parameters;
  std::vector<SqlValue> vtab_parameters;
  std::vector<SqlValue> ctas_parameters;
  std::unique_ptr<StatementExecution> execution;
  std::unique_ptr<session_detail::TriggeredMutation> triggered;
  std::unique_ptr<session_detail::PreparedVirtualTableMutation> vtab_mutation;
  std::optional<BoundPragma> pragma;
  std::vector<ResultColumnMetadata> pragma_columns;
  std::optional<BoundAlterTable> alter;
  std::optional<BoundCreateVirtualTable> create_vtab;
  std::optional<BoundDropObject> drop_object;
  std::optional<BoundReindex> reindex;
  std::optional<session_detail::CtasExecutionSpec> ctas;
  std::vector<std::vector<SqlValue>> pragma_rows{};
  std::size_t pragma_row_index = 0U;
  std::vector<std::vector<SqlValue>> returning_rows{};
  std::size_t returning_row_index = 0U;
  std::optional<TransactionCommand> transaction;
  std::optional<TransactionStatement> active_statement;
  std::optional<std::uint64_t> pending_changes;
  std::optional<std::int64_t> pending_deferred_fk;
  std::optional<std::int64_t> pending_deferred_imm_fk;
  std::optional<std::uint64_t> candidate_generation;
  std::optional<Error> last_error;
  std::uint64_t compiled_fk_config_generation = 0;
  std::uint64_t compiled_registration_generation = 0;
  std::uint64_t metadata_version = 1U;
  StatementState lifecycle = StatementState::kReady;
  bool allow_virtual_tables = true;
  bool refreshes_catalog = false;
  bool success_pending = false;
};

WriteStatement::WriteStatement(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WriteStatement::WriteStatement(WriteStatement&&) noexcept = default;
WriteStatement& WriteStatement::operator=(WriteStatement&&) noexcept = default;
WriteStatement::~WriteStatement() = default;

bool WriteStatement::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

Utf8View WriteStatement::sql() const noexcept {
  return valid() ? Utf8View{impl_->sql} : Utf8View{};
}

bool WriteStatement::read_only() const noexcept {
  if (!valid()) {
    return true;
  }
  if (impl_->triggered != nullptr || impl_->vtab_mutation != nullptr || impl_->alter.has_value() ||
      impl_->create_vtab.has_value() || impl_->drop_object.has_value() ||
      impl_->reindex.has_value() || impl_->ctas.has_value()) {
    return false;
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->program->read_only();
  }
  if (impl_->pragma.has_value()) {
    const BoundPragmaKind kind = impl_->pragma->kind;
    if (kind == BoundPragmaKind::kWalCheckpoint) {
      return false;
    }
    if (!impl_->pragma->has_argument) {
      return true;
    }
    return kind != BoundPragmaKind::kUserVersion && kind != BoundPragmaKind::kSchemaVersion &&
           kind != BoundPragmaKind::kApplicationId && kind != BoundPragmaKind::kJournalMode;
  }
  return true;
}

bool WriteStatement::busy() const noexcept {
  return valid() && impl_->lifecycle == StatementState::kRow;
}

std::size_t WriteStatement::parameter_count() const noexcept {
  return valid() ? impl_->parameter_names.size() : 0U;
}

std::optional<std::string_view> WriteStatement::parameter_name(
    std::size_t parameter_index_value) const noexcept {
  if (!valid() || parameter_index_value == 0U ||
      parameter_index_value > impl_->parameter_names.size()) {
    return std::nullopt;
  }
  const auto& name = impl_->parameter_names[parameter_index_value - 1U];
  return name.has_value() ? std::optional<std::string_view>{*name} : std::nullopt;
}

std::size_t WriteStatement::parameter_index(std::string_view name) const noexcept {
  if (!valid()) {
    return 0U;
  }
  for (std::size_t index = 0; index < impl_->parameter_names.size(); ++index) {
    if (impl_->parameter_names[index] == name) {
      return index + 1U;
    }
  }
  return 0U;
}

std::span<const ResultColumnMetadata> WriteStatement::result_columns() const noexcept {
  if (!valid() || impl_->ctas.has_value()) {
    return {};
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->program->result_columns();
  }
  if (impl_->triggered != nullptr && !impl_->triggered->returning_columns.empty()) {
    return impl_->triggered->returning_columns;
  }
  if (impl_->pragma.has_value() && !impl_->pragma_columns.empty()) {
    return impl_->pragma_columns;
  }
  return {};
}

std::uint64_t WriteStatement::metadata_version() const noexcept {
  return valid() ? impl_->metadata_version : 0U;
}

std::span<const SqlValue> WriteStatement::row() const noexcept {
  if (!valid() || impl_->ctas.has_value()) {
    return {};
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->vm.row();
  }
  if (impl_->triggered != nullptr && impl_->lifecycle == StatementState::kRow &&
      impl_->returning_row_index < impl_->returning_rows.size()) {
    return impl_->returning_rows[impl_->returning_row_index];
  }
  if (impl_->pragma.has_value() && impl_->lifecycle == StatementState::kRow &&
      impl_->pragma_row_index < impl_->pragma_rows.size()) {
    return impl_->pragma_rows[impl_->pragma_row_index];
  }
  return {};
}

Status WriteStatement::BindInt64(std::size_t parameter_index_value, std::int64_t value) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::kReady) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          SessionError(ErrorCode::kOutOfRange, "parameter index is out of range"));
    }
    if (impl_->execution != nullptr && !impl_->ctas.has_value()) {
      return impl_->execution->vm.BindInt64(
          ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
    }
    return Bind(parameter_index_value, SqlValue::Integer(value));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteStatement::Bind(std::size_t parameter_index_value, const SqlValue& value) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::kReady) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          SessionError(ErrorCode::kOutOfRange, "parameter index is out of range"));
    }
    if (impl_->execution == nullptr && impl_->triggered == nullptr &&
        impl_->vtab_mutation == nullptr && !impl_->ctas.has_value()) {
      return std::unexpected(Misuse("statement does not accept parameter bindings"));
    }
    if (impl_->vtab_mutation != nullptr) {
      if (parameter_index_value - 1U < impl_->vtab_parameters.size()) {
        impl_->vtab_parameters[parameter_index_value - 1U] = value.Clone();
      }
      return {};
    }
    if (impl_->ctas.has_value()) {
      if (parameter_index_value - 1U < impl_->ctas_parameters.size()) {
        impl_->ctas_parameters[parameter_index_value - 1U] = value.Clone();
      }
      if (impl_->execution != nullptr) {
        return impl_->execution->vm.Bind(
            ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
      }
      return {};
    }
    if (impl_->execution != nullptr) {
      return impl_->execution->vm.Bind(
          ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
    }
    if (parameter_index_value - 1U < impl_->triggered_parameters.size()) {
      impl_->triggered_parameters[parameter_index_value - 1U] = value.Clone();
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteStatement::ClearBindings() {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot clear bindings on a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::kReady) {
      return std::unexpected(Misuse("parameters can only be cleared while a statement is ready"));
    }
    if (impl_->vtab_mutation != nullptr) {
      for (SqlValue& val : impl_->vtab_parameters) {
        val = SqlValue{};
      }
      return {};
    }
    if (impl_->ctas.has_value()) {
      for (SqlValue& val : impl_->ctas_parameters) {
        val = SqlValue{};
      }
      if (impl_->execution != nullptr) {
        return impl_->execution->vm.ClearBindings();
      }
      return {};
    }
    if (impl_->execution != nullptr) {
      return impl_->execution->vm.ClearBindings();
    }
    for (SqlValue& val : impl_->triggered_parameters) {
      val = SqlValue{};
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteStep> WriteStatement::Step() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse("cannot step a moved-from writable statement"));
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr
                               ? impl_->FailForOutOfMemory(impl_->transaction.has_value())
                               : Error::OutOfMemory());
  }
}

Status WriteStatement::Reset() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse("cannot reset a moved-from writable statement"));
    }
    return impl_->Reset();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr ? impl_->FailForOutOfMemory(false)
                                            : Error::OutOfMemory());
  }
}

Status WriteStatement::Finalize() {
  try {
    if (impl_ == nullptr) {
      return {};
    }
    return impl_->Finalize();
  } catch (const std::bad_alloc&) {
    impl_->FinalizeNoThrow();
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession> WriteSession::Open(std::string_view path, WriteSessionOptions options) {
  try {
    if (path == ":memory:" || path.empty()) {
      options.temporary_storage.mode = TemporaryStoreMode::kMemory;
      return Open(std::make_unique<MemoryVfs>(), path, options);
    }
    return Open(std::make_unique<NativeVfs>(), path, options);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession> WriteSession::Open(std::unique_ptr<Vfs> vfs, std::string_view path,
                                        WriteSessionOptions options) {
  try {
    if (vfs == nullptr) {
      return std::unexpected(Misuse("write session requires an owned VFS"));
    }
    const bool is_memory = (path == ":memory:" || path.empty());
    if (is_memory) {
      options.temporary_storage.mode = TemporaryStoreMode::kMemory;
    }
    auto valid_options = ValidateTemporaryStorageOptions(options.temporary_storage);
    if (!valid_options.has_value()) {
      return std::unexpected(std::move(valid_options.error()));
    }
    const std::string_view effective_path = is_memory ? ":memory:" : path;
    Result<std::unique_ptr<BtreeDatabase>> database =
        std::unexpected(Internal("database initialization not started"));
    if (options.read_only) {
      if (is_memory) {
        // Touch empty in-memory slot so read-only Pager::Open sees a valid 0-byte image.
        auto created = vfs->Open(effective_path, FileOpenOptions{
                                                     .kind = FileKind::kMainDatabase,
                                                     .access = FileAccessMode::kReadWrite,
                                                     .create = true,
                                                 });
        if (!created.has_value()) {
          return std::unexpected(std::move(created.error()));
        }
      }
      database =
          BtreeDatabase::Open(*vfs, effective_path, PagerOptions{.exclusive_in_memory = is_memory});
    } else {
      RollbackJournalOptions journal_options;
      if (options.temporary_storage.mode == TemporaryStoreMode::kMemory) {
        journal_options.statement_journal_spill_threshold = std::nullopt;
      }
      database = BtreeDatabase::OpenWritable(*vfs, effective_path,
                                             WritablePagerOptions{
                                                 .pager = {.exclusive_in_memory = is_memory},
                                                 .journal = journal_options,
                                                 .create_if_missing = options.create_if_missing,
                                             });
    }
    if (!database.has_value()) {
      return std::unexpected(std::move(database.error()));
    }
    BtreeDatabase* const database_identity = database->get();
    auto temporary_storage = TemporaryStorageFactory::Create(*vfs, database_identity->pager(),
                                                             options.temporary_storage);
    if (!temporary_storage.has_value()) {
      return std::unexpected(std::move(temporary_storage.error()));
    }
    auto coordinator = options.read_only
                           ? TransactionCoordinator::OpenReadOnly(std::move(*database))
                           : TransactionCoordinator::Open(std::move(*database));
    if (!coordinator.has_value()) {
      return std::unexpected(std::move(coordinator.error()));
    }
    auto state = std::make_shared<State>(std::move(vfs), *database_identity,
                                         std::move(*coordinator), std::move(*temporary_storage));
    state->in_memory = is_memory;
    state->read_only = options.read_only;
    state->display_path =
        is_memory ? std::string{} : std::string{database_identity->pager().path()};
    return WriteSession(std::move(state));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

WriteSession::WriteSession(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
WriteSession::WriteSession(WriteSession&&) noexcept = default;
WriteSession& WriteSession::operator=(WriteSession&&) noexcept = default;
WriteSession::~WriteSession() = default;

bool WriteSession::valid() const noexcept { return state_ != nullptr; }

bool WriteSession::read_only() const noexcept { return valid() && state_->read_only; }

bool WriteSession::in_memory() const noexcept { return valid() && state_->in_memory; }

std::string_view WriteSession::path() const noexcept {
  return valid() ? std::string_view{state_->display_path} : std::string_view{};
}

Result<WritePrepareOutput> WriteSession::Prepare(Utf8View source, WritePrepareOptions options) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot prepare on a moved-from write session"));
    }
    ParseResult parsed = ParseOne(source);
    if (!parsed.has_value()) {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value()) {
      return WritePrepareOutput{
          .statement = std::nullopt,
          .next_offset = parsed->next_offset,
      };
    }
    const std::size_t consumed = parsed->next_offset.value();
    if (consumed > source.size_bytes()) {
      return std::unexpected(Internal("parser returned an out-of-range tail offset"));
    }
    std::string retained_sql{source.bytes().substr(0, consumed)};

    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto pending = state_->coordinator.pending_completion();
    const bool completes_transaction =
        std::holds_alternative<CommitTransactionStatement>(parsed->tree->statement()) ||
        std::holds_alternative<RollbackTransactionStatement>(parsed->tree->statement()) ||
        std::holds_alternative<ReleaseSavepointStatement>(parsed->tree->statement()) ||
        (pending == TransactionCompletionKind::Commit &&
         std::holds_alternative<RollbackToSavepointStatement>(parsed->tree->statement()));
    struct CompileVtabScope final {
      bool& flag;
      bool prev;
      CompileVtabScope(bool& target, bool value) noexcept : flag(target), prev(target) {
        flag = value;
      }
      ~CompileVtabScope() { flag = prev; }
    };
    const CompileVtabScope vtab_scope{state_->compile_allow_virtual_tables,
                                      options.allow_virtual_tables};
    auto compiled = completes_transaction && pending.has_value() && state_->catalog != nullptr
                        ? state_->Compile(std::move(*parsed->tree))
                        : session_detail::CompilePreparedStatement(
                              *state_, std::move(*parsed->tree), Utf8View{retained_sql});
    if (!compiled.has_value()) {
      if (compiled.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(compiled.error()));
    }
    auto impl = std::make_unique<WriteStatement::Impl>(
        state_, std::move(retained_sql), std::move(*compiled), options.allow_virtual_tables);
    WritePrepareOutput output{
        .statement = std::nullopt,
        .next_offset = parsed->next_offset,
    };
    output.statement.emplace(WriteStatement(std::move(impl)));
    return output;
  } catch (const std::bad_alloc&) {
    if (state_ != nullptr) {
      session_detail::CleanupPreparationAfterAllocationFailure(*state_);
    }
    return std::unexpected(Error::OutOfMemory());
  }
}

std::uint64_t WriteSession::changes() const noexcept { return valid() ? state_->changes : 0U; }

std::uint64_t WriteSession::total_changes() const noexcept {
  return valid() ? state_->total_changes : 0U;
}

std::int64_t WriteSession::last_insert_rowid() const noexcept {
  return valid() ? state_->last_insert_rowid : 0;
}

bool WriteSession::autocommit() const noexcept {
  return valid() && state_->coordinator.autocommit();
}

void WriteSession::SetBusyHandler(BusyHandler handler) {
  if (valid()) {
    state_->busy_timeout_ms = 0;
    state_->coordinator.SetBusyHandler(std::move(handler));
  }
}

void WriteSession::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (valid()) {
    const std::int64_t ms = timeout.count() < 0 ? 0 : timeout.count();
    state_->busy_timeout_ms = ms;
    state_->coordinator.SetBusyTimeout(std::chrono::milliseconds{ms});
  }
}

void WriteSession::Interrupt() noexcept {
  if (state_ != nullptr) {
    state_->interrupted.store(true, std::memory_order_release);
  }
}

bool WriteSession::is_interrupted() const noexcept {
  return state_ != nullptr && state_->interrupted.load(std::memory_order_acquire);
}

DatabaseLock WriteSession::database_lock() const noexcept {
  return valid() ? state_->coordinator.database_lock() : DatabaseLock::kNone;
}

bool WriteSession::wal_mode() const noexcept {
  return valid() && state_->coordinator.journal_mode() == JournalMode::kWal;
}

Result<bool> WriteSession::SetWalMode(bool enabled) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot change WAL mode on a moved-from write session"));
    }
    if (state_->in_memory) {
      return false;
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    auto switched =
        state_->coordinator.SetJournalMode(enabled ? JournalMode::kWal : JournalMode::kDelete);
    if (!switched.has_value()) {
      if (switched.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(switched.error()));
    }
    return *switched == JournalMode::kWal;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WriteSession::CheckpointResult> WriteSession::CheckpointWal(CheckpointMode mode) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot checkpoint WAL on a moved-from write session"));
    }
    if (state_->in_memory) {
      return CheckpointResult{};
    }
    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    WalCheckpointMode internal_mode = WalCheckpointMode::kPassive;
    switch (mode) {
      case CheckpointMode::kPassive:
        internal_mode = WalCheckpointMode::kPassive;
        break;
      case CheckpointMode::kFull:
        internal_mode = WalCheckpointMode::kFull;
        break;
      case CheckpointMode::kRestart:
        internal_mode = WalCheckpointMode::kRestart;
        break;
      case CheckpointMode::kTruncate:
        internal_mode = WalCheckpointMode::kTruncate;
        break;
      case CheckpointMode::kNoOp:
        internal_mode = WalCheckpointMode::kNoOp;
        break;
    }
    auto result = state_->coordinator.CheckpointWal(internal_mode);
    if (!result.has_value()) {
      if (result.error().code() == ErrorCode::kInterrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(result.error()));
    }
    return CheckpointResult{
        .busy = result->busy,
        .log_frames = result->log_frames,
        .checkpointed_frames = result->checkpointed_frames,
    };
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void WriteSession::SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
  if (valid()) {
    state_->coordinator.SetWalAutoCheckpoint(frame_threshold);
  }
}

std::uint32_t WriteSession::wal_auto_checkpoint() const noexcept {
  return valid() ? state_->coordinator.wal_auto_checkpoint() : 0U;
}

void WriteSession::SetRecursiveTriggers(bool enabled) noexcept {
  if (valid()) {
    state_->recursive_triggers = enabled;
  }
}

bool WriteSession::recursive_triggers() const noexcept {
  return valid() && state_->recursive_triggers;
}

Status WriteSession::RegisterScalarFunction(std::string name, FunctionArity arity,
                                            FunctionDeterminism determinism,
                                            CustomScalarFunctionCallback callback,
                                            std::shared_ptr<void> user_data) {
  if (!valid()) {
    return std::unexpected(Misuse("cannot register function on a moved-from write session"));
  }
  return state_->registrations.RegisterScalar(std::move(name), arity, determinism, callback,
                                              std::move(user_data));
}

Status WriteSession::RegisterAggregateFunction(std::string name, FunctionArity arity,
                                               FunctionDeterminism determinism,
                                               CustomAggregateHooks hooks,
                                               std::shared_ptr<void> user_data) {
  if (!valid()) {
    return std::unexpected(Misuse("cannot register aggregate on a moved-from write session"));
  }
  return state_->registrations.RegisterAggregate(std::move(name), arity, determinism, hooks,
                                                 std::move(user_data));
}

Status WriteSession::RemoveFunction(std::string_view name, std::optional<FunctionArity> arity) {
  if (!valid()) {
    return std::unexpected(Misuse("cannot remove function on a moved-from write session"));
  }
  return state_->registrations.RemoveFunction(name, arity);
}

Status WriteSession::RegisterCollation(std::shared_ptr<Collation> collation) {
  if (!valid()) {
    return std::unexpected(Misuse("cannot register collation on a moved-from write session"));
  }
  return state_->registrations.RegisterCollation(std::move(collation));
}

Status WriteSession::RemoveCollation(std::string_view name) {
  if (!valid()) {
    return std::unexpected(Misuse("cannot remove collation on a moved-from write session"));
  }
  return state_->registrations.RemoveCollation(name);
}

Status WriteSession::RegisterVirtualTableModule(std::shared_ptr<VirtualTableModule> module) {
  if (!valid()) {
    return std::unexpected(
        Misuse("cannot register virtual table module on a moved-from write session"));
  }
  return state_->registrations.RegisterModule(std::move(module));
}

Status WriteSession::RemoveVirtualTableModule(std::string_view name) {
  if (!valid()) {
    return std::unexpected(
        Misuse("cannot remove virtual table module on a moved-from write session"));
  }
  return state_->registrations.RemoveModule(name);
}

Status WriteSession::DropVirtualTableModules(std::span<const std::string_view> keep_names) {
  if (!valid()) {
    return std::unexpected(
        Misuse("cannot drop virtual table modules on a moved-from write session"));
  }
  return state_->registrations.DropModules(keep_names);
}

}  // namespace modern_sqlite
