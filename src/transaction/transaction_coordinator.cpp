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

using transaction_detail::CombineErrors;
using transaction_detail::EqualSavepointName;

namespace transaction_detail {

CoordinatorState::CoordinatorState(std::unique_ptr<BtreeDatabase> database) noexcept
    : database_(std::move(database)), pager_(&database_->pager()), fast_writer_(*this, 0U) {}

CoordinatorState::~CoordinatorState() = default;

Result<JournalMode> CoordinatorState::SetJournalMode(JournalMode mode) {
  if (HasAnyActiveStatement()) {
    return std::unexpected(Error::Busy("cannot change journal mode with an active statement"));
  }
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(
        Error::Misuse("cannot change journal mode inside an active or pending transaction"));
  }
  const bool involves_wal = mode == JournalMode::Wal || pager_->journal_mode() == JournalMode::Wal;
  if (involves_wal &&
      (transaction_state_ != TransactionState::Autocommit || pager_->state() != PagerState::Open)) {
    return std::unexpected(
        Error::Misuse("cannot change journal mode inside an active or pending transaction"));
  }
  if (!involves_wal && pager_->state() != PagerState::Open &&
      pager_->state() != PagerState::Reader && pager_->state() != PagerState::WriterLocked) {
    return pager_->journal_mode();
  }
  return pager_->SetJournalMode(mode);
}

Result<WalCheckpointResult> CoordinatorState::CheckpointWal(WalCheckpointMode mode) {
  if (HasAnyActiveStatement()) {
    return std::unexpected(Error::Busy("cannot checkpoint WAL with an active statement"));
  }
  if (terminal_phase_ != TerminalPhase::None || pager_->state() != PagerState::Open) {
    return std::unexpected(Error::Make(ErrorCode::Locked, "database table is locked"));
  }
  return pager_->CheckpointWal(mode);
}

Status CoordinatorState::SetEmptyDatabasePageSize(ByteCount page_size) {
  if (HasAnyActiveStatement() || terminal_phase_ != TerminalPhase::None ||
      pager_->state() != PagerState::Open) {
    return {};
  }
  return pager_->SetEmptyDatabasePageSize(page_size);
}

AutoVacuumMode CoordinatorState::effective_auto_vacuum_mode() const noexcept {
  if (const DatabaseHeader* const hdr = pager_->header();
      hdr != nullptr && pager_->page_count() != 0U) {
    if (hdr->largest_root_page().value() == 0U) {
      return AutoVacuumMode::None;
    }
    return hdr->incremental_vacuum() != 0U ? AutoVacuumMode::Incremental : AutoVacuumMode::Full;
  }
  return pending_auto_vacuum_mode_.value_or(AutoVacuumMode::None);
}

Status CoordinatorState::BeginFreshWriteTransaction(bool acquire_exclusive, bool concurrent) {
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

Status CoordinatorState::Begin(TransactionMode mode) {
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(Error::Misuse("transaction cleanup must finish before begin"));
  }
  if (transaction_state_ != TransactionState::Autocommit) {
    return std::unexpected(Error::Misuse("cannot start a transaction within a transaction"));
  }
  if (!HasAnyActiveStatement() && pager_->state() != PagerState::Open) {
    return std::unexpected(Error::Misuse("cannot start a transaction within a transaction"));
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
      return std::unexpected(Error::Misuse("transaction mode is invalid"));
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

Status CoordinatorState::Commit() {
  if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
      terminal_phase_ == TerminalPhase::RollbackCleanup) {
    return std::unexpected(Error::Misuse("rollback cleanup cannot be completed by commit"));
  }
  if (terminal_phase_ == TerminalPhase::CommitAttempt ||
      terminal_phase_ == TerminalPhase::CommitCleanup) {
    return ContinueCommit();
  }
  if (active_write_count_ > 0U) {
    return std::unexpected(Error::Busy("cannot commit transaction - SQL statements in progress"));
  }
  if (transaction_state_ == TransactionState::Autocommit) {
    return std::unexpected(Error::Misuse("cannot commit without an active transaction"));
  }

  if (pager_->state() == PagerState::Open) {
    ResetTransactionMetadataOnly();
    return {};
  }
  terminal_phase_ = TerminalPhase::CommitAttempt;
  return ContinueCommit();
}

Status CoordinatorState::Rollback() {
  if (terminal_phase_ == TerminalPhase::CommitCleanup) {
    return std::unexpected(Error::Misuse("committed transaction cleanup cannot be rolled back"));
  }
  if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
      terminal_phase_ == TerminalPhase::RollbackCleanup) {
    return ContinueRollback();
  }
  if (transaction_state_ == TransactionState::Autocommit && active_write_count_ == 0U &&
      !pager_->in_write_transaction() && terminal_phase_ != TerminalPhase::CommitAttempt) {
    return std::unexpected(Error::Misuse("cannot rollback without an active transaction"));
  }

  EndAllWriterEpochs();
  RemoveAllWriteStatements();
  writer_.reset();
  return PerformFullRollback(CursorAbortMode());
}

Status CoordinatorState::Savepoint(Utf8View name) {
  auto ready = CheckSavepointNameAndWriteActivity(
      name, "cannot open savepoint - SQL statements in progress");
  if (!ready.has_value()) {
    return ready;
  }
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(Error::Misuse("transaction cleanup must finish before a new savepoint"));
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

Status CoordinatorState::Release(Utf8View name) {
  auto ready = CheckSavepointNameAndWriteActivity(
      name, "cannot release savepoint - SQL statements in progress");
  if (!ready.has_value()) {
    return ready;
  }
  const auto found = FindSavepoint(name.bytes());
  if (!found.has_value()) {
    return std::unexpected(Error::Generic("no such savepoint"));
  }
  if (transaction_state_ == TransactionState::Savepoint && *found == 0U) {
    if (terminal_phase_ == TerminalPhase::RollbackAttempt ||
        terminal_phase_ == TerminalPhase::RollbackCleanup) {
      return std::unexpected(
          Error::Misuse("rollback cleanup cannot be completed by savepoint release"));
    }
    return Commit();
  }
  if (terminal_phase_ != TerminalPhase::None) {
    return std::unexpected(
        Error::Misuse("transaction cleanup must finish before savepoint release"));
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

Status CoordinatorState::RollbackTo(Utf8View name) {
  if (!ValidateUtf8(name).has_value()) {
    return std::unexpected(Error::Format("savepoint name is not valid UTF-8"));
  }
  if (terminal_phase_ == TerminalPhase::CommitCleanup ||
      terminal_phase_ == TerminalPhase::RollbackAttempt ||
      terminal_phase_ == TerminalPhase::RollbackCleanup) {
    return std::unexpected(Error::Misuse("transaction cleanup blocks savepoint rollback"));
  }
  const auto found = FindSavepoint(name.bytes());
  if (!found.has_value()) {
    return std::unexpected(Error::Generic("no such savepoint"));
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

void CoordinatorState::AddActiveStatementReserved(ActiveStatement stmt) {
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

void CoordinatorState::RemoveActiveStatement(std::uint64_t token) noexcept {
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

void CoordinatorState::RemoveNewerWriteStatements(std::uint64_t after_token,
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

void CoordinatorState::RemoveAllWriteStatements() noexcept {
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

Result<JournalSavepointId> CoordinatorState::CreatePagerSavepointSafely() {
  if (pager_->journal_mode() == JournalMode::Wal) {
    auto saved = database_->SaveAllCursors();
    if (!saved.has_value()) {
      return std::unexpected(std::move(saved.error()));
    }
  }
  return pager_->CreateSavepoint();
}

Status CoordinatorState::CheckSavepointNameAndWriteActivity(Utf8View name,
                                                            std::string_view busy_message) const {
  if (active_write_count_ > 0U) {
    return std::unexpected(Error::Busy(busy_message));
  }
  if (!ValidateUtf8(name).has_value()) {
    return std::unexpected(Error::Format("savepoint name is not valid UTF-8"));
  }
  return {};
}

std::optional<std::size_t> CoordinatorState::FindSavepoint(std::string_view name) const noexcept {
  for (std::size_t index = savepoints_.size(); index > 0U; --index) {
    if (EqualSavepointName(savepoints_[index - 1U].name, name)) {
      return index - 1U;
    }
  }
  return std::nullopt;
}

Status CoordinatorState::MaterializeSavepoints() {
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

void CoordinatorState::EndAllWriterEpochs() noexcept {
  if (primary_active_.has_value()) {
    EndWriterEpoch(*primary_active_);
  }
  for (ActiveStatement& entry : extra_active_) {
    EndWriterEpoch(entry);
  }
}

Status CoordinatorState::PerformFullRollback(std::optional<BtreeCursorTripMode> trip_mode) {
  if (schema_changed_) {
    schema_reset_pending_ = true;
  }
  rollback_attempt_ = RollbackAttempt{.trip_mode = trip_mode, .cursor_fence = std::nullopt};
  terminal_phase_ = TerminalPhase::RollbackAttempt;
  return ContinueRollback();
}

Status CoordinatorState::AutomaticFullRollback(Error primary,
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

Status CoordinatorState::ContinueCommit() {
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

Status CoordinatorState::ContinueRollback() {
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

Status CoordinatorState::EndReadForCompletion() {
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
    return std::unexpected(Error::Misuse("pager terminal cleanup is not ready"));
  }
  return {};
}

Status CoordinatorState::FinishReadCleanup() {
  auto ended = EndReadForCompletion();
  if (!ended.has_value()) {
    return ended;
  }
  ResetTransactionMetadataOnly();
  return {};
}

Status CoordinatorState::FinishRollbackCleanup() {
  if (!rollback_attempt_.cursor_fence.has_value()) {
    return std::unexpected(Error::Internal("rollback cursor fence outcome is missing"));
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

void CoordinatorState::ResetTransactionMetadataOnly() noexcept {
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

}  // namespace transaction_detail

Result<TransactionCoordinator> TransactionCoordinator::Open(
    std::unique_ptr<BtreeDatabase> database) {
  if (database == nullptr) {
    return std::unexpected(Error::Misuse("transaction coordinator requires a B-tree database"));
  }
  const Pager& pager = database->pager();
  if (!pager.writable()) {
    return std::unexpected(Error::Misuse("transaction coordinator requires a writable pager"));
  }
  if (pager.state() != PagerState::Open || pager.in_read_transaction()) {
    return std::unexpected(Error::Misuse("transaction coordinator requires an idle pager"));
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
    return std::unexpected(Error::Misuse("transaction coordinator requires a B-tree database"));
  }
  const Pager& pager = database->pager();
  if (pager.state() != PagerState::Open || pager.in_read_transaction()) {
    return std::unexpected(Error::Misuse("transaction coordinator requires an idle pager"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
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
    return std::unexpected(Error::Misuse("transaction coordinator is moved from"));
  }
  try {
    return state_->RollbackTo(name);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
