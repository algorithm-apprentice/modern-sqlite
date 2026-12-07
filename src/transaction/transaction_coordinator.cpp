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

namespace modern_sqlite {
namespace {

[[nodiscard]] Error MakeError(ErrorCode code, std::string_view message) noexcept {
  try {
    return Error::Create(code, std::string{message});
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] Error Misuse(std::string_view message) noexcept {
  return MakeError(ErrorCode::kMisuse, message);
}

[[nodiscard]] Error Generic(std::string_view message) noexcept {
  return MakeError(ErrorCode::kGeneric, message);
}

[[nodiscard]] Error Format(std::string_view message) noexcept {
  return MakeError(ErrorCode::kFormat, message);
}

[[nodiscard]] Error Internal(std::string_view message) noexcept {
  return MakeError(ErrorCode::kInternal, message);
}

[[nodiscard]] Error Busy(std::string_view message) noexcept {
  return MakeError(ErrorCode::kBusy, message);
}

[[nodiscard]] Error SchemaChanged(std::string_view message) noexcept {
  return MakeError(ErrorCode::kSchemaChanged, message);
}

[[nodiscard]] Error TooLarge(std::string_view message) noexcept {
  return MakeError(ErrorCode::kTooLarge, message);
}

[[nodiscard]] Error CombineErrors(const Error& primary, const Error& cleanup,
                                  std::string_view context) noexcept {
  try {
    std::string message{primary.message()};
    message.append("; ");
    message.append(context);
    message.append(" failed with ");
    message.append(ErrorCodeName(cleanup.code()));
    message.append(": ");
    message.append(cleanup.message());
    auto combined = Error::FromSqliteCode(primary.sqlite_code(), std::move(message));
    if (combined.has_value()) {
      return std::move(*combined);
    }
    return MakeError(primary.code(), primary.message());
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] bool EqualSavepointName(std::string_view left, std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0U; index < left.size(); ++index) {
    const auto left_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(left[index]));
    const auto right_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(right[index]));
    if (SqliteToLower(left_byte) != SqliteToLower(right_byte)) {
      return false;
    }
  }
  return true;
}

}  // namespace

namespace transaction_detail {

enum class TerminalPhase : std::uint8_t {
  kNone,
  kCommitAttempt,
  kCommitCleanup,
  kRollbackAttempt,
  kRollbackCleanup,
};

struct ActiveStatement {
  std::uint64_t token;
  TransactionStatementOptions options;
  bool implicit;
  bool epoch_ended = false;
  std::optional<JournalSavepointId> savepoint;
};

struct NamedSavepoint {
  std::string name;
  std::optional<JournalSavepointId> pager_id;
};

struct RollbackAttempt {
  std::optional<BtreeCursorTripMode> trip_mode;
  std::optional<Status> cursor_fence;
};

class CoordinatorState final {
 public:
  explicit CoordinatorState(std::unique_ptr<BtreeDatabase> database) noexcept;
  CoordinatorState(const CoordinatorState&) = delete;
  CoordinatorState& operator=(const CoordinatorState&) = delete;
  CoordinatorState(CoordinatorState&&) = delete;
  CoordinatorState& operator=(CoordinatorState&&) = delete;
  ~CoordinatorState();

  [[nodiscard]] bool autocommit() const noexcept {
    return transaction_state_ == TransactionState::kAutocommit;
  }

  [[nodiscard]] TransactionState state() const noexcept { return transaction_state_; }

  [[nodiscard]] bool statement_active() const noexcept { return active_.has_value(); }

  [[nodiscard]] std::optional<TransactionCompletionKind> pending_completion() const noexcept {
    switch (terminal_phase_) {
      case TerminalPhase::kCommitAttempt:
      case TerminalPhase::kCommitCleanup:
        return TransactionCompletionKind::Commit;
      case TerminalPhase::kRollbackAttempt:
      case TerminalPhase::kRollbackCleanup:
        return TransactionCompletionKind::Rollback;
      case TerminalPhase::kNone:
        return std::nullopt;
    }
    std::terminate();
  }

  [[nodiscard]] std::size_t savepoint_count() const noexcept { return savepoints_.size(); }

  [[nodiscard]] PagerState pager_state() const noexcept { return pager_->state(); }

  [[nodiscard]] DatabaseLock database_lock() const noexcept { return pager_->database_lock(); }

  [[nodiscard]] JournalMode journal_mode() const noexcept { return pager_->journal_mode(); }

  [[nodiscard]] Result<JournalMode> SetJournalMode(JournalMode mode) {
    if (active_.has_value()) {
      return std::unexpected(Busy("cannot change journal mode with an active statement"));
    }
    if (terminal_phase_ != TerminalPhase::kNone ||
        transaction_state_ != TransactionState::kAutocommit ||
        pager_->state() != PagerState::kOpen) {
      return std::unexpected(
          Misuse("cannot change journal mode inside an active or pending transaction"));
    }
    return pager_->SetJournalMode(mode);
  }

  [[nodiscard]] Result<WalCheckpointResult> CheckpointWal(WalCheckpointMode mode) {
    if (active_.has_value()) {
      return std::unexpected(Busy("cannot checkpoint WAL with an active statement"));
    }
    if (terminal_phase_ != TerminalPhase::kNone || pager_->state() != PagerState::kOpen) {
      return std::unexpected(MakeError(ErrorCode::kLocked, "database table is locked"));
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
    if (active_.has_value() || terminal_phase_ != TerminalPhase::kNone ||
        pager_->state() != PagerState::kOpen) {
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

  [[nodiscard]] BtreeDatabase& WriterDatabase(std::uint64_t token) noexcept {
    if (!active_.has_value() || active_->token != token ||
        active_->options.access != StatementAccess::kWrite) {
      std::terminate();
    }
    return *database_;
  }

  [[nodiscard]] Status WriterRandomBytes(std::uint64_t token, MutableByteView output) {
    if (!active_.has_value() || active_->token != token ||
        active_->options.access != StatementAccess::kWrite) {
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
                                               bool require_reusable_stmt = true) noexcept {
    if (terminal_phase_ != TerminalPhase::kNone || active_.has_value() ||
        options.access != StatementAccess::kRead ||
        options.rollback != StatementRollbackMode::kStatement ||
        next_statement_token_ == std::numeric_limits<std::uint64_t>::max() ||
        (require_reusable_stmt && reusable_statement_ == nullptr)) {
      return false;
    }
    const bool implicit = transaction_state_ == TransactionState::kAutocommit;
    if (pager_->state() == PagerState::kOpen) {
      if (!pager_->TryBeginExclusiveMemoryRead() && !pager_->TryBeginFastWalRead()) {
        return false;
      }
      ++counters_.pager_read_begins;
    }
    ++next_statement_token_;
    token_out = next_statement_token_;
    options.uses_statement_journal = false;
    active_ = ActiveStatement{
        .token = token_out,
        .options = options,
        .implicit = implicit,
        .epoch_ended = false,
        .savepoint = std::nullopt,
    };
    return true;
  }

  [[nodiscard]] bool TryBeginFastExplicitWriteToken(TransactionStatementOptions options,
                                                    std::uint64_t& token_out,
                                                    TransactionWriter*& writer_out) noexcept {
    if (terminal_phase_ != TerminalPhase::kNone || active_.has_value() ||
        options.access != StatementAccess::kWrite || options.read_only ||
        (options.rollback != StatementRollbackMode::kStatement &&
         options.rollback != StatementRollbackMode::kTransaction) ||
        options.uses_statement_journal || transaction_state_ == TransactionState::kAutocommit ||
        !pager_->writable() || !pager_->in_write_transaction() || !savepoints_.empty() ||
        !writer_.has_value() ||
        next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
      return false;
    }
    if (!writer_->TryBeginManagedStatementFast()) {
      return false;
    }
    ++next_statement_token_;
    token_out = next_statement_token_;
    fast_writer_.token_ = token_out;
    writer_out = &fast_writer_;
    active_ = ActiveStatement{
        .token = token_out,
        .options = options,
        .implicit = false,
        .epoch_ended = false,
        .savepoint = std::nullopt,
    };
    return true;
  }

  [[nodiscard]] bool TrySucceedFastStatement(std::uint64_t token) noexcept {
    if (!active_.has_value() || active_->token != token ||
        terminal_phase_ != TerminalPhase::kNone) {
      return false;
    }
    if (active_->options.access == StatementAccess::kRead) {
      if (!active_->implicit) {
        active_.reset();
        return true;
      }
      if (!pager_->TryEndExclusiveMemoryRead() && !pager_->TryEndFastWalRead()) {
        return false;
      }
      active_.reset();
      return true;
    }
    if (active_->implicit || active_->savepoint.has_value() ||
        pager_->write_failure_code().has_value()) {
      return false;
    }
    EndActiveWriterEpoch();
    active_.reset();
    return true;
  }

  [[nodiscard]] bool TryBeginFastExplicitWriteStatement(
      TransactionStatementOptions options, std::uint64_t& token_out,
      std::unique_ptr<TransactionWriter>& writer_out) noexcept {
    if (terminal_phase_ != TerminalPhase::kNone || active_.has_value() ||
        options.access != StatementAccess::kWrite || options.read_only ||
        (options.rollback != StatementRollbackMode::kStatement &&
         options.rollback != StatementRollbackMode::kTransaction) ||
        options.uses_statement_journal || transaction_state_ == TransactionState::kAutocommit ||
        !pager_->writable() || !pager_->in_write_transaction() || !savepoints_.empty() ||
        !writer_.has_value() || reusable_statement_ == nullptr || reusable_writer_ == nullptr ||
        next_statement_token_ == std::numeric_limits<std::uint64_t>::max()) {
      return false;
    }
    if (!writer_->TryBeginManagedStatementFast()) {
      return false;
    }
    ++next_statement_token_;
    token_out = next_statement_token_;
    writer_out = std::move(reusable_writer_);
    writer_out->token_ = token_out;
    active_ = ActiveStatement{
        .token = token_out,
        .options = options,
        .implicit = false,
        .epoch_ended = false,
        .savepoint = std::nullopt,
    };
    return true;
  }

  [[nodiscard]] Result<std::uint64_t> ReserveStatementToken(TransactionStatementOptions options) {
    if (terminal_phase_ != TerminalPhase::kNone) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new statement"));
    }
    if (options.access == StatementAccess::kWrite && !pager_->writable()) {
      return std::unexpected(
          MakeError(ErrorCode::kReadOnly, "attempt to write a readonly database"));
    }
    if (active_.has_value()) {
      return std::unexpected(Busy("another transaction statement is active"));
    }
    switch (options.access) {
      case StatementAccess::kRead:
      case StatementAccess::kWrite:
        break;
      default:
        return std::unexpected(Misuse("statement access mode is invalid"));
    }
    switch (options.rollback) {
      case StatementRollbackMode::kTransaction:
      case StatementRollbackMode::kStatement:
        break;
      default:
        return std::unexpected(Misuse("statement rollback mode is invalid"));
    }
    if (options.access == StatementAccess::kRead &&
        options.rollback == StatementRollbackMode::kTransaction) {
      return std::unexpected(Misuse("read statements cannot request transaction rollback"));
    }
    if (options.access == StatementAccess::kWrite && options.read_only) {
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
    const bool resource_error = cause == ErrorCode::kOutOfMemory || cause == ErrorCode::kFull;
    const bool full_rollback =
        cause == ErrorCode::kIo || (cause == ErrorCode::kInterrupted && !options.read_only) ||
        (resource_error && (options.access == StatementAccess::kRead ||
                            options.rollback == StatementRollbackMode::kTransaction ||
                            !options.uses_statement_journal));
    if (full_rollback && !active_.has_value() && terminal_phase_ == TerminalPhase::kNone &&
        (!autocommit() || pager_->state() != PagerState::kOpen)) {
      const auto trip_mode = StatementTripMode(options, autocommit(), cause);
      auto failed = AutomaticFullRollback(std::move(error), trip_mode);
      if (failed.has_value()) {
        std::terminate();
      }
      return std::move(failed.error());
    }
    return error;
  }

  [[nodiscard]] Status BeginFreshWriteTransaction(bool acquire_exclusive) {
    std::uint32_t busy_attempts = 0;
    while (true) {
      auto begun_read = pager_->BeginRead(busy_attempts);
      if (!begun_read.has_value()) {
        return begun_read;
      }
      ++counters_.pager_read_begins;
      auto begun_write = pager_->BeginWrite();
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
      if (primary.code() != ErrorCode::kBusy) {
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
    if (active_.has_value()) {
      return std::unexpected(Busy("cannot begin a transaction with an active statement"));
    }
    if (terminal_phase_ != TerminalPhase::kNone) {
      return std::unexpected(Misuse("transaction cleanup must finish before begin"));
    }
    if (transaction_state_ != TransactionState::kAutocommit ||
        pager_->state() != PagerState::kOpen) {
      return std::unexpected(Misuse("cannot start a transaction within a transaction"));
    }
    switch (mode) {
      case TransactionMode::kDeferred:
        transaction_state_ = TransactionState::kExplicit;
        return {};
      case TransactionMode::kImmediate:
      case TransactionMode::kExclusive:
        break;
      default:
        return std::unexpected(Misuse("transaction mode is invalid"));
    }

    auto begun = BeginFreshWriteTransaction(mode == TransactionMode::kExclusive);
    if (!begun.has_value()) {
      return begun;
    }
    transaction_state_ = TransactionState::kExplicit;
    return {};
  }

  [[nodiscard]] Status Commit() {
    if (active_.has_value()) {
      return std::unexpected(Busy("cannot commit with an active statement"));
    }
    if (terminal_phase_ == TerminalPhase::kRollbackAttempt ||
        terminal_phase_ == TerminalPhase::kRollbackCleanup) {
      return std::unexpected(Misuse("rollback cleanup cannot be completed by commit"));
    }
    if (terminal_phase_ == TerminalPhase::kCommitAttempt ||
        terminal_phase_ == TerminalPhase::kCommitCleanup) {
      return ContinueCommit();
    }
    if (transaction_state_ == TransactionState::kAutocommit) {
      return std::unexpected(Misuse("cannot commit without an active transaction"));
    }

    if (pager_->state() == PagerState::kOpen) {
      ResetLogicalState();
      return {};
    }
    terminal_phase_ = TerminalPhase::kCommitAttempt;
    return ContinueCommit();
  }

  [[nodiscard]] Status Rollback() {
    if (terminal_phase_ == TerminalPhase::kCommitCleanup) {
      return std::unexpected(Misuse("committed transaction cleanup cannot be rolled back"));
    }
    if (terminal_phase_ == TerminalPhase::kRollbackAttempt ||
        terminal_phase_ == TerminalPhase::kRollbackCleanup) {
      return ContinueRollback();
    }
    if (transaction_state_ == TransactionState::kAutocommit && !active_.has_value() &&
        pager_->state() == PagerState::kOpen && terminal_phase_ != TerminalPhase::kCommitAttempt) {
      return std::unexpected(Misuse("cannot rollback without an active transaction"));
    }

    EndActiveWriterEpoch();
    active_.reset();
    writer_.reset();
    return PerformFullRollback(CursorAbortMode());
  }

  [[nodiscard]] Status Savepoint(Utf8View name) {
    auto ready = CheckSavepointNameAndActivity(name);
    if (!ready.has_value()) {
      return ready;
    }
    if (terminal_phase_ != TerminalPhase::kNone) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new savepoint"));
    }

    std::string owned_name{name.bytes()};
    savepoints_.reserve(savepoints_.size() + 1U);
    std::optional<JournalSavepointId> pager_id;
    if (pager_->in_write_transaction()) {
      auto created = pager_->CreateSavepoint();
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
    if (transaction_state_ == TransactionState::kAutocommit) {
      transaction_state_ = TransactionState::kSavepoint;
    }
    return {};
  }

  [[nodiscard]] Status Release(Utf8View name) {
    auto ready = CheckSavepointNameAndActivity(name);
    if (!ready.has_value()) {
      return ready;
    }
    const auto found = FindSavepoint(name.bytes());
    if (!found.has_value()) {
      return std::unexpected(Generic("no such savepoint"));
    }
    if (transaction_state_ == TransactionState::kSavepoint && *found == 0U) {
      if (terminal_phase_ == TerminalPhase::kRollbackAttempt ||
          terminal_phase_ == TerminalPhase::kRollbackCleanup) {
        return std::unexpected(Misuse("rollback cleanup cannot be completed by savepoint release"));
      }
      return Commit();
    }
    if (terminal_phase_ != TerminalPhase::kNone) {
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
    auto ready = CheckSavepointNameAndActivity(name);
    if (!ready.has_value()) {
      return ready;
    }
    if (terminal_phase_ == TerminalPhase::kCommitCleanup ||
        terminal_phase_ == TerminalPhase::kRollbackAttempt ||
        terminal_phase_ == TerminalPhase::kRollbackCleanup) {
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
      terminal_phase_ = TerminalPhase::kNone;
    }
    savepoints_.erase(savepoints_.begin() + static_cast<std::ptrdiff_t>(*found + 1U),
                      savepoints_.end());
    return {};
  }

  [[nodiscard]] Status BeginStatement(TransactionStatementOptions options, std::uint64_t token) {
    if (active_.has_value()) {
      return std::unexpected(Busy("another transaction statement is active"));
    }
    if (terminal_phase_ != TerminalPhase::kNone) {
      return std::unexpected(Misuse("transaction cleanup must finish before a new statement"));
    }
    const bool implicit = transaction_state_ == TransactionState::kAutocommit;
    const bool began_read = pager_->state() == PagerState::kOpen;

    if (options.access == StatementAccess::kRead) {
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
      active_ = ActiveStatement{
          .token = token,
          .options = options,
          .implicit = implicit,
          .epoch_ended = false,
          .savepoint = std::nullopt,
      };
      return {};
    }

    if (began_read) {
      auto begun = BeginFreshWriteTransaction(false);
      if (!begun.has_value()) {
        return begun;
      }
    } else if (!pager_->in_write_transaction()) {
      // Explicit DEFERRED transaction already holding SHARED: do not drop
      // SHARED or wait on busy handler to avoid an upgrade deadlock.
      auto write = pager_->BeginWrite();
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
    if (!implicit && options.rollback == StatementRollbackMode::kStatement &&
        options.uses_statement_journal) {
      auto created = pager_->CreateSavepoint();
      if (!created.has_value()) {
        if (created.error().code() == ErrorCode::kOutOfMemory) {
          return std::unexpected(std::move(created.error()));
        }
        return AutomaticFullRollback(std::move(created.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_creates;
      statement_savepoint = *created;
    }

    if (!writer_.has_value()) {
      auto opened = BtreeWriteSession::OpenManaged(*database_);
      if (!opened.has_value()) {
        Error primary = std::move(opened.error());
        if (statement_savepoint.has_value()) {
          auto released = pager_->ReleaseSavepoint(*statement_savepoint);
          if (!released.has_value()) {
            primary = CombineErrors(primary, released.error(), "statement savepoint cleanup");
            return AutomaticFullRollback(std::move(primary), CursorAbortMode());
          }
          ++counters_.pager_savepoint_releases;
        } else if (implicit) {
          const auto trip_mode = StatementTripMode(options, implicit, primary.code());
          return AutomaticFullRollback(std::move(primary), trip_mode);
        }
        return std::unexpected(std::move(primary));
      }
      writer_ = std::move(*opened);
      ++counters_.btree_writer_opens;
    }
    auto epoch = writer_->BeginManagedStatement();
    if (!epoch.has_value()) {
      const auto trip_mode = StatementTripMode(options, implicit, epoch.error().code());
      return AutomaticFullRollback(std::move(epoch.error()), trip_mode);
    }

    active_ = ActiveStatement{
        .token = token,
        .options = options,
        .implicit = implicit,
        .epoch_ended = false,
        .savepoint = statement_savepoint,
    };
    return {};
  }

  [[nodiscard]] bool StatementValid(std::uint64_t token) const noexcept {
    return FindStatement(token) != nullptr;
  }

  [[nodiscard]] Result<BtreeWriteSession*> WriterFor(std::uint64_t token) {
    const ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
    }
    if (active->options.access != StatementAccess::kWrite || !writer_.has_value() ||
        active->epoch_ended) {
      return std::unexpected(Misuse("transaction statement has no active writer"));
    }
    return &*writer_;
  }

  [[nodiscard]] Status StatementSucceed(std::uint64_t token) {
    ActiveStatement* active = FindStatement(token);
    if (active == nullptr) {
      return std::unexpected(SchemaChanged("transaction statement is stale"));
    }
    if (terminal_phase_ == TerminalPhase::kCommitAttempt ||
        terminal_phase_ == TerminalPhase::kCommitCleanup) {
      return ContinueCommit();
    }
    if (terminal_phase_ == TerminalPhase::kRollbackAttempt ||
        terminal_phase_ == TerminalPhase::kRollbackCleanup) {
      return std::unexpected(Misuse("rollback cleanup cannot be completed by statement success"));
    }
    if (active->options.access == StatementAccess::kRead) {
      return FinishReadStatement();
    }

    EndActiveWriterEpoch();
    if (const auto failure = pager_->write_failure_code(); failure.has_value()) {
      Error error = MakeError(*failure, "write statement requires transaction rollback");
      if (!active->implicit && active->options.rollback == StatementRollbackMode::kStatement &&
          active->savepoint.has_value()) {
        return std::unexpected(std::move(error));
      }
      const auto trip_mode = StatementTripMode(active->options, active->implicit, failure);
      return AutomaticFullRollback(std::move(error), trip_mode);
    }
    if (!active->implicit) {
      if (active->savepoint.has_value()) {
        auto released = pager_->ReleaseSavepoint(*active->savepoint);
        if (!released.has_value()) {
          return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
        }
        ++counters_.pager_savepoint_releases;
      }
      active_.reset();
      return {};
    }

    writer_.reset();
    terminal_phase_ = TerminalPhase::kCommitAttempt;
    auto committed = ContinueCommit();
    if (!committed.has_value()) {
      Error primary = std::move(committed.error());
      if (terminal_phase_ == TerminalPhase::kCommitCleanup) {
        return std::unexpected(std::move(primary));
      }
      return AutomaticFullRollback(std::move(primary), std::nullopt);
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
    if (terminal_phase_ == TerminalPhase::kCommitCleanup) {
      return std::unexpected(Misuse("committed statement cleanup cannot be rolled back"));
    }
    if (terminal_phase_ == TerminalPhase::kRollbackAttempt ||
        terminal_phase_ == TerminalPhase::kRollbackCleanup) {
      return ContinueRollback();
    }
    const bool io_error = cause == ErrorCode::kIo;
    const bool interrupted = cause == ErrorCode::kInterrupted;
    const bool resource_error = cause == ErrorCode::kOutOfMemory || cause == ErrorCode::kFull;
    if (active->options.access == StatementAccess::kRead && !io_error && !resource_error &&
        (!interrupted || active->options.read_only)) {
      return FinishReadStatement();
    }

    const StatementRollbackMode effective_rollback =
        mode_override.value_or(active->options.rollback);
    EndActiveWriterEpoch();
    if (active->implicit || effective_rollback == StatementRollbackMode::kTransaction || io_error ||
        interrupted ||
        (!active->savepoint.has_value() &&
         (resource_error || !cause.has_value() || pager_->write_failure_code().has_value()))) {
      const auto trip_mode = StatementTripMode(active->options, active->implicit, cause);
      writer_.reset();
      return PerformFullRollback(trip_mode);
    }

    if (!active->savepoint.has_value()) {
      active_.reset();
      return {};
    }
    writer_.reset();
    auto rolled_back = database_->RollbackToSavepoint(*active->savepoint);
    if (!rolled_back.has_value()) {
      return AutomaticFullRollback(std::move(rolled_back.error()), CursorAbortMode());
    }
    ++counters_.pager_savepoint_rollbacks;
    auto released = pager_->ReleaseSavepoint(*active->savepoint);
    if (!released.has_value()) {
      return AutomaticFullRollback(std::move(released.error()), CursorAbortMode());
    }
    ++counters_.pager_savepoint_releases;
    active_.reset();
    return {};
  }

  [[nodiscard]] Status InitializeDatabase(std::uint64_t token, BtreeDatabaseOptions options) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->InitializeDatabase(options);
  }

  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtree(std::uint64_t token) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->CreateTableBtree();
  }

  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtree(std::uint64_t token,
                                                          IndexComparisonInfo comparison_info) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->CreateIndexBtree(std::move(comparison_info));
  }

  [[nodiscard]] Result<std::uint32_t> IncrementSchemaCookie(std::uint64_t token) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    schema_changed_ = true;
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
    schema_changed_ = true;
    return pager_->SetSchemaCookie(field.value);
  }

  [[nodiscard]] Status SetUserVersion(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return pager_->SetUserVersion(field.value);
  }

  [[nodiscard]] Status SetApplicationId(std::uint64_t token, HeaderFieldValue field) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return pager_->SetApplicationId(field.value);
  }

  [[nodiscard]] Status EnsureMinimumSchemaFormat(std::uint64_t token,
                                                 DatabaseSchemaFormat minimum_format) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return pager_->EnsureMinimumSchemaFormat(static_cast<std::uint32_t>(minimum_format));
  }

  [[nodiscard]] Status ReplaceDatabasePages(std::uint64_t token, std::span<const ByteView> pages) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    schema_changed_ = true;
    return pager_->ReplaceDatabaseImage(pages);
  }

  [[nodiscard]] bool TryOpenTableBtreeFast(std::uint64_t token, PageNumber root_page,
                                           std::optional<TableBtreeWriter>& out) noexcept {
    return active_.has_value() && active_->token == token &&
           active_->options.access == StatementAccess::kWrite && writer_.has_value() &&
           !active_->epoch_ended && writer_->TryOpenTableBtreeFast(root_page, out);
  }

  [[nodiscard]] bool TryInsertTableRightmostFast(std::uint64_t token, PageNumber root_page,
                                                 std::int64_t rowid, ByteView payload) noexcept {
    return active_.has_value() && active_->token == token &&
           active_->options.access == StatementAccess::kWrite && writer_.has_value() &&
           !active_->epoch_ended && writer_->TryInsertTableRightmostFast(root_page, rowid, payload);
  }

  [[nodiscard]] bool TryValidateTableWriteRootFast(std::uint64_t token,
                                                   PageNumber root_page) noexcept {
    return active_.has_value() && active_->token == token &&
           active_->options.access == StatementAccess::kWrite && writer_.has_value() &&
           !active_->epoch_ended && writer_->TryValidateTableWriteRootFast(root_page);
  }

  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      std::uint64_t token, PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->TryBulkBuildInt64Index(root_page, sorted_pairs);
  }

  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtree(std::uint64_t token, PageNumber root_page) {
    if (active_.has_value() && active_->token == token &&
        active_->options.access == StatementAccess::kWrite && writer_.has_value() &&
        !active_->epoch_ended) {
      return writer_->OpenTableBtree(root_page);
    }
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->OpenTableBtree(root_page);
  }

  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtree(std::uint64_t token, PageNumber root_page,
                                                        IndexComparisonInfo comparison_info) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->OpenIndexBtree(root_page, std::move(comparison_info));
  }

  [[nodiscard]] Status DropBtree(std::uint64_t token, PageNumber root_page) {
    auto writer = WriterFor(token);
    if (!writer.has_value()) {
      return std::unexpected(std::move(writer.error()));
    }
    return (*writer)->DropBtree(root_page);
  }

 private:
  [[nodiscard]] BtreeCursorTripMode CursorAbortMode() const noexcept {
    return schema_changed_ ? BtreeCursorTripMode::All : BtreeCursorTripMode::WriteOnly;
  }

  [[nodiscard]] std::optional<BtreeCursorTripMode> StatementTripMode(
      TransactionStatementOptions options, bool implicit,
      std::optional<ErrorCode> cause) const noexcept {
    const bool resource_error = cause == ErrorCode::kOutOfMemory || cause == ErrorCode::kFull;
    const bool uses_journal =
        options.access == StatementAccess::kWrite && options.uses_statement_journal;
    if (!implicit || cause == ErrorCode::kIo || cause == ErrorCode::kInterrupted ||
        (resource_error && !uses_journal)) {
      return CursorAbortMode();
    }
    return std::nullopt;
  }

  [[nodiscard]] Status CheckSavepointNameAndActivity(Utf8View name) const {
    if (active_.has_value()) {
      return std::unexpected(Busy("savepoint control requires no active statement"));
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
      auto created = pager_->CreateSavepoint();
      if (!created.has_value()) {
        return AutomaticFullRollback(std::move(created.error()), CursorAbortMode());
      }
      ++counters_.pager_savepoint_creates;
      savepoint.pager_id = *created;
    }
    return {};
  }

  [[nodiscard]] ActiveStatement* CurrentStatement() noexcept {
    if (!active_.has_value()) {
      return nullptr;
    }
    return std::addressof(*active_);
  }

  [[nodiscard]] const ActiveStatement* CurrentStatement() const noexcept {
    if (!active_.has_value()) {
      return nullptr;
    }
    return std::addressof(*active_);
  }

  [[nodiscard]] ActiveStatement* FindStatement(std::uint64_t token) noexcept {
    ActiveStatement* active = CurrentStatement();
    return active != nullptr && active->token == token ? active : nullptr;
  }

  [[nodiscard]] const ActiveStatement* FindStatement(std::uint64_t token) const noexcept {
    const ActiveStatement* active = CurrentStatement();
    return active != nullptr && active->token == token ? active : nullptr;
  }

  void EndActiveWriterEpoch() noexcept {
    ActiveStatement* active = CurrentStatement();
    if (active == nullptr) {
      return;
    }
    if (active->options.access == StatementAccess::kWrite && !active->epoch_ended &&
        writer_.has_value()) {
      writer_->EndManagedStatement();
      active->epoch_ended = true;
    }
  }

  [[nodiscard]] Status FinishReadStatement() {
    const ActiveStatement* active = CurrentStatement();
    if (active == nullptr) {
      return std::unexpected(Internal("active read statement is absent"));
    }
    if (!active->implicit) {
      active_.reset();
      return {};
    }
    if (!pager_->TryEndExclusiveMemoryRead()) {
      auto ended = pager_->EndRead();
      if (!ended.has_value()) {
        return ended;
      }
    }
    active_.reset();
    return {};
  }

  [[nodiscard]] Status PerformFullRollback(std::optional<BtreeCursorTripMode> trip_mode) {
    if (schema_changed_) {
      schema_reset_pending_ = true;
    }
    rollback_attempt_ = RollbackAttempt{.trip_mode = trip_mode, .cursor_fence = std::nullopt};
    terminal_phase_ = TerminalPhase::kRollbackAttempt;
    return ContinueRollback();
  }

  [[nodiscard]] Status AutomaticFullRollback(Error primary,
                                             std::optional<BtreeCursorTripMode> trip_mode) {
    EndActiveWriterEpoch();
    writer_.reset();
    auto rolled_back = PerformFullRollback(trip_mode);
    if (!rolled_back.has_value()) {
      return std::unexpected(CombineErrors(primary, rolled_back.error(), "full rollback"));
    }
    return std::unexpected(std::move(primary));
  }

  [[nodiscard]] Status ContinueCommit() {
    switch (pager_->state()) {
      case PagerState::kOpen:
        ResetLogicalState();
        return {};
      case PagerState::kReader:
        terminal_phase_ = TerminalPhase::kCommitCleanup;
        return FinishReadCleanup();
      case PagerState::kWriterLocked:
      case PagerState::kWriterCacheModified:
      case PagerState::kWriterDatabaseModified:
      case PagerState::kWriterFinished:
      case PagerState::kError:
        break;
    }
    const std::uint64_t generation_before_commit = pager_->write_transaction_generation();
    auto committed = pager_->Commit();
    if (!committed.has_value()) {
      if (pager_->state() == PagerState::kWriterFinished) {
        writer_.reset();
        terminal_phase_ = TerminalPhase::kCommitCleanup;
      } else if (committed.error().code() == ErrorCode::kBusy && !autocommit() &&
                 pager_->write_transaction_generation() == generation_before_commit) {
        // Explicit COMMIT hit lock contention before sealing the write phase:
        // keep writer_ and the transaction open so the caller can continue
        // mutating, retry COMMIT, or execute ROLLBACK.
        terminal_phase_ = TerminalPhase::kNone;
      } else {
        writer_.reset();
        terminal_phase_ = TerminalPhase::kCommitAttempt;
      }
      return committed;
    }
    writer_.reset();
    ++counters_.pager_commits;
    terminal_phase_ = TerminalPhase::kCommitCleanup;
    return FinishReadCleanup();
  }

  [[nodiscard]] Status ContinueRollback() {
    if (terminal_phase_ == TerminalPhase::kRollbackCleanup) {
      return FinishRollbackCleanup();
    }
    if (!rollback_attempt_.cursor_fence.has_value()) {
      rollback_attempt_.cursor_fence.emplace(
          database_->PrepareRollbackCursors(rollback_attempt_.trip_mode));
    }
    switch (pager_->state()) {
      case PagerState::kOpen:
      case PagerState::kReader:
        terminal_phase_ = TerminalPhase::kRollbackCleanup;
        return FinishRollbackCleanup();
      case PagerState::kWriterLocked:
      case PagerState::kWriterCacheModified:
      case PagerState::kWriterDatabaseModified:
      case PagerState::kWriterFinished:
      case PagerState::kError:
        break;
    }
    auto rolled_back = pager_->Rollback();
    if (!rolled_back.has_value()) {
      terminal_phase_ = TerminalPhase::kRollbackAttempt;
      return rolled_back;
    }
    ++counters_.pager_rollbacks;
    terminal_phase_ = TerminalPhase::kRollbackCleanup;
    return FinishRollbackCleanup();
  }

  [[nodiscard]] Status EndReadForCompletion() {
    if (pager_->state() == PagerState::kReader) {
      auto ended = pager_->EndRead();
      if (!ended.has_value()) {
        return ended;
      }
    } else if (pager_->state() != PagerState::kOpen) {
      return std::unexpected(Misuse("pager terminal cleanup is not ready"));
    }
    return {};
  }

  [[nodiscard]] Status FinishReadCleanup() {
    auto ended = EndReadForCompletion();
    if (!ended.has_value()) {
      return ended;
    }
    ResetLogicalState();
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
    ResetLogicalState();
    return outcome;
  }

  void ResetLogicalState() noexcept {
    writer_.reset();
    active_.reset();
    savepoints_.clear();
    transaction_state_ = TransactionState::kAutocommit;
    terminal_phase_ = TerminalPhase::kNone;
    schema_changed_ = false;
    rollback_attempt_ = {};
  }

  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_;
  std::optional<BtreeWriteSession> writer_;
  std::optional<ActiveStatement> active_;
  std::vector<NamedSavepoint> savepoints_;
  std::uint64_t next_statement_token_ = 0;
  TransactionState transaction_state_ = TransactionState::kAutocommit;
  TerminalPhase terminal_phase_ = TerminalPhase::kNone;
  bool schema_changed_ = false;
  bool schema_reset_pending_ = false;
  RollbackAttempt rollback_attempt_;
  TransactionWorkCounters counters_;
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
  return valid() ? impl_->access : StatementAccess::kRead;
}

TransactionWriter* TransactionStatement::writer() noexcept {
  return valid() && impl_->access == StatementAccess::kWrite ? impl_->writer.get() : nullptr;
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

Result<bool> TransactionWriter::TryBulkBuildInt64Index(
    PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs) {
  return state_->TryBulkBuildInt64Index(token_, root_page, sorted_pairs);
}

Result<IndexBtreeWriter> TransactionWriter::OpenIndexBtree(PageNumber root_page,
                                                           IndexComparisonInfo comparison_info) {
  return state_->OpenIndexBtree(token_, root_page, std::move(comparison_info));
}

Status TransactionWriter::DropBtree(PageNumber root_page) {
  return state_->DropBtree(token_, root_page);
}

BtreeDatabase& TransactionWriter::database() noexcept { return state_->WriterDatabase(token_); }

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
  if (pager.state() != PagerState::kOpen || pager.in_read_transaction()) {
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
  if (pager.state() != PagerState::kOpen || pager.in_read_transaction()) {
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
  return state_ == nullptr ? TransactionState::kAutocommit : state_->state();
}

bool TransactionCoordinator::statement_active() const noexcept {
  return state_ != nullptr && state_->statement_active();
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
  return state_ == nullptr ? DatabaseLock::kNone : state_->database_lock();
}

JournalMode TransactionCoordinator::journal_mode() const noexcept {
  return state_ == nullptr ? JournalMode::kDelete : state_->journal_mode();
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
  return state_ == nullptr ? SynchronousMode::kFull : state_->synchronous_mode();
}

std::uint8_t TransactionCoordinator::synchronous_level() const noexcept {
  return state_ == nullptr ? static_cast<std::uint8_t>(SynchronousMode::kFull)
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
    if (options.access == StatementAccess::kRead &&
        state_->TryBeginFastReadStatement(options, fast_token)) {
      std::unique_ptr<TransactionStatement::Impl> impl = state_->TakeReusableStatement();
      impl->state = state_;
      impl->token = fast_token;
      impl->access = StatementAccess::kRead;
      impl->writer.reset();
      return TransactionStatement{std::move(impl)};
    }
    std::unique_ptr<TransactionWriter> fast_writer;
    if (options.access == StatementAccess::kWrite &&
        state_->TryBeginFastExplicitWriteStatement(options, fast_token, fast_writer)) {
      std::unique_ptr<TransactionStatement::Impl> impl = state_->TakeReusableStatement();
      impl->state = state_;
      impl->token = fast_token;
      impl->access = StatementAccess::kWrite;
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
    if (options.access == StatementAccess::kWrite) {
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
                                                   FastStatementToken& out) noexcept {
  if (state_ == nullptr) {
    return false;
  }
  std::uint64_t token = 0U;
  if (options.access == StatementAccess::kRead) {
    if (!state_->TryBeginFastReadStatement(options, token, /*require_reusable_stmt=*/false)) {
      return false;
    }
    out = FastStatementToken{
        .token = token,
        .access = StatementAccess::kRead,
        .writer = nullptr,
    };
    return true;
  }
  if (options.access == StatementAccess::kWrite) {
    TransactionWriter* writer = nullptr;
    if (!state_->TryBeginFastExplicitWriteToken(options, token, writer)) {
      return false;
    }
    out = FastStatementToken{
        .token = token,
        .access = StatementAccess::kWrite,
        .writer = writer,
    };
    return true;
  }
  return false;
}

bool TransactionCoordinator::TrySucceedStatementFast(std::uint64_t token) noexcept {
  return state_ != nullptr && state_->TrySucceedFastStatement(token);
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
