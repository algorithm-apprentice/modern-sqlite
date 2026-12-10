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
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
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

[[nodiscard]] inline Error DdlStepError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] inline Error DdlStepInternal(std::string message) {
  return Error::Create(ErrorCode::Internal, std::move(message));
}

template <typename SessionState>
inline void InvalidateCatalog(SessionState& state) noexcept {
  state.expired_catalog_generation = state.catalog_generation;
  state.catalog_initialized = false;
}

template <typename SessionState>
[[nodiscard]] Status SyncShadowTablesIfCurrentSchema(SessionState& state) {
  if (state.catalog == nullptr) {
    return {};
  }
  const std::uint64_t live_data_version = state.pager->data_version();
  if (!state.registrations.NeedsShadowVirtualTableSync(live_data_version,
                                                       state.mutation_generation)) {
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
  return state.registrations.SyncConnectedVirtualTables(
      state.catalog, state.database, fmt, live_data_version, state.vtab_tx.touched,
      state.mutation_generation, &state.temporary_storage);
}

template <typename SessionState>
[[nodiscard]] Status SyncVirtualTablesBeforeCommit(SessionState& state) {
  if (state.vtab_tx.touched.empty()) {
    return {};
  }
  auto sync_stmt = state.coordinator.BeginStatement(TransactionStatementOptions{
      .access = StatementAccess::Write,
      .rollback = StatementRollbackMode::StatementScope,
      .uses_statement_journal = true,
      .read_only = false,
  });
  if (!sync_stmt.has_value()) {
    return std::unexpected(std::move(sync_stmt.error()));
  }
  if (!state.catalog_initialized || state.catalog == nullptr) {
    std::vector<AttachedCatalogDatabase> attached_sources;
    if (!state.attached_dbs.empty()) {
      state.attached_dbs.FillCatalogSources(attached_sources);
    }
    if (auto ref = RefreshCatalogSnapshot(*state.database, state.catalog, state.catalog_initialized,
                                          state.catalog_generation, state.temp_schema_entries,
                                          state.attached_dbs.temp_database(), attached_sources);
        !ref.has_value()) {
      [[maybe_unused]] const Status rb = sync_stmt->Rollback(ref.error().code());
      return ref;
    }
  }
  const std::uint32_t fmt =
      state.pager->header() != nullptr ? state.pager->header()->schema_format() : 4U;
  const auto reg_snap = state.registrations.snapshot();
  if (auto synced = SyncVirtualTableTransaction(state.vtab_tx,
                                                VirtualTableShadowFlushContext{
                                                    .database = state.database,
                                                    .writer = sync_stmt->writer(),
                                                    .schema_format = fmt,
                                                    .catalog = state.catalog,
                                                    .registrations = reg_snap.get(),
                                                });
      !synced.has_value()) {
    [[maybe_unused]] const Status rb = sync_stmt->Rollback(synced.error().code());
    return synced;
  }
  return sync_stmt->Succeed();
}

template <typename Statement, typename Fn, typename OnOom>
[[nodiscard]] Result<WriteStep> WithDdlOomGuard(Statement& stmt, Fn&& fn, OnOom&& on_oom) {
  try {
    return fn();
  } catch (const std::bad_alloc&) {
    on_oom();
    return std::unexpected(stmt.FailForOutOfMemory(true));
  } catch (const std::length_error&) {
    on_oom();
    return std::unexpected(stmt.FailForOutOfMemory(true));
  }
}

template <typename Statement, typename Fn>
[[nodiscard]] Result<WriteStep> WithDdlOomGuard(Statement& stmt, Fn&& fn) {
  return WithDdlOomGuard(stmt, std::forward<Fn>(fn), []() noexcept {});
}

template <typename Statement>
[[nodiscard]] Status BeginStatementOrFail(Statement& stmt,
                                          const TransactionStatementOptions& opts) {
  auto tx = stmt.state->coordinator.BeginStatement(opts);
  if (!tx.has_value()) {
    if (tx.error().code() == ErrorCode::Interrupted) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(stmt.Fail(std::move(tx.error())).error());
    }
    if (tx.error().code() == ErrorCode::Busy) {
      return std::unexpected(stmt.Fail(std::move(tx.error())).error());
    }
    return std::unexpected(stmt.FailAndRollback(std::move(tx.error())).error());
  }
  stmt.active_statement.emplace(std::move(*tx));
  return {};
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> FailRollbackCombined(Statement& stmt, Error primary,
                                                     std::string_view rollback_ctx) {
  const Status rolled = stmt.RollbackActiveStatement(primary.code());
  if (!rolled.has_value()) {
    return stmt.Fail(CombineErrors(primary, rolled.error(), rollback_ctx));
  }
  return stmt.Fail(std::move(primary));
}

template <typename SessionState>
[[nodiscard]] DropExecutionContext BuildDropExecutionContext(
    SessionState& state, BtreeDatabase* database, TransactionWriter* writer,
    std::uint32_t schema_format, const SessionRegistrationSnapshot* reg_snap,
    std::span<const VmAttachedDatabase> extra_databases = {},
    TransactionWriter* main_writer = nullptr) noexcept {
  return DropExecutionContext{
      .database = database,
      .writer = writer,
      .main_database = state.database,
      .main_writer = main_writer,
      .current_catalog = state.catalog,
      .catalog_generation = state.catalog_generation,
      .schema_format = schema_format,
      .temporary_storage = &state.temporary_storage,
      .interrupted = &state.interrupted,
      .recursive_triggers = state.recursive_triggers,
      .foreign_keys = state.foreign_keys,
      .defer_foreign_keys = state.defer_foreign_keys,
      .reverse_unordered_selects = state.reverse_unordered_selects,
      .deferred_fk_violations = state.deferred_fk_violations,
      .deferred_imm_fk_violations = state.deferred_imm_fk_violations,
      .registrations = reg_snap,
      .update_hook =
          state.tx_hooks.update_hook.callback != nullptr ? &state.tx_hooks.update_hook : nullptr,
      .extra_databases = extra_databases,
      .vtab_tx_state = &state.vtab_tx,
  };
}

constexpr int kStatementTriggerVtabSavepointId = -3;

template <typename SessionState>
struct StatementVtabSavepointGuard final {
  SessionState* state = nullptr;
  int savepoint_id = kStatementTriggerVtabSavepointId;
  std::size_t created_watermark = 0U;
  std::size_t dropped_watermark = 0U;
  bool armed = false;

  void Release() noexcept {
    if (armed && state != nullptr) {
      [[maybe_unused]] const Status rel =
          ReleaseVirtualTableTransaction(state->vtab_tx, savepoint_id);
      armed = false;
    }
  }

  void RollbackAndRelease() noexcept {
    if (armed && state != nullptr) {
      const bool tx_still_open = !state->coordinator.autocommit() ||
                                 state->coordinator.active_write_statement_count() > 0U ||
                                 state->attached_dbs.HasAnyActiveWriteStatement();
      if (tx_still_open) {
        [[maybe_unused]] const Status rb =
            RollbackToVirtualTableTransaction(state->vtab_tx,
                                              VirtualTableSavepointRestore{
                                                  .savepoint_id = savepoint_id,
                                                  .created_watermark = created_watermark,
                                                  .dropped_watermark = dropped_watermark,
                                              },
                                              state->registrations);
        [[maybe_unused]] const Status rel =
            ReleaseVirtualTableTransaction(state->vtab_tx, savepoint_id);
      }
      armed = false;
    }
  }

  void Disarm() noexcept { armed = false; }

  ~StatementVtabSavepointGuard() noexcept { RollbackAndRelease(); }
};

struct VersionedDdlDescriptor {
  bool present = false;
  CatalogVersion required_version{};
  std::uint16_t target_db = kMainDatabaseIndex;
  bool no_op = false;
  bool always_write_main = false;
  bool write_all_extra_writable = false;
};

struct VersionedDdlAcquireOptions {
  std::string_view label{};
  bool check_interrupted_before_tx = false;
  bool ensure_temp_database = false;
  bool begin_extra_when_any_attached = false;
  bool write_all_extra_writable = false;
  bool sync_shadow_tables = false;
  bool allow_downgrade_to_data_statement = false;
};

struct AcquiredDdlTransaction {
  bool downgraded_to_data_statement = false;
  bool no_op = false;
  bool was_autocommit = false;
  BtreeDatabase* target_database = nullptr;
  Pager* target_pager = nullptr;
  TransactionWriter* writer = nullptr;
};

template <typename Statement, typename DescribeFn>
[[nodiscard]] Result<AcquiredDdlTransaction> AcquireVersionedDdlTransaction(
    Statement& stmt, bool already_recompiled, const VersionedDdlAcquireOptions& opts,
    DescribeFn&& describe) {
  static_cast<void>(already_recompiled);
  bool retried_live_cookie = false;
  while (true) {
    VersionedDdlDescriptor desc = describe();
    if (!desc.present) {
      return std::unexpected(
          stmt.Fail(DdlStepInternal(std::string{opts.label} + " execution missing bound command"))
              .error());
    }
    if (!stmt.state->catalog_initialized || stmt.state->catalog == nullptr) {
      if (auto refreshed = stmt.state->RefreshCatalog(); !refreshed.has_value()) {
        return std::unexpected(stmt.Fail(std::move(refreshed.error())).error());
      }
    }
    if (desc.required_version != stmt.state->catalog->version()) {
      if (auto recompiled = stmt.Recompile(); !recompiled.has_value()) {
        return std::unexpected(stmt.Fail(std::move(recompiled.error())).error());
      }
      desc = describe();
      if (!desc.present) {
        if (opts.allow_downgrade_to_data_statement) {
          return AcquiredDdlTransaction{.downgraded_to_data_statement = true};
        }
        return std::unexpected(
            stmt.Fail(DdlStepInternal(std::string{opts.label} + " recompile lost bound command"))
                .error());
      }
    }
    if (opts.check_interrupted_before_tx &&
        stmt.state->interrupted.load(std::memory_order_acquire)) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
      return std::unexpected(
          stmt.Fail(DdlStepError(ErrorCode::Interrupted, "statement execution was interrupted"))
              .error());
    }
    if (opts.ensure_temp_database && !desc.no_op && desc.target_db == kTempDatabaseIndex) {
      if (auto ensured = stmt.state->EnsureTempDatabase(); !ensured.has_value()) {
        return std::unexpected(stmt.Fail(std::move(ensured.error())).error());
      }
    }
    const bool was_autocommit = stmt.state->coordinator.autocommit();
    const bool writes_main =
        desc.always_write_main || (!desc.no_op && desc.target_db == kMainDatabaseIndex);
    if (auto begun = BeginStatementOrFail(
            stmt,
            TransactionStatementOptions{
                .access = writes_main ? StatementAccess::Write : StatementAccess::Read,
                .rollback = StatementRollbackMode::StatementScope,
                .uses_statement_journal = writes_main,
                .read_only = !writes_main,
            });
        !begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    BtreeDatabase* target_database = stmt.state->database;
    Pager* target_pager = stmt.state->pager;
    TransactionWriter* writer = stmt.active_statement->writer();
    const std::optional<std::uint16_t> extra_write_db =
        (!desc.no_op && desc.target_db != kMainDatabaseIndex)
            ? std::optional<std::uint16_t>{desc.target_db}
            : std::nullopt;
    const bool need_extra = extra_write_db.has_value() || (opts.begin_extra_when_any_attached &&
                                                           !stmt.state->attached_dbs.empty());
    if (need_extra) {
      const bool write_all_extra = opts.write_all_extra_writable || desc.write_all_extra_writable;
      if (auto ex = stmt.state->attached_dbs.BeginExtraStatements(
              extra_write_db, extra_write_db.has_value() || write_all_extra,
              StatementRollbackMode::StatementScope, stmt.extra_statements, write_all_extra);
          !ex.has_value()) {
        return std::unexpected(stmt.FailAndRollback(std::move(ex.error())).error());
      }
      if (extra_write_db.has_value()) {
        const AttachedDatabaseSlot* const slot = stmt.state->attached_dbs.FindSlot(*extra_write_db);
        if (slot == nullptr) {
          return std::unexpected(
              stmt.FailAndRollback(DdlStepError(ErrorCode::Generic,
                                                "no such database for " + std::string{opts.label}))
                  .error());
        }
        target_database = slot->database;
        target_pager = slot->pager;
        writer = stmt.extra_statements.WriterFor(*extra_write_db);
      }
    }
    if ((desc.always_write_main || !desc.no_op) && writer == nullptr) {
      return std::unexpected(
          stmt.FailAndRollback(DdlStepInternal(std::string{opts.label} +
                                               " execution requires a transaction writer"))
              .error());
    }
    const std::uint32_t live_cookie =
        stmt.state->pager->header() != nullptr ? stmt.state->pager->header()->schema_cookie() : 0U;
    if (live_cookie != desc.required_version.schema_cookie ||
        stmt.state->attached_dbs.NeedsCatalogReload()) {
      if (auto rolled = stmt.RollbackActiveStatement(ErrorCode::SchemaChanged);
          !rolled.has_value()) {
        return std::unexpected(stmt.Fail(std::move(rolled.error())).error());
      }
      InvalidateCatalog(*stmt.state);
      if (retried_live_cookie) {
        return std::unexpected(
            stmt.Fail(DdlStepError(ErrorCode::SchemaChanged, "database schema has changed"))
                .error());
      }
      if (auto recompiled = stmt.Recompile(); !recompiled.has_value()) {
        return std::unexpected(stmt.Fail(std::move(recompiled.error())).error());
      }
      retried_live_cookie = true;
      if (opts.allow_downgrade_to_data_statement && !describe().present) {
        return AcquiredDdlTransaction{.downgraded_to_data_statement = true};
      }
      continue;
    }
    if (opts.sync_shadow_tables) {
      if (auto synced = SyncShadowTablesIfCurrentSchema(*stmt.state); !synced.has_value()) {
        return std::unexpected(
            FailRollbackCombined(stmt, std::move(synced.error()), "vtab sync rollback").error());
      }
    }
    return AcquiredDdlTransaction{
        .downgraded_to_data_statement = false,
        .no_op = desc.no_op,
        .was_autocommit = was_autocommit,
        .target_database = target_database,
        .target_pager = target_pager,
        .writer = writer,
    };
  }
}

template <typename Statement, typename VisitRowFn>
[[nodiscard]] Status EvaluateScalarExpressionVm(Statement& stmt, VisitRowFn&& visit_value) {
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
    visit_value(stmt.execution->vm.row()[0]);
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

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepAlterTableImpl(Statement& stmt,
                                                   bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled, VersionedDdlAcquireOptions{.label = "ALTER TABLE"}, [&]() {
          return stmt.alter.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.alter->required_catalog_version,
                           .target_db = stmt.alter->database_index,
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
    const Status executed = ExecuteAlterTable(*stmt.alter, alter_ctx);
    if (!executed.has_value()) {
      return FailRollbackCombined(stmt, executed.error(), "ALTER TABLE rollback");
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    InvalidateCatalog(*stmt.state);
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepDropObjectImpl(Statement& stmt,
                                                   bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.drop_object.has_value() && !stmt.drop_object->no_op &&
        stmt.state->catalog != nullptr &&
        stmt.drop_object->required_catalog_version == stmt.state->catalog->version() &&
        (stmt.drop_object->kind == BoundDropObjectKind::Table ||
         stmt.drop_object->kind == BoundDropObjectKind::Index) &&
        (stmt.state->coordinator.statement_active() ||
         stmt.state->attached_dbs.HasAnyActiveStatement())) {
      return stmt.Fail(DdlStepError(ErrorCode::Locked, "database table is locked"));
    }
    auto acquired = AcquireVersionedDdlTransaction(
        stmt, already_recompiled,
        VersionedDdlAcquireOptions{
            .label = "DROP",
            .begin_extra_when_any_attached = stmt.state->foreign_keys,
            .write_all_extra_writable = stmt.state->foreign_keys,
            .sync_shadow_tables = stmt.state->foreign_keys,
        },
        [&]() {
          return stmt.drop_object.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.drop_object->required_catalog_version,
                           .target_db = stmt.drop_object->database_index,
                           .no_op = stmt.drop_object->no_op,
                           .always_write_main =
                               stmt.state->foreign_keys && !stmt.state->read_only,
                       }
                     : VersionedDdlDescriptor{};
        });
    if (!acquired.has_value()) {
      return std::unexpected(std::move(acquired.error()));
    }
    if (stmt.drop_object.has_value() && !acquired->no_op &&
        (stmt.drop_object->kind == BoundDropObjectKind::Table ||
         stmt.drop_object->kind == BoundDropObjectKind::Index)) {
      const std::size_t own_extra_count = stmt.extra_statements.statements.size();
      if (stmt.state->coordinator.active_statement_count() > 1U ||
          stmt.state->attached_dbs.TotalActiveStatementCount() > own_extra_count) {
        return FailRollbackCombined(
            stmt, DdlStepError(ErrorCode::Locked, "database table is locked"), "DROP rollback");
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
    using SessionStateT = std::remove_reference_t<decltype(*stmt.state)>;
    StatementVtabSavepointGuard<SessionStateT> drop_vtab_sp{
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
    auto executed = ExecuteDropObject(*stmt.drop_object, drop_ctx);
    if (!executed.has_value()) {
      const bool was_drop_table =
          stmt.drop_object.has_value() && stmt.drop_object->kind == BoundDropObjectKind::Table;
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
          DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
      stmt.state->ResetTransactionForeignKeyState(true);
      stmt.state->changes = 0;
      return rolled;
    }
    stmt.pending_changes = executed->fk_delete_changes;
    stmt.pending_deferred_fk = executed->delta_deferred_fk;
    stmt.pending_deferred_imm_fk = executed->delta_deferred_imm_fk;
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
          });
        }
      }
      InvalidateCatalog(*stmt.state);
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepReindexImpl(Statement& stmt, bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(stmt, already_recompiled,
                                                   VersionedDdlAcquireOptions{
                                                       .label = "REINDEX",
                                                       .begin_extra_when_any_attached = true,
                                                       .write_all_extra_writable = true,
                                                   },
                                                   [&]() {
                                                     return stmt.reindex.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.reindex->required_catalog_version,
                           .no_op = stmt.reindex->indexes.empty(),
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
    auto executed = ExecuteReindex(*stmt.reindex, ctx);
    if (!executed.has_value()) {
      return FailRollbackCombined(stmt, std::move(executed.error()), "REINDEX rollback");
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepCreateVirtualTableImpl(Statement& stmt,
                                                           bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(stmt, already_recompiled,
                                                   VersionedDdlAcquireOptions{
                                                       .label = "CREATE VIRTUAL TABLE",
                                                       .check_interrupted_before_tx = true,
                                                   },
                                                   [&]() {
                                                     return stmt.create_vtab.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.create_vtab->required_catalog_version,
                           .no_op = stmt.create_vtab->no_op,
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
        *stmt.create_vtab, CreateVirtualTableContext{
                               .pager = stmt.state->pager,
                               .database = stmt.state->database,
                               .writer = acquired->writer,
                               .schema_format = fmt,
                               .mutation_generation = stmt.state->mutation_generation,
                               .catalog = stmt.state->catalog,
                               .registrations = &stmt.state->registrations,
                           });
    if (!created.has_value()) {
      return FailRollbackCombined(stmt, std::move(created.error()),
                                  "CREATE VIRTUAL TABLE rollback");
    }
    const std::string created_name = stmt.create_vtab->table_name;
    const std::string created_module = stmt.create_vtab->module_name;
    const std::vector<std::string> created_args = stmt.create_vtab->module_arguments;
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
      });
    }
    if (!acquired->no_op) {
      InvalidateCatalog(*stmt.state);
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepVirtualTableMutationImpl(Statement& stmt,
                                                             bool already_recompiled = false) {
  return WithDdlOomGuard(
      stmt,
      [&]() -> Result<WriteStep> {
        auto acquired = AcquireVersionedDdlTransaction(stmt, already_recompiled,
                                                       VersionedDdlAcquireOptions{
                                                           .label = "virtual table mutation",
                                                           .check_interrupted_before_tx = true,
                                                           .begin_extra_when_any_attached = true,
                                                           .sync_shadow_tables = true,
                                                       },
                                                       [&]() {
                                                         return stmt.vtab_mutation != nullptr
                         ? VersionedDdlDescriptor{
                               .present = true,
                               .required_version = stmt.vtab_mutation->required_catalog_version,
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
            *stmt.vtab_mutation, stmt.vtab_parameters,
            VirtualTableMutationContext{
                .database = stmt.state->database,
                .writer = acquired->writer,
                .schema_format = current_schema_format,
                .catalog = stmt.state->catalog,
                .catalog_generation = stmt.state->catalog_generation,
                .temporary_storage = &stmt.state->temporary_storage,
                .interrupted = &stmt.state->interrupted,
                .registrations = reg_snap.get(),
                .extra_databases = stmt.extra_statements.vm_views,
                .tx_state = &stmt.state->vtab_tx,
                .authorizer = &stmt.state->authorizer,
                .limits = &stmt.state->limits,
                .vm_limits = stmt.state->limits.vm_limits(),
                .reverse_unordered_selects = stmt.state->reverse_unordered_selects,
            },
            &partial_on_fail);
        if (!executed.has_value()) {
          if (stmt.vtab_mutation->conflict_action == ConflictAction::Fail &&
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
                      .mutation_generation = stmt.state->mutation_generation,
                  },
                  stmt.state->vtab_tx.touched);
              CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
            }
            return stmt.Fail(std::move(executed.error()));
          }
          const std::optional<StatementRollbackMode> mode_override =
              (stmt.vtab_mutation->conflict_action == ConflictAction::Rollback &&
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
                  .mutation_generation = stmt.state->mutation_generation,
              },
              stmt.state->vtab_tx.touched);
          CommitVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
        }
        stmt.lifecycle = decltype(stmt.lifecycle)::Done;
        return WriteStep::Done;
      },
      [&]() noexcept {
        if (stmt.state != nullptr && stmt.state->coordinator.autocommit()) {
          RollbackVirtualTableTransaction(stmt.state->vtab_tx, stmt.state->registrations);
        }
      });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepCreateTableAsSelectImpl(Statement& stmt,
                                                            bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(stmt, already_recompiled,
                                                   VersionedDdlAcquireOptions{
                                                       .label = "CREATE TABLE AS SELECT",
                                                       .ensure_temp_database = true,
                                                       .begin_extra_when_any_attached = true,
                                                       .sync_shadow_tables = true,
                                                   },
                                                   [&]() {
                                                     return stmt.ctas.has_value()
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.ctas->required_catalog_version,
                           .target_db = stmt.ctas->database_index,
                           .no_op = stmt.ctas->no_op,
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
        *stmt.ctas, stmt.execution != nullptr ? &stmt.execution->vm : nullptr, ctas_ctx);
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
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepTriggeredImpl(Statement& stmt,
                                                  bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    auto acquired = AcquireVersionedDdlTransaction(stmt, already_recompiled,
                                                   VersionedDdlAcquireOptions{
                                                       .label = "triggered write",
                                                       .begin_extra_when_any_attached = true,
                                                       .sync_shadow_tables = true,
                                                       .allow_downgrade_to_data_statement = true,
                                                   },
                                                   [&]() {
                                                     const bool trig_active =
                                                         stmt.state->catalog != nullptr &&
                                                         !stmt.state->catalog->triggers().empty();
                                                     return stmt.triggered != nullptr
                     ? VersionedDdlDescriptor{
                           .present = true,
                           .required_version = stmt.triggered->required_catalog_version,
                           .target_db = stmt.triggered->target_database_index,
                           .always_write_main =
                               stmt.triggered->target_database_index == kMainDatabaseIndex ||
                               (trig_active && !stmt.state->read_only),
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
        .authorizer = &stmt.state->authorizer,
        .limits = &stmt.state->limits,
        .update_hook = &stmt.state->tx_hooks.update_hook,
        .vm_limits = stmt.state->limits.vm_limits(),
        .vtab_tx_state = &stmt.state->vtab_tx,
    };
    using SessionStateT = std::remove_reference_t<decltype(*stmt.state)>;
    StatementVtabSavepointGuard<SessionStateT> stmt_vtab_sp{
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
          if (stmt.state->coordinator.autocommit() && !stmt.HasOtherActiveWriteStatements() &&
              (next_deferred + next_deferred_imm) != 0) {
            stmt_vtab_sp.Disarm();
            auto rolled = stmt.FailAndRollback(
                DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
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
          DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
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
      stmt.success_pending = true;
      stmt.returning_rows = std::move(outcome->returning_rows);
      stmt.returning_row_index = 0U;
      stmt.lifecycle = decltype(stmt.lifecycle)::Row;
      return WriteStep::Row;
    }
    stmt.success_pending = true;
    auto completed = stmt.CompletePendingSuccess();
    if (!completed.has_value()) {
      stmt_vtab_sp.RollbackAndRelease();
      return stmt.Fail(std::move(completed.error()));
    }
    stmt_vtab_sp.Release();
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepPragmaHeaderWriteImpl(Statement& stmt) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (!stmt.pragma.has_value()) {
      return stmt.Fail(DdlStepInternal("PRAGMA header write missing bound command"));
    }
    if (stmt.state->interrupted.load(std::memory_order_acquire)) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
      return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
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
      InvalidateCatalog(*stmt.state);
    }
    if (!completed.has_value()) {
      return stmt.Fail(std::move(completed.error()));
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepTempSchemaDdlImpl(Statement& stmt,
                                                      bool already_recompiled = false) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (!stmt.temp_ddl.has_value()) {
      return stmt.Fail(DdlStepInternal("TEMP schema DDL execution missing bound command"));
    }
    if (stmt.state->interrupted.load(std::memory_order_acquire)) {
      if (!stmt.state->coordinator.statement_active() &&
          !stmt.state->attached_dbs.HasAnyActiveStatement()) {
        stmt.state->interrupted.store(false, std::memory_order_release);
      }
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
      InvalidateCatalog(*stmt.state);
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
  });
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
            return std::unexpected(DdlStepError(
                ErrorCode::Busy, "cannot commit transaction - SQL statements in progress"));
          }
          if (!stmt.state->coordinator.autocommit() &&
              (stmt.state->deferred_fk_violations + stmt.state->deferred_imm_fk_violations) != 0) {
            return std::unexpected(
                DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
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
              ++stmt.state->blob_invalidation_generation;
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
            return std::unexpected(DdlStepError(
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
          if (stmt.state->coordinator.active_write_statement_count() > 0U ||
              stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
            return std::unexpected(DdlStepError(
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
                DdlStepError(ErrorCode::Constraint, "FOREIGN KEY constraint failed"));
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
            ++stmt.state->mutation_generation;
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
      *stmt.transaction);
  if (!status.has_value()) {
    return std::unexpected(stmt.FormatTransactionError(std::move(status.error())));
  }
  return {};
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepAttachDetachImpl(Statement& stmt) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (!stmt.attach_detach.has_value()) {
      return stmt.Fail(DdlStepInternal("ATTACH/DETACH execution missing command"));
    }
    const AttachDetachCommand& cmd = *stmt.attach_detach;
    if (!stmt.state->coordinator.autocommit()) {
      return stmt.Fail(DdlStepError(ErrorCode::Generic,
                                    cmd.is_attach ? "cannot ATTACH database within transaction"
                                                  : "cannot DETACH database within transaction"));
    }
    if (cmd.is_attach) {
      if (stmt.state->coordinator.active_write_statement_count() > 0U ||
          stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
        return stmt.Fail(DdlStepError(ErrorCode::Locked, "database is locked"));
      }
    } else if (stmt.state->coordinator.statement_active() ||
               stmt.state->attached_dbs.HasAnyActiveStatement()) {
      return stmt.Fail(
          DdlStepError(ErrorCode::Locked, "database " + cmd.schema_name + " is locked"));
    }
    if (cmd.is_attach) {
      std::string file_path;
      if (cmd.literal_path.has_value()) {
        file_path = *cmd.literal_path;
      } else if (stmt.execution != nullptr) {
        auto evaluated = EvaluateScalarExpressionVm(stmt, [&](const SqlValue& val) {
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
        });
        if (!evaluated.has_value()) {
          return stmt.Fail(std::move(evaluated.error()));
        }
        if (!stmt.state->coordinator.autocommit()) {
          return stmt.Fail(
              DdlStepError(ErrorCode::Generic, "cannot ATTACH database within transaction"));
        }
        if (stmt.state->coordinator.active_write_statement_count() > 0U ||
            stmt.state->attached_dbs.HasAnyActiveWriteStatement()) {
          return stmt.Fail(DdlStepError(ErrorCode::Locked, "database is locked"));
        }
      }
      const int attach_limit = stmt.state->limits.Get(WriteSession::LimitId::Attached);
      if (attach_limit >= 0 &&
          stmt.state->attached_dbs.attached_count() >= static_cast<std::size_t>(attach_limit)) {
        return stmt.Fail(DdlStepError(ErrorCode::Generic, "too many attached databases - max " +
                                                              std::to_string(attach_limit)));
      }
      if (auto attached =
              stmt.state->attached_dbs.Attach(file_path, cmd.schema_name, &stmt.state->interrupted);
          !attached.has_value()) {
        return stmt.Fail(std::move(attached.error()));
      }
      InvalidateCatalog(*stmt.state);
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
      InvalidateCatalog(*stmt.state);
      stmt.state->prepared_cache.Clear();
    }
    stmt.lifecycle = decltype(stmt.lifecycle)::Done;
    return WriteStep::Done;
  });
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepVacuumImpl(Statement& stmt) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (!stmt.vacuum.has_value()) {
      return stmt.Fail(DdlStepInternal("VACUUM execution missing command"));
    }
    const VacuumCommand& cmd = *stmt.vacuum;
    if (!stmt.state->coordinator.autocommit()) {
      return stmt.Fail(DdlStepError(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
    }
    if (stmt.state->coordinator.statement_active() ||
        stmt.state->attached_dbs.HasAnyActiveStatement()) {
      return stmt.Fail(
          DdlStepError(ErrorCode::Generic, "cannot VACUUM - SQL statements in progress"));
    }
    std::string into_path;
    if (cmd.has_into) {
      if (cmd.into_literal_path.has_value()) {
        into_path = *cmd.into_literal_path;
      } else if (stmt.execution != nullptr) {
        bool valid_text = false;
        auto evaluated = EvaluateScalarExpressionVm(stmt, [&](const SqlValue& val) {
          if (const auto tv = val.text_value(); tv.has_value()) {
            into_path.assign(tv->bytes());
            valid_text = true;
          }
        });
        if (!evaluated.has_value()) {
          return stmt.Fail(std::move(evaluated.error()));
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
        return stmt.Fail(
            DdlStepError(ErrorCode::Generic, "cannot VACUUM from within a transaction"));
      }
      if (vac_ctx.source_coordinator->statement_active()) {
        return stmt.Fail(
            DdlStepError(ErrorCode::Generic, "cannot VACUUM - SQL statements in progress"));
      }
    }

    if (auto st = ExecuteVacuum(vac_ctx, cmd.has_into, into_path); !st.has_value()) {
      return stmt.Fail(std::move(st.error()));
    }
    if (!cmd.has_into) {
      ++stmt.state->catalog_generation;
      InvalidateCatalog(*stmt.state);
      ++stmt.state->mutation_generation;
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
  });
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
      !stmt.state->tx_hooks.has_any_tx_hook() && stmt.active_fast_statement.has_value() &&
      !stmt.pending_deferred_fk.has_value() && !stmt.pending_deferred_imm_fk.has_value() &&
      !stmt.state->coordinator.pending_completion().has_value() &&
      stmt.state->coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
    if (stmt.execution->program->mutation_result().publishes_changes) {
      const std::uint64_t ch = stmt.execution->vm.change_count();
      stmt.state->changes = ch;
      stmt.state->total_changes += ch;
      ++stmt.state->mutation_generation;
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
    if (stmt.refreshes_catalog &&
        stmt.state->coordinator.pending_completion() != TransactionCompletionKind::Commit) {
      InvalidateCatalog(*stmt.state);
    }
    return stmt.Fail(std::move(completed.error()));
  }
  stmt.lifecycle = State::Done;
  return WriteStep::Done;
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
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
  return FinishSteppedExecutionImpl(stmt, std::move(stepped));
} catch (const std::bad_alloc&) {
  return std::unexpected(stmt.FailForOutOfMemory(true));
} catch (const std::length_error&) {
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
    if (stmt.active_fast_statement.has_value()) {
      if (!state.coordinator.TrySucceedStatementFast(stmt.active_fast_statement->token)) {
        [[maybe_unused]] const Status finished =
            state.coordinator.SucceedFastStatement(stmt.active_fast_statement->token);
      }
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
