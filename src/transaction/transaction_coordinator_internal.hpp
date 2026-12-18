#ifndef MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"

namespace modern_sqlite {

namespace transaction_detail {

[[nodiscard]] inline Error Misuse(std::string_view message) noexcept {
  return Error::Misuse(message);
}
[[nodiscard]] inline Error Generic(std::string_view message) noexcept {
  return Error::Generic(message);
}
[[nodiscard]] inline Error Format(std::string_view message) noexcept {
  return Error::Format(message);
}
[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return Error::Internal(message);
}
[[nodiscard]] inline Error Busy(std::string_view message) noexcept { return Error::Busy(message); }
[[nodiscard]] inline Error SchemaChanged(std::string_view message) noexcept {
  return Error::SchemaChanged(message);
}
[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return Error::TooLarge(message);
}
[[nodiscard]] inline Error CombineErrors(const Error& primary, const Error& cleanup,
                                         std::string_view context) noexcept {
  return primary.WithCleanupFailure(cleanup, context);
}
[[nodiscard]] inline bool EqualSavepointName(std::string_view left,
                                             std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

enum class TerminalPhase : std::uint8_t {
  None,
  CommitAttempt,
  CommitCleanup,
  RollbackAttempt,
  RollbackCleanup,
};

struct ActiveStatement {
  std::uint64_t token = 0U;
  TransactionStatementOptions options{};
  bool implicit = true;
  bool epoch_ended = false;
  bool schema_changed = false;
  std::uint64_t writer_epoch = 0U;
  std::optional<JournalSavepointId> savepoint;
};

struct StatementSavepointEntry {
  std::uint64_t token;
  JournalSavepointId pager_id;
  bool released;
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
      case TerminalPhase::None:
        return std::nullopt;
      case TerminalPhase::CommitAttempt:
      case TerminalPhase::CommitCleanup:
        return TransactionCompletionKind::Commit;
      case TerminalPhase::RollbackAttempt:
      case TerminalPhase::RollbackCleanup:
        return TransactionCompletionKind::Rollback;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::size_t savepoint_count() const noexcept { return savepoints_.size(); }

  [[nodiscard]] PagerState pager_state() const noexcept { return pager_->state(); }

  [[nodiscard]] DatabaseLock database_lock() const noexcept { return pager_->database_lock(); }

  [[nodiscard]] JournalMode journal_mode() const noexcept { return pager_->journal_mode(); }

  [[nodiscard]] Result<JournalMode> SetJournalMode(JournalMode mode);
  [[nodiscard]] Result<WalCheckpointResult> CheckpointWal(WalCheckpointMode mode);

  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept {
    pager_->SetWalAutoCheckpoint(frame_threshold);
  }

  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept {
    return pager_->wal_auto_checkpoint();
  }

  [[nodiscard]] Status SetEmptyDatabasePageSize(ByteCount page_size);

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

  [[nodiscard]] TransactionWorkCounters work_counters() const noexcept { return counters_; }

  [[nodiscard]] bool TakeSchemaResetRequest() noexcept {
    return std::exchange(schema_reset_pending_, false);
  }

  void SetPendingAutoVacuumMode(AutoVacuumMode mode) noexcept { pending_auto_vacuum_mode_ = mode; }

  [[nodiscard]] std::optional<AutoVacuumMode> pending_auto_vacuum_mode() const noexcept {
    return pending_auto_vacuum_mode_;
  }

  [[nodiscard]] AutoVacuumMode effective_auto_vacuum_mode() const noexcept;

  [[nodiscard]] Status BeginFreshWriteTransaction(bool acquire_exclusive, bool concurrent = false);
  [[nodiscard]] Status Begin(TransactionMode mode);
  [[nodiscard]] Status Commit();
  [[nodiscard]] Status Rollback();
  [[nodiscard]] Status Savepoint(Utf8View name);
  [[nodiscard]] Status Release(Utf8View name);
  [[nodiscard]] Status RollbackTo(Utf8View name);

  [[nodiscard]] bool TryBeginFastReadStatement(TransactionStatementOptions options,
                                               std::uint64_t& token_out,
                                               bool require_reusable_stmt = true,
                                               std::optional<Error>* error_out = nullptr) noexcept;
  [[nodiscard]] bool TryBeginFastExplicitWriteToken(TransactionStatementOptions options,
                                                    std::uint64_t& token_out,
                                                    TransactionWriter*& writer_out) noexcept;
  [[nodiscard]] bool TrySucceedFastStatement(std::uint64_t token,
                                             std::optional<Error>* error_out = nullptr) noexcept;
  [[nodiscard]] bool TryBeginFastExplicitWriteStatement(
      TransactionStatementOptions options, std::uint64_t& token_out,
      std::unique_ptr<TransactionWriter>& writer_out) noexcept;
  [[nodiscard]] Result<std::uint64_t> ReserveStatementToken(TransactionStatementOptions options);
  [[nodiscard]] Result<std::unique_ptr<TransactionWriter>> CreateWriterCapability(
      std::uint64_t token);
  void RecycleWriter(std::unique_ptr<TransactionWriter> writer) noexcept;
  [[nodiscard]] std::unique_ptr<TransactionStatement::Impl> TakeReusableStatement() noexcept;
  void RecycleStatement(std::unique_ptr<TransactionStatement::Impl> impl) noexcept;
  [[nodiscard]] Error FailStatementSetup(TransactionStatementOptions options, Error error);
  [[nodiscard]] Status BeginStatement(TransactionStatementOptions options, std::uint64_t token);
  [[nodiscard]] bool StatementValid(std::uint64_t token) const noexcept {
    return FindStatement(token) != nullptr;
  }
  [[nodiscard]] bool StatementHasSavepoint(std::uint64_t token) const noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return active != nullptr && active->savepoint.has_value();
  }
  [[nodiscard]] Result<std::pair<BtreeWriteSession*, std::uint64_t>> WriterFor(std::uint64_t token);
  [[nodiscard]] Status StatementReleaseSavepoint(std::uint64_t token);
  [[nodiscard]] Status StatementSucceed(std::uint64_t token);
  [[nodiscard]] Status StatementRollback(
      std::uint64_t token, std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt);

 private:
  friend class modern_sqlite::TransactionWriter;

  struct HeaderWriteOptions {
    bool save_all_cursors = false;
    bool mark_schema_changed = false;
  };

  [[nodiscard]] bool HasAnyActiveStatement() const noexcept {
    return active_read_count_ != 0U || active_write_count_ != 0U;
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

  [[nodiscard]] BtreeWriteSession* ActiveWriteSessionFast(std::uint64_t token) noexcept {
    const ActiveStatement* const active = FindStatement(token);
    return (active != nullptr && active->options.access == StatementAccess::Write &&
            writer_.has_value() && !active->epoch_ended)
               ? &*writer_
               : nullptr;
  }

  void EndWriterEpoch(ActiveStatement& active) noexcept {
    if (active.options.access == StatementAccess::Write && !active.epoch_ended &&
        writer_.has_value()) {
      writer_->EndManagedStatement(active.writer_epoch);
      active.epoch_ended = true;
    }
  }

  [[nodiscard]] BtreeCursorTripMode CursorAbortMode() const noexcept {
    return schema_changed_ ? BtreeCursorTripMode::All : BtreeCursorTripMode::WriteOnly;
  }

  void AddActiveStatementReserved(ActiveStatement stmt);
  void RemoveActiveStatement(std::uint64_t token) noexcept;
  void RemoveNewerWriteStatements(std::uint64_t after_token,
                                  bool& rolled_back_schema_change) noexcept;
  void RemoveAllWriteStatements() noexcept;
  [[nodiscard]] Result<JournalSavepointId> CreatePagerSavepointSafely();
  [[nodiscard]] Status ReleaseStatementSavepointEntry(ActiveStatement& active);
  [[nodiscard]] std::optional<BtreeCursorTripMode> StatementTripMode(
      TransactionStatementOptions options, bool implicit,
      std::optional<ErrorCode> cause) const noexcept;
  [[nodiscard]] Status CheckSavepointNameAndWriteActivity(Utf8View name,
                                                          std::string_view busy_message) const;
  [[nodiscard]] std::optional<std::size_t> FindSavepoint(std::string_view name) const noexcept;
  [[nodiscard]] Status MaterializeSavepoints();
  void EndAllWriterEpochs() noexcept;
  [[nodiscard]] Status FinishReadStatement(std::uint64_t token);
  [[nodiscard]] Status PrepareHeaderWrite(std::uint64_t token, HeaderWriteOptions opts);
  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtree(std::uint64_t token);
  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtree(std::uint64_t token,
                                                          IndexComparisonInfo comparison_info);
  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtree(std::uint64_t token, PageNumber root_page);
  [[nodiscard]] bool TryOpenTableBtreeFast(std::uint64_t token, PageNumber root_page,
                                           std::optional<TableBtreeWriter>& out) noexcept;
  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtree(std::uint64_t token, PageNumber root_page,
                                                        IndexComparisonInfo comparison_info);
  [[nodiscard]] bool TryOpenIndexBtreeFast(std::uint64_t token, PageNumber root_page,
                                           const IndexComparisonInfo& comparison_info,
                                           std::optional<IndexBtreeWriter>& out) noexcept;
  [[nodiscard]] Status PerformFullRollback(std::optional<BtreeCursorTripMode> trip_mode);
  [[nodiscard]] Status AutomaticFullRollback(Error primary,
                                             std::optional<BtreeCursorTripMode> trip_mode);
  [[nodiscard]] Status ContinueCommit();
  [[nodiscard]] Status ContinueRollback();
  [[nodiscard]] Status EndReadForCompletion();
  [[nodiscard]] Status FinishReadCleanup();
  [[nodiscard]] Status FinishRollbackCleanup();
  void ResetTransactionMetadataOnly() noexcept;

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

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_TRANSACTION_TRANSACTION_COORDINATOR_INTERNAL_HPP_
