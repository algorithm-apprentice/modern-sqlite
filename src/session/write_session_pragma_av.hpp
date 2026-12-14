#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_AV_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_AV_HPP_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "write_session_ddl_steps.hpp"

namespace modern_sqlite::session_detail {

[[nodiscard]] inline std::optional<AutoVacuumMode> ParseAutoVacuumModeArg(
    const BoundPragma& pragma) noexcept {
  if (pragma.text_value.has_value()) {
    const std::string_view sv = *pragma.text_value;
    if (CatalogNamesEqual(sv, "none")) {
      return AutoVacuumMode::None;
    }
    if (CatalogNamesEqual(sv, "full")) {
      return AutoVacuumMode::Full;
    }
    if (CatalogNamesEqual(sv, "incremental")) {
      return AutoVacuumMode::Incremental;
    }
  }
  if (pragma.int_value.has_value()) {
    if (*pragma.int_value == 0) {
      return AutoVacuumMode::None;
    }
    if (*pragma.int_value == 1) {
      return AutoVacuumMode::Full;
    }
    if (*pragma.int_value == 2) {
      return AutoVacuumMode::Incremental;
    }
  }
  return std::nullopt;
}

template <typename Statement>
[[nodiscard]] Result<WriteStep> StepPragmaAutoVacuumWriteImpl(Statement& stmt) {
  return WithDdlOomGuard(stmt, [&]() -> Result<WriteStep> {
    if (stmt.cold == nullptr || !stmt.cold->pragma.has_value()) {
      return stmt.Fail(DdlStepInternal("auto_vacuum PRAGMA missing bound command"));
    }
    const BoundPragma& pragma = *stmt.cold->pragma;
    if (stmt.state->interrupted.load(std::memory_order_acquire)) {
      return stmt.Fail(DdlStepError(ErrorCode::Interrupted, "PRAGMA execution was interrupted"));
    }

    Pager* target_pager = stmt.state->pager;
    TransactionCoordinator* target_coordinator = &stmt.state->coordinator;
    bool target_read_only = stmt.state->read_only;
    bool target_is_main = true;
    bool target_is_temp_unopened = false;
    if (pragma.schema_qualified) {
      if (pragma.attached_schema_name.has_value()) {
        auto resolved = stmt.state->ResolveTargetSchema(*pragma.attached_schema_name);
        if (!resolved.has_value()) {
          stmt.lifecycle = decltype(stmt.lifecycle)::Done;
          return WriteStep::Done;
        }
        target_pager = resolved->pager;
        target_coordinator = resolved->coordinator;
        target_read_only = resolved->read_only;
        target_is_main = resolved->is_main;
      } else if (pragma.schema_scope.has_value() && *pragma.schema_scope == SchemaScope::Temp) {
        target_is_main = false;
        if (AttachedDatabaseSlot* const slot =
                stmt.state->attached_dbs.FindSlot(kTempDatabaseIndex);
            slot != nullptr) {
          target_pager = slot->pager;
          target_coordinator = &slot->coordinator;
          target_read_only = slot->read_only;
        } else {
          target_is_temp_unopened = true;
        }
      }
    }

    struct ScopedTxGuard final {
      std::optional<TransactionStatement> tx{};
      bool armed = false;
      ~ScopedTxGuard() noexcept {
        if (armed && tx.has_value() && tx->valid()) {
          try {
            [[maybe_unused]] const Status rb = tx->Rollback(ErrorCode::OutOfMemory);
          } catch (...) {
            armed = false;
          }
        }
      }
      ScopedTxGuard() = default;
      ScopedTxGuard(const ScopedTxGuard&) = delete;
      ScopedTxGuard& operator=(const ScopedTxGuard&) = delete;
    };

    const auto probe_mode_and_pages = [&](std::uint32_t& pages_out,
                                          AutoVacuumMode& mode_out) -> Status {
      if (target_is_temp_unopened) {
        pages_out = 0U;
        mode_out = AutoVacuumMode::None;
        return {};
      }
      if (!target_coordinator->statement_active()) {
        auto read_stmt = target_coordinator->BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Read,
            .read_only = true,
        });
        if (!read_stmt.has_value()) {
          return std::unexpected(std::move(read_stmt.error()));
        }
        ScopedTxGuard guard;
        guard.tx.emplace(std::move(*read_stmt));
        guard.armed = true;
        pages_out = target_pager->page_count();
        mode_out = target_coordinator->effective_auto_vacuum_mode();
        guard.armed = false;
        return guard.tx->Succeed();
      }
      pages_out = target_pager->page_count();
      mode_out = target_coordinator->effective_auto_vacuum_mode();
      return {};
    };

    const auto run_target_write = [&](auto&& fn) -> Result<WriteStep> {
      if (target_read_only) {
        return stmt.Fail(DdlStepError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
      }
      if (target_is_main) {
        auto begun =
            BeginStatementOrFail(stmt, TransactionStatementOptions{
                                           .access = StatementAccess::Write,
                                           .rollback = StatementRollbackMode::StatementScope,
                                           .uses_statement_journal = true,
                                           .read_only = false,
                                       });
        if (!begun.has_value()) {
          return std::unexpected(std::move(begun.error()));
        }
        TransactionWriter* const writer = stmt.active_statement->writer();
        if (writer == nullptr) {
          return stmt.FailAndRollback(
              DdlStepInternal("PRAGMA write requires a transaction writer"));
        }
        if (auto st = fn(*writer); !st.has_value()) {
          return stmt.FailAndRollback(std::move(st.error()));
        }
        stmt.success_pending = true;
        if (auto completed = stmt.CompletePendingSuccess(); !completed.has_value()) {
          return stmt.Fail(std::move(completed.error()));
        }
        stmt.lifecycle = decltype(stmt.lifecycle)::Done;
        return WriteStep::Done;
      }
      auto write_stmt = target_coordinator->BeginStatement(TransactionStatementOptions{
          .access = StatementAccess::Write,
          .rollback = StatementRollbackMode::StatementScope,
          .uses_statement_journal = true,
          .read_only = false,
      });
      if (!write_stmt.has_value()) {
        return stmt.Fail(std::move(write_stmt.error()));
      }
      ScopedTxGuard guard;
      guard.tx.emplace(std::move(*write_stmt));
      guard.armed = true;
      TransactionWriter* const writer = guard.tx->writer();
      if (writer == nullptr) {
        guard.armed = false;
        [[maybe_unused]] const Status rb = guard.tx->Rollback(ErrorCode::Internal);
        return stmt.Fail(DdlStepInternal("PRAGMA write requires a transaction writer"));
      }
      if (auto st = fn(*writer); !st.has_value()) {
        guard.armed = false;
        [[maybe_unused]] const Status rb = guard.tx->Rollback(st.error().code());
        return stmt.Fail(std::move(st.error()));
      }
      guard.armed = false;
      if (auto done = guard.tx->Succeed(); !done.has_value()) {
        return stmt.Fail(std::move(done.error()));
      }
      stmt.lifecycle = decltype(stmt.lifecycle)::Done;
      return WriteStep::Done;
    };

    if (pragma.kind == BoundPragmaKind::AutoVacuum) {
      const std::optional<AutoVacuumMode> requested = ParseAutoVacuumModeArg(pragma);
      if (!requested.has_value() || target_is_temp_unopened) {
        stmt.lifecycle = decltype(stmt.lifecycle)::Done;
        return WriteStep::Done;
      }
      std::uint32_t pages = 0U;
      AutoVacuumMode current = AutoVacuumMode::None;
      if (auto probed = probe_mode_and_pages(pages, current); !probed.has_value()) {
        return stmt.Fail(std::move(probed.error()));
      }
      if (pages > 0U && current != AutoVacuumMode::None && *requested != AutoVacuumMode::None &&
          current != *requested) {
        const std::uint32_t flag = *requested == AutoVacuumMode::Incremental ? 1U : 0U;
        auto res = run_target_write(
            [flag](TransactionWriter& writer) { return writer.SetIncrementalVacuumFlag(flag); });
        if (!res.has_value()) {
          return res;
        }
      }
      target_coordinator->SetPendingAutoVacuumMode(*requested);
      stmt.lifecycle = decltype(stmt.lifecycle)::Done;
      return WriteStep::Done;
    }

    // BoundPragmaKind::IncrementalVacuum
    std::uint32_t pages = 0U;
    AutoVacuumMode current = AutoVacuumMode::None;
    if (auto probed = probe_mode_and_pages(pages, current); !probed.has_value()) {
      return stmt.Fail(std::move(probed.error()));
    }
    if (pages <= 1U || current != AutoVacuumMode::Incremental) {
      stmt.lifecycle = decltype(stmt.lifecycle)::Done;
      return WriteStep::Done;
    }
    std::uint32_t max_pages = 0U;
    if (pragma.has_argument && pragma.int_value.has_value()) {
      if (*pragma.int_value < 0) {
        max_pages = 1U;
      } else if (*pragma.int_value > 0) {
        max_pages = static_cast<std::uint32_t>(std::min<std::int64_t>(
            *pragma.int_value,
            static_cast<std::int64_t>((std::numeric_limits<std::uint32_t>::max)())));
      }
    }
    return run_target_write([max_pages](TransactionWriter& writer) -> Status {
      auto res = writer.RunIncrementalVacuum(max_pages);
      return res.has_value() ? Status{} : Status{std::unexpected(std::move(res.error()))};
    });
  });
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_PRAGMA_AV_HPP_
