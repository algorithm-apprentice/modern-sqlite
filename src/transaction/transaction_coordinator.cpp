#include "modern_sqlite/transaction/transaction_coordinator.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "transaction_coordinator_internal.hpp"

namespace modern_sqlite {

using transaction_detail::Busy;
using transaction_detail::CombineErrors;
using transaction_detail::EqualSavepointName;
using transaction_detail::Format;
using transaction_detail::Generic;
using transaction_detail::Internal;
using transaction_detail::Misuse;
using transaction_detail::SchemaChanged;
using transaction_detail::TooLarge;

namespace transaction_detail {

class CoordinatorState final {
 public:
  explicit CoordinatorState(std::unique_ptr<BtreeDatabase> database) noexcept;
  CoordinatorState(const CoordinatorState&) = delete;
  CoordinatorState& operator=(const CoordinatorState&) = delete;
  CoordinatorState(CoordinatorState&&) = delete;
  CoordinatorState& operator=(CoordinatorState&&) = delete;
  ~CoordinatorState();

  [[nodiscard]] bool autocommit() const noexcept {
    return transaction_state_ == TransactionState::Autocommit;
  }

  [[nodiscard]] TransactionState state() const noexcept { return transaction_state_; }

  [[nodiscard]] bool statement_active() const noexcept { return HasAnyActiveStatement(); }

  [[nodiscard]] std::size_t active_statement_count() const noexcept {
    return active_read_count_ + active_write_count_;
  }

  [[nodiscard]] std::size_t active_write_statement_count() const noexcept {
    return active_write_count_;
  }

  [[nodiscard]] std::optional<TransactionCompletionKind> pending_completion() const noexcept {
    switch (terminal_phase_) {
      case TerminalPhase::CommitAttempt:
      case TerminalPhase::CommitCleanup:
        return TransactionCompletionKind::Commit;
      case TerminalPhase::RollbackAttempt:
      case TerminalPhase::RollbackCleanup:
        return TransactionCompletionKind::Rollback;
      case TerminalPhase::None:
        return std::nullopt;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::size_t savepoint_count() const noexcept { return savepoints_.size(); }

  [[nodiscard]] PagerState pager_state() const noexcept { return pager_->state(); }

  [[nodiscard]] DatabaseLock database_lock() const noexcept { return pager_->database_lock(); }

  [[nodiscard]] JournalMode journal_mode() const noexcept { return pager_->journal_mode(); }

  [[nodiscard]] Result<JournalMode> SetJournalMode(JournalMode mode) {
    if (HasAnyActiveStatement()) {
      return std::unexpected(Busy("cannot change journal mode with an active statement"));
    }
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(
          Misuse("cannot change journal mode inside an active or pending transaction"));
    }
    const bool involves_wal =
        mode == JournalMode::Wal || pager_->journal_mode() == JournalMode::Wal;
    if (involves_wal && (transaction_state_ != TransactionState::Autocommit ||
                         pager_->state() != PagerState::Open)) {
      return std::unexpected(
          Misuse("cannot change journal mode inside an active or pending transaction"));
    }
    if (!involves_wal && pager_->state() != PagerState::Open &&
        pager_->state() != PagerState::Reader && pager_->state() != PagerState::WriterLocked) {
      return pager_->journal_mode();
    }
    return pager_->SetJournalMode(mode);
  }

  [[nodiscard]] Result<WalCheckpointResult> CheckpointWal(WalCheckpointMode mode) {
    if (HasAnyActiveStatement()) {
      return std::unexpected(Busy("cannot checkpoint WAL with an active statement"));
    }
    if (terminal_phase_ != TerminalPhase::None || pager_->state() != PagerState::Open) {
      return std::unexpected(Error::Make(ErrorCode::Locked, "database table is locked"));
    }
    return pager_->CheckpointWal(mode);
  }

  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
    pager_->SetWalAutoCheckpoint(frame_threshold);
  }

  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept {
    return pager_->wal_auto_checkpoint();
  }

  [[nodiscard]] Status SetEmptyDatabasePageSize(ByteCount page_size) {
    if (HasAnyActiveStatement() || terminal_phase_ != TerminalPhase::None ||
        pager_->state() != PagerState::Open) {
      return {};
    }
    return pager_->SetEmptyDatabasePageSize(page_size);
  }

  void SetCacheCapacityPages(std::size_t capacity_pages) noexcept {
    pager_->SetCacheCapacityPages(capacity_pages);
  }

  void SetSynchronousMode(SynchronousMode mode) noexcept { pager_->SetSynchronousMode(mode); }

  void SetSynchronousLevel(std::uint8_t level) noexcept { pager_->SetSynchronousLevel(level); }

  [[nodiscard]] SynchronousMode synchronous_mode() const noexcept {
    return pager_->synchronous_mode();
  }

  [[nodiscard]] std::uint8_t synchronous_level() const noexcept {
    return pager_->synchronous_level();
  }

  void SetBusyHandler(BusyHandler handler) { pager_->SetBusyHandler(std::move(handler)); }

  void SetBusyTimeout(std::chrono::milliseconds timeout) { pager_->SetBusyTimeout(timeout); }

  void SetInterruptFlag(const std::atomic<bool>* flag) noexcept { pager_->SetInterruptFlag(flag); }

  [[nodiscard]] BtreeDatabase* TryWriterDatabase(std::uint64_t token) noexcept {
    const ActiveStatement* const active = FindStatement(token);
    if (active == nullptr || active->options.access != StatementAccess::Write) {
      return nullptr;
    }
    return database_.get();
  }

  [[nodiscard]] Status WriterRandomBytes(std::uint64_t token, MutableByteView output) {
    const ActiveStatement* const active = FindStatement(token);
    if (active == nullptr || active->options.access != StatementAccess::Write) {
      return std::unexpected(Misuse("transaction writer capability is stale"));
    }
    return pager_->RandomBytes(output);
  }

  [[nodiscard]] TransactionWorkCounters work_counters() const noexcept { return counters_; }

  [[nodiscard]] bool TakeSchemaResetRequest() noexcept {
    return std::exchange(schema_reset_pending_, false);
  }

  [[nodiscard]] bool TryBeginFastReadStatement(TransactionStatementOptions options,
                                               std::uint64_t& token_out,
                                               bool require_reusable_stmt = true,
                                               std::optional<Error>* error_out = nullptr) noexcept {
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

  [[nodiscard]] bool TryBeginFastExplicitWriteToken(TransactionStatementOptions options,
                                                    std::uint64_t& token_out,
                                                    TransactionWriter*& writer_out) noexcept {
    if (terminal_phase_ != TerminalPhase::None || HasAnyActiveStatement() ||
        options.access != StatementAccess::Write || options.read_only ||
        (options.rollback != StatementRollbackMode::StatementScope &&
         options.rollback != StatementRollbackMode::TransactionScope) ||
        options.uses_statement_journal || transaction_state_ == TransactionState::Autocommit ||
        !pager_->writable() || !pager_->in_write_transaction() || !savepoints_.empty() ||
        !writer_.has_value() ||
        next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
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

  [[nodiscard]] bool TrySucceedFastStatement(std::uint64_t token,
                                             std::optional<Error>* error_out = nullptr) noexcept {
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

  [[nodiscard]] bool TryBeginFastExplicitWriteStatement(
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

  [[nodiscard]] Result<std::uint64_t> ReserveStatementToken(TransactionStatementOptions options) {
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new statement"));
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
        return std::unexpected(Misuse("statement access mode is invalid"));
    }
    switch (options.rollback) {
      case StatementRollbackMode::TransactionScope:
      case StatementRollbackMode::StatementScope:
        break;
      default:
        return std::unexpected(Misuse("statement rollback mode is invalid"));
    }
    if (options.access == StatementAccess::Read &&
        options.rollback == StatementRollbackMode::TransactionScope) {
      return std::unexpected(Misuse("read statements cannot request transaction rollback"));
    }
    if (options.access == StatementAccess::Write && options.read_only) {
      return std::unexpected(Misuse("read-only statements cannot request write access"));
    }
    if (next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(TooLarge("transaction statement generation is exhausted"));
    }
    ++next_statement_token_;
    return next_statement_token_;
  }

  [[nodiscard]] Result<std::unique_ptr<TransactionWriter>> CreateWriterCapability(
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

  void RecycleWriter(std::unique_ptr<TransactionWriter> writer) noexcept {
    if (writer != nullptr && reusable_writer_ == nullptr) {
      writer->token_ = 0U;
      reusable_writer_ = std::move(writer);
    }
  }

  [[nodiscard]] std::unique_ptr<TransactionStatement::Impl> TakeReusableStatement() noexcept;
  void RecycleStatement(std::unique_ptr<TransactionStatement::Impl> impl) noexcept;

  [[nodiscard]] Error FailStatementSetup(TransactionStatementOptions options, Error error) {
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

  [[nodiscard]] Status BeginFreshWriteTransaction(bool acquire_exclusive, bool concurrent = false) {
    std::uint32_t busy_attempts = 0;
    while (true) {
      auto begun_read = pager_->BeginRead(busy_attempts);
      if (!begun_read.has_value()) {
        return begun_read;
      }
      ++counters_.pager_read_begins;
      auto begun_write = concurrent ? pager_->BeginConcurrentWrite() : pager_->BeginWrite();
      if (begun_write.has_value()) {
        ++counters_.pager_write_begins;
        if (!acquire_exclusive) {
          return {};
        }
        auto exclusive = pager_->AcquireExclusiveLock(busy_attempts);
        if (exclusive.has_value()) {
          return {};
        }
        Error primary = std::move(exclusive.error());
        auto rolled = pager_->Rollback();
        if (!rolled.has_value()) {
          return std::unexpected(CombineErrors(primary, rolled.error(), "exclusive lock cleanup"));
        }
        auto ended = pager_->EndRead();
        if (!ended.has_value()) {
          return std::unexpected(CombineErrors(primary, ended.error(), "read cleanup"));
        }
        return std::unexpected(std::move(primary));
      }
      Error primary = std::move(begun_write.error());
      auto ended = pager_->EndRead();
      if (!ended.has_value()) {
        return std::unexpected(CombineErrors(primary, ended.error(), "read cleanup"));
      }
      if (primary.code() != ErrorCode::Busy) {
        return std::unexpected(std::move(primary));
      }
      auto retry = pager_->WaitBusy(busy_attempts);
      if (!retry.has_value()) {
        return std::unexpected(std::move(retry.error()));
      }
      if (!*retry) {
        return std::unexpected(std::move(primary));
      }
      if (busy_attempts < std::numeric_limits<std::uint32_t>::max()) {
        ++busy_attempts;
      }
    }
  }

  [[nodiscard]] Status Begin(TransactionMode mode) {
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(Misuse("transaction cleanup must finish before begin"));
    }
    if (transaction_state_ != TransactionState::Autocommit) {
      return std::unexpected(Misuse("cannot start a transaction within a transaction"));
    }
    if (!HasAnyActiveStatement() && pager_->state() != PagerState::Open) {
      return std::unexpected(Misuse("cannot start a transaction within a transaction"));
    }
    switch (mode) {
      case TransactionMode::Deferred:
        transaction_state_ = TransactionState::Explicit;
        return {};
      case TransactionMode::Concurrent:
        if (pager_->journal_mode() == JournalMode::Wal && pager_->state() == PagerState::Open &&
            !HasAnyActiveStatement()) {
          concurrent_transaction_ = true;
          pager_->ArmConcurrentTransaction();
        }
        transaction_state_ = TransactionState::Explicit;
        return {};
      case TransactionMode::Immediate:
      case TransactionMode::Exclusive:
        break;
      default:
        return std::unexpected(Misuse("transaction mode is invalid"));
    }

    const bool acquire_exclusive = mode == TransactionMode::Exclusive;
    if (pager_->state() == PagerState::Open) {
      auto begun = BeginFreshWriteTransaction(acquire_exclusive);
      if (!begun.has_value()) {
        return begun;
      }
    } else if (!pager_->in_write_transaction()) {
      auto write = pager_->BeginWrite();
      if (!write.has_value()) {
        return write;
      }
      ++counters_.pager_write_begins;
      if (acquire_exclusive) {
        auto exclusive = pager_->AcquireExclusiveLock(0U);
        if (!exclusive.has_value()) {
          return AutomaticFullRollback(std::move(exclusive.error()), std::nullopt);
        }
      }
    } else if (acquire_exclusive) {
      auto exclusive = pager_->AcquireExclusiveLock(0U);
      if (!exclusive.has_value()) {
        return exclusive;
      }
    }
    transaction_state_ = TransactionState::Explicit;
    return {};
  }

  [[nodiscard]] Status Commit() {
    if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
        terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return std::unexpected(Misuse("rollback cleanup cannot be completed by commit"));
    }
    if (terminal_phase_ == TerminalPhase::CommitAttempt ||
        terminal_phase_ == TerminalPhase::CommitCleanup) {
      return ContinueCommit();
    }
    if (active_write_count_ > 0U) {
      return std::unexpected(Busy("cannot commit transaction - SQL statements in progress"));
    }
    if (transaction_state_ == TransactionState::Autocommit) {
      return std::unexpected(Misuse("cannot commit without an active transaction"));
    }

    if (pager_->state() == PagerState::Open) {
      ResetTransactionMetadataOnly();
      return {};
    }
    terminal_phase_ = TerminalPhase::CommitAttempt;
    return ContinueCommit();
  }

  [[nodiscard]] Status Rollback() {
    if (terminal_phase_ == TerminalPhase::CommitCleanup) {
      return std::unexpected(Misuse("committed transaction cleanup cannot be rolled back"));
    }
    if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
        terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return ContinueRollback();
    }
    if (transaction_state_ == TransactionState::Autocommit && active_write_count_ == 0U &&
        !pager_->in_write_transaction() && terminal_phase_ != TerminalPhase::CommitAttempt) {
      return std::unexpected(Misuse("cannot rollback without an active transaction"));
    }

    EndAllWriterEpochs();
    RemoveAllWriteStatements();
    writer_.reset();
    return PerformFullRollback(CursorAbortMode());
  }

  [[nodiscard]] Status Savepoint(Utf8View name) {
    auto ready = CheckSavepointNameAndWriteActivity(
        name, "cannot open savepoint - SQL statements in progress");
    if (!ready.has_value()) {
      return ready;
    }
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new savepoint"));
    }

    std::string owned_name{name.bytes()};
    savepoints_.reserve(savepoints_.size() + 1U);
    std::optional<JournalSavepointId> pager_id;
    if (pager_->in_write_transaction()) {
      auto created = CreatePagerSavepointSafely();
      if (!created.has_value()) {
        return AutomaticFullRollback(std::move(created.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_creates;
      pager_id = *created;
    }
    savepoints_.push_back(NamedSavepoint{
        .name = std::move(owned_name),
        .pager_id = pager_id,
    });
    if (transaction_state_ == TransactionState::Autocommit) {
      transaction_state_ = TransactionState::Savepoint;
    }
    return {};
  }

  [[nodiscard]] Status Release(Utf8View name) {
    auto ready = CheckSavepointNameAndWriteActivity(
        name, "cannot release savepoint - SQL statements in progress");
    if (!ready.has_value()) {
      return ready;
    }
    const auto found = FindSavepoint(name.bytes());
    if (!found.has_value()) {
      return std::unexpected(Generic("no such savepoint"));
    }
    if (transaction_state_ == TransactionState::Savepoint && *found == 0U) {
      if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
          terminal_phase_ == TerminalPhase::RollbackCleanup) {
        return std::unexpected(Misuse("rollback cleanup cannot be completed by savepoint release"));
      }
      return Commit();
    }
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(Misuse("transaction cleanup must finish before savepoint release"));
    }

    const std::optional<JournalSavepointId> pager_id = savepoints_[*found].pager_id;
    if (pager_id.has_value()) {
      auto released = pager_->ReleaseSavepoint(*pager_id);
      if (!released.has_value()) {
        return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_releases;
    }
    savepoints_.erase(savepoints_.begin() + static_cast<std::ptrdiff_t>(*found), savepoints_.end());
    return {};
  }

  [[nodiscard]] Status RollbackTo(Utf8View name) {
    if (!ValidateUtf8(name).has_value()) {
      return std::unexpected(Format("savepoint name is not valid UTF-8"));
    }
    if (terminal_phase_ == TerminalPhase::CommitCleanup ||
        terminal_phase_ == TerminalPhase::RollbackAttempt ||
        terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return std::unexpected(Misuse("transaction cleanup blocks savepoint rollback"));
    }
    const auto found = FindSavepoint(name.bytes());
    if (!found.has_value()) {
      return std::unexpected(Generic("no such savepoint"));
    }

    const std::optional<JournalSavepointId> pager_id = savepoints_[*found].pager_id;
    if (schema_changed_) {
      schema_reset_pending_ = true;
    }
    EndAllWriterEpochs();
    RemoveAllWriteStatements();
    auto tripped = database_->TripCursors(CursorAbortMode());
    if (!tripped.has_value()) {
      return AutomaticFullRollback(std::move(tripped.error()), CursorAbortMode());
    }
    if (pager_id.has_value()) {
      writer_.reset();
      auto rolled_back = database_->RollbackToSavepoint(*pager_id);
      if (!rolled_back.has_value()) {
        return AutomaticFullRollback(std::move(rolled_back.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_rollbacks;
      terminal_phase_ = TerminalPhase::None;
    }
    savepoints_.erase(savepoints_.begin() + static_cast<std::ptrdiff_t>(*found + 1U),
                      savepoints_.end());
    return {};
  }

  [[nodiscard]] Status BeginStatement(TransactionStatementOptions options, std::uint64_t token) {
    if (terminal_phase_ != TerminalPhase::None) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new statement"));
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
    const bool need_statement_savepoint =
        options.rollback == StatementRollbackMode::StatementScope &&
        options.uses_statement_journal && (!implicit || had_active_writers);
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

  [[nodiscard]] bool StatementValid(std::uint64_t token) const noexcept {
    return FindStatement(token) != nullptr;
  }

  [[nodiscard]] bool StatementHasSavepoint(std::uint64_t token) const noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return active != nullptr && active->savepoint.has_value();
  }

  [[nodiscard]] Result<std::pair<BtreeWriteSession*, std::uint64_t>> WriterFor(
      std::uint64_t token) {
    const ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
    }
    if (active->options.access != StatementAccess::Write || !writer_.has_value() ||
        active->epoch_ended) {
      return std::unexpected(Misuse("transaction statement has no active writer"));
    }
    return std::pair{&*writer_, active->writer_epoch};
  }

  [[nodiscard]] Status StatementReleaseSavepoint(std::uint64_t token) {
    ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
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

  [[nodiscard]] Status StatementSucceed(std::uint64_t token) {
    ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
    }
    if (terminal_phase_ == TerminalPhase::CommitAttempt ||
        terminal_phase_ == TerminalPhase::CommitCleanup) {
      return ContinueCommit();
    }
    if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
        terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return std::unexpected(Misuse("rollback cleanup cannot be completed by statement success"));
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

  [[nodiscard]] Status StatementRollback(
      std::uint64_t token, std::optional<ErrorCode> cause,
      std::optional<StatementRollbackMode> mode_override = std::nullopt) {
    ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
    }
    if (terminal_phase_ == TerminalPhase::CommitCleanup) {
      return std::unexpected(Misuse("committed statement cleanup cannot be rolled back"));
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

    const StatementRollbackMode effective_rollback =
        mode_override.value_or(active->options.rollback);
    const bool is_autocommit = autocommit();
    EndWriterEpoch(*active);
    const bool can_statement_rollback =
        active->savepoint.has_value() &&
        effective_rollback == StatementRollbackMode::StatementScope && !io_error && !interrupted;
    const bool lost_autocommit_atomicity = active->implicit &&
                                           active->options.uses_statement_journal &&
                                           !active->savepoint.has_value();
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

  [[nodiscard]] Status InitializeDatabase(std::uint64_t token, BtreeDatabaseOptions options) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (options.auto_vacuum == AutoVacuumMode::None && pending_auto_vacuum_mode_.has_value()) {
      options.auto_vacuum = *pending_auto_vacuum_mode_;
    }
    return writer->first->InitializeDatabase(options);
  }

  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtree(std::uint64_t token) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->CreateTableBtreeForEpoch(writer->second);
  }

  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtree(std::uint64_t token,
                                                          IndexComparisonInfo comparison_info) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->CreateIndexBtreeForEpoch(std::move(comparison_info), writer->second);
  }

  [[nodiscard]] Result<std::uint32_t> IncrementSchemaCookie(std::uint64_t token) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
    schema_changed_ = true;
    if (ActiveStatement* active = FindStatement(token); active != nullptr) {
      active->schema_changed = true;
    }
    return pager_->IncrementSchemaCookie();
  }

  struct HeaderFieldValue {
    std::uint32_t value = 0U;
  };

  [[nodiscard]] Status SetSchemaCookie(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return saved;
    }
    schema_changed_ = true;
    if (ActiveStatement* active = FindStatement(token); active != nullptr) {
      active->schema_changed = true;
    }
    return pager_->SetSchemaCookie(field.value);
  }

  [[nodiscard]] Status SetUserVersion(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return saved;
    }
    return pager_->SetUserVersion(field.value);
  }

  [[nodiscard]] Status SetIncrementalVacuumFlag(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return saved;
    }
    return pager_->SetIncrementalVacuumFlag(field.value);
  }

  [[nodiscard]] Status SetApplicationId(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return saved;
    }
    return pager_->SetApplicationId(field.value);
  }

  [[nodiscard]] Status EnsureMinimumSchemaFormat(std::uint64_t token,
                                                 DatabaseSchemaFormat minimum_format) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveCursorsOnRoot(PageNumber{1}); !saved.has_value()) {
      return saved;
    }
    return pager_->EnsureMinimumSchemaFormat(static_cast<std::uint32_t>(minimum_format));
  }

  [[nodiscard]] Status ReplaceDatabasePages(std::uint64_t token, std::span<const ByteView> pages) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      return saved;
    }
    schema_changed_ = true;
    if (ActiveStatement* active = FindStatement(token); active != nullptr) {
      active->schema_changed = true;
    }
    return pager_->ReplaceDatabaseImage(pages);
  }

  [[nodiscard]] bool TryOpenTableBtreeFast(std::uint64_t token, PageNumber root_page,
                                           std::optional<TableBtreeWriter>& out) noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return active != nullptr && active->options.access == StatementAccess::Write &&
           writer_.has_value() && !active->epoch_ended &&
           writer_->TryOpenTableBtreeFastForEpoch(root_page, active->writer_epoch, out);
  }

  [[nodiscard]] BtreeWriteSession* ActiveWriteSessionFast(std::uint64_t token) noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return (active != nullptr && active->options.access == StatementAccess::Write &&
            writer_.has_value() && !active->epoch_ended)
               ? &*writer_
               : nullptr;
  }

  [[nodiscard]] bool TryInsertTableRightmostFast(std::uint64_t token, PageNumber root_page,
                                                 std::int64_t rowid, ByteView payload) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryInsertTableRightmostFast(root_page, rowid, payload);
  }

  [[nodiscard]] bool TryValidateTableWriteRootFast(std::uint64_t token,
                                                   PageNumber root_page) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryValidateTableWriteRootFast(root_page);
  }

  [[nodiscard]] bool TryOpenWriteRootFast(std::uint64_t token, PageNumber root_page,
                                          bool is_table) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryOpenWriteRootFast(root_page, is_table);
  }

  [[nodiscard]] bool TryContainsTableRowIdFast(std::uint64_t token, PageNumber root_page,
                                               std::int64_t rowid, bool& found_out,
                                               TableLeafHint* hint_out) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryContainsTableRowIdFast(root_page, rowid, found_out, hint_out);
  }

  [[nodiscard]] bool TryPeekTableRowFast(std::uint64_t token, PageNumber root_page,
                                         std::int64_t rowid, std::optional<TableLeafHint> hint,
                                         bool& found_out, ByteView& local_payload_out,
                                         TableLeafHint* hint_out) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr &&
           ws->TryPeekTableRowFast(root_page, rowid, hint, found_out, local_payload_out, hint_out);
  }

  [[nodiscard]] bool TryUpdateTableInPlaceFast(std::uint64_t token, PageNumber root_page,
                                               std::int64_t rowid, ByteView payload,
                                               std::optional<TableLeafHint> hint) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryUpdateTableInPlaceFast(root_page, rowid, payload, hint);
  }

  [[nodiscard]] bool TryDeleteTableFast(std::uint64_t token, PageNumber root_page,
                                        std::int64_t rowid, bool& deleted_out,
                                        std::optional<TableLeafHint> hint) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryDeleteTableFast(root_page, rowid, deleted_out, hint);
  }

  [[nodiscard]] IndexFastMutationStatus TryInsertIndexFast(
      std::uint64_t token, PageNumber root_page, std::span<const SqlValue> values,
      const IndexComparisonInfo& info, std::optional<std::size_t> unique_key_count) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr ? ws->TryInsertIndexFast(root_page, values, info, unique_key_count)
                         : IndexFastMutationStatus::Fallback;
  }

  [[nodiscard]] IndexFastMutationStatus TryDeleteIndexFast(
      std::uint64_t token, PageNumber root_page, std::span<const SqlValue> values,
      const IndexComparisonInfo& info) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr ? ws->TryDeleteIndexFast(root_page, values, info)
                         : IndexFastMutationStatus::Fallback;
  }

  [[nodiscard]] bool TryFindIndexPrefixRowIdFast(std::uint64_t token, PageNumber root_page,
                                                 std::span<const SqlValue> key,
                                                 const IndexComparisonInfo& info,
                                                 std::optional<std::int64_t>& rowid_out) noexcept {
    BtreeWriteSession* const ws = ActiveWriteSessionFast(token);
    return ws != nullptr && ws->TryFindIndexPrefixRowIdFast(root_page, key, info, rowid_out);
  }

  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      std::uint64_t token, PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->TryBulkBuildInt64Index(root_page, sorted_pairs);
  }

  [[nodiscard]] Result<bool> TryBulkBuildRealIndex(
      std::uint64_t token, PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->TryBulkBuildRealIndex(root_page, sorted_pairs);
  }

  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtree(std::uint64_t token, PageNumber root_page) {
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

  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtree(std::uint64_t token, PageNumber root_page,
                                                        IndexComparisonInfo comparison_info) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->OpenIndexBtreeForEpoch(root_page, std::move(comparison_info),
                                                 writer->second);
  }

  [[nodiscard]] bool TryOpenIndexBtreeFast(std::uint64_t token, PageNumber root_page,
                                           const IndexComparisonInfo& comparison_info,
                                           std::optional<IndexBtreeWriter>& out) noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return active != nullptr && active->options.access == StatementAccess::Write &&
           writer_.has_value() && !active->epoch_ended &&
           writer_->TryOpenIndexBtreeFastForEpoch(root_page, comparison_info, active->writer_epoch,
                                                  out);
  }

  [[nodiscard]] Status DropBtree(std::uint64_t token, PageNumber root_page) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->DropBtree(root_page);
  }

  [[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropBtreeAndCompactRoot(
      std::uint64_t token, PageNumber root_page) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->DropBtreeAndCompactRoot(root_page);
  }

  [[nodiscard]] Result<std::uint32_t> RunIncrementalVacuum(std::uint64_t token,
                                                           HeaderFieldValue max_pages) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return writer->first->RunIncrementalVacuum(max_pages.value);
  }

  void SetPendingAutoVacuumMode(AutoVacuumMode mode) noexcept { pending_auto_vacuum_mode_ = mode; }

  [[nodiscard]] std::optional<AutoVacuumMode> pending_auto_vacuum_mode() const noexcept {
    return pending_auto_vacuum_mode_;
  }

  [[nodiscard]] AutoVacuumMode effective_auto_vacuum_mode() const noexcept {
    if (const DatabaseHeader* const hdr = pager_->header();
        hdr != nullptr && pager_->page_count() != 0U) {
      if (hdr->largest_root_page().value() == 0U) {
        return AutoVacuumMode::None;
      }
      return hdr->incremental_vacuum() != 0U ? AutoVacuumMode::Incremental : AutoVacuumMode::Full;
    }
    return pending_auto_vacuum_mode_.value_or(AutoVacuumMode::None);
  }

 private:
  [[nodiscard]] bool HasAnyActiveStatement() const noexcept {
    return (active_read_count_ + active_write_count_) > 0U;
  }

  void AddActiveStatementReserved(ActiveStatement stmt) {
    const StatementAccess access = stmt.options.access;
    if (!primary_active_.has_value()) {
      primary_active_.emplace(stmt);
    } else {
      extra_active_.push_back(stmt);
    }
    if (access == StatementAccess::Read) {
      ++active_read_count_;
    } else {
      ++active_write_count_;
    }
  }

  void RemoveActiveStatement(std::uint64_t token) noexcept {
    if (primary_active_.has_value() && primary_active_->token == token) {
      if (primary_active_->options.access == StatementAccess::Read) {
        --active_read_count_;
      } else {
        --active_write_count_;
      }
      if (!extra_active_.empty()) {
        primary_active_.emplace(extra_active_.back());
        extra_active_.pop_back();
      } else {
        primary_active_.reset();
      }
      return;
    }
    for (std::size_t i = 0U; i < extra_active_.size(); ++i) {
      if (extra_active_[i].token == token) {
        if (extra_active_[i].options.access == StatementAccess::Read) {
          --active_read_count_;
        } else {
          --active_write_count_;
        }
        if (i + 1U < extra_active_.size()) {
          extra_active_[i] = extra_active_.back();
        }
        extra_active_.pop_back();
        return;
      }
    }
  }

  void RemoveNewerWriteStatements(std::uint64_t after_token,
                                  bool& rolled_back_schema_change) noexcept {
    if (primary_active_.has_value() && primary_active_->options.access == StatementAccess::Write &&
        primary_active_->token > after_token) {
      rolled_back_schema_change = rolled_back_schema_change || primary_active_->schema_changed;
      EndWriterEpoch(*primary_active_);
      primary_active_.reset();
      --active_write_count_;
    }
    std::size_t idx = 0U;
    while (idx < extra_active_.size()) {
      ActiveStatement& entry = extra_active_[idx];
      if (entry.options.access == StatementAccess::Write && entry.token > after_token) {
        rolled_back_schema_change = rolled_back_schema_change || entry.schema_changed;
        EndWriterEpoch(entry);
        --active_write_count_;
        if (idx + 1U < extra_active_.size()) {
          entry = extra_active_.back();
        }
        extra_active_.pop_back();
      } else {
        ++idx;
      }
    }
    if (!primary_active_.has_value() && !extra_active_.empty()) {
      primary_active_.emplace(extra_active_.back());
      extra_active_.pop_back();
    }
  }

  void RemoveAllWriteStatements() noexcept {
    if (primary_active_.has_value() && primary_active_->options.access == StatementAccess::Write) {
      primary_active_.reset();
    }
    std::erase_if(extra_active_, [](const ActiveStatement& entry) {
      return entry.options.access == StatementAccess::Write;
    });
    if (!primary_active_.has_value() && !extra_active_.empty()) {
      primary_active_.emplace(extra_active_.back());
      extra_active_.pop_back();
    }
    active_write_count_ = 0U;
    statement_savepoints_.clear();
  }

  [[nodiscard]] Result<JournalSavepointId> CreatePagerSavepointSafely() {
    if (pager_->journal_mode() == JournalMode::Wal) {
      auto saved = database_->SaveAllCursors();
      if (!saved.has_value()) {
        return std::unexpected(std::move(saved.error()));
      }
    }
    return pager_->CreateSavepoint();
  }

  [[nodiscard]] Status ReleaseStatementSavepointEntry(ActiveStatement& active) {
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

  [[nodiscard]] BtreeCursorTripMode CursorAbortMode() const noexcept {
    return schema_changed_ ? BtreeCursorTripMode::All : BtreeCursorTripMode::WriteOnly;
  }

  [[nodiscard]] std::optional<BtreeCursorTripMode> StatementTripMode(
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

  [[nodiscard]] Status CheckSavepointNameAndWriteActivity(Utf8View name,
                                                          std::string_view busy_message) const {
    if (active_write_count_ > 0U) {
      return std::unexpected(Busy(busy_message));
    }
    if (!ValidateUtf8(name).has_value()) {
      return std::unexpected(Format("savepoint name is not valid UTF-8"));
    }
    return {};
  }

  [[nodiscard]] std::optional<std::size_t> FindSavepoint(std::string_view name) const noexcept {
    for (std::size_t index = savepoints_.size(); index > 0U; --index) {
      if (EqualSavepointName(savepoints_[index - 1U].name, name)) {
        return index - 1U;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] Status MaterializeSavepoints() {
    for (NamedSavepoint& savepoint : savepoints_) {
      if (savepoint.pager_id.has_value()) {
        continue;
      }
      auto created = CreatePagerSavepointSafely();
      if (!created.has_value()) {
        return AutomaticFullRollback(std::move(created.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_creates;
      savepoint.pager_id = *created;
    }
    return {};
  }

  [[nodiscard]] ActiveStatement* FindStatement(std::uint64_t token) noexcept {
    if (primary_active_.has_value() && primary_active_->token == token) {
      return std::addressof(*primary_active_);
    }
    for (ActiveStatement& entry : extra_active_) {
      if (entry.token == token) {
        return std::addressof(entry);
      }
    }
    return nullptr;
  }

  [[nodiscard]] const ActiveStatement* FindStatement(std::uint64_t token) const noexcept {
    if (primary_active_.has_value() && primary_active_->token == token) {
      return std::addressof(*primary_active_);
    }
    for (const ActiveStatement& entry : extra_active_) {
      if (entry.token == token) {
        return std::addressof(entry);
      }
    }
    return nullptr;
  }

  void EndWriterEpoch(ActiveStatement& active) noexcept {
    if (active.options.access == StatementAccess::Write && !active.epoch_ended &&
        writer_.has_value()) {
      writer_->EndManagedStatement(active.writer_epoch);
      active.epoch_ended = true;
    }
  }

  void EndAllWriterEpochs() noexcept {
    if (primary_active_.has_value()) {
      EndWriterEpoch(*primary_active_);
    }
    for (ActiveStatement& entry : extra_active_) {
      EndWriterEpoch(entry);
    }
  }

  [[nodiscard]] Status FinishReadStatement(std::uint64_t token) {
    if (FindStatement(token) == nullptr) {
      return std::unexpected(Internal("active read statement is absent"));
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

  [[nodiscard]] Status PerformFullRollback(std::optional<BtreeCursorTripMode> trip_mode) {
    if (schema_changed_) {
      schema_reset_pending_ = true;
    }
    rollback_attempt_ = RollbackAttempt{.trip_mode = trip_mode, .cursor_fence = std::nullopt};
    terminal_phase_ = TerminalPhase::RollbackAttempt;
    return ContinueRollback();
  }

  [[nodiscard]] Status AutomaticFullRollback(Error primary,
                                             std::optional<BtreeCursorTripMode> trip_mode) {
    EndAllWriterEpochs();
    RemoveAllWriteStatements();
    writer_.reset();
    auto rolled_back = PerformFullRollback(trip_mode);
    if (!rolled_back.has_value()) {
      return std::unexpected(CombineErrors(primary, rolled_back.error(), "full rollback"));
    }
    return std::unexpected(std::move(primary));
  }

  [[nodiscard]] Status ContinueCommit() {
    switch (pager_->state()) {
      case PagerState::Open:
        ResetTransactionMetadataOnly();
        return {};
      case PagerState::Reader:
        terminal_phase_ = TerminalPhase::CommitCleanup;
        return FinishReadCleanup();
      case PagerState::WriterLocked:
      case PagerState::WriterCacheModified:
      case PagerState::WriterDatabaseModified:
      case PagerState::WriterFinished:
      case PagerState::Error:
        break;
    }
    if (auto saved = database_->SaveAllCursors(); !saved.has_value()) {
      if (!autocommit()) {
        terminal_phase_ = TerminalPhase::None;
      }
      return saved;
    }
    if (pager_->header() != nullptr && pager_->header()->largest_root_page().value() != 0U &&
        pager_->header()->incremental_vacuum() == 0U && pager_->transaction_modified() &&
        !pager_->is_final_image() && pager_->state() != PagerState::WriterFinished) {
      auto vac = writer_.has_value() ? writer_->RunIncrementalVacuum(0U)
                                     : BtreeWriteSession::RunAutoVacuumOnCommit(*database_);
      if (!vac.has_value()) {
        if (!autocommit()) {
          terminal_phase_ = TerminalPhase::None;
        }
        return std::unexpected(std::move(vac.error()));
      }
    }
    const std::uint64_t generation_before_commit = pager_->write_transaction_generation();
    auto committed = pager_->Commit();
    if (!committed.has_value()) {
      if (pager_->state() == PagerState::WriterFinished) {
        writer_.reset();
        terminal_phase_ = TerminalPhase::CommitCleanup;
      } else if (committed.error().code() == ErrorCode::Busy && !autocommit() &&
                 pager_->write_transaction_generation() == generation_before_commit) {
        // Explicit COMMIT hit lock contention before sealing the write phase:
        // keep writer_ and the transaction open so the caller can continue
        // mutating, retry COMMIT, or execute ROLLBACK.
        terminal_phase_ = TerminalPhase::None;
      } else {
        writer_.reset();
        terminal_phase_ = TerminalPhase::CommitAttempt;
      }
      return committed;
    }
    writer_.reset();
    ++counters_.pager_commits;
    terminal_phase_ = TerminalPhase::CommitCleanup;
    return FinishReadCleanup();
  }

  [[nodiscard]] Status ContinueRollback() {
    if (terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return FinishRollbackCleanup();
    }
    if (!rollback_attempt_.cursor_fence.has_value()) {
      rollback_attempt_.cursor_fence.emplace(
          database_->PrepareRollbackCursors(rollback_attempt_.trip_mode));
    }
    switch (pager_->state()) {
      case PagerState::Open:
      case PagerState::Reader:
        terminal_phase_ = TerminalPhase::RollbackCleanup;
        return FinishRollbackCleanup();
      case PagerState::WriterLocked:
      case PagerState::WriterCacheModified:
      case PagerState::WriterDatabaseModified:
      case PagerState::WriterFinished:
      case PagerState::Error:
        break;
    }
    auto rolled_back = pager_->Rollback();
    if (!rolled_back.has_value()) {
      terminal_phase_ = TerminalPhase::RollbackAttempt;
      return rolled_back;
    }
    ++counters_.pager_rollbacks;
    terminal_phase_ = TerminalPhase::RollbackCleanup;
    return FinishRollbackCleanup();
  }

  [[nodiscard]] Status EndReadForCompletion() {
    if (active_read_count_ > 0U) {
      // Surviving read statements still require the pager's Reader snapshot.
      return {};
    }
    if (pager_->state() == PagerState::Reader) {
      auto ended = pager_->EndRead();
      if (!ended.has_value()) {
        return ended;
      }
    } else if (pager_->state() != PagerState::Open) {
      return std::unexpected(Misuse("pager terminal cleanup is not ready"));
    }
    return {};
  }

  [[nodiscard]] Status FinishReadCleanup() {
    auto ended = EndReadForCompletion();
    if (!ended.has_value()) {
      return ended;
    }
    ResetTransactionMetadataOnly();
    return {};
  }

  [[nodiscard]] Status FinishRollbackCleanup() {
    if (!rollback_attempt_.cursor_fence.has_value()) {
      return std::unexpected(Internal("rollback cursor fence outcome is missing"));
    }
    auto ended = EndReadForCompletion();
    if (!ended.has_value()) {
      const Status& fence = *rollback_attempt_.cursor_fence;
      return fence.has_value() ? std::move(ended)
                               : Status{std::unexpected(CombineErrors(fence.error(), ended.error(),
                                                                      "rollback read cleanup"))};
    }
    Status outcome = std::move(*rollback_attempt_.cursor_fence);
    ResetTransactionMetadataOnly();
    return outcome;
  }

  void ResetTransactionMetadataOnly() noexcept {
    writer_.reset();
    RemoveAllWriteStatements();
    savepoints_.clear();
    transaction_state_ = TransactionState::Autocommit;
    terminal_phase_ = TerminalPhase::None;
    concurrent_transaction_ = false;
    if (pager_->concurrent_tracking() && !pager_->in_write_transaction()) {
      pager_->DisarmConcurrentTransaction();
    }
    schema_changed_ = false;
    rollback_attempt_ = {};
  }

  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_;
  std::optional<BtreeWriteSession> writer_;
  std::optional<ActiveStatement> primary_active_;
  std::vector<ActiveStatement> extra_active_;
  std::size_t active_read_count_ = 0U;
  std::size_t active_write_count_ = 0U;
  std::vector<StatementSavepointEntry> statement_savepoints_;
  std::vector<NamedSavepoint> savepoints_;
  std::uint64_t next_statement_token_ = 0;
  TransactionState transaction_state_ = TransactionState::Autocommit;
  TerminalPhase terminal_phase_ = TerminalPhase::None;
  bool concurrent_transaction_ = false;
  bool schema_changed_ = false;
  bool schema_reset_pending_ = false;
  RollbackAttempt rollback_attempt_;
  TransactionWorkCounters counters_;
  std::optional<AutoVacuumMode> pending_auto_vacuum_mode_;
  std::unique_ptr<TransactionStatement::Impl> reusable_statement_;
  std::unique_ptr<TransactionWriter> reusable_writer_;
  TransactionWriter fast_writer_;
};

}  // namespace transaction_detail

struct TransactionStatement::Impl final {
  Impl(std::shared_ptr<transaction_detail::CoordinatorState> shared_state, std::uint64_t value,
       StatementAccess statement_access, std::unique_ptr<TransactionWriter> capability) noexcept
      : state(std::move(shared_state)),
        token(value),
        access(statement_access),
        writer(std::move(capability)) {}

  std::shared_ptr<transaction_detail::CoordinatorState> state;
  std::uint64_t token;
  StatementAccess access;
  std::unique_ptr<TransactionWriter> writer;
};

namespace transaction_detail {
CoordinatorState::CoordinatorState(std::unique_ptr<BtreeDatabase> database) noexcept
    : database_(std::move(database)), pager_(&database_->pager()), fast_writer_(*this, 0U) {}

CoordinatorState::~CoordinatorState() = default;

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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
  return state_->InitializeDatabase(token_, options);
}

Result<TableBtreeWriter> TransactionWriter::CreateTableBtree() {
  return state_->CreateTableBtree(token_);
}

Result<IndexBtreeWriter> TransactionWriter::CreateIndexBtree(IndexComparisonInfo comparison_info) {
  return state_->CreateIndexBtree(token_, std::move(comparison_info));
}

Result<std::uint32_t> TransactionWriter::IncrementSchemaCookie() {
  return state_->IncrementSchemaCookie(token_);
}

Status TransactionWriter::SetSchemaCookie(std::uint32_t cookie) {
  return state_->SetSchemaCookie(token_,
                                 transaction_detail::CoordinatorState::HeaderFieldValue{cookie});
}

Status TransactionWriter::SetUserVersion(std::uint32_t user_version) {
  return state_->SetUserVersion(
      token_, transaction_detail::CoordinatorState::HeaderFieldValue{user_version});
}

Status TransactionWriter::SetIncrementalVacuumFlag(std::uint32_t value) {
  return state_->SetIncrementalVacuumFlag(
      token_, transaction_detail::CoordinatorState::HeaderFieldValue{value});
}

Status TransactionWriter::SetApplicationId(std::uint32_t application_id) {
  return state_->SetApplicationId(
      token_, transaction_detail::CoordinatorState::HeaderFieldValue{application_id});
}

Status TransactionWriter::EnsureMinimumSchemaFormat(DatabaseSchemaFormat minimum_format) {
  return state_->EnsureMinimumSchemaFormat(token_, minimum_format);
}

Status TransactionWriter::ReplaceDatabasePages(std::span<const ByteView> pages) {
  return state_->ReplaceDatabasePages(token_, pages);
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
  return state_->TryInsertTableRightmostFast(token_, root_page, rowid, payload);
}

bool TransactionWriter::TryValidateTableWriteRootFast(PageNumber root_page) noexcept {
  return state_->TryValidateTableWriteRootFast(token_, root_page);
}
bool TransactionWriter::TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept {
  return state_->TryOpenWriteRootFast(token_, root_page, is_table);
}
BtreeWriteSession* TransactionWriter::TryActiveWriteSessionFast() noexcept {
  return state_->ActiveWriteSessionFast(token_);
}
bool TransactionWriter::TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                                  bool& found_out,
                                                  TableLeafHint* hint_out) noexcept {
  return state_->TryContainsTableRowIdFast(token_, root_page, rowid, found_out, hint_out);
}
bool TransactionWriter::TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                            std::optional<TableLeafHint> hint, bool& found_out,
                                            ByteView& local_payload_out,
                                            TableLeafHint* hint_out) noexcept {
  return state_->TryPeekTableRowFast(token_, root_page, rowid, hint, found_out, local_payload_out,
                                     hint_out);
}
bool TransactionWriter::TryUpdateTableInPlaceFast(PageNumber root_page, std::int64_t rowid,
                                                  ByteView payload,
                                                  std::optional<TableLeafHint> hint) noexcept {
  return state_->TryUpdateTableInPlaceFast(token_, root_page, rowid, payload, hint);
}
bool TransactionWriter::TryDeleteTableFast(PageNumber root_page, std::int64_t rowid,
                                           bool& deleted_out,
                                           std::optional<TableLeafHint> hint) noexcept {
  return state_->TryDeleteTableFast(token_, root_page, rowid, deleted_out, hint);
}
IndexFastMutationStatus TransactionWriter::TryInsertIndexFast(
    PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
    std::optional<std::size_t> unique_key_count) noexcept {
  return state_->TryInsertIndexFast(token_, root_page, values, info, unique_key_count);
}
IndexFastMutationStatus TransactionWriter::TryDeleteIndexFast(
    PageNumber root_page, std::span<const SqlValue> values,
    const IndexComparisonInfo& info) noexcept {
  return state_->TryDeleteIndexFast(token_, root_page, values, info);
}
bool TransactionWriter::TryFindIndexPrefixRowIdFast(
    PageNumber root_page, std::span<const SqlValue> key, const IndexComparisonInfo& info,
    std::optional<std::int64_t>& rowid_out) noexcept {
  return state_->TryFindIndexPrefixRowIdFast(token_, root_page, key, info, rowid_out);
}

Result<bool> TransactionWriter::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  return state_->TryBulkBuildInt64Index(token_, root_page, sorted_pairs);
}

Result<bool> TransactionWriter::TryBulkBuildRealIndex(
    PageNumber root_page, std::span<const BulkIndexRealPair> sorted_pairs) {
  return state_->TryBulkBuildRealIndex(token_, root_page, sorted_pairs);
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
  return state_->DropBtree(token_, root_page);
}

Result<std::optional<BtreeRelocatedRoot>> TransactionWriter::DropBtreeAndCompactRoot(
    PageNumber root_page) {
  return state_->DropBtreeAndCompactRoot(token_, root_page);
}

Result<std::uint32_t> TransactionWriter::RunIncrementalVacuum(std::uint32_t max_pages) {
  return state_->RunIncrementalVacuum(
      token_, transaction_detail::CoordinatorState::HeaderFieldValue{max_pages});
}

BtreeDatabase* TransactionWriter::TryDatabase() noexcept {
  return state_ != nullptr ? state_->TryWriterDatabase(token_) : nullptr;
}

Status TransactionWriter::RandomBytes(MutableByteView output) {
  return state_->WriterRandomBytes(token_, output);
}

Result<TransactionCoordinator> TransactionCoordinator::Open(
    std::unique_ptr<BtreeDatabase> database) {
  if (database == nullptr) {
    return std::unexpected(Misuse("transaction coordinator requires a B-tree database"));
  }
  const Pager& pager = database->pager();
  if (!pager.writable()) {
    return std::unexpected(Misuse("transaction coordinator requires a writable pager"));
  }
  if (pager.state() != PagerState::Open || pager.in_read_transaction()) {
    return std::unexpected(Misuse("transaction coordinator requires an idle pager"));
  }
  try {
    auto state = std::make_shared<transaction_detail::CoordinatorState>(std::move(database));
    return TransactionCoordinator{std::move(state)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<TransactionCoordinator> TransactionCoordinator::OpenReadOnly(
    std::unique_ptr<BtreeDatabase> database) {
  if (database == nullptr) {
    return std::unexpected(Misuse("transaction coordinator requires a B-tree database"));
  }
  const Pager& pager = database->pager();
  if (pager.state() != PagerState::Open || pager.in_read_transaction()) {
    return std::unexpected(Misuse("transaction coordinator requires an idle pager"));
  }
  try {
    auto state = std::make_shared<transaction_detail::CoordinatorState>(std::move(database));
    return TransactionCoordinator{std::move(state)};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool TransactionCoordinator::valid() const noexcept { return state_ != nullptr; }

bool TransactionCoordinator::autocommit() const noexcept {
  return state_ == nullptr || state_->autocommit();
}

TransactionState TransactionCoordinator::state() const noexcept {
  return state_ == nullptr ? TransactionState::Autocommit : state_->state();
}

bool TransactionCoordinator::statement_active() const noexcept {
  return state_ != nullptr && state_->statement_active();
}

std::size_t TransactionCoordinator::active_statement_count() const noexcept {
  return state_ == nullptr ? 0U : state_->active_statement_count();
}

std::size_t TransactionCoordinator::active_write_statement_count() const noexcept {
  return state_ == nullptr ? 0U : state_->active_write_statement_count();
}

std::optional<TransactionCompletionKind> TransactionCoordinator::pending_completion()
    const noexcept {
  return state_ == nullptr ? std::nullopt : state_->pending_completion();
}

std::size_t TransactionCoordinator::savepoint_count() const noexcept {
  return state_ == nullptr ? 0U : state_->savepoint_count();
}

std::optional<PagerState> TransactionCoordinator::pager_state() const noexcept {
  return state_ == nullptr ? std::nullopt : std::optional<PagerState>{state_->pager_state()};
}

DatabaseLock TransactionCoordinator::database_lock() const noexcept {
  return state_ == nullptr ? DatabaseLock::None : state_->database_lock();
}

JournalMode TransactionCoordinator::journal_mode() const noexcept {
  return state_ == nullptr ? JournalMode::Delete : state_->journal_mode();
}

Result<JournalMode> TransactionCoordinator::SetJournalMode(JournalMode mode) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->SetJournalMode(mode);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<WalCheckpointResult> TransactionCoordinator::CheckpointWal(WalCheckpointMode mode) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->CheckpointWal(mode);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void TransactionCoordinator::SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
  if (state_ != nullptr) {
    state_->SetWalAutoCheckpoint(frame_threshold);
  }
}

std::uint32_t TransactionCoordinator::wal_auto_checkpoint() const noexcept {
  return state_ == nullptr ? 0U : state_->wal_auto_checkpoint();
}

Status TransactionCoordinator::SetEmptyDatabasePageSize(ByteCount page_size) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  return state_->SetEmptyDatabasePageSize(page_size);
}

void TransactionCoordinator::SetPendingAutoVacuumMode(AutoVacuumMode mode) noexcept {
  if (state_ != nullptr) {
    state_->SetPendingAutoVacuumMode(mode);
  }
}

std::optional<AutoVacuumMode> TransactionCoordinator::pending_auto_vacuum_mode() const noexcept {
  return state_ == nullptr ? std::nullopt : state_->pending_auto_vacuum_mode();
}

AutoVacuumMode TransactionCoordinator::effective_auto_vacuum_mode() const noexcept {
  return state_ == nullptr ? AutoVacuumMode::None : state_->effective_auto_vacuum_mode();
}

void TransactionCoordinator::SetCacheCapacityPages(std::size_t capacity_pages) noexcept {
  if (state_ != nullptr) {
    state_->SetCacheCapacityPages(capacity_pages);
  }
}

void TransactionCoordinator::SetSynchronousMode(SynchronousMode mode) noexcept {
  if (state_ != nullptr) {
    state_->SetSynchronousMode(mode);
  }
}

void TransactionCoordinator::SetSynchronousLevel(std::uint8_t level) noexcept {
  if (state_ != nullptr) {
    state_->SetSynchronousLevel(level);
  }
}

SynchronousMode TransactionCoordinator::synchronous_mode() const noexcept {
  return state_ == nullptr ? SynchronousMode::Full : state_->synchronous_mode();
}

std::uint8_t TransactionCoordinator::synchronous_level() const noexcept {
  return state_ == nullptr ? static_cast<std::uint8_t>(SynchronousMode::Full)
                           : state_->synchronous_level();
}

TransactionWorkCounters TransactionCoordinator::work_counters() const noexcept {
  return state_ == nullptr ? TransactionWorkCounters{} : state_->work_counters();
}

bool TransactionCoordinator::TakeSchemaResetRequest() noexcept {
  return state_ != nullptr && state_->TakeSchemaResetRequest();
}

void TransactionCoordinator::SetBusyHandler(BusyHandler handler) {
  if (state_ != nullptr) {
    state_->SetBusyHandler(std::move(handler));
  }
}

void TransactionCoordinator::SetBusyTimeout(std::chrono::milliseconds timeout) {
  if (state_ != nullptr) {
    state_->SetBusyTimeout(timeout);
  }
}

void TransactionCoordinator::SetInterruptFlag(const std::atomic<bool>* flag) noexcept {
  if (state_ != nullptr) {
    state_->SetInterruptFlag(flag);
  }
}

Status TransactionCoordinator::Begin(TransactionMode mode) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->Begin(mode);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::Commit() {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->Commit();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::Rollback() {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->Rollback();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::Savepoint(Utf8View name) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->Savepoint(name);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::Release(Utf8View name) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->Release(name);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status TransactionCoordinator::RollbackTo(Utf8View name) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->RollbackTo(name);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<TransactionStatement> TransactionCoordinator::BeginStatement(
    TransactionStatementOptions options) {
  if (state_ == nullptr) {
    return std::unexpected(Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
    return std::unexpected(SchemaChanged("transaction statement is stale"));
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
