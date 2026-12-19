#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_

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

template <typename Statement>
[[nodiscard]] Result<AcquiredDdlTransaction> AcquireVersionedDdlTransaction(
    Statement& stmt, bool already_recompiled, const VersionedDdlAcquireOptions& opts,
    VersionedDdlDescriptor (*describe)(const Statement&)) {
  static_cast<void>(already_recompiled);
  bool retried_live_cookie = false;
  while (true) {
    VersionedDdlDescriptor desc = describe(stmt);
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
      desc = describe(stmt);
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
      if (opts.allow_downgrade_to_data_statement && !describe(stmt).present) {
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

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_DDL_HELPERS_HPP_
