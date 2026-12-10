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
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "prepared_statement_cache.hpp"
#include "session_internal.hpp"
#include "session_registrations.hpp"
#include "write_session_alter.hpp"
#include "write_session_attached.hpp"
#include "write_session_ddl_steps.hpp"
#include "write_session_drop_ctas.hpp"
#include "write_session_explain.hpp"
#include "write_session_ext.hpp"
#include "write_session_optimize.hpp"
#include "write_session_pragma.hpp"
#include "write_session_pragma_av.hpp"
#include "write_session_pragma_vtab.hpp"
#include "write_session_state.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"

namespace modern_sqlite {
namespace {

using session_detail::BindFailure;
using session_detail::CombineErrors;
using session_detail::LogicalFailure;
using session_detail::LoweringFailure;
using session_detail::OptimizerFailure;
using session_detail::ParseFailure;
using session_detail::StatementState;

[[nodiscard]] Error Misuse(std::string_view message) noexcept { return Error::Misuse(message); }

[[nodiscard]] Error Internal(std::string_view message) noexcept { return Error::Internal(message); }

using session_detail::CompiledStatement;
using session_detail::TransactionCommand;
using StatementExecution = session_detail::PreparedStatementExecution;

using session_detail::ToRollbackMode;
using session_detail::ToStatementAccess;

[[nodiscard]] std::vector<std::optional<std::string>> ParameterNames(
    const BoundStatement& statement) {
  return session_detail::ExtractParameterNames(statement);
}

[[nodiscard]] Error SqlTransactionError(Error error) {
  if (error.code() != ErrorCode::Misuse) {
    return error;
  }
  return Error::Create(ErrorCode::Generic, std::string{error.message()});
}

}  // namespace

WriteSession::State::~State() {
  prepared_cache.Clear();
  attached_dbs.RollbackAllOnClose();
  if (coordinator.valid()) {
    coordinator.SetInterruptFlag(nullptr);
  }
  if (coordinator.valid() &&
      (!coordinator.autocommit() || coordinator.active_write_statement_count() > 0U)) {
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

Status WriteSession::State::EnsureTempDatabase() {
  std::vector<std::string> sp_names;
  sp_names.reserve(savepoint_fk_stack.size());
  for (const SavepointFkSnapshot& snap : savepoint_fk_stack) {
    sp_names.push_back(snap.name);
  }
  auto st = attached_dbs.EnsureTempDatabase(!coordinator.autocommit(), sp_names, &interrupted);
  if (st.has_value()) {
    temp_schema_ever_opened = true;
  }
  return st;
}

Status WriteSession::State::CleanupPreparation() {
  if (coordinator.TakeSchemaResetRequest()) {
    expired_catalog_generation = catalog_generation;
    catalog_initialized = false;
    prepared_cache.Clear();
  }
  Status ex_cleaned = attached_dbs.FinishPrepareReads();
  Status main_cleaned = prepare_read.Finish(*pager);
  if (!main_cleaned.has_value()) {
    return main_cleaned;
  }
  return ex_cleaned;
}

Status WriteSession::State::InitializePrepareCatalog() {
  if (coordinator.pending_completion().has_value() && !coordinator.statement_active()) {
    return RefreshCatalog();
  }
  if (catalog_initialized && (attached_dbs.empty() || !attached_dbs.NeedsCatalogReload())) {
    return {};
  }
  if (coordinator.statement_active()) {
    return RefreshCatalog();
  }
  auto begun = prepare_read.Begin(*pager);
  if (!begun.has_value()) {
    return begun;
  }
  if (!attached_dbs.empty()) {
    if (auto ex_begun = attached_dbs.BeginPrepareReads(); !ex_begun.has_value()) {
      return ex_begun;
    }
    if (attached_dbs.NeedsCatalogReload()) {
      catalog_initialized = false;
    }
  }
  std::vector<AttachedCatalogDatabase> attached_sources;
  if (!attached_dbs.empty()) {
    attached_dbs.FillCatalogSources(attached_sources);
  }
  auto refreshed = session_detail::RefreshCatalogSnapshot(
      *database, catalog, catalog_initialized, catalog_generation, temp_schema_entries,
      attached_dbs.temp_database(), attached_sources);
  if (!refreshed.has_value()) {
    return refreshed;
  }
  attached_dbs.RecordLoadedCatalogCookies();
  if (catalog != nullptr) {
    const std::uint32_t fmt = pager->header() != nullptr ? pager->header()->schema_format() : 4U;
    if (auto synced = registrations.SyncConnectedVirtualTables(
            catalog, database, fmt, pager->data_version(), vtab_tx.touched, mutation_generation,
            &temporary_storage);
        !synced.has_value()) {
      return synced;
    }
  }
  return {};
}

Status WriteSession::State::RefreshCatalog() {
  auto cleaned = CleanupPreparation();
  if (!cleaned.has_value()) {
    return cleaned;
  }
  auto statement =
      coordinator.BeginStatement(TransactionStatementOptions{.access = StatementAccess::Read});
  if (!statement.has_value()) {
    return std::unexpected(std::move(statement.error()));
  }
  session_detail::ExtraStatementGroup extra_reads;
  if (!attached_dbs.empty()) {
    if (auto ex = attached_dbs.BeginExtraStatements(
            std::nullopt, false, StatementRollbackMode::StatementScope, extra_reads);
        !ex.has_value()) {
      [[maybe_unused]] const Status rb = statement->Rollback(ex.error().code());
      return ex;
    }
    if (attached_dbs.NeedsCatalogReload()) {
      catalog_initialized = false;
    }
  }
  std::vector<AttachedCatalogDatabase> attached_sources;
  if (!attached_dbs.empty()) {
    attached_dbs.FillCatalogSources(attached_sources);
  }
  auto refreshed = session_detail::RefreshCatalogSnapshot(
      *database, catalog, catalog_initialized, catalog_generation, temp_schema_entries,
      attached_dbs.temp_database(), attached_sources);
  if (!refreshed.has_value()) {
    [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(refreshed.error().code());
    auto rolled_back = statement->Rollback(refreshed.error().code());
    return !rolled_back.has_value()
               ? Status{std::unexpected(CombineErrors(refreshed.error(), rolled_back.error(),
                                                      "catalog load rollback"))}
               : Status{std::unexpected(std::move(refreshed.error()))};
  }
  attached_dbs.RecordLoadedCatalogCookies();
  prepared_cache.Clear();
  if (catalog != nullptr) {
    const std::uint32_t fmt = pager->header() != nullptr ? pager->header()->schema_format() : 4U;
    if (auto synced = registrations.SyncConnectedVirtualTables(
            catalog, database, fmt, pager->data_version(), vtab_tx.touched, mutation_generation,
            &temporary_storage);
        !synced.has_value()) {
      [[maybe_unused]] const Status ex_rb = extra_reads.Rollback(synced.error().code());
      [[maybe_unused]] const Status rb = statement->Rollback(synced.error().code());
      return synced;
    }
  }
  if (auto ex_ok = extra_reads.Succeed(); !ex_ok.has_value()) {
    [[maybe_unused]] const Status rb = statement->Rollback(ex_ok.error().code());
    return ex_ok;
  }
  return statement->Succeed();
}

Result<CompiledStatement> WriteSession::State::Compile(SyntaxTree tree, bool* schema_check) {
  const ExplainMode explain_mode = tree.explain_mode();
  const ByteOffset source_offset = tree.source_offset();
  std::vector<ExplainQueryPlanRow> explain_qplan_rows;
  const auto compile_inner = [&]() -> Result<CompiledStatement> {
    if (schema_check != nullptr) {
      *schema_check = false;
    }
    if (catalog == nullptr) {
      return std::unexpected(Internal("statement compilation requires a catalog"));
    }
    if (!compile_allow_virtual_tables &&
        std::holds_alternative<CreateVirtualTableStatement>(tree.statement())) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "unsafe use of virtual table"));
    }
    if (auto synced = registrations.SyncConnectedVirtualTables(catalog, nullptr, 4U, std::nullopt,
                                                               vtab_tx.touched);
        !synced.has_value()) {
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
        return std::unexpected(Error::Create(ErrorCode::Generic, "unsafe use of virtual table"));
      }
      if (auto lim = session_detail::ValidateParameterCountLimit(
              limits, (*maybe_vtab_mut)->parameter_names.size());
          !lim.has_value()) {
        return std::unexpected(std::move(lim.error()));
      }
      auto auth = session_detail::AuthorizeSyntaxDmlStatement(authorizer, tree, catalog,
                                                              reg_snap.get(), &limits, true);
      if (!auth.has_value()) {
        return std::unexpected(std::move(auth.error()));
      }
      if (*auth == session_detail::AuthorizationOutcome::IgnoreStatement) {
        return CompiledStatement{.authorized_noop = true};
      }
      std::vector<std::optional<std::string>> vparams = (*maybe_vtab_mut)->parameter_names;
      std::vector<SqlValue> vvals(vparams.size());
      return CompiledStatement{
          .vtab_mutation = std::move(*maybe_vtab_mut),
          .vtab_parameters = std::move(vvals),
          .parameter_names = std::move(vparams),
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
      if (auto lim = session_detail::ValidateParameterCountLimit(
              limits, (*maybe_triggered)->parameter_names.size());
          !lim.has_value()) {
        return std::unexpected(std::move(lim.error()));
      }
      auto auth = session_detail::AuthorizeSyntaxDmlStatement(authorizer, tree, catalog,
                                                              reg_snap.get(), &limits, true);
      if (!auth.has_value()) {
        return std::unexpected(std::move(auth.error()));
      }
      if (*auth == session_detail::AuthorizationOutcome::IgnoreStatement) {
        return CompiledStatement{.authorized_noop = true};
      }
      std::vector<std::optional<std::string>> trig_params = (*maybe_triggered)->parameter_names;
      std::vector<SqlValue> trig_values(trig_params.size());
      return CompiledStatement{
          .triggered = std::move(*maybe_triggered),
          .triggered_parameters = std::move(trig_values),
          .parameter_names = std::move(trig_params),
      };
    }
    auto bound = BindStatement(
        std::move(tree), catalog,
        reg_snap->bind_environment().WithAllowVirtualTables(compile_allow_virtual_tables));
    if (!bound.has_value()) {
      if (schema_check != nullptr) {
        *schema_check = bound.error().requires_schema_check;
      }
      return std::unexpected(BindFailure(bound.error(), source_offset));
    }
    if (auto lim = session_detail::ValidateStatementLimits(limits, *bound); !lim.has_value()) {
      return std::unexpected(std::move(lim.error()));
    }
    if (authorizer.callback != nullptr) {
      auto auth = session_detail::AuthorizeBoundStatement(authorizer, *bound, *catalog);
      if (!auth.has_value()) {
        return std::unexpected(std::move(auth.error()));
      }
      if (*auth == session_detail::AuthorizationOutcome::IgnoreStatement) {
        return CompiledStatement{.authorized_noop = true};
      }
    }
    const VmLimits vm_limits = limits.vm_limits();
    const auto compile_scalar_select =
        [&](BoundSelect query) -> Result<std::unique_ptr<StatementExecution>> {
      auto logical = BuildLogicalStatementPlan(BoundStatement{std::move(query)});
      if (!logical.has_value()) {
        return std::unexpected(LogicalFailure(logical.error()));
      }
      auto physical = OptimizeLogicalStatementPlan(
          std::move(*logical), OptimizerOptions{
                                   .allow_file_backed_automatic_indexes =
                                       temporary_storage.file_spill_enabled() || in_memory,
                                   .reverse_unordered_selects = reverse_unordered_selects,
                                   .virtual_tables = reg_snap->virtual_table_registry(),
                               });
      if (!physical.has_value()) {
        return std::unexpected(OptimizerFailure(physical.error()));
      }
      auto lowered = LowerPlan(std::get<PhysicalPlan>(*physical));
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_shared<BytecodeProgram>(std::move(*lowered));
      RecordProgramTouchedTables(*program);
      auto vm = Vm::Create(*program, reg_snap->vm_environment(), vm_limits);
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      return std::make_unique<StatementExecution>(std::move(reg_snap), std::move(program),
                                                  std::move(*vm));
    };
    if (auto* attach_stmt = std::get_if<BoundAttachDatabase>(&*bound); attach_stmt != nullptr) {
      CompiledStatement output{
          .attach_detach =
              session_detail::AttachDetachCommand{
                  .is_attach = true,
                  .literal_path = std::move(attach_stmt->literal_path),
                  .schema_name = std::move(attach_stmt->schema_name),
              },
          .parameter_names = std::move(attach_stmt->parameter_names),
          .refreshes_catalog = true,
      };
      if (attach_stmt->path_query.has_value()) {
        auto exec = compile_scalar_select(std::move(*attach_stmt->path_query));
        if (!exec.has_value()) {
          return std::unexpected(std::move(exec.error()));
        }
        output.execution = std::move(*exec);
      }
      return output;
    }
    if (auto* detach_stmt = std::get_if<BoundDetachDatabase>(&*bound); detach_stmt != nullptr) {
      return CompiledStatement{
          .attach_detach =
              session_detail::AttachDetachCommand{
                  .is_attach = false,
                  .schema_name = std::move(detach_stmt->schema_name),
              },
          .refreshes_catalog = true,
      };
    }
    if (auto* vacuum_stmt = std::get_if<BoundVacuum>(&*bound); vacuum_stmt != nullptr) {
      CompiledStatement output{
          .vacuum =
              session_detail::VacuumCommand{
                  .database_index = vacuum_stmt->database_index,
                  .schema_name = std::move(vacuum_stmt->schema_name),
                  .has_into = vacuum_stmt->has_into,
                  .into_literal_path = std::move(vacuum_stmt->into_literal_path),
              },
          .parameter_names = std::move(vacuum_stmt->parameter_names),
          .refreshes_catalog = !vacuum_stmt->has_into,
      };
      if (vacuum_stmt->into_path_query.has_value()) {
        auto exec = compile_scalar_select(std::move(*vacuum_stmt->into_path_query));
        if (!exec.has_value()) {
          return std::unexpected(std::move(exec.error()));
        }
        output.execution = std::move(*exec);
      }
      return output;
    }
    if (const auto* schema_ddl = std::get_if<BoundSchemaDdl>(&*bound);
        schema_ddl != nullptr && schema_ddl->scope == SchemaScope::Temp) {
      return CompiledStatement{
          .temp_ddl = *schema_ddl,
          .refreshes_catalog = !schema_ddl->no_op,
      };
    }
    std::optional<std::string> dropped_main_view_name;
    if (const auto* schema_ddl = std::get_if<BoundSchemaDdl>(&*bound);
        schema_ddl != nullptr && schema_ddl->scope == SchemaScope::Main &&
        schema_ddl->kind == BoundSchemaDdlKind::DropView && !schema_ddl->no_op) {
      dropped_main_view_name = schema_ddl->object_name;
    }
    std::vector<std::optional<std::string>> parameter_names = ParameterNames(*bound);
    auto logical = BuildLogicalStatementPlan(std::move(*bound));
    if (!logical.has_value()) {
      return std::unexpected(LogicalFailure(logical.error()));
    }
    auto physical = OptimizeLogicalStatementPlan(
        std::move(*logical), OptimizerOptions{
                                 .allow_file_backed_automatic_indexes =
                                     temporary_storage.file_spill_enabled() || in_memory,
                                 .reverse_unordered_selects = reverse_unordered_selects,
                                 .virtual_tables = reg_snap->virtual_table_registry(),
                             });
    if (!physical.has_value()) {
      return std::unexpected(OptimizerFailure(physical.error()));
    }

    CompiledStatement output{
        .dropped_main_view_name = std::move(dropped_main_view_name),
        .parameter_names = std::move(parameter_names),
    };
    if (const auto* read = std::get_if<PhysicalPlan>(&*physical); read != nullptr) {
      if (explain_mode == ExplainMode::QueryPlan) {
        explain_qplan_rows = ExplainQueryPlanRows(*read);
      }
      auto lowered = LowerPlan(*read);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      auto program = std::make_shared<BytecodeProgram>(std::move(*lowered));
      RecordProgramTouchedTables(*program);
      auto vm = Vm::Create(*program, reg_snap->vm_environment(), vm_limits);
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = std::make_unique<StatementExecution>(std::move(reg_snap),
                                                              std::move(program), std::move(*vm));
      return output;
    }
    if (const auto* mutation = std::get_if<PhysicalMutationPlan>(&*physical); mutation != nullptr) {
      if (explain_mode == ExplainMode::QueryPlan) {
        explain_qplan_rows = ExplainMutationQueryPlanRows(*mutation);
      }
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
      auto program = std::make_shared<BytecodeProgram>(std::move(*lowered));
      RecordProgramTouchedTables(*program);
      auto vm = Vm::Create(*program, reg_snap->vm_environment(), vm_limits);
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
        if (explain_mode == ExplainMode::QueryPlan) {
          explain_qplan_rows = ExplainQueryPlanRows(*ctas_plan->query_plan);
        }
        auto lowered = LowerPlan(*ctas_plan->query_plan);
        if (!lowered.has_value()) {
          return std::unexpected(LoweringFailure(lowered.error()));
        }
        auto program = std::make_unique<BytecodeProgram>(std::move(*lowered));
        auto vm = Vm::Create(*program, reg_snap->vm_environment(), vm_limits);
        if (!vm.has_value()) {
          return std::unexpected(std::move(vm.error()));
        }
        output.execution = std::make_unique<StatementExecution>(std::move(reg_snap),
                                                                std::move(program), std::move(*vm));
      }
      output.ctas_parameters.resize(output.parameter_names.size());
      output.ctas = session_detail::CtasExecutionSpec{
          .required_catalog_version = ctas_plan->required_catalog_version,
          .database_index = ctas_plan->database_index,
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
                        !std::is_same_v<T, BoundPragma> && !std::is_same_v<T, BoundAlterTable> &&
                        !std::is_same_v<T, BoundAttachDatabase> &&
                        !std::is_same_v<T, BoundDetachDatabase> &&
                        !std::is_same_v<T, BoundVacuum>) {
            output.transaction.emplace(std::forward<decltype(command)>(command));
          }
        },
        std::move(*physical));
    if (!output.transaction.has_value()) {
      return std::unexpected(Internal("physical statement plan has no executable payload"));
    }
    return output;
  };
  auto result = compile_inner();
  if (!result.has_value() || explain_mode == ExplainMode::None) {
    return result;
  }
  auto explain_compiled = session_detail::ConvertCompiledToExplain(explain_mode, std::move(*result),
                                                                   explain_qplan_rows);
  if (explain_compiled.explain.has_value() && catalog != nullptr) {
    explain_compiled.explain->required_catalog_version = catalog->version();
  }
  return explain_compiled;
}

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
        temp_ddl(std::move(compiled.temp_ddl)),
        dropped_main_view_name(std::move(compiled.dropped_main_view_name)),
        reindex(std::move(compiled.reindex)),
        ctas(std::move(compiled.ctas)),
        attach_detach(std::move(compiled.attach_detach)),
        vacuum(std::move(compiled.vacuum)),
        transaction(std::move(compiled.transaction)),
        explain(std::move(compiled.explain)),
        compiled_fk_config_generation(state != nullptr ? state->fk_config_generation : 0U),
        compiled_registration_generation(state != nullptr ? state->registrations.generation() : 0U),
        cache_slot(compiled.cache_slot),
        allow_virtual_tables(allow_vtabs),
        refreshes_catalog(compiled.refreshes_catalog),
        authorized_noop(compiled.authorized_noop) {
    RefreshFastStepEligible();
  }

  ~Impl() { FinalizeNoThrow(); }

  void RefreshFastStepEligible() noexcept {
    fast_step_eligible = lifecycle != StatementState::Finalized && execution != nullptr &&
                         !execution->program->uses_extra_databases() && !refreshes_catalog &&
                         !pragma.has_value() && !transaction.has_value() && triggered == nullptr &&
                         !alter.has_value() && !create_vtab.has_value() &&
                         vtab_mutation == nullptr && !drop_object.has_value() &&
                         !temp_ddl.has_value() && !reindex.has_value() && !ctas.has_value() &&
                         !attach_detach.has_value() && !vacuum.has_value() && !authorized_noop;
  }

  [[nodiscard]] bool valid() const noexcept {
    return lifecycle != StatementState::Finalized &&
           (execution != nullptr || triggered != nullptr || vtab_mutation != nullptr ||
            pragma.has_value() || alter.has_value() || create_vtab.has_value() ||
            drop_object.has_value() || temp_ddl.has_value() || reindex.has_value() ||
            ctas.has_value() || attach_detach.has_value() || vacuum.has_value() ||
            transaction.has_value() || explain.has_value() || authorized_noop);
  }

  [[nodiscard]] Result<void> Recompile() {
    if (state->pending_deserialized_error.has_value()) {
      return std::unexpected(*state->pending_deserialized_error);
    }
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
        attach_detach.has_value() != compiled->attach_detach.has_value() ||
        vacuum.has_value() != compiled->vacuum.has_value() ||
        (vtab_mutation != nullptr) != (compiled->vtab_mutation != nullptr) ||
        transaction.has_value() != compiled->transaction.has_value() ||
        explain.has_value() != compiled->explain.has_value() ||
        (explain.has_value() && explain->mode != compiled->explain->mode)) {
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
    cache_slot = session_detail::PreparedReadCache::kNoSlot;
    triggered = std::move(compiled->triggered);
    vtab_mutation = std::move(compiled->vtab_mutation);
    pragma = std::move(compiled->pragma);
    pragma_columns = std::move(compiled->pragma_columns);
    alter = std::move(compiled->alter);
    create_vtab = std::move(compiled->create_vtab);
    drop_object = std::move(compiled->drop_object);
    temp_ddl = std::move(compiled->temp_ddl);
    dropped_main_view_name = std::move(compiled->dropped_main_view_name);
    reindex = std::move(compiled->reindex);
    ctas = std::move(compiled->ctas);
    attach_detach = std::move(compiled->attach_detach);
    vacuum = std::move(compiled->vacuum);
    transaction = std::move(compiled->transaction);
    if (explain.has_value() && compiled->explain.has_value() &&
        explain->parameters.size() == compiled->explain->parameters.size()) {
      compiled->explain->parameters = std::move(explain->parameters);
    }
    explain = std::move(compiled->explain);
    explain_row_index = 0U;
    compiled_fk_config_generation = state->fk_config_generation;
    compiled_registration_generation = state->registrations.generation();
    refreshes_catalog = compiled->refreshes_catalog;
    RefreshFastStepEligible();
    ++metadata_version;
    ++reprepare_count;
    return {};
  }

  [[nodiscard]] Result<WriteStep> Fail(Error error) {
    if (error.code() == ErrorCode::Interrupted && !state->coordinator.statement_active()) {
      state->interrupted.store(false, std::memory_order_release);
    }
    last_error = error;
    lifecycle = StatementState::Error;
    return std::unexpected(std::move(error));
  }

  [[nodiscard]] bool HasActiveStatement() const noexcept {
    return active_statement.has_value() || active_fast_statement.has_value() ||
           !extra_statements.empty();
  }

  [[nodiscard]] std::size_t OwnMainWriteStatementCount() const noexcept {
    if (active_fast_statement.has_value() &&
        state->coordinator.FastStatementValid(active_fast_statement->token) &&
        active_fast_statement->access == StatementAccess::Write) {
      return 1U;
    }
    if (active_statement.has_value() && active_statement->valid() &&
        active_statement->access() == StatementAccess::Write) {
      return 1U;
    }
    return 0U;
  }

  [[nodiscard]] bool HasOtherActiveWriteStatements() const noexcept {
    return state->coordinator.active_write_statement_count() > OwnMainWriteStatementCount() ||
           state->attached_dbs.TotalActiveWriteStatementCount() >
               extra_statements.ActiveWriteStatementCount();
  }

  void DiscardPendingCompletion() noexcept {
    active_statement.reset();
    active_fast_statement.reset();
    extra_statements.Discard();
    success_pending = false;
    pending_changes.reset();
    pending_deferred_fk.reset();
    pending_deferred_imm_fk.reset();
  }

  [[nodiscard]] Status RollbackActiveStatement(
      std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt) {
    if (!HasActiveStatement()) {
      if (!transaction.has_value() ||
          (cause != ErrorCode::OutOfMemory && cause != ErrorCode::Full && cause != ErrorCode::Io &&
           cause != ErrorCode::Interrupted)) {
        return {};
      }
      const auto completion = state->coordinator.pending_completion();
      const auto pager_state = state->coordinator.pager_state();
      if (completion == TransactionCompletionKind::Rollback ||
          (completion == TransactionCompletionKind::Commit &&
           (pager_state == PagerState::WriterFinished || pager_state == PagerState::Reader ||
            pager_state == PagerState::Open))) {
        return {};
      }
      if (!completion.has_value() && state->coordinator.autocommit() &&
          !state->coordinator.statement_active() && pager_state == PagerState::Open) {
        return {};
      }
      Status rolled = state->coordinator.Rollback();
      [[maybe_unused]] const Status ex_rb = state->attached_dbs.RollbackTransaction();
      if (state->coordinator.autocommit()) {
        session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
        state->ResetTransactionForeignKeyState(true);
      }
      return rolled;
    }
    const bool was_autocommit = state->coordinator.autocommit();
    const std::uint64_t commits_before = state->coordinator.work_counters().pager_commits;
    const std::size_t total_writers_before = state->coordinator.active_write_statement_count() +
                                             state->attached_dbs.TotalActiveWriteStatementCount();
    const bool might_commit_surviving = was_autocommit && total_writers_before == 1U &&
                                        mode_override != StatementRollbackMode::TransactionScope &&
                                        cause != ErrorCode::Io && cause != ErrorCode::Interrupted &&
                                        active_statement.has_value() && active_statement->valid() &&
                                        active_statement->access() == StatementAccess::Write &&
                                        active_statement->has_statement_savepoint();
    if (might_commit_surviving) {
      const bool fk_violated =
          (state->deferred_fk_violations + state->deferred_imm_fk_violations) != 0;
      const bool hook_rejected =
          !fk_violated && !session_detail::InvokeCommitHookIfSet(state->tx_hooks).has_value();
      if (fk_violated || hook_rejected) {
        mode_override = StatementRollbackMode::TransactionScope;
        if (hook_rejected) {
          session_detail::InvokeRollbackHookIfSet(state->tx_hooks);
        }
      }
    }
    Status ex_rolled = extra_statements.Rollback(cause.value_or(ErrorCode::Generic), mode_override);
    Status rolled_back;
    bool still_valid = false;
    if (active_fast_statement.has_value()) {
      if (!state->coordinator.FastStatementValid(active_fast_statement->token)) {
        DiscardPendingCompletion();
        return ex_rolled;
      }
      rolled_back = state->coordinator.RollbackFastStatement(active_fast_statement->token, cause,
                                                             mode_override);
      still_valid = state->coordinator.FastStatementValid(active_fast_statement->token);
    } else if (active_statement.has_value()) {
      if (!active_statement->valid()) {
        DiscardPendingCompletion();
        return ex_rolled;
      }
      rolled_back = active_statement->Rollback(cause, mode_override);
      still_valid = active_statement->valid();
    }
    if (!still_valid) {
      if (pending_changes.has_value()) {
        state->changes = 0;
      }
      DiscardPendingCompletion();
    }
    if (mode_override == StatementRollbackMode::TransactionScope ||
        (!was_autocommit && state->coordinator.autocommit())) {
      if (!state->coordinator.autocommit()) {
        Status tx_main_rb = state->coordinator.Rollback();
        if (!tx_main_rb.has_value() && rolled_back.has_value()) {
          rolled_back = std::move(tx_main_rb);
        }
      }
      Status tx_ex_rb = state->attached_dbs.RollbackTransaction();
      if (!tx_ex_rb.has_value() && ex_rolled.has_value()) {
        ex_rolled = std::move(tx_ex_rb);
      }
    }
    const bool committed_surviving =
        was_autocommit && state->coordinator.work_counters().pager_commits > commits_before;
    const bool no_active_writers = state->coordinator.active_write_statement_count() == 0U &&
                                   !state->attached_dbs.HasAnyActiveWriteStatement();
    if (committed_surviving && state->coordinator.autocommit() && no_active_writers) {
      session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
      state->ResetTransactionForeignKeyState(false);
      if (state->pager->journal_mode() == JournalMode::Wal) {
        session_detail::InvokeWalHookIfSet(state->tx_hooks, "main",
                                           static_cast<int>(state->pager->page_count()));
      }
    } else if (state->coordinator.autocommit() && no_active_writers) {
      session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
      if (state->explicit_transaction || !state->savepoint_fk_stack.empty() ||
          state->deferred_fk_violations != 0 || state->deferred_imm_fk_violations != 0 ||
          mode_override == StatementRollbackMode::TransactionScope ||
          (execution != nullptr && !execution->program->read_only()) || triggered != nullptr ||
          vtab_mutation != nullptr || alter.has_value() || create_vtab.has_value() ||
          drop_object.has_value() || temp_ddl.has_value() || reindex.has_value() ||
          ctas.has_value() || (pragma.has_value() && pragma->has_argument)) {
        state->ResetTransactionForeignKeyState(true);
      }
    }
    if (!rolled_back.has_value()) {
      return rolled_back;
    }
    return ex_rolled;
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
    if (!HasActiveStatement()) {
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
    if ((active_fast_statement.has_value() &&
         !state->coordinator.FastStatementValid(active_fast_statement->token)) ||
        (active_statement.has_value() && !active_statement->valid()) ||
        (!extra_statements.empty() && !extra_statements.AllValid())) {
      [[maybe_unused]] const Status rb = RollbackActiveStatement();
      DiscardPendingCompletion();
      return {};
    }
    const bool is_write_commit = pending_changes.has_value() || refreshes_catalog ||
                                 triggered != nullptr ||
                                 (pragma.has_value() && pragma->has_argument) ||
                                 (execution != nullptr && !execution->program->read_only());
    const bool has_other_writers = HasOtherActiveWriteStatements();
    const std::int64_t final_deferred_fk =
        state->deferred_fk_violations + pending_deferred_fk.value_or(0);
    const std::int64_t final_deferred_imm_fk =
        state->deferred_imm_fk_violations + pending_deferred_imm_fk.value_or(0);
    if (is_write_commit && state->coordinator.autocommit() && !has_other_writers) {
      if ((final_deferred_fk + final_deferred_imm_fk) != 0) {
        [[maybe_unused]] const Status rb =
            RollbackActiveStatement(ErrorCode::Constraint, StatementRollbackMode::TransactionScope);
        state->ResetTransactionForeignKeyState(true);
        state->changes = 0;
        return std::unexpected(Error::Constraint("FOREIGN KEY constraint failed"));
      }
      if (auto commit_ok = session_detail::InvokeCommitHookIfSet(state->tx_hooks);
          !commit_ok.has_value()) {
        [[maybe_unused]] const Status rb =
            RollbackActiveStatement(ErrorCode::Constraint, StatementRollbackMode::TransactionScope);
        session_detail::InvokeRollbackHookIfSet(state->tx_hooks);
        return commit_ok;
      }
    }
    const bool sync_commit_vtab = is_write_commit && state->coordinator.autocommit() &&
                                  !has_other_writers && vtab_mutation == nullptr &&
                                  !state->vtab_tx.touched.empty();
    if (sync_commit_vtab) {
      TransactionWriter* const main_writer =
          active_fast_statement.has_value()
              ? active_fast_statement->writer
              : (active_statement.has_value() ? active_statement->writer() : nullptr);
      if (main_writer != nullptr) {
        const std::uint32_t current_schema_format =
            state->pager != nullptr && state->pager->header() != nullptr
                ? state->pager->header()->schema_format()
                : 4U;
        const auto reg_snap = state->registrations.snapshot();
        if (auto synced = session_detail::SyncVirtualTableTransaction(
                state->vtab_tx,
                session_detail::VirtualTableShadowFlushContext{
                    .database = state->database,
                    .writer = main_writer,
                    .schema_format = current_schema_format,
                    .catalog = state->catalog,
                    .registrations = reg_snap.get(),
                });
            !synced.has_value()) {
          [[maybe_unused]] const Status rb = RollbackActiveStatement(
              synced.error().code(), StatementRollbackMode::TransactionScope);
          return synced;
        }
      }
    }
    if (!extra_statements.empty()) {
      Status ex_succeeded = extra_statements.Succeed();
      if (!ex_succeeded.has_value()) {
        [[maybe_unused]] const Status rb = RollbackActiveStatement(ex_succeeded.error().code());
        return ex_succeeded;
      }
    }
    Status succeeded;
    bool still_valid = false;
    if (active_fast_statement.has_value()) {
      succeeded = state->coordinator.SucceedFastStatement(active_fast_statement->token);
      if (!succeeded.has_value()) {
        still_valid = state->coordinator.FastStatementValid(active_fast_statement->token);
      }
    } else if (active_statement.has_value()) {
      succeeded = active_statement->Succeed();
      if (!succeeded.has_value()) {
        still_valid = active_statement->valid();
      }
    }
    if (!succeeded.has_value()) {
      if (sync_commit_vtab && !still_valid && state->coordinator.autocommit() &&
          state->coordinator.pending_completion() != TransactionCompletionKind::Commit) {
        session_detail::RollbackVirtualTableTransaction(state->vtab_tx, state->registrations);
      }
      if (!still_valid) {
        if (pending_changes.has_value()) {
          state->changes = 0;
        }
        DiscardPendingCompletion();
      }
      return succeeded;
    }
    if (is_write_commit) {
      ++state->mutation_generation;
    }
    if (pending_changes.has_value()) {
      state->changes = *pending_changes;
      state->total_changes += *pending_changes;
    }
    if (!state->coordinator.autocommit() ||
        state->coordinator.active_write_statement_count() > 0U ||
        state->attached_dbs.HasAnyActiveWriteStatement()) {
      if (pending_deferred_fk.has_value()) {
        state->deferred_fk_violations += *pending_deferred_fk;
      }
      if (pending_deferred_imm_fk.has_value()) {
        state->deferred_imm_fk_violations += *pending_deferred_imm_fk;
      }
    }
    if (is_write_commit && state->coordinator.autocommit() &&
        state->coordinator.active_write_statement_count() == 0U &&
        !state->attached_dbs.HasAnyActiveWriteStatement()) {
      if (sync_commit_vtab) {
        state->registrations.StampShadowVirtualTableSynced(
            session_detail::SessionRegistrationTable::ShadowSyncStamp{
                .data_version = state->pager->data_version(),
                .mutation_generation = state->mutation_generation,
            },
            state->vtab_tx.touched);
        session_detail::CommitVirtualTableTransaction(state->vtab_tx, state->registrations);
      }
      state->ResetTransactionForeignKeyState();
      if (state->pager->journal_mode() == JournalMode::Wal) {
        session_detail::InvokeWalHookIfSet(state->tx_hooks, "main",
                                           static_cast<int>(state->pager->page_count()));
      }
    }
    DiscardPendingCompletion();
    return {};
  }

  [[nodiscard]] Error FormatTransactionError(Error error) const {
    return SqlTransactionError(std::move(error));
  }

  [[nodiscard]] Status ExecuteTransactionCommand() {
    return session_detail::ExecuteTransactionCommandImpl(*this);
  }

  [[nodiscard]] Result<WriteStep> ContinueFailedRollback() {
    auto continued =
        HasActiveStatement() ? RollbackActiveStatement() : state->coordinator.Rollback();
    if (state != nullptr && state->coordinator.autocommit()) {
      state->ResetTransactionForeignKeyState(true);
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
    if (lifecycle == StatementState::Row && execution != nullptr && !pragma.has_value() &&
        triggered == nullptr && !alter.has_value() && !create_vtab.has_value() &&
        vtab_mutation == nullptr && !drop_object.has_value() && !temp_ddl.has_value() &&
        !reindex.has_value() && !ctas.has_value() && !attach_detach.has_value() &&
        !vacuum.has_value()) {
      return session_detail::StepDataStatement(*this, false);
    }
    if (lifecycle == StatementState::Ready && execution != nullptr && !pragma.has_value() &&
        !transaction.has_value() && triggered == nullptr && !alter.has_value() &&
        !create_vtab.has_value() && vtab_mutation == nullptr && !drop_object.has_value() &&
        !temp_ddl.has_value() && !reindex.has_value() && !ctas.has_value() &&
        !attach_detach.has_value() && !vacuum.has_value()) {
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
    if (lifecycle != StatementState::Row &&
        (lifecycle == StatementState::Done || lifecycle == StatementState::Error)) {
      const auto completion = state->coordinator.pending_completion();
      if (lifecycle == StatementState::Error && completion == TransactionCompletionKind::Rollback &&
          (!transaction.has_value() ||
           !std::holds_alternative<BoundRollbackTransaction>(*transaction))) {
        return ContinueFailedRollback();
      }
      if (lifecycle == StatementState::Error && transaction.has_value() && completion.has_value()) {
        last_error.reset();
        lifecycle = StatementState::Ready;
        retrying_transaction_cleanup = true;
      } else {
        auto reset = ResetForReexecution(false);
        if (!reset.has_value()) {
          return Fail(std::move(reset.error()));
        }
      }
    }
    if (lifecycle == StatementState::Ready) {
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
        } else {
          const auto required_version = [&]() -> std::optional<CatalogVersion> {
            if (triggered != nullptr) {
              return triggered->required_catalog_version;
            }
            if (alter.has_value()) {
              return alter->required_catalog_version;
            }
            if (create_vtab.has_value()) {
              return create_vtab->required_catalog_version;
            }
            if (vtab_mutation != nullptr) {
              return vtab_mutation->required_catalog_version;
            }
            if (drop_object.has_value()) {
              return drop_object->required_catalog_version;
            }
            if (reindex.has_value()) {
              return reindex->required_catalog_version;
            }
            if (ctas.has_value()) {
              return ctas->required_catalog_version;
            }
            if (explain.has_value()) {
              return explain->required_catalog_version;
            }
            return std::nullopt;
          }();
          if (explain.has_value() && !state->coordinator.pending_completion().has_value() &&
              state->catalog_initialized && state->catalog != nullptr) {
            auto changed = session_detail::CheckPrepareSchema(
                *state->pager, state->catalog, state->catalog_initialized, state->prepare_read);
            if (!changed.has_value()) {
              return Fail(std::move(changed.error()));
            }
            if (!state->attached_dbs.empty() && state->catalog_initialized) {
              if (auto ex_begun = state->attached_dbs.BeginPrepareReads(); !ex_begun.has_value()) {
                return Fail(std::move(ex_begun.error()));
              }
              const bool ex_changed = state->attached_dbs.NeedsCatalogReload();
              if (auto ex_done = state->attached_dbs.FinishPrepareReads(); !ex_done.has_value()) {
                return Fail(std::move(ex_done.error()));
              }
              if (ex_changed) {
                state->catalog_initialized = false;
              }
            }
          }
          if (required_version.has_value() &&
              !state->coordinator.pending_completion().has_value() &&
              (!state->catalog_initialized || state->catalog == nullptr ||
               *required_version != state->catalog->version() ||
               ((triggered != nullptr || ctas.has_value() || vtab_mutation != nullptr ||
                 explain.has_value()) &&
                compiled_fk_config_generation != state->fk_config_generation) ||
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
      if (authorized_noop) {
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
      if (explain.has_value()) {
        explain_row_index = 0U;
        if (explain->rows.empty()) {
          lifecycle = StatementState::Done;
          return WriteStep::Done;
        }
        lifecycle = StatementState::Row;
        return WriteStep::Row;
      }
      if (execution == nullptr) {
        if (auto prog = session_detail::CheckNonVmProgressHook(state->progress_handler);
            !prog.has_value()) {
          return Fail(std::move(prog.error()));
        }
      }
      if (pragma.has_value()) {
        pragma_rows.clear();
        pragma_row_index = 0U;
        if (pragma->has_argument && (pragma->kind == BoundPragmaKind::UserVersion ||
                                     pragma->kind == BoundPragmaKind::SchemaVersion ||
                                     pragma->kind == BoundPragmaKind::ApplicationId)) {
          return StepPragmaHeaderWrite();
        }
        if ((pragma->has_argument && pragma->kind == BoundPragmaKind::AutoVacuum) ||
            pragma->kind == BoundPragmaKind::IncrementalVacuum) {
          return session_detail::StepPragmaAutoVacuumWriteImpl(*this);
        }
        if (pragma->kind == BoundPragmaKind::Optimize) {
          if (auto refreshed = state->RefreshCatalog(); !refreshed.has_value()) {
            return Fail(std::move(refreshed.error()));
          }
          auto targets = session_detail::CollectOptimizeTargets(
              *pragma, session_detail::OptimizeContext{
                           .pager = state->pager,
                           .database = state->database,
                           .coordinator = &state->coordinator,
                           .catalog = state->catalog,
                           .touched_tables = state->touched_tables,
                       });
          if (!targets.has_value()) {
            return Fail(std::move(targets.error()));
          }
          if (session_detail::IsPragmaOptimizeDebugOnly(*pragma)) {
            pragma_rows = session_detail::FormatOptimizeDebugRows(*targets);
            lifecycle = pragma_rows.empty() ? StatementState::Done : StatementState::Row;
            return pragma_rows.empty() ? WriteStep::Done : WriteStep::Row;
          }
          if (!state->read_only) {
            WriteSession self{state};
            if (auto st = session_detail::RunOptimizeAnalyzeTargets(self, *targets);
                !st.has_value()) {
              return Fail(std::move(st.error()));
            }
          }
          lifecycle = StatementState::Done;
          return WriteStep::Done;
        }
        const auto reg_snap = state->registrations.snapshot();
        const session_detail::PragmaExecutionContext pragma_ctx =
            state->MakePragmaContext(reg_snap.get());
        auto executed = session_detail::ExecutePragma(*pragma, pragma_ctx);
        if (!executed.has_value()) {
          return Fail(std::move(executed.error()));
        }
        pragma_rows = std::move(*executed);
        if (pragma_rows.empty()) {
          lifecycle = StatementState::Done;
          return WriteStep::Done;
        }
        lifecycle = StatementState::Row;
        return WriteStep::Row;
      }
      if (transaction.has_value()) {
        const bool is_rollback = std::holds_alternative<BoundRollbackTransaction>(*transaction);
        if (!is_rollback && state->interrupted.load(std::memory_order_acquire)) {
          return Fail(Error::Create(ErrorCode::Interrupted, "transaction command was interrupted"));
        }
        auto executed = ExecuteTransactionCommand();
        if (!executed.has_value()) {
          return FailAndRollback(std::move(executed.error()));
        }
        if (is_rollback && !state->coordinator.statement_active() &&
            !state->attached_dbs.HasAnyActiveStatement()) {
          state->interrupted.store(false, std::memory_order_release);
        }
        lifecycle = StatementState::Done;
        return WriteStep::Done;
      }
    }

    if (explain.has_value() && lifecycle == StatementState::Row) {
      ++explain_row_index;
      if (explain_row_index < explain->rows.size()) {
        return WriteStep::Row;
      }
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
    if (pragma.has_value() && lifecycle == StatementState::Row) {
      ++pragma_row_index;
      if (pragma_row_index < pragma_rows.size()) {
        return WriteStep::Row;
      }
      lifecycle = StatementState::Done;
      return WriteStep::Done;
    }
    if (triggered != nullptr) {
      if (lifecycle == StatementState::Row) {
        ++returning_row_index;
        if (returning_row_index < returning_rows.size()) {
          return WriteStep::Row;
        }
        if (success_pending) {
          auto completed = CompletePendingSuccess();
          if (!completed.has_value()) {
            return Fail(std::move(completed.error()));
          }
        }
        lifecycle = StatementState::Done;
        return WriteStep::Done;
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
    if (temp_ddl.has_value()) {
      return StepTempSchemaDdl(prepared_before_entry);
    }
    if (reindex.has_value()) {
      return StepReindex(prepared_before_entry);
    }
    if (ctas.has_value()) {
      return StepCreateTableAsSelect(prepared_before_entry);
    }
    if (attach_detach.has_value()) {
      return session_detail::StepAttachDetachImpl(*this);
    }
    if (vacuum.has_value()) {
      return session_detail::StepVacuumImpl(*this);
    }

    return session_detail::StepDataStatement(*this, prepared_before_entry);
  }

  [[nodiscard]] Result<WriteStep> StepPragmaHeaderWrite() {
    return session_detail::StepPragmaHeaderWriteImpl(*this);
  }

  [[nodiscard]] Result<WriteStep> StepAlterTable(bool already_recompiled = false) {
    return session_detail::StepAlterTableImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepDropObject(bool already_recompiled = false) {
    return session_detail::StepDropObjectImpl(*this, already_recompiled);
  }
  [[nodiscard]] Result<WriteStep> StepTempSchemaDdl(bool already_recompiled = false) {
    return session_detail::StepTempSchemaDdlImpl(*this, already_recompiled);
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

  [[nodiscard]] Result<WriteStep> StepTriggered(bool already_recompiled = false) {
    return session_detail::StepTriggeredImpl(*this, already_recompiled);
  }

  [[nodiscard]] Status ReprepareAfterSchemaError(const Error& primary) {
    if (HasActiveStatement() || state->coordinator.pending_completion().has_value()) {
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

  [[nodiscard]] Result<WriteStep> StepExecution() {
    return session_detail::StepExecutionImpl(*this);
  }

  [[nodiscard]] Result<WriteStep> FinishSteppedExecution(Result<VmStep> stepped) {
    return session_detail::FinishSteppedExecutionImpl(*this, std::move(stepped));
  }

  [[nodiscard]] Status ResetForReexecution(bool report_previous_error) {
    if (lifecycle == StatementState::Done && !HasActiveStatement() && !success_pending &&
        execution != nullptr && pragma_rows.empty() && returning_rows.empty()) {
      if (!execution->vm.TryResetFast()) {
        auto reset = execution->vm.Reset();
        if (!reset.has_value()) {
          return reset;
        }
      }
      lifecycle = StatementState::Ready;
      candidate_generation.reset();
      return {};
    }
    const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
    deferred_done_after_fast_step = false;
    std::optional<Error> previous;
    if (lifecycle == StatementState::Error && last_error.has_value()) {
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
    lifecycle = StatementState::Ready;
    candidate_generation.reset();
    pragma_rows.clear();
    pragma_row_index = 0U;
    explain_row_index = 0U;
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
    if (lifecycle == StatementState::Finalized) {
      return {};
    }
    const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
    deferred_done_after_fast_step = false;
    std::optional<Error> error;
    if (lifecycle == StatementState::Error && last_error.has_value()) {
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
    if (!error.has_value() && execution != nullptr && state != nullptr &&
        cache_slot != session_detail::PreparedReadCache::kNoSlot) {
      state->prepared_cache.TryRecycle(cache_slot, std::move(execution), state->catalog_generation,
                                       state->registrations.generation());
    }
    cache_slot = session_detail::PreparedReadCache::kNoSlot;
    execution.reset();
    triggered.reset();
    vtab_mutation.reset();
    pragma.reset();
    alter.reset();
    create_vtab.reset();
    drop_object.reset();
    temp_ddl.reset();
    dropped_main_view_name.reset();
    reindex.reset();
    ctas.reset();
    attach_detach.reset();
    vacuum.reset();
    extra_statements.Discard();
    pragma_columns.clear();
    pragma_rows.clear();
    pragma_row_index = 0U;
    returning_rows.clear();
    returning_row_index = 0U;
    transaction.reset();
    explain.reset();
    explain_row_index = 0U;
    parameter_names.clear();
    triggered_parameters.clear();
    vtab_parameters.clear();
    ctas_parameters.clear();
    sql.clear();
    lifecycle = StatementState::Finalized;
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
      if (HasActiveStatement() || (executing_statement && transaction.has_value())) {
        const Status rolled_back = RollbackActiveStatement(ErrorCode::OutOfMemory);
        if (!rolled_back.has_value()) {
          error = CombineErrors(error, rolled_back.error(), "statement rollback");
        }
        active_statement.reset();
        active_fast_statement.reset();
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
    lifecycle = StatementState::Error;
    return error;
  }

  void FinalizeNoThrow() noexcept {
    if (lifecycle == StatementState::Finalized) {
      return;
    }
    const bool had_active = HasActiveStatement() || lifecycle == StatementState::Row;
    deferred_done_after_fast_step = false;
    try {
      if (execution != nullptr) {
        [[maybe_unused]] const Status reset = execution->vm.Reset();
      }
      if (success_pending) {
        [[maybe_unused]] const Status completed = CompletePendingSuccess();
      } else {
        if (!extra_statements.empty()) {
          [[maybe_unused]] const Status ex_rb = extra_statements.Rollback(ErrorCode::Generic);
        }
        if (active_fast_statement.has_value()) {
          [[maybe_unused]] const Status rolled_back =
              state->coordinator.RollbackFastStatement(active_fast_statement->token);
        } else if (active_statement.has_value()) {
          [[maybe_unused]] const Status rolled_back = active_statement->Rollback();
        }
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
    active_fast_statement.reset();
    if (execution != nullptr && state != nullptr &&
        cache_slot != session_detail::PreparedReadCache::kNoSlot) {
      state->prepared_cache.TryRecycle(cache_slot, std::move(execution), state->catalog_generation,
                                       state->registrations.generation());
    }
    cache_slot = session_detail::PreparedReadCache::kNoSlot;
    execution.reset();
    triggered.reset();
    vtab_mutation.reset();
    pragma.reset();
    alter.reset();
    create_vtab.reset();
    drop_object.reset();
    temp_ddl.reset();
    dropped_main_view_name.reset();
    reindex.reset();
    ctas.reset();
    attach_detach.reset();
    vacuum.reset();
    extra_statements.Discard();
    pragma_columns.clear();
    pragma_rows.clear();
    pragma_row_index = 0U;
    returning_rows.clear();
    returning_row_index = 0U;
    transaction.reset();
    explain.reset();
    explain_row_index = 0U;
    parameter_names.clear();
    triggered_parameters.clear();
    vtab_parameters.clear();
    ctas_parameters.clear();
    sql.clear();
    last_error.reset();
    lifecycle = StatementState::Finalized;
    fast_step_eligible = false;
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
  std::optional<BoundSchemaDdl> temp_ddl;
  std::optional<std::string> dropped_main_view_name;
  std::optional<BoundReindex> reindex;
  std::optional<session_detail::CtasExecutionSpec> ctas;
  std::optional<session_detail::AttachDetachCommand> attach_detach;
  std::optional<session_detail::VacuumCommand> vacuum;
  std::vector<std::vector<SqlValue>> pragma_rows{};
  std::size_t pragma_row_index = 0U;
  std::vector<std::vector<SqlValue>> returning_rows{};
  std::size_t returning_row_index = 0U;
  std::optional<TransactionCommand> transaction;
  std::optional<session_detail::ExplainPlanData> explain;
  std::size_t explain_row_index = 0U;
  std::optional<TransactionStatement> active_statement;
  std::optional<TransactionCoordinator::FastStatementToken> active_fast_statement;
  session_detail::ExtraStatementGroup extra_statements{};
  std::optional<std::uint64_t> pending_changes;
  std::optional<std::int64_t> pending_deferred_fk;
  std::optional<std::int64_t> pending_deferred_imm_fk;
  std::optional<std::uint64_t> candidate_generation;
  std::optional<Error> last_error;
  std::uint64_t compiled_fk_config_generation = 0;
  std::uint64_t compiled_registration_generation = 0;
  std::uint64_t metadata_version = 1U;
  std::uint64_t reprepare_count = 0U;
  std::size_t cache_slot = session_detail::PreparedReadCache::kNoSlot;
  StatementState lifecycle = StatementState::Ready;
  bool allow_virtual_tables = true;
  bool refreshes_catalog = false;
  bool authorized_noop = false;
  bool success_pending = false;
  bool deferred_done_after_fast_step = false;
  bool fast_step_eligible = false;
};

WriteStatement::WriteStatement(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WriteStatement::WriteStatement(WriteStatement&&) noexcept = default;
WriteStatement& WriteStatement::operator=(WriteStatement&&) noexcept = default;
WriteStatement::~WriteStatement() = default;

bool WriteStatement::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

Utf8View WriteStatement::sql() const noexcept {
  return valid() ? Utf8View{impl_->sql} : Utf8View{};
}

Result<std::string> WriteStatement::ExpandedSql(bool treat_bindings_as_null) const {
  if (!valid()) {
    return std::unexpected(Misuse("cannot expand SQL for a finalized writable statement"));
  }
  std::span<const SqlValue> bindings{};
  if (!treat_bindings_as_null) {
    if (impl_->execution != nullptr) {
      bindings = impl_->execution->vm.bindings();
    } else if (impl_->triggered != nullptr) {
      bindings = impl_->triggered_parameters;
    } else if (impl_->vtab_mutation != nullptr) {
      bindings = impl_->vtab_parameters;
    } else if (impl_->ctas.has_value()) {
      bindings = impl_->ctas_parameters;
    } else if (impl_->explain.has_value()) {
      bindings = impl_->explain->parameters;
    }
  }
  return session_detail::ExpandStatementSql(impl_->sql, impl_->parameter_names, bindings);
}

int WriteStatement::explain_mode() const noexcept {
  if (!valid()) {
    return 0;
  }
  if (impl_->explain.has_value()) {
    return static_cast<int>(impl_->explain->mode);
  }
  return session_detail::DetectExplainMode(impl_->sql);
}

bool WriteStatement::read_only() const noexcept {
  if (!valid()) {
    return true;
  }
  if (impl_->explain.has_value()) {
    return impl_->explain->inner_read_only;
  }
  if (impl_->triggered != nullptr || impl_->vtab_mutation != nullptr || impl_->alter.has_value() ||
      impl_->create_vtab.has_value() || impl_->drop_object.has_value() ||
      impl_->temp_ddl.has_value() || impl_->reindex.has_value() || impl_->ctas.has_value() ||
      impl_->vacuum.has_value()) {
    return false;
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->program->read_only();
  }
  if (impl_->pragma.has_value()) {
    const BoundPragmaKind kind = impl_->pragma->kind;
    if (kind == BoundPragmaKind::WalCheckpoint || kind == BoundPragmaKind::IncrementalVacuum) {
      return false;
    }
    if (kind == BoundPragmaKind::Optimize) {
      return session_detail::IsPragmaOptimizeDebugOnly(*impl_->pragma);
    }
    if (!impl_->pragma->has_argument) {
      return true;
    }
    return kind != BoundPragmaKind::UserVersion && kind != BoundPragmaKind::SchemaVersion &&
           kind != BoundPragmaKind::ApplicationId && kind != BoundPragmaKind::JournalMode &&
           kind != BoundPragmaKind::AutoVacuum;
  }
  return true;
}

bool WriteStatement::busy() const noexcept {
  return valid() && impl_->lifecycle == StatementState::Row;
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
  if (!valid() || impl_->ctas.has_value() || impl_->attach_detach.has_value() ||
      impl_->vacuum.has_value()) {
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
  if (impl_->explain.has_value()) {
    return impl_->explain->columns;
  }
  return {};
}

std::uint64_t WriteStatement::metadata_version() const noexcept {
  return valid() ? impl_->metadata_version : 0U;
}

std::uint64_t WriteStatement::reprepare_count() const noexcept {
  return valid() ? impl_->reprepare_count : 0U;
}

std::size_t WriteStatement::memory_used_bytes() const noexcept {
  if (!valid()) {
    return 0U;
  }
  std::size_t bytes = sizeof(Impl) + impl_->sql.capacity();
  if (impl_->execution != nullptr && impl_->execution->program != nullptr) {
    bytes += impl_->execution->program->verification_metrics().owned_bytes;
  }
  return bytes;
}

std::span<const SqlValue> WriteStatement::row() const noexcept {
  if (!valid() || impl_->ctas.has_value() || impl_->attach_detach.has_value() ||
      impl_->vacuum.has_value()) {
    return {};
  }
  if (impl_->execution != nullptr) {
    return impl_->execution->vm.row();
  }
  if (impl_->triggered != nullptr && impl_->lifecycle == StatementState::Row &&
      impl_->returning_row_index < impl_->returning_rows.size()) {
    return impl_->returning_rows[impl_->returning_row_index];
  }
  if (impl_->pragma.has_value() && impl_->lifecycle == StatementState::Row &&
      impl_->pragma_row_index < impl_->pragma_rows.size()) {
    return impl_->pragma_rows[impl_->pragma_row_index];
  }
  if (impl_->explain.has_value() && impl_->lifecycle == StatementState::Row &&
      impl_->explain_row_index < impl_->explain->rows.size()) {
    return impl_->explain->rows[impl_->explain_row_index];
  }
  return {};
}

Status WriteStatement::BindInt64(std::size_t parameter_index_value, std::int64_t value) {
  if (TryBindInt64Fast(parameter_index_value, value)) {
    return {};
  }
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::OutOfRange, "parameter index is out of range"));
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

bool WriteStatement::TryBindInt64Fast(std::size_t parameter_index_value,
                                      std::int64_t value) noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->lifecycle != StatementState::Ready ||
      impl_->execution == nullptr || impl_->ctas.has_value() || parameter_index_value == 0U ||
      parameter_index_value > impl_->parameter_names.size()) {
    return false;
  }
  return impl_->execution->vm.TryBindInt64Fast(
      ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), value);
}

bool WriteStatement::TryBindTextFast(std::size_t parameter_index_value,
                                     std::string_view text) noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->lifecycle != StatementState::Ready ||
      impl_->execution == nullptr || impl_->ctas.has_value() || parameter_index_value == 0U ||
      parameter_index_value > impl_->parameter_names.size()) {
    return false;
  }
  return impl_->execution->vm.TryBindTextFast(
      ParameterId(static_cast<std::uint32_t>(parameter_index_value - 1U)), text);
}

Status WriteStatement::Bind(std::size_t parameter_index_value, const SqlValue& value) {
  try {
    if (!valid()) {
      return std::unexpected(Misuse("cannot bind a finalized writable statement"));
    }
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(Misuse("parameters can only be bound while a statement is ready"));
    }
    if (parameter_index_value == 0U || parameter_index_value > impl_->parameter_names.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::OutOfRange, "parameter index is out of range"));
    }
    if (impl_->execution == nullptr && impl_->triggered == nullptr &&
        impl_->vtab_mutation == nullptr && !impl_->ctas.has_value() &&
        !impl_->explain.has_value()) {
      return std::unexpected(Misuse("statement does not accept parameter bindings"));
    }
    if (impl_->explain.has_value()) {
      if (parameter_index_value - 1U < impl_->explain->parameters.size()) {
        impl_->explain->parameters[parameter_index_value - 1U] = value.Clone();
      }
      return {};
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
    if (impl_->lifecycle != StatementState::Ready) {
      return std::unexpected(Misuse("parameters can only be cleared while a statement is ready"));
    }
    if (impl_->vtab_mutation != nullptr) {
      for (SqlValue& val : impl_->vtab_parameters) {
        val = SqlValue{};
      }
      return {};
    }
    if (impl_->explain.has_value()) {
      for (SqlValue& val : impl_->explain->parameters) {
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

bool WriteStatement::TryStepFast(WriteStep& out) noexcept {
  return impl_ != nullptr && session_detail::TryStepFastImpl(*impl_, out);
}

Result<WriteStep> WriteStatement::Step() {
  try {
    if (impl_ == nullptr) {
      return std::unexpected(Misuse("cannot step a moved-from writable statement"));
    }
    if (impl_->execution != nullptr && impl_->execution->vm.has_pending_fast_error()) {
      auto finished = impl_->FinishSteppedExecution(
          std::unexpected(impl_->execution->vm.TakePendingFastError()));
      if (!finished.has_value() && finished.error().code() == ErrorCode::SchemaChanged) {
        auto prepared = impl_->ReprepareAfterSchemaError(finished.error());
        if (!prepared.has_value()) {
          return impl_->Fail(std::move(prepared.error()));
        }
        return session_detail::StepDataStatement(*impl_, true);
      }
      return finished;
    }
    if (impl_->deferred_done_after_fast_step) {
      impl_->deferred_done_after_fast_step = false;
      return impl_->FinishSteppedExecution(VmStep::Done);
    }
    if (impl_->valid() && impl_->lifecycle == StatementState::Row && impl_->execution != nullptr &&
        !impl_->pragma.has_value() && impl_->triggered == nullptr && !impl_->alter.has_value() &&
        !impl_->create_vtab.has_value() && impl_->vtab_mutation == nullptr &&
        !impl_->drop_object.has_value() && !impl_->reindex.has_value() &&
        !impl_->ctas.has_value()) {
      auto stepped = impl_->execution->vm.Step();
      if (stepped.has_value() && *stepped == VmStep::Row) {
        return WriteStep::Row;
      }
      auto finished = impl_->FinishSteppedExecution(std::move(stepped));
      if (!finished.has_value() && finished.error().code() == ErrorCode::SchemaChanged) {
        auto prepared = impl_->ReprepareAfterSchemaError(finished.error());
        if (!prepared.has_value()) {
          return impl_->Fail(std::move(prepared.error()));
        }
        return session_detail::StepDataStatement(*impl_, true);
      }
      return finished;
    }
    return impl_->Step();
  } catch (const std::bad_alloc&) {
    return std::unexpected(impl_ != nullptr
                               ? impl_->FailForOutOfMemory(impl_->transaction.has_value())
                               : Error::OutOfMemory());
  }
}

Status WriteStatement::Reset() {
  if (TryResetFast()) {
    return {};
  }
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

bool WriteStatement::TryResetFast() noexcept {
  if (impl_ == nullptr || !impl_->valid() || impl_->lifecycle != StatementState::Done ||
      impl_->HasActiveStatement() || impl_->success_pending || impl_->execution == nullptr ||
      impl_->deferred_done_after_fast_step || !impl_->pragma_rows.empty() ||
      !impl_->returning_rows.empty()) {
    return false;
  }
  if (!impl_->execution->vm.TryResetFast()) {
    return false;
  }
  impl_->lifecycle = StatementState::Ready;
  impl_->candidate_generation.reset();
  return true;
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
      options.temporary_storage.mode = TemporaryStoreMode::Memory;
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
      options.temporary_storage.mode = TemporaryStoreMode::Memory;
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
                                                     .kind = FileKind::MainDatabase,
                                                     .access = FileAccessMode::ReadWrite,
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
      if (options.temporary_storage.mode == TemporaryStoreMode::Memory) {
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
    if (const Status reg_st = state->registrations.SetFallbackEponymousResolver(
            session_detail::CreatePragmaEponymousResolver(
                std::weak_ptr<session_detail::PragmaVtabSessionHost>{state}));
        !reg_st.has_value()) {
      return std::unexpected(reg_st.error());
    }
    return WriteSession(std::move(state));
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

WriteSession::WriteSession(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
WriteSession::WriteSession(WriteSession&&) noexcept = default;
WriteSession& WriteSession::operator=(WriteSession&&) noexcept = default;
WriteSession::~WriteSession() = default;

void WriteSession::DisconnectAllVirtualTables() noexcept {
  if (state_ == nullptr) {
    return;
  }
  state_->prepared_cache.Clear();
  session_detail::RollbackVirtualTableTransaction(state_->vtab_tx, state_->registrations);
  state_->registrations.DisconnectAllVirtualTables();
}

bool WriteSession::HasFunction(std::string_view name, int arity) const noexcept {
  if (!valid() || name.empty()) {
    return false;
  }
  const auto snap = state_->registrations.snapshot();
  if (snap == nullptr) {
    return false;
  }
  const FunctionRegistry& reg = snap->function_registry();
  const auto matches_arity = [&](const FunctionArity& fn_arity) noexcept {
    if (arity < 0) {
      return !fn_arity.is_exact();
    }
    return fn_arity.Accepts(static_cast<std::size_t>(arity));
  };
  static constexpr std::array<std::pair<std::string_view, FunctionArity>, 7U> kBinderBuiltins{{
      {"coalesce", FunctionArity::AtLeast(2)},
      {"ifnull", FunctionArity::Exact(2)},
      {"iif", FunctionArity::AtLeast(2)},
      {"if", FunctionArity::AtLeast(2)},
      {"likely", FunctionArity::Exact(1)},
      {"unlikely", FunctionArity::Exact(1)},
      {"likelihood", FunctionArity::Exact(2)},
  }};
  for (const auto& [bname, barity] : kBinderBuiltins) {
    if (EqualAsciiCaseInsensitive(bname, name) && matches_arity(barity)) {
      return true;
    }
  }
  for (const ScalarFunction& fn : reg.functions()) {
    if (EqualAsciiCaseInsensitive(fn.name(), name) && matches_arity(fn.arity())) {
      return true;
    }
  }
  for (const AggregateFunction& fn : reg.aggregate_functions()) {
    if (EqualAsciiCaseInsensitive(fn.name(), name) && matches_arity(fn.arity())) {
      return true;
    }
  }
  for (const AggregateFunction* fn : reg.aggregate_pointers()) {
    if (fn != nullptr && EqualAsciiCaseInsensitive(fn->name(), name) &&
        matches_arity(fn->arity())) {
      return true;
    }
  }
  return false;
}

std::size_t WriteSession::SqlKeywordCount() noexcept { return SqliteKeywordCount(); }

std::optional<std::string_view> WriteSession::SqlKeywordName(std::size_t index) noexcept {
  return SqliteKeywordName(index);
}

bool WriteSession::IsSqlKeyword(std::string_view text) noexcept { return IsSqliteKeyword(text); }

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
    if (state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    const int sql_limit = state_->limits.Get(LimitId::SqlLength);
    if (sql_limit >= 0 && source.size_bytes() > static_cast<std::size_t>(sql_limit)) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "statement too long"));
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    const auto make_cache_key = [&]() noexcept {
      return session_detail::PreparedReadCache::LookupKey{
          .source_sql = source.bytes(),
          .catalog_generation = state_->catalog_generation,
          .registration_generation = state_->registrations.generation(),
          .allow_virtual_tables = options.allow_virtual_tables,
          .allow_auto_index = state_->temporary_storage.file_spill_enabled() || state_->in_memory,
          .reverse_unordered_selects = state_->reverse_unordered_selects,
      };
    };
    if (state_->authorizer.callback == nullptr && state_->catalog_initialized &&
        state_->catalog != nullptr && !state_->coordinator.pending_completion().has_value() &&
        state_->prepared_cache.MightContain(source.bytes())) {
      if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
        return std::unexpected(std::move(cleaned.error()));
      }
      if (state_->catalog_initialized && state_->catalog != nullptr &&
          !state_->coordinator.pending_completion().has_value()) {
        auto hit = state_->prepared_cache.Lookup(make_cache_key(), state_->limits.vm_limits());
        if (!hit.has_value()) {
          return std::unexpected(std::move(hit.error()));
        }
        if (hit->has_value()) {
          CompiledStatement cached{};
          cached.execution = std::move((*hit)->execution);
          cached.parameter_names = std::move((*hit)->parameter_names);
          cached.cache_slot = (*hit)->slot;
          WritePrepareOutput out{.statement = std::nullopt,
                                 .next_offset = ByteOffset{(*hit)->consumed_offset}};
          out.statement.emplace(WriteStatement(std::make_unique<WriteStatement::Impl>(
              state_, std::move((*hit)->retained_sql), std::move(cached),
              options.allow_virtual_tables)));
          return out;
        }
      }
    }
#endif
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
      if (compiled.error().code() == ErrorCode::Interrupted &&
          !state_->coordinator.statement_active()) {
        state_->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(std::move(compiled.error()));
    }
#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0
    if (state_->authorizer.callback == nullptr && compiled->execution != nullptr &&
        !compiled->refreshes_catalog && state_->catalog_initialized && state_->catalog != nullptr &&
        !state_->coordinator.pending_completion().has_value() &&
        session_detail::PreparedReadCache::IsCacheableReadProgram(*compiled->execution->program)) {
      compiled->cache_slot = state_->prepared_cache.TryInsert(
          make_cache_key(), consumed, retained_sql, compiled->execution->registrations,
          compiled->execution->program, compiled->parameter_names);
    }
#endif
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

}  // namespace modern_sqlite
