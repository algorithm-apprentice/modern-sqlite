#ifndef MODERN_SQLITE_TRANSACTION_TRANSACTION_COORDINATOR_HPP_
#define MODERN_SQLITE_TRANSACTION_TRANSACTION_COORDINATOR_HPP_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

class VmExecutionContext;
class Vm;

class Pager;
enum class PagerState : std::uint8_t;

namespace transaction_detail {
class CoordinatorState;
}

enum class TransactionMode : std::uint8_t {
  Deferred,
  Immediate,
  Exclusive,
  Concurrent,
};

enum class TransactionState : std::uint8_t {
  Autocommit,
  Explicit,
  Savepoint,
};

enum class TransactionCompletionKind : std::uint8_t {
  Commit,
  Rollback,
};

enum class StatementAccess : std::uint8_t {
  Read,
  Write,
};

enum class StatementRollbackMode : std::uint8_t {
  TransactionScope,
  StatementScope,
};

struct TransactionStatementOptions {
  StatementAccess access = StatementAccess::Read;
  StatementRollbackMode rollback = StatementRollbackMode::StatementScope;
  bool uses_statement_journal = true;
  bool read_only = access == StatementAccess::Read;
};

struct TransactionWorkCounters {
  std::uint64_t pager_read_begins = 0;
  std::uint64_t pager_write_begins = 0;
  std::uint64_t pager_savepoint_creates = 0;
  std::uint64_t pager_savepoint_releases = 0;
  std::uint64_t pager_savepoint_rollbacks = 0;
  std::uint64_t pager_commits = 0;
  std::uint64_t pager_rollbacks = 0;
  std::uint64_t btree_writer_opens = 0;
};

class TransactionWriter final {
 public:
  TransactionWriter(const TransactionWriter&) = delete;
  TransactionWriter& operator=(const TransactionWriter&) = delete;
  TransactionWriter(TransactionWriter&&) = delete;
  TransactionWriter& operator=(TransactionWriter&&) = delete;
  ~TransactionWriter() = default;

  [[nodiscard]] Status InitializeDatabase(BtreeDatabaseOptions options = {});
  [[nodiscard]] Result<TableBtreeWriter> CreateTableBtree();
  [[nodiscard]] Result<IndexBtreeWriter> CreateIndexBtree(IndexComparisonInfo comparison_info);
  [[nodiscard]] Result<std::uint32_t> IncrementSchemaCookie();
  [[nodiscard]] Status SetSchemaCookie(std::uint32_t cookie);
  [[nodiscard]] Status SetUserVersion(std::uint32_t user_version);
  [[nodiscard]] Status SetIncrementalVacuumFlag(std::uint32_t value);
  [[nodiscard]] Status SetApplicationId(std::uint32_t application_id);
  [[nodiscard]] Status EnsureMinimumSchemaFormat(DatabaseSchemaFormat minimum_format);
  [[nodiscard]] Result<TableBtreeWriter> OpenTableBtree(PageNumber root_page);
  [[nodiscard]] bool TryOpenTableBtreeFast(PageNumber root_page,
                                           std::optional<TableBtreeWriter>& out) noexcept;
  [[nodiscard]] bool TryInsertTableRightmostFast(PageNumber root_page, std::int64_t rowid,
                                                 ByteView payload) noexcept;
  [[nodiscard]] bool TryValidateTableWriteRootFast(PageNumber root_page) noexcept;
  [[nodiscard]] bool TryOpenWriteRootFast(PageNumber root_page, bool is_table) noexcept;
  [[nodiscard]] BtreeWriteSession* TryActiveWriteSessionFast() noexcept;
  [[nodiscard]] bool TryContainsTableRowIdFast(PageNumber root_page, std::int64_t rowid,
                                               bool& found_out,
                                               TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryPeekTableRowFast(PageNumber root_page, std::int64_t rowid,
                                         std::optional<TableLeafHint> hint, bool& found_out,
                                         ByteView& local_payload_out,
                                         TableLeafHint* hint_out = nullptr) noexcept;
  [[nodiscard]] bool TryUpdateTableInPlaceFast(
      PageNumber root_page, std::int64_t rowid, ByteView payload,
      std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] bool TryDeleteTableFast(PageNumber root_page, std::int64_t rowid, bool& deleted_out,
                                        std::optional<TableLeafHint> hint = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryInsertIndexFast(
      PageNumber root_page, std::span<const SqlValue> values, const IndexComparisonInfo& info,
      std::optional<std::size_t> unique_key_count = std::nullopt) noexcept;
  [[nodiscard]] IndexFastMutationStatus TryDeleteIndexFast(
      PageNumber root_page, std::span<const SqlValue> values,
      const IndexComparisonInfo& info) noexcept;
  [[nodiscard]] bool TryFindIndexPrefixRowIdFast(PageNumber root_page,
                                                 std::span<const SqlValue> key,
                                                 const IndexComparisonInfo& info,
                                                 std::optional<std::int64_t>& rowid_out) noexcept;
  [[nodiscard]] Result<bool> TryBulkBuildInt64Index(
      PageNumber root_page, std::span<const BulkIndexInt64Pair> sorted_pairs);
  [[nodiscard]] Result<bool> TryBulkBuildRealIndex(PageNumber root_page,
                                                   std::span<const BulkIndexRealPair> sorted_pairs);
  [[nodiscard]] Result<IndexBtreeWriter> OpenIndexBtree(PageNumber root_page,
                                                        IndexComparisonInfo comparison_info);
  [[nodiscard]] bool TryOpenIndexBtreeFast(PageNumber root_page,
                                           const IndexComparisonInfo& comparison_info,
                                           std::optional<IndexBtreeWriter>& out) noexcept;
  [[nodiscard]] Status DropBtree(PageNumber root_page);
  [[nodiscard]] Result<std::optional<BtreeRelocatedRoot>> DropBtreeAndCompactRoot(
      PageNumber root_page);
  [[nodiscard]] Result<std::uint32_t> RunIncrementalVacuum(std::uint32_t max_pages = 0U);
  [[nodiscard]] Status ReplaceDatabasePages(std::span<const ByteView> pages);

 private:
  friend class transaction_detail::CoordinatorState;
  friend class VmExecutionContext;
  friend class Vm;

  TransactionWriter(transaction_detail::CoordinatorState& state, std::uint64_t token) noexcept
      : state_(&state), token_(token) {}

  [[nodiscard]] BtreeDatabase* TryDatabase() noexcept;
  [[nodiscard]] Status RandomBytes(MutableByteView output);

  transaction_detail::CoordinatorState* state_;
  std::uint64_t token_;
};

class TransactionCoordinator;

class TransactionStatement final {
 public:
  TransactionStatement(const TransactionStatement&) = delete;
  TransactionStatement& operator=(const TransactionStatement&) = delete;
  TransactionStatement(TransactionStatement&&) noexcept;
  TransactionStatement& operator=(TransactionStatement&&) noexcept;
  ~TransactionStatement();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] StatementAccess access() const noexcept;
  [[nodiscard]] bool has_statement_savepoint() const noexcept;
  [[nodiscard]] TransactionWriter* writer() noexcept;

  [[nodiscard]] Status Succeed();
  [[nodiscard]] Status ReleaseStatementSavepoint();
  [[nodiscard]] Status Rollback(std::optional<ErrorCode> cause = std::nullopt,
                                std::optional<StatementRollbackMode> mode_override = std::nullopt);

 private:
  friend class TransactionCoordinator;
  friend class transaction_detail::CoordinatorState;

  struct Impl;

  explicit TransactionStatement(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

class TransactionCoordinator final {
 public:
  [[nodiscard]] static Result<TransactionCoordinator> Open(std::unique_ptr<BtreeDatabase> database);
  [[nodiscard]] static Result<TransactionCoordinator> OpenReadOnly(
      std::unique_ptr<BtreeDatabase> database);

  TransactionCoordinator(const TransactionCoordinator&) = delete;
  TransactionCoordinator& operator=(const TransactionCoordinator&) = delete;
  TransactionCoordinator(TransactionCoordinator&&) noexcept = default;
  TransactionCoordinator& operator=(TransactionCoordinator&&) noexcept = default;
  ~TransactionCoordinator() = default;

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool autocommit() const noexcept;
  [[nodiscard]] TransactionState state() const noexcept;
  [[nodiscard]] bool statement_active() const noexcept;
  [[nodiscard]] std::size_t active_statement_count() const noexcept;
  [[nodiscard]] std::size_t active_write_statement_count() const noexcept;
  [[nodiscard]] std::optional<TransactionCompletionKind> pending_completion() const noexcept;
  [[nodiscard]] std::size_t savepoint_count() const noexcept;
  [[nodiscard]] std::optional<PagerState> pager_state() const noexcept;
  [[nodiscard]] DatabaseLock database_lock() const noexcept;
  [[nodiscard]] JournalMode journal_mode() const noexcept;
  [[nodiscard]] Result<JournalMode> SetJournalMode(JournalMode mode);
  [[nodiscard]] Result<WalCheckpointResult> CheckpointWal(
      WalCheckpointMode mode = WalCheckpointMode::Passive);
  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept;
  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept;
  [[nodiscard]] Status SetEmptyDatabasePageSize(ByteCount page_size);
  void SetPendingAutoVacuumMode(AutoVacuumMode mode) noexcept;
  [[nodiscard]] std::optional<AutoVacuumMode> pending_auto_vacuum_mode() const noexcept;
  [[nodiscard]] AutoVacuumMode effective_auto_vacuum_mode() const noexcept;
  void SetCacheCapacityPages(std::size_t capacity_pages) noexcept;
  void SetSynchronousMode(SynchronousMode mode) noexcept;
  void SetSynchronousLevel(std::uint8_t level) noexcept;
  [[nodiscard]] SynchronousMode synchronous_mode() const noexcept;
  [[nodiscard]] std::uint8_t synchronous_level() const noexcept;
  [[nodiscard]] TransactionWorkCounters work_counters() const noexcept;
  [[nodiscard]] bool TakeSchemaResetRequest() noexcept;
  void SetBusyHandler(BusyHandler handler);
  void SetBusyTimeout(std::chrono::milliseconds timeout);
  void SetInterruptFlag(const std::atomic<bool>* flag) noexcept;

  [[nodiscard]] Status Begin(TransactionMode mode = TransactionMode::Deferred);
  [[nodiscard]] Status Commit();
  [[nodiscard]] Status Rollback();
  [[nodiscard]] Status Savepoint(Utf8View name);
  [[nodiscard]] Status Release(Utf8View name);
  [[nodiscard]] Status RollbackTo(Utf8View name);

  [[nodiscard]] Result<TransactionStatement> BeginStatement(
      TransactionStatementOptions options = {});

  struct FastStatementToken {
    std::uint64_t token = 0U;
    StatementAccess access = StatementAccess::Read;
    TransactionWriter* writer = nullptr;
  };
  // Lightweight statement lifecycle for callers that already own this coordinator's lifetime.
  [[nodiscard]] bool TryBeginStatementFast(TransactionStatementOptions options,
                                           FastStatementToken& out,
                                           std::optional<Error>* error_out = nullptr) noexcept;
  [[nodiscard]] bool TrySucceedStatementFast(std::uint64_t token,
                                             std::optional<Error>* error_out = nullptr) noexcept;
  [[nodiscard]] bool FastStatementValid(std::uint64_t token) const noexcept;
  [[nodiscard]] Status SucceedFastStatement(std::uint64_t token);
  [[nodiscard]] Status ReleaseFastStatementSavepoint(std::uint64_t token);
  [[nodiscard]] Status RollbackFastStatement(
      std::uint64_t token, std::optional<ErrorCode> cause = std::nullopt,
      std::optional<StatementRollbackMode> mode_override = std::nullopt);

 private:
  explicit TransactionCoordinator(
      std::shared_ptr<transaction_detail::CoordinatorState> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<transaction_detail::CoordinatorState> state_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_TRANSACTION_TRANSACTION_COORDINATOR_HPP_
