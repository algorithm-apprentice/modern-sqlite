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
#include "write_session_drop_ctas.hpp"
#include "write_session_explain.hpp"
#include "write_session_ext.hpp"
#include "write_session_optimize.hpp"
#include "write_session_pragma.hpp"
#include "write_session_pragma_vtab.hpp"
#include "write_session_state.hpp"
#include "write_session_triggers.hpp"
#include "write_session_vtab.hpp"
#include "write_statement_impl.hpp"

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

}  // namespace

namespace session_detail {
ColdCommandState::ColdCommandState() = default;
ColdCommandState::~ColdCommandState() = default;
ColdCommandState::ColdCommandState(ColdCommandState&&) noexcept = default;
ColdCommandState& ColdCommandState::operator=(ColdCommandState&&) noexcept = default;
}  // namespace session_detail

WriteSession::State::State(std::unique_ptr<Vfs> owned_vfs, BtreeDatabase& owned_database,
                           TransactionCoordinator owned_coordinator,
                           TemporaryStorageFactory owned_temporary_storage) noexcept
    : vfs(std::move(owned_vfs)),
      database(&owned_database),
      pager(&owned_database.pager()),
      coordinator(std::move(owned_coordinator)),
      temporary_storage(std::move(owned_temporary_storage)) {
  coordinator.SetInterruptFlag(&interrupted);
}

WriteSession::State::~State() {
  ClearRecycledPools();
  ClearStatementCaches();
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

void WriteSession::State::ClearRecycledPools() noexcept {
  recycled_statement.reset();
  recycled_vm.Reset();
  recycled_program.Reset();
  recycled_physical_plan.Reset();
  recycled_logical_plan.Reset();
  recycled_bound_select.Reset();
  recycled_syntax_tree.Reset();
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
  if (coordinator.TakeSchemaResetRequest()) [[unlikely]] {
    expired_catalog_generation = catalog_generation;
    catalog_initialized = false;
    ClearStatementCaches();
  }
  if (!prepare_read.active() && attached_dbs.empty()) [[likely]] {
    return {};
  }
  Status ex_cleaned = attached_dbs.empty() ? Status{} : attached_dbs.FinishPrepareReads();
  Status main_cleaned = prepare_read.active() ? prepare_read.Finish(*pager) : Status{};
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
            catalog, database, fmt, pager->data_version(), vtab_tx.touched,
            shadow_vtab_mutation_generation, &temporary_storage);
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
  ClearStatementCaches();
  if (catalog != nullptr) {
    const std::uint32_t fmt = pager->header() != nullptr ? pager->header()->schema_format() : 4U;
    if (auto synced = registrations.SyncConnectedVirtualTables(
            catalog, database, fmt, pager->data_version(), vtab_tx.touched,
            shadow_vtab_mutation_generation, &temporary_storage);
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

Result<CompiledStatement> WriteSession::State::CompileSelectFast(SyntaxTree& tree,
                                                                 bool* schema_check) {
  const ByteOffset source_offset = tree.source_offset();
  if (registrations.has_connected_virtual_tables() || !catalog->virtual_tables().empty())
      [[unlikely]] {
    if (auto synced = registrations.SyncConnectedVirtualTables(catalog, nullptr, 4U, std::nullopt,
                                                               vtab_tx.touched);
        !synced.has_value()) {
      return std::unexpected(std::move(synced.error()));
    }
  }
  auto reg_snap = registrations.snapshot();
  auto bound_select = BindSelectStatementReusing(
      recycled_bound_select, std::move(tree), catalog,
      reg_snap->bind_environment().WithAllowVirtualTables(compile_allow_virtual_tables));
  if (!bound_select.has_value()) [[unlikely]] {
    if (schema_check != nullptr) {
      *schema_check = bound_select.error().requires_schema_check;
    }
    return std::unexpected(BindFailure(bound_select.error(), source_offset));
  }
  if (auto lim = session_detail::ValidateSelectLimits(limits, *bound_select); !lim.has_value())
      [[unlikely]] {
    recycled_bound_select = std::move(*bound_select).ReleaseStorageForReuse(&recycled_syntax_tree);
    return std::unexpected(std::move(lim.error()));
  }
  std::vector<std::optional<std::string>> select_params;
  if (!bound_select->parameters().empty()) {
    session_detail::CopyParameterNames(*bound_select, select_params);
  }
  auto logical = BuildLogicalPlanReusing(recycled_logical_plan, std::move(*bound_select));
  if (!logical.has_value()) [[unlikely]] {
    return std::unexpected(LogicalFailure(logical.error()));
  }
  auto physical =
      OptimizeLogicalPlanReusing(recycled_physical_plan, std::move(*logical),
                                 OptimizerOptions{
                                     .allow_file_backed_automatic_indexes =
                                         temporary_storage.file_spill_enabled() || in_memory,
                                     .reverse_unordered_selects = reverse_unordered_selects,
                                     .virtual_tables = reg_snap->virtual_table_registry(),
                                     .publish_access_candidates = false,
                                 });
  if (!physical.has_value()) [[unlikely]] {
    return std::unexpected(OptimizerFailure(physical.error()));
  }
  auto lowered = LowerPlanSharedReusing(recycled_program, *physical, {},
                                        ProgramVerificationMode::TrustedInternalRelease);
  std::move(*physical).ReleaseForReuse(recycled_physical_plan, recycled_logical_plan,
                                       recycled_bound_select, &recycled_syntax_tree);
  if (!lowered.has_value()) [[unlikely]] {
    return std::unexpected(LoweringFailure(lowered.error()));
  }
  std::shared_ptr<BytecodeProgram> program = std::move(*lowered);
  RecordProgramTouchedTables(*program);
  auto vm =
      Vm::CreateReusing(recycled_vm, *program, reg_snap->vm_environment(), limits.vm_limits());
  if (!vm.has_value()) [[unlikely]] {
    return std::unexpected(std::move(vm.error()));
  }
  return CompiledStatement{
      .execution = session_detail::PreparedStatementExecutionHandle{StatementExecution{
          std::move(reg_snap), std::move(program), std::move(*vm)}},
      .parameter_names = std::move(select_params),
  };
}

Result<CompiledStatement> WriteSession::State::Compile(SyntaxTree& tree, bool* schema_check) {
  if (schema_check != nullptr) {
    *schema_check = false;
  }
  if (catalog == nullptr) [[unlikely]] {
    return std::unexpected(Internal("statement compilation requires a catalog"));
  }
  if (tree.explain_mode() == ExplainMode::None &&
      std::holds_alternative<SelectStatement>(tree.statement()) && authorizer.callback == nullptr &&
      collation_needed_callback == nullptr) [[likely]] {
    return CompileSelectFast(tree, schema_check);
  }
  return CompileGeneral(tree, schema_check);
}

Result<CompiledStatement> WriteSession::State::CompileGeneral(SyntaxTree& tree,
                                                              bool* schema_check) {
  const ExplainMode explain_mode = tree.explain_mode();
  const ByteOffset source_offset = tree.source_offset();
  std::vector<ExplainQueryPlanRow> explain_qplan_rows;
  const auto compile_inner = [&]() -> Result<CompiledStatement> {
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
    const bool is_dml_statement = std::holds_alternative<InsertStatement>(tree.statement()) ||
                                  std::holds_alternative<UpdateStatement>(tree.statement()) ||
                                  std::holds_alternative<DeleteStatement>(tree.statement());
    if (is_dml_statement) {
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
        (*maybe_vtab_mut)->parsed_tree.emplace(std::move(tree));
        CompiledStatement output{.parameter_names = std::move(vparams)};
        auto& cold = output.ensure_cold();
        cold.vtab_mutation = std::move(*maybe_vtab_mut);
        cold.vtab_parameters = std::move(vvals);
        return output;
      }
      auto maybe_triggered = session_detail::MaybePrepareTriggeredMutation(
          tree, catalog,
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
        (*maybe_triggered)->parsed_tree.emplace(std::move(tree));
        CompiledStatement output{.parameter_names = std::move(trig_params)};
        auto& cold = output.ensure_cold();
        cold.triggered = std::move(*maybe_triggered);
        cold.triggered_parameters = std::move(trig_values);
        return output;
      }
    }
    auto bound = BindWithCollationNeededRetry(std::move(tree), reg_snap);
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
        [&](BoundSelect query) -> Result<session_detail::PreparedStatementExecutionHandle> {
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
      auto lowered = LowerPlanShared(std::get<PhysicalPlan>(*physical));
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      std::shared_ptr<BytecodeProgram> program = std::move(*lowered);
      RecordProgramTouchedTables(*program);
      auto vm = Vm::Create(*program, reg_snap->vm_environment(), vm_limits);
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      return session_detail::PreparedStatementExecutionHandle{
          StatementExecution{std::move(reg_snap), std::move(program), std::move(*vm)}};
    };
    if (auto* attach_stmt = std::get_if<BoundAttachDatabase>(&*bound); attach_stmt != nullptr) {
      CompiledStatement output{
          .parameter_names = std::move(attach_stmt->parameter_names),
          .refreshes_catalog = true,
      };
      output.ensure_cold().attach_detach = session_detail::AttachDetachCommand{
          .is_attach = true,
          .literal_path = std::move(attach_stmt->literal_path),
          .schema_name = std::move(attach_stmt->schema_name),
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
      CompiledStatement output{.refreshes_catalog = true};
      output.ensure_cold().attach_detach = session_detail::AttachDetachCommand{
          .is_attach = false,
          .schema_name = std::move(detach_stmt->schema_name),
      };
      return output;
    }
    if (auto* vacuum_stmt = std::get_if<BoundVacuum>(&*bound); vacuum_stmt != nullptr) {
      CompiledStatement output{
          .parameter_names = std::move(vacuum_stmt->parameter_names),
          .refreshes_catalog = !vacuum_stmt->has_into,
      };
      output.ensure_cold().vacuum = session_detail::VacuumCommand{
          .database_index = vacuum_stmt->database_index,
          .schema_name = std::move(vacuum_stmt->schema_name),
          .has_into = vacuum_stmt->has_into,
          .into_literal_path = std::move(vacuum_stmt->into_literal_path),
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
      CompiledStatement output{.refreshes_catalog = !schema_ddl->no_op};
      output.ensure_cold().temp_ddl = *schema_ddl;
      return output;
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
        std::move(*logical),
        OptimizerOptions{
            .allow_file_backed_automatic_indexes =
                temporary_storage.file_spill_enabled() || in_memory,
            .reverse_unordered_selects = reverse_unordered_selects,
            .virtual_tables = reg_snap->virtual_table_registry(),
            .publish_access_candidates = explain_mode == ExplainMode::QueryPlan,
        });
    if (!physical.has_value()) {
      return std::unexpected(OptimizerFailure(physical.error()));
    }

    CompiledStatement output{
        .parameter_names = std::move(parameter_names),
    };
    if (dropped_main_view_name.has_value()) {
      output.ensure_cold().dropped_main_view_name = std::move(dropped_main_view_name);
    }
    if (const auto* read = std::get_if<PhysicalPlan>(&*physical); read != nullptr) {
      if (explain_mode == ExplainMode::QueryPlan) {
        explain_qplan_rows = ExplainQueryPlanRows(*read);
      }
      auto lowered = LowerPlanShared(*read);
      if (!lowered.has_value()) {
        return std::unexpected(LoweringFailure(lowered.error()));
      }
      std::shared_ptr<BytecodeProgram> program = std::move(*lowered);
      RecordProgramTouchedTables(*program);
      auto vm = Vm::CreateReusing(recycled_vm, *program, reg_snap->vm_environment(), vm_limits);
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = session_detail::PreparedStatementExecutionHandle{
          StatementExecution{std::move(reg_snap), std::move(program), std::move(*vm)}};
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
      auto vm = Vm::CreateReusing(recycled_vm, *program, reg_snap->vm_environment(), vm_limits);
      if (!vm.has_value()) {
        return std::unexpected(std::move(vm.error()));
      }
      output.execution = session_detail::PreparedStatementExecutionHandle{
          StatementExecution{std::move(reg_snap), std::move(program), std::move(*vm)}};
      return output;
    }
    if (const auto* pragma = std::get_if<BoundPragma>(&*physical); pragma != nullptr) {
      auto& cold = output.ensure_cold();
      cold.pragma = *pragma;
      cold.pragma_columns = session_detail::PragmaResultColumns(*pragma);
      return output;
    }
    if (const auto* alter_stmt = std::get_if<BoundAlterTable>(&*physical); alter_stmt != nullptr) {
      output.ensure_cold().alter = *alter_stmt;
      output.refreshes_catalog = true;
      return output;
    }
    if (const auto* create_vtab_stmt = std::get_if<BoundCreateVirtualTable>(&*physical);
        create_vtab_stmt != nullptr) {
      output.ensure_cold().create_vtab = *create_vtab_stmt;
      output.refreshes_catalog = !create_vtab_stmt->no_op;
      return output;
    }
    if (const auto* drop_stmt = std::get_if<BoundDropObject>(&*physical); drop_stmt != nullptr) {
      output.ensure_cold().drop_object = *drop_stmt;
      output.refreshes_catalog = !drop_stmt->no_op;
      return output;
    }
    if (const auto* reindex_stmt = std::get_if<BoundReindex>(&*physical); reindex_stmt != nullptr) {
      output.ensure_cold().reindex = *reindex_stmt;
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
        output.execution = session_detail::PreparedStatementExecutionHandle{
            StatementExecution{std::move(reg_snap), std::move(program), std::move(*vm)}};
      }
      auto& cold = output.ensure_cold();
      cold.ctas_parameters.resize(output.parameter_names.size());
      cold.ctas = session_detail::CtasExecutionSpec{
          .required_catalog_version = ctas_plan->required_catalog_version,
          .database_index = ctas_plan->database_index,
          .table_name = std::move(ctas_plan->table_name),
          .canonical_sql = std::move(ctas_plan->canonical_sql),
          .columns = std::move(ctas_plan->columns),
          .no_op = ctas_plan->no_op,
      };
      output.refreshes_catalog = !cold.ctas->no_op;
      return output;
    }
    if (const auto* cmd = std::get_if<BoundBeginTransaction>(&*physical); cmd != nullptr) {
      output.ensure_cold().transaction.emplace(*cmd);
    } else if (const auto* commit = std::get_if<BoundCommitTransaction>(&*physical);
               commit != nullptr) {
      output.ensure_cold().transaction.emplace(*commit);
    } else if (const auto* rb = std::get_if<BoundRollbackTransaction>(&*physical); rb != nullptr) {
      output.ensure_cold().transaction.emplace(*rb);
    } else if (auto* sp = std::get_if<BoundSavepoint>(&*physical); sp != nullptr) {
      output.ensure_cold().transaction.emplace(std::move(*sp));
    } else if (auto* rel = std::get_if<BoundReleaseSavepoint>(&*physical); rel != nullptr) {
      output.ensure_cold().transaction.emplace(std::move(*rel));
    } else if (auto* rb_sp = std::get_if<BoundRollbackToSavepoint>(&*physical); rb_sp != nullptr) {
      output.ensure_cold().transaction.emplace(std::move(*rb_sp));
    }
    if (output.cold == nullptr || !output.cold->transaction.has_value()) {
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
  if (explain_compiled.cold != nullptr && explain_compiled.cold->explain.has_value() &&
      catalog != nullptr) {
    explain_compiled.cold->explain->required_catalog_version = catalog->version();
  }
  return explain_compiled;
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
  state_->ClearStatementCaches();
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
    std::optional<std::uint64_t> sql_hash;
    if (!state_->prepared_cache.empty() && state_->authorizer.callback == nullptr &&
        state_->catalog_initialized && state_->catalog != nullptr &&
        !state_->coordinator.pending_completion().has_value() && !source.bytes().empty() &&
        source.bytes().size() <= session_detail::PreparedReadCache::kMaxCachedSqlBytes) {
      sql_hash = session_detail::PreparedReadCache::HashSql(source.bytes());
      if (state_->prepared_cache.MightContain(source.bytes(), sql_hash)) {
        if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
          return std::unexpected(std::move(cleaned.error()));
        }
        if (state_->catalog_initialized && state_->catalog != nullptr &&
            !state_->coordinator.pending_completion().has_value()) {
          auto hit = state_->prepared_cache.Lookup(make_cache_key(), state_->limits.vm_limits(),
                                                   sql_hash, &state_->recycled_vm);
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
            if (state_->recycled_statement != nullptr) {
              auto impl = std::move(state_->recycled_statement);
              impl->Reinitialize(state_, (*hit)->retained_sql, std::move(cached),
                                 options.allow_virtual_tables);
              out.statement.emplace(WriteStatement(std::move(impl)));
            } else {
              out.statement.emplace(WriteStatement(std::make_unique<WriteStatement::Impl>(
                  state_, std::move((*hit)->retained_sql), std::move(cached),
                  options.allow_virtual_tables)));
            }
            return out;
          }
        }
      }
    }
#endif
    ParseResult parsed = ParseOneReusing(state_->recycled_syntax_tree, source);
    if (!parsed.has_value()) [[unlikely]] {
      return std::unexpected(ParseFailure(parsed.error()));
    }
    if (!parsed->tree.has_value()) [[unlikely]] {
      return WritePrepareOutput{
          .statement = std::nullopt,
          .next_offset = parsed->next_offset,
      };
    }
    const std::size_t consumed = parsed->next_offset.value();
    if (consumed > source.size_bytes()) [[unlikely]] {
      return std::unexpected(Internal("parser returned an out-of-range tail offset"));
    }
    const std::string_view consumed_sql = source.bytes().substr(0, consumed);

    auto cleaned = state_->CleanupPreparation();
    if (!cleaned.has_value()) [[unlikely]] {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto pending = state_->coordinator.pending_completion();
    const bool completes_transaction =
        pending.has_value() && state_->catalog != nullptr &&
        (std::holds_alternative<CommitTransactionStatement>(parsed->tree->statement()) ||
         std::holds_alternative<RollbackTransactionStatement>(parsed->tree->statement()) ||
         std::holds_alternative<ReleaseSavepointStatement>(parsed->tree->statement()) ||
         (pending == TransactionCompletionKind::Commit &&
          std::holds_alternative<RollbackToSavepointStatement>(parsed->tree->statement())));
    struct CompileVtabScope final {
      bool* flag;
      bool prev;
      CompileVtabScope(bool& target, bool value) noexcept
          : flag(target != value ? &target : nullptr), prev(target) {
        if (flag != nullptr) {
          *flag = value;
        }
      }
      ~CompileVtabScope() {
        if (flag != nullptr) {
          *flag = prev;
        }
      }
    };
    const CompileVtabScope vtab_scope{state_->compile_allow_virtual_tables,
                                      options.allow_virtual_tables};
    auto compiled = completes_transaction ? state_->Compile(*parsed->tree)
                                          : session_detail::CompilePreparedStatement(
                                                *state_, *parsed->tree, Utf8View{consumed_sql});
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
          make_cache_key(), consumed, compiled->execution->registrations,
          compiled->execution->program, compiled->parameter_names, sql_hash, &state_->recycled_vm,
          &state_->recycled_program);
    }
#endif
    std::unique_ptr<WriteStatement::Impl> impl;
    if (state_->recycled_statement != nullptr) {
      impl = std::move(state_->recycled_statement);
      impl->Reinitialize(state_, consumed_sql, std::move(*compiled), options.allow_virtual_tables);
    } else {
      impl = std::make_unique<WriteStatement::Impl>(
          state_, std::string{consumed_sql}, std::move(*compiled), options.allow_virtual_tables);
    }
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
