#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "transaction_coordinator_internal.hpp"

namespace modern_sqlite {

using transaction_detail::CombineErrors;

namespace transaction_detail {

bool CoordinatorState::TryBeginFastReadStatement(TransactionStatementOptions options,
                                                 std::uint64_t& token_out,
                                                 bool require_reusable_stmt,
                                                 std::optional<Error>* error_out) noexcept {
  if (terminal_phase_ != TerminalPhase::None || HasAnyActiveStatement() ||
      options.access != StatementAccess::Read ||
      options.rollback != StatementRollbackMode::StatementScope ||
      next_statement_token_ == std::numeric_limits<std::uint64_t>::max() ||
      (require_reusable_stmt && reusable_statement_ == nullptr)) {
    return false;
  }
  const bool implicit = transaction_state_ == TransactionState::Autocommit;
  if (pager_->state() == PagerState::Open) {
    if (!pager_->TryBeginExclusiveMemoryRead() && !pager_->TryBeginFastWalRead()) {
      if (error_out == nullptr || pager_->has_busy_handler()) {
        return false;
      }
      try {
        auto begun = pager_->BeginRead();
        if (!begun.has_value()) {
          *error_out = FailStatementSetup(options, std::move(begun.error()));
          return false;
        }
      } catch (const std::bad_alloc&) {
        try {
          *error_out = FailStatementSetup(options, Error::OutOfMemory());
        } catch (const std::bad_alloc&) {
          *error_out = Error::OutOfMemory();
        } catch (const std::length_error&) {
          *error_out = Error::OutOfMemory();
        }
        return false;
      } catch (const std::length_error&) {
        try {
          *error_out = FailStatementSetup(options, Error::OutOfMemory());
        } catch (const std::bad_alloc&) {
          *error_out = Error::OutOfMemory();
        } catch (const std::length_error&) {
          *error_out = Error::OutOfMemory();
        }
        return false;
      }
    }
    ++counters_.pager_read_begins;
  }
  ++next_statement_token_;
  token_out = next_statement_token_;
  options.uses_statement_journal = false;
  primary_active_ = ActiveStatement{
      .token = token_out,
      .options = options,
      .implicit = implicit,
      .epoch_ended = false,
      .writer_epoch = 0U,
      .savepoint = std::nullopt,
  };
  ++active_read_count_;
  return true;
}

bool CoordinatorState::TryBeginFastExplicitWriteToken(TransactionStatementOptions options,
                                                      std::uint64_t& token_out,
                                                      TransactionWriter*& writer_out) noexcept {
  if (terminal_phase_ != TerminalPhase::None || HasAnyActiveStatement() ||
      options.access != StatementAccess::Write || options.read_only ||
      (options.rollback != StatementRollbackMode::StatementScope &&
       options.rollback != StatementRollbackMode::TransactionScope) ||
      options.uses_statement_journal || transaction_state_ == TransactionState::Autocommit ||
      !pager_->writable() || !pager_->in_write_transaction() || !savepoints_.empty() ||
      !writer_.has_value() || next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
    return false;
  }
  std::uint64_t writer_epoch = 0U;
  if (!writer_->TryBeginManagedStatementFast(writer_epoch)) {
    return false;
  }
  ++next_statement_token_;
  token_out = next_statement_token_;
  fast_writer_.token_ = token_out;
  writer_out = &fast_writer_;
  primary_active_ = ActiveStatement{
      .token = token_out,
      .options = options,
      .implicit = false,
      .epoch_ended = false,
      .writer_epoch = writer_epoch,
      .savepoint = std::nullopt,
  };
  ++active_write_count_;
  database_->NoteExternalMutation();
  return true;
}

bool CoordinatorState::TrySucceedFastStatement(std::uint64_t token,
                                               std::optional<Error>* error_out) noexcept {
  if (!primary_active_.has_value() || !extra_active_.empty() || primary_active_->token != token ||
      terminal_phase_ != TerminalPhase::None) {
    return false;
  }
  if (primary_active_->options.access == StatementAccess::Read) {
    if (!autocommit()) {
      primary_active_.reset();
      --active_read_count_;
      return true;
    }
    if (!pager_->TryEndExclusiveMemoryRead() && !pager_->TryEndFastWalRead()) {
      if (error_out == nullptr) {
        return false;
      }
      try {
        auto ended = pager_->EndRead();
        if (!ended.has_value()) {
          *error_out = std::move(ended.error());
          return false;
        }
      } catch (const std::bad_alloc&) {
        *error_out = Error::OutOfMemory();
        return false;
      } catch (const std::length_error&) {
        *error_out = Error::OutOfMemory();
        return false;
      }
    }
    primary_active_.reset();
    --active_read_count_;
    return true;
  }
  if (autocommit() || primary_active_->savepoint.has_value() ||
      pager_->write_failure_code().has_value()) {
    return false;
  }
  EndWriterEpoch(*primary_active_);
  primary_active_.reset();
  --active_write_count_;
  return true;
}

bool CoordinatorState::TryBeginFastExplicitWriteStatement(
    TransactionStatementOptions options, std::uint64_t& token_out,
    std::unique_ptr<TransactionWriter>& writer_out) noexcept {
  if (terminal_phase_ != TerminalPhase::None || HasAnyActiveStatement() ||
      options.access != StatementAccess::Write || options.read_only ||
      (options.rollback != StatementRollbackMode::StatementScope &&
       options.rollback != StatementRollbackMode::TransactionScope) ||
      options.uses_statement_journal || transaction_state_ == TransactionState::Autocommit ||
      !pager_->writable() || !pager_->in_write_transaction() || !savepoints_.empty() ||
      !writer_.has_value() || reusable_statement_ == nullptr || reusable_writer_ == nullptr ||
      next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
    return false;
  }
  std::uint64_t writer_epoch = 0U;
  if (!writer_->TryBeginManagedStatementFast(writer_epoch)) {
    return false;
  }
  ++next_statement_token_;
  token_out = next_statement_token_;
  writer_out = std::move(reusable_writer_);
  writer_out->token_ = token_out;
  primary_active_ = ActiveStatement{
      .token = token_out,
      .options = options,
      .implicit = false,
      .epoch_ended = false,
      .writer_epoch = writer_epoch,
      .savepoint = std::nullopt,
  };
  ++active_write_count_;
  database_->NoteExternalMutation();
  return true;
}

Result<std::uint64_t> CoordinatorState::ReserveStatementToken(TransactionStatementOptions options) {
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(Error::Misuse("transaction cleanup must finish before a new statement"));
  }
  if (options.access == StatementAccess::Write && !pager_->writable()) {
    return std::unexpected(
        Error::Make(ErrorCode::ReadOnly, "attempt to write a readonly database"));
  }
  switch (options.access) {
    case StatementAccess::Read:
    case StatementAccess::Write:
      break;
    default:
      return std::unexpected(Error::Misuse("statement access mode is invalid"));
  }
  switch (options.rollback) {
    case StatementRollbackMode::TransactionScope:
    case StatementRollbackMode::StatementScope:
      break;
    default:
      return std::unexpected(Error::Misuse("statement rollback mode is invalid"));
  }
  if (options.access == StatementAccess::Read &&
      options.rollback == StatementRollbackMode::TransactionScope) {
    return std::unexpected(Error::Misuse("read statements cannot request transaction rollback"));
  }
  if (options.access == StatementAccess::Write && options.read_only) {
    return std::unexpected(Error::Misuse("read-only statements cannot request write access"));
  }
  if (next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(Error::TooLarge("transaction statement generation is exhausted"));
  }
  ++next_statement_token_;
  return next_statement_token_;
}

Result<std::unique_ptr<TransactionWriter>> CoordinatorState::CreateWriterCapability(
    std::uint64_t token) {
  if (reusable_writer_ != nullptr) {
    std::unique_ptr<TransactionWriter> reused = std::move(reusable_writer_);
    reused->token_ = token;
    return reused;
  }
  try {
    return std::unique_ptr<TransactionWriter>{new TransactionWriter{*this, token}};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void CoordinatorState::RecycleWriter(std::unique_ptr<TransactionWriter> writer) noexcept {
  if (writer != nullptr && reusable_writer_ == nullptr) {
    writer->token_ = 0U;
    reusable_writer_ = std::move(writer);
  }
}

Error CoordinatorState::FailStatementSetup(TransactionStatementOptions options, Error error) {
  const ErrorCode cause = error.code();
  const bool resource_error = cause == ErrorCode::OutOfMemory || cause == ErrorCode::Full;
  const bool full_rollback =
      cause == ErrorCode::Io || (cause == ErrorCode::Interrupted && !options.read_only) ||
      (resource_error && (options.access == StatementAccess::Read ||
                          options.rollback == StatementRollbackMode::TransactionScope ||
                          !options.uses_statement_journal));
  const bool only_autocommit_readers = autocommit() && active_write_count_ == 0U &&
                                       !pager_->in_write_transaction() && active_read_count_ > 0U;
  if (full_rollback && active_write_count_ == 0U && !only_autocommit_readers &&
      terminal_phase_ == TerminalPhase::None &&
      (!autocommit() || pager_->state() != PagerState::Open)) {
    const auto trip_mode = StatementTripMode(options, autocommit(), cause);
    auto failed = AutomaticFullRollback(std::move(error), trip_mode);
    if (failed.has_value()) {
      std::terminate();
    }
    return std::move(failed.error());
  }
  return error;
}

Status CoordinatorState::BeginStatement(TransactionStatementOptions options, std::uint64_t token) {
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(Error::Misuse("transaction cleanup must finish before a new statement"));
  }
  if (primary_active_.has_value()) {
    extra_active_.reserve(extra_active_.size() + 1U);
  }
  const bool implicit = transaction_state_ == TransactionState::Autocommit;
  const bool began_read = pager_->state() == PagerState::Open;

  if (options.access == StatementAccess::Read) {
    if (began_read) {
      if (!pager_->TryBeginExclusiveMemoryRead()) {
        auto read = pager_->BeginRead();
        if (!read.has_value()) {
          return read;
        }
      }
      ++counters_.pager_read_begins;
    }
    options.uses_statement_journal = false;
    AddActiveStatementReserved(ActiveStatement{
        .token = token,
        .options = options,
        .implicit = implicit,
        .epoch_ended = false,
        .writer_epoch = 0U,
        .savepoint = std::nullopt,
    });
    return {};
  }

  const bool had_active_writers = active_write_count_ > 0U;
  const bool started_new_write_from_reader = !began_read && !pager_->in_write_transaction();
  if (began_read) {
    auto begun = BeginFreshWriteTransaction(false, concurrent_transaction_);
    if (!begun.has_value()) {
      return begun;
    }
  } else if (started_new_write_from_reader) {
    // Explicit DEFERRED/CONCURRENT transaction or active autocommit read statement holding
    // SHARED: do not drop SHARED or wait on busy handler to avoid an upgrade deadlock.
    auto write = concurrent_transaction_ ? pager_->BeginConcurrentWrite() : pager_->BeginWrite();
    if (!write.has_value()) {
      return write;
    }
    ++counters_.pager_write_begins;
  }
  auto materialized = MaterializeSavepoints();
  if (!materialized.has_value()) {
    return materialized;
  }

  std::optional<JournalSavepointId> statement_savepoint;
  const bool need_statement_savepoint = options.rollback == StatementRollbackMode::StatementScope &&
                                        options.uses_statement_journal &&
                                        (!implicit || had_active_writers);
  if (need_statement_savepoint) {
    statement_savepoints_.reserve(statement_savepoints_.size() + 1U);
    auto created = CreatePagerSavepointSafely();
    if (!created.has_value()) {
      if (created.error().code() == ErrorCode::OutOfMemory) {
        return std::unexpected(std::move(created.error()));
      }
      return AutomaticFullRollback(std::move(created.error()), CursorAbortMode());
    }
    ++counters_.pager_savepoint_creates;
    statement_savepoint = *created;
  }

  const auto rollback_partial_write_setup = [&](Error primary) -> Status {
    if (statement_savepoint.has_value()) {
      auto released = pager_->ReleaseSavepoint(*statement_savepoint);
      if (!released.has_value()) {
        primary = CombineErrors(primary, released.error(), "statement savepoint cleanup");
        return AutomaticFullRollback(std::move(primary), CursorAbortMode());
      }
      ++counters_.pager_savepoint_releases;
      return std::unexpected(std::move(primary));
    }
    if (implicit && !had_active_writers) {
      const auto trip_mode = StatementTripMode(options, implicit, primary.code());
      return AutomaticFullRollback(std::move(primary), trip_mode);
    }
    return std::unexpected(std::move(primary));
  };

  if (!writer_.has_value()) {
    auto opened = BtreeWriteSession::OpenManaged(*database_);
    if (!opened.has_value()) {
      return rollback_partial_write_setup(std::move(opened.error()));
    }
    writer_ = std::move(*opened);
    ++counters_.btree_writer_opens;
  }
  auto epoch = writer_->BeginManagedStatement();
  if (!epoch.has_value()) {
    if (epoch.error().code() == ErrorCode::OutOfMemory) {
      return rollback_partial_write_setup(std::move(epoch.error()));
    }
    const auto trip_mode = StatementTripMode(options, implicit, epoch.error().code());
    return AutomaticFullRollback(std::move(epoch.error()), trip_mode);
  }

  if (statement_savepoint.has_value()) {
    statement_savepoints_.push_back(StatementSavepointEntry{
        .token = token,
        .pager_id = *statement_savepoint,
        .released = false,
    });
  }
  AddActiveStatementReserved(ActiveStatement{
      .token = token,
      .options = options,
      .implicit = implicit,
      .epoch_ended = false,
      .writer_epoch = *epoch,
      .savepoint = statement_savepoint,
  });
  database_->NoteExternalMutation();
  return {};
}

Result<std::pair<BtreeWriteSession*, std::uint64_t>> CoordinatorState::WriterFor(
    std::uint64_t token) {
  const ActiveStatement* active = FindStatement(token);
  if (active == nullptr) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  if (active->options.access != StatementAccess::Write || !writer_.has_value() ||
      active->epoch_ended) {
    return std::unexpected(Error::Misuse("transaction statement has no active writer"));
  }
  return std::pair{&*writer_, active->writer_epoch};
}

Status CoordinatorState::StatementReleaseSavepoint(std::uint64_t token) {
  ActiveStatement* active = FindStatement(token);
  if (active == nullptr) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  if (active->options.access != StatementAccess::Write || !active->savepoint.has_value()) {
    return {};
  }
  auto released = ReleaseStatementSavepointEntry(*active);
  if (!released.has_value()) {
    return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
  }
  return {};
}

Status CoordinatorState::StatementSucceed(std::uint64_t token) {
  ActiveStatement* active = FindStatement(token);
  if (active == nullptr) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  if (terminal_phase_ == TerminalPhase::CommitAttempt ||
      terminal_phase_ == TerminalPhase::CommitCleanup) {
    return ContinueCommit();
  }
  if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
      terminal_phase_ == TerminalPhase::RollbackCleanup) {
    return std::unexpected(
        Error::Misuse("rollback cleanup cannot be completed by statement success"));
  }
  if (active->options.access == StatementAccess::Read) {
    return FinishReadStatement(token);
  }

  EndWriterEpoch(*active);
  const bool is_autocommit = autocommit();
  if (const auto failure = pager_->write_failure_code(); failure.has_value()) {
    Error error = Error::Make(*failure, "write statement requires transaction rollback");
    if ((!is_autocommit || active_write_count_ > 1U) &&
        active->options.rollback == StatementRollbackMode::StatementScope &&
        active->savepoint.has_value()) {
      return std::unexpected(std::move(error));
    }
    const auto trip_mode = StatementTripMode(active->options, is_autocommit, failure);
    return AutomaticFullRollback(std::move(error), trip_mode);
  }
  if (!is_autocommit || active_write_count_ > 1U) {
    if (active->savepoint.has_value()) {
      auto released = ReleaseStatementSavepointEntry(*active);
      if (!released.has_value()) {
        return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
      }
    }
    RemoveActiveStatement(token);
    return {};
  }

  if (active->savepoint.has_value()) {
    auto released = ReleaseStatementSavepointEntry(*active);
    if (!released.has_value()) {
      return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
    }
  }
  const TransactionStatementOptions saved_options = active->options;
  writer_.reset();
  terminal_phase_ = TerminalPhase::CommitAttempt;
  auto committed = ContinueCommit();
  if (!committed.has_value()) {
    Error primary = std::move(committed.error());
    if (terminal_phase_ == TerminalPhase::CommitCleanup) {
      return std::unexpected(std::move(primary));
    }
    const auto trip_mode = StatementTripMode(saved_options, true, primary.code());
    return AutomaticFullRollback(std::move(primary), trip_mode);
  }
  return {};
}

Status CoordinatorState::StatementRollback(std::uint64_t token, std::optional<ErrorCode> cause,
                                           std::optional<StatementRollbackMode> mode_override) {
  ActiveStatement* active = FindStatement(token);
  if (active == nullptr) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  if (terminal_phase_ == TerminalPhase::CommitCleanup) {
    return std::unexpected(Error::Misuse("committed statement cleanup cannot be rolled back"));
  }
  if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
      terminal_phase_ == TerminalPhase::RollbackCleanup) {
    return ContinueRollback();
  }
  const bool io_error = cause == ErrorCode::Io;
  const bool interrupted = cause == ErrorCode::Interrupted;
  const bool resource_error = cause == ErrorCode::OutOfMemory || cause == ErrorCode::Full;
  if (active->options.access == StatementAccess::Read) {
    if (!io_error && !resource_error && (!interrupted || active->options.read_only)) {
      return FinishReadStatement(token);
    }
    if (autocommit() && active_write_count_ == 0U && !pager_->in_write_transaction() &&
        active_read_count_ > 1U) {
      RemoveActiveStatement(token);
      return {};
    }
    const auto trip_mode = StatementTripMode(active->options, autocommit(), cause);
    EndAllWriterEpochs();
    RemoveAllWriteStatements();
    writer_.reset();
    RemoveActiveStatement(token);
    return PerformFullRollback(trip_mode);
  }

  const StatementRollbackMode effective_rollback = mode_override.value_or(active->options.rollback);
  const bool is_autocommit = autocommit();
  EndWriterEpoch(*active);
  const bool can_statement_rollback = active->savepoint.has_value() &&
                                      effective_rollback == StatementRollbackMode::StatementScope &&
                                      !io_error && !interrupted;
  const bool lost_autocommit_atomicity =
      active->implicit && active->options.uses_statement_journal && !active->savepoint.has_value();
  if (!can_statement_rollback &&
      (is_autocommit || lost_autocommit_atomicity ||
       effective_rollback == StatementRollbackMode::TransactionScope || io_error || interrupted ||
       resource_error || !cause.has_value() || pager_->write_failure_code().has_value())) {
    const auto trip_mode = StatementTripMode(active->options, is_autocommit, cause);
    EndAllWriterEpochs();
    RemoveAllWriteStatements();
    writer_.reset();
    return PerformFullRollback(trip_mode);
  }

  if (!active->savepoint.has_value()) {
    RemoveActiveStatement(token);
    return {};
  }

  const JournalSavepointId sp_id = *active->savepoint;
  const TransactionStatementOptions saved_options = active->options;
  bool rolled_back_schema_change = active->schema_changed;
  std::optional<std::size_t> sp_idx;
  for (std::size_t i = 0U; i < statement_savepoints_.size(); ++i) {
    if (statement_savepoints_[i].token == token) {
      sp_idx = i;
      break;
    }
  }
  RemoveNewerWriteStatements(token, rolled_back_schema_change);

  const bool has_other_writers = active_write_count_ > 1U;
  if (!has_other_writers) {
    writer_.reset();
  }
  if (rolled_back_schema_change) {
    schema_reset_pending_ = true;
  }

  auto rolled_back = database_->RollbackToSavepoint(sp_id);
  if (!rolled_back.has_value()) {
    return AutomaticFullRollback(std::move(rolled_back.error()), CursorAbortMode());
  }
  ++counters_.pager_savepoint_rollbacks;
  database_->NoteExternalMutation();
  if (has_other_writers && writer_.has_value()) {
    auto refreshed = writer_->OnSavepointRollback();
    if (!refreshed.has_value()) {
      return AutomaticFullRollback(std::move(refreshed.error()), CursorAbortMode());
    }
  }

  if (sp_idx.has_value()) {
    statement_savepoints_[*sp_idx].released = true;
    statement_savepoints_.erase(
        statement_savepoints_.begin() + static_cast<std::ptrdiff_t>(*sp_idx + 1U),
        statement_savepoints_.end());
    std::size_t first_released = statement_savepoints_.size();
    while (first_released > 0U && statement_savepoints_[first_released - 1U].released) {
      --first_released;
    }
    if (first_released < statement_savepoints_.size()) {
      const JournalSavepointId oldest = statement_savepoints_[first_released].pager_id;
      auto released = pager_->ReleaseSavepoint(oldest);
      if (!released.has_value()) {
        return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_releases;
      statement_savepoints_.erase(
          statement_savepoints_.begin() + static_cast<std::ptrdiff_t>(first_released),
          statement_savepoints_.end());
    }
  } else {
    auto released = pager_->ReleaseSavepoint(sp_id);
    if (!released.has_value()) {
      return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
    }
    ++counters_.pager_savepoint_releases;
  }
  if (ActiveStatement* current = FindStatement(token); current != nullptr) {
    current->savepoint.reset();
  }
  RemoveActiveStatement(token);
  if (autocommit() && active_write_count_ == 0U && pager_->in_write_transaction()) {
    writer_.reset();
    terminal_phase_ = TerminalPhase::CommitAttempt;
    auto committed = ContinueCommit();
    if (!committed.has_value()) {
      Error primary = std::move(committed.error());
      if (terminal_phase_ == TerminalPhase::CommitCleanup) {
        return std::unexpected(std::move(primary));
      }
      const auto trip_mode = StatementTripMode(saved_options, true, primary.code());
      return AutomaticFullRollback(std::move(primary), trip_mode);
    }
  }
  return {};
}

Status CoordinatorState::ReleaseStatementSavepointEntry(ActiveStatement& active) {
  if (!active.savepoint.has_value()) {
    return {};
  }
  const JournalSavepointId sp_id = *active.savepoint;
  active.savepoint.reset();
  bool found = false;
  for (StatementSavepointEntry& entry : statement_savepoints_) {
    if (entry.token == active.token) {
      entry.released = true;
      found = true;
      break;
    }
  }
  if (!found) {
    auto rel = pager_->ReleaseSavepoint(sp_id);
    if (!rel.has_value()) {
      return rel;
    }
    ++counters_.pager_savepoint_releases;
    return {};
  }
  std::size_t first_released = statement_savepoints_.size();
  while (first_released > 0U && statement_savepoints_[first_released - 1U].released) {
    --first_released;
  }
  if (first_released < statement_savepoints_.size()) {
    const JournalSavepointId oldest = statement_savepoints_[first_released].pager_id;
    auto rel = pager_->ReleaseSavepoint(oldest);
    if (!rel.has_value()) {
      return rel;
    }
    ++counters_.pager_savepoint_releases;
    statement_savepoints_.erase(
        statement_savepoints_.begin() + static_cast<std::ptrdiff_t>(first_released),
        statement_savepoints_.end());
  }
  return {};
}

std::optional<BtreeCursorTripMode> CoordinatorState::StatementTripMode(
    TransactionStatementOptions options, bool implicit,
    std::optional<ErrorCode> cause) const noexcept {
  const bool resource_error = cause == ErrorCode::OutOfMemory || cause == ErrorCode::Full;
  const bool uses_journal =
      options.access == StatementAccess::Write && options.uses_statement_journal;
  if (schema_changed_ || !implicit || cause == ErrorCode::Io || cause == ErrorCode::Interrupted ||
      (resource_error && !uses_journal)) {
    return CursorAbortMode();
  }
  return std::nullopt;
}

Status CoordinatorState::FinishReadStatement(std::uint64_t token) {
  if (FindStatement(token) == nullptr) {
    return std::unexpected(Error::Internal("active read statement is absent"));
  }
  const bool should_end_read = autocommit() && active_write_count_ == 0U &&
                               active_read_count_ == 1U && pager_->state() == PagerState::Reader;
  if (should_end_read) {
    if (!pager_->TryEndExclusiveMemoryRead()) {
      auto ended = pager_->EndRead();
      if (!ended.has_value()) {
        return ended;
      }
    }
  }
  RemoveActiveStatement(token);
  return {};
}

Status CoordinatorState::PrepareHeaderWrite(std::uint64_t token, HeaderWriteOptions opts) {
  auto writer = WriterFor(token);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  auto saved = opts.save_all_cursors ? database_->SaveAllCursors()
                                     : database_->SaveCursorsOnRoot(PageNumber{1});
  if (!saved.has_value()) {
    return saved;
  }
  if (opts.mark_schema_changed) {
    schema_changed_ = true;
    if (ActiveStatement* active = FindStatement(token); active != nullptr) {
      active->schema_changed = true;
    }
  }
  return {};
}

Result<TableBtreeWriter> CoordinatorState::CreateTableBtree(std::uint64_t token) {
  auto writer = WriterFor(token);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->CreateTableBtreeForEpoch(writer->second);
}

Result<IndexBtreeWriter> CoordinatorState::CreateIndexBtree(std::uint64_t token,
                                                            IndexComparisonInfo comparison_info) {
  auto writer = WriterFor(token);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->CreateIndexBtreeForEpoch(std::move(comparison_info), writer->second);
}

Result<TableBtreeWriter> CoordinatorState::OpenTableBtree(std::uint64_t token,
                                                          PageNumber root_page) {
  if (const ActiveStatement* const active = FindStatement(token);
      active != nullptr && active->options.access == StatementAccess::Write &&
      writer_.has_value() && !active->epoch_ended) {
    return writer_->OpenTableBtreeForEpoch(root_page, active->writer_epoch);
  }
  auto writer = WriterFor(token);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->OpenTableBtreeForEpoch(root_page, writer->second);
}

bool CoordinatorState::TryOpenTableBtreeFast(std::uint64_t token, PageNumber root_page,
                                             std::optional<TableBtreeWriter>& out) noexcept {
  const ActiveStatement* const active = FindStatement(token);
  return active != nullptr && active->options.access == StatementAccess::Write &&
         writer_.has_value() && !active->epoch_ended &&
         writer_->TryOpenTableBtreeFastForEpoch(root_page, active->writer_epoch, out);
}

Result<IndexBtreeWriter> CoordinatorState::OpenIndexBtree(std::uint64_t token, PageNumber root_page,
                                                          IndexComparisonInfo comparison_info) {
  auto writer = WriterFor(token);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->OpenIndexBtreeForEpoch(root_page, std::move(comparison_info),
                                               writer->second);
}

bool CoordinatorState::TryOpenIndexBtreeFast(std::uint64_t token, PageNumber root_page,
                                             const IndexComparisonInfo& comparison_info,
                                             std::optional<IndexBtreeWriter>& out) noexcept {
  const ActiveStatement* const active = FindStatement(token);
  return active != nullptr && active->options.access == StatementAccess::Write &&
         writer_.has_value() && !active->epoch_ended &&
         writer_->TryOpenIndexBtreeFastForEpoch(root_page, comparison_info, active->writer_epoch,
                                                out);
}

std::unique_ptr<TransactionStatement::Impl> CoordinatorState::TakeReusableStatement() noexcept {
  return std::move(reusable_statement_);
}

void CoordinatorState::RecycleStatement(std::unique_ptr<TransactionStatement::Impl> impl) noexcept {
  if (impl != nullptr && reusable_statement_ == nullptr) {
    reusable_statement_ = std::move(impl);
  }
}

}  // namespace transaction_detail

TransactionStatement::TransactionStatement(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

TransactionStatement::TransactionStatement(TransactionStatement&&) noexcept = default;

TransactionStatement& TransactionStatement::operator=(TransactionStatement&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  if (impl_ != nullptr) {
    const std::shared_ptr<transaction_detail::CoordinatorState> owner = std::move(impl_->state);
    if (owner != nullptr) {
      if (impl_->writer != nullptr) {
        owner->RecycleWriter(std::move(impl_->writer));
      }
      owner->RecycleStatement(std::move(impl_));
    }
    impl_.reset();
  }
  impl_ = std::move(other.impl_);
  return *this;
}

TransactionStatement::~TransactionStatement() {
  if (impl_ != nullptr) {
    const std::shared_ptr<transaction_detail::CoordinatorState> owner = std::move(impl_->state);
    if (owner != nullptr) {
      if (impl_->writer != nullptr) {
        owner->RecycleWriter(std::move(impl_->writer));
      }
      owner->RecycleStatement(std::move(impl_));
    }
  }
}

bool TransactionStatement::valid() const noexcept {
  return impl_ != nullptr && impl_->state != nullptr && impl_->state->StatementValid(impl_->token);
}

StatementAccess TransactionStatement::access() const noexcept {
  return valid() ? impl_->access : StatementAccess::Read;
}

bool TransactionStatement::has_statement_savepoint() const noexcept {
  return impl_ != nullptr && impl_->state != nullptr &&
         impl_->state->StatementHasSavepoint(impl_->token);
}

TransactionWriter* TransactionStatement::writer() noexcept {
  return valid() && impl_->access == StatementAccess::Write ? impl_->writer.get() : nullptr;
}

Status TransactionStatement::Succeed() {
  if (!valid()) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return impl_->state->StatementSucceed(impl_->token);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionStatement::ReleaseStatementSavepoint() {
  if (!valid()) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return impl_->state->StatementReleaseSavepoint(impl_->token);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionStatement::Rollback(std::optional<ErrorCode> cause,
                                      std::optional<StatementRollbackMode> mode_override) {
  if (!valid()) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return impl_->state->StatementRollback(impl_->token, cause, mode_override);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionWriter::InitializeDatabase(BtreeDatabaseOptions options) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  if (options.auto_vacuum == AutoVacuumMode::None &&
      state_->pending_auto_vacuum_mode_.has_value()) {
    options.auto_vacuum = *state_->pending_auto_vacuum_mode_;
  }
  return writer->first->InitializeDatabase(options);
}

Result<TableBtreeWriter> TransactionWriter::CreateTableBtree() {
  return state_->CreateTableBtree(token_);
}

Result<IndexBtreeWriter> TransactionWriter::CreateIndexBtree(IndexComparisonInfo comparison_info) {
  return state_->CreateIndexBtree(token_, std::move(comparison_info));
}

Result<std::uint32_t> TransactionWriter::IncrementSchemaCookie() {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = true});
      !prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  return state_->pager_->IncrementSchemaCookie();
}

Status TransactionWriter::SetSchemaCookie(std::uint32_t cookie) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = true});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->SetSchemaCookie(cookie);
}

Status TransactionWriter::SetUserVersion(std::uint32_t user_version) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = false});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->SetUserVersion(user_version);
}

Status TransactionWriter::SetIncrementalVacuumFlag(std::uint32_t value) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = false});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->SetIncrementalVacuumFlag(value);
}

Status TransactionWriter::SetApplicationId(std::uint32_t application_id) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = false});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->SetApplicationId(application_id);
}

Status TransactionWriter::EnsureMinimumSchemaFormat(DatabaseSchemaFormat minimum_format) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = false, .mark_schema_changed = false});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->EnsureMinimumSchemaFormat(static_cast<std::uint32_t>(minimum_format));
}

Status TransactionWriter::ReplaceDatabasePages(std::span<const ByteView> pages) {
  if (auto prepared = state_->PrepareHeaderWrite(
          token_, {.save_all_cursors = true, .mark_schema_changed = true});
      !prepared.has_value()) {
    return prepared;
  }
  return state_->pager_->ReplaceDatabaseImage(pages);
}

Result<TableBtreeWriter> TransactionWriter::OpenTableBtree(PageNumber root_page) {
  return state_->OpenTableBtree(token_, root_page);
}

bool TransactionWriter::TryOpenTableBtreeFast(PageNumber root_page,
                                              std::optional<TableBtreeWriter>& out) noexcept {
  return state_->TryOpenTableBtreeFast(token_, root_page, out);
}

bool TransactionWriter::TryInsertTableRightmostFast(PageNumber root_page, std::int64_t rowid,
                                                    ByteView payload) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryInsertTableRightmostFast(root_page, rowid, payload);
}

bool TransactionWriter::TryValidateTableWriteRootFast(PageNumber root_page) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryValidateTableWriteRootFast(root_page);
}

bool TransactionWriter::TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryOpenWriteRootFast(root_page, is_table);
}

BtreeWriteSession* TransactionWriter::TryActiveWriteSessionFast() noexcept {
  return state_->ActiveWriteSessionFast(token_);
}

bool TransactionWriter::TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                                  bool& found_out,
                                                  TableLeafHint* hint_out) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryContainsTableRowIdFast(root_page, rowid, found_out, hint_out);
}

bool TransactionWriter::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                            std::optional<TableLeafHint> hint, bool& found_out,
                                            ByteView& local_payload_out,
                                            TableLeafHint* hint_out) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr &&
         ws->TryPeekTableRowFast(root_page, rowid, hint, found_out, local_payload_out, hint_out);
}

bool TransactionWriter::TryUpdateTableInPlaceFast(PageNumber root_page, std::int64_t rowid,
                                                  ByteView payload,
                                                  std::optional<TableLeafHint> hint) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryUpdateTableInPlaceFast(root_page, rowid, payload, hint);
}

bool TransactionWriter::TryDeleteTableFast(PageNumber root_page, std::int64_t rowid,
                                           bool& deleted_out,
                                           std::optional<TableLeafHint> hint) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryDeleteTableFast(root_page, rowid, deleted_out, hint);
}

IndexFastMutationStatus TransactionWriter::TryInsertIndexFast(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    std::optional<std::size_t> unique_key_count) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr ? ws->TryInsertIndexFast(root_page, values, info, unique_key_count)
                       : IndexFastMutationStatus::Fallback;
}

IndexFastMutationStatus TransactionWriter::TryDeleteIndexFast(
    PageNumber root_page, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr ? ws->TryDeleteIndexFast(root_page, values, info)
                       : IndexFastMutationStatus::Fallback;
}

bool TransactionWriter::TryFindIndexPrefixRowIdFast(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) noexcept {
  BtreeWriteSession* const ws = state_->ActiveWriteSessionFast(token_);
  return ws != nullptr && ws->TryFindIndexPrefixRowIdFast(root_page, key, info, rowid_out);
}

Result<bool> TransactionWriter::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->TryBulkBuildInt64Index(root_page, sorted_pairs);
}

Result<bool> TransactionWriter::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->TryBulkBuildRealIndex(root_page, sorted_pairs);
}

Result<IndexBtreeWriter> TransactionWriter::OpenIndexBtree(PageNumber root_page,
                                                           IndexComparisonInfo comparison_info) {
  return state_->OpenIndexBtree(token_, root_page, std::move(comparison_info));
}

bool TransactionWriter::TryOpenIndexBtreeFast(PageNumber root_page,
                                              const IndexComparisonInfo& comparison_info,
                                              std::optional<IndexBtreeWriter>& out) noexcept {
  return state_->TryOpenIndexBtreeFast(token_, root_page, comparison_info, out);
}

Status TransactionWriter::DropBtree(PageNumber root_page) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->DropBtree(root_page);
}

Result<std::optional<BtreeRelocatedRoot>> TransactionWriter::DropBtreeAndCompactRoot(
    PageNumber root_page) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->DropBtreeAndCompactRoot(root_page);
}

Result<std::uint32_t> TransactionWriter::RunIncrementalVacuum(std::uint32_t max_pages) {
  auto writer = state_->WriterFor(token_);
  if (!writer.has_value()) {
    return std::unexpected(std::move(writer.error()));
  }
  return writer->first->RunIncrementalVacuum(max_pages);
}

BtreeDatabase* TransactionWriter::TryDatabase() noexcept {
  if (state_ == nullptr) {
    return nullptr;
  }
  const transaction_detail::ActiveStatement* const active = state_->FindStatement(token_);
  if (active == nullptr || active->options.access != StatementAccess::Write) {
    return nullptr;
  }
  return state_->database_.get();
}

Status TransactionWriter::RandomBytes(MutableByteView output) {
  const transaction_detail::ActiveStatement* const active = state_->FindStatement(token_);
  if (active == nullptr || active->options.access != StatementAccess::Write) {
    return std::unexpected(Error::Misuse("transaction writer capability is stale"));
  }
  return state_->pager_->RandomBytes(output);
}

Result<TransactionStatement> TransactionCoordinator::BeginStatement(
    TransactionStatementOptions options) {
  if (state_ == nullptr) {
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
  }
  {
    std::uint64_t fast_token = 0U;
    if (options.access == StatementAccess::Read &&
        state_->TryBeginFastReadStatement(options, fast_token)) {
      std::unique_ptr<TransactionStatement::Impl> impl = state_->TakeReusableStatement();
      impl->state = state_;
      impl->token = fast_token;
      impl->access = StatementAccess::Read;
      impl->writer.reset();
      return TransactionStatement{std::move(impl)};
    }
    std::unique_ptr<TransactionWriter> fast_writer;
    if (options.access == StatementAccess::Write &&
        state_->TryBeginFastExplicitWriteStatement(options, fast_token, fast_writer)) {
      std::unique_ptr<TransactionStatement::Impl> impl = state_->TakeReusableStatement();
      impl->state = state_;
      impl->token = fast_token;
      impl->access = StatementAccess::Write;
      impl->writer = std::move(fast_writer);
      return TransactionStatement{std::move(impl)};
    }
  }
  bool reserved = false;
  try {
    auto token = state_->ReserveStatementToken(options);
    if (!token.has_value()) {
      return std::unexpected(std::move(token.error()));
    }
    reserved = true;
    std::unique_ptr<TransactionWriter> writer;
    if (options.access == StatementAccess::Write) {
      auto capability = state_->CreateWriterCapability(*token);
      if (!capability.has_value()) {
        return std::unexpected(state_->FailStatementSetup(options, std::move(capability.error())));
      }
      writer = std::move(*capability);
    }
    std::unique_ptr<TransactionStatement::Impl> impl = state_->TakeReusableStatement();
    if (impl != nullptr) {
      impl->state = state_;
      impl->token = *token;
      impl->access = options.access;
      impl->writer = std::move(writer);
    } else {
      impl = std::make_unique<TransactionStatement::Impl>(state_, *token, options.access,
                                                          std::move(writer));
    }
    auto begun = state_->BeginStatement(options, *token);
    if (!begun.has_value()) {
      impl->state.reset();
      if (impl->writer != nullptr) {
        state_->RecycleWriter(std::move(impl->writer));
      }
      state_->RecycleStatement(std::move(impl));
      return std::unexpected(state_->FailStatementSetup(options, std::move(begun.error())));
    }
    return TransactionStatement{std::move(impl)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(reserved ? state_->FailStatementSetup(options, Error::OutOfMemory())
                                    : Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(reserved ? state_->FailStatementSetup(options, Error::OutOfMemory())
                                    : Error::OutOfMemory());
  }
}

bool TransactionCoordinator::TryBeginStatementFast(TransactionStatementOptions options,
                                                   FastStatementToken& out,
                                                   std::optional<Error>* error_out) noexcept {
  if (state_ == nullptr) {
    return false;
  }
  std::uint64_t token = 0U;
  if (options.access == StatementAccess::Read) {
    if (!state_->TryBeginFastReadStatement(options, token, /*require_reusable_stmt=*/false,
                                           error_out)) {
      return false;
    }
    out = FastStatementToken{
        .token = token,
        .access = StatementAccess::Read,
        .writer = nullptr,
    };
    return true;
  }
  if (options.access == StatementAccess::Write) {
    TransactionWriter* writer = nullptr;
    if (!state_->TryBeginFastExplicitWriteToken(options, token, writer)) {
      return false;
    }
    out = FastStatementToken{
        .token = token,
        .access = StatementAccess::Write,
        .writer = writer,
    };
    return true;
  }
  return false;
}

bool TransactionCoordinator::TrySucceedStatementFast(std::uint64_t token,
                                                     std::optional<Error>* error_out) noexcept {
  return state_ != nullptr && state_->TrySucceedFastStatement(token, error_out);
}

bool TransactionCoordinator::FastStatementValid(std::uint64_t token) const noexcept {
  return state_ != nullptr && state_->StatementValid(token);
}

Status TransactionCoordinator::SucceedFastStatement(std::uint64_t token) {
  if (state_ == nullptr || !state_->StatementValid(token)) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return state_->StatementSucceed(token);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::ReleaseFastStatementSavepoint(std::uint64_t token) {
  if (state_ == nullptr || !state_->StatementValid(token)) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return state_->StatementReleaseSavepoint(token);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::RollbackFastStatement(
    std::uint64_t token, std::optional<ErrorCode> cause,
    std::optional<StatementRollbackMode> mode_override) {
  if (state_ == nullptr || !state_->StatementValid(token)) {
    return std::unexpected(Error::SchemaChanged("transaction statement is stale"));
  }
  try {
    return state_->StatementRollback(token, cause, mode_override);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
