#ifndef MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_
#define MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/result_column_metadata.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/temporary_storage/options.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

enum class WriteStep : std::uint8_t {
  Row,
  Done,
};

class WriteSession;

class WriteStatement final {
 public:
  WriteStatement(const WriteStatement&) = delete;
  WriteStatement& operator=(const WriteStatement&) = delete;
  WriteStatement(WriteStatement&&) noexcept;
  WriteStatement& operator=(WriteStatement&&) noexcept;
  ~WriteStatement();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] Utf8View sql() const noexcept;
  [[nodiscard]] Result<std::string> ExpandedSql(bool treat_bindings_as_null = false) const;
  [[nodiscard]] bool read_only() const noexcept;
  [[nodiscard]] int explain_mode() const noexcept;
  [[nodiscard]] bool busy() const noexcept;

  [[nodiscard]] std::size_t parameter_count() const noexcept;
  [[nodiscard]] std::optional<std::string_view> parameter_name(
      std::size_t parameter_index) const noexcept;
  [[nodiscard]] std::size_t parameter_index(std::string_view parameter_name) const noexcept;

  [[nodiscard]] std::span<const ResultColumnMetadata> result_columns() const noexcept;
  [[nodiscard]] std::uint64_t metadata_version() const noexcept;
  [[nodiscard]] std::uint64_t reprepare_count() const noexcept;
  [[nodiscard]] std::size_t memory_used_bytes() const noexcept;
  [[nodiscard]] std::span<const SqlValue> row() const noexcept;

  [[nodiscard]] Status Bind(std::size_t parameter_index, const SqlValue& value);
  [[nodiscard]] Status BindInt64(std::size_t parameter_index, std::int64_t value);
  [[nodiscard]] bool TryBindInt64Fast(std::size_t parameter_index, std::int64_t value) noexcept;
  [[nodiscard]] bool TryBindTextFast(std::size_t parameter_index, std::string_view text) noexcept;
  [[nodiscard]] Status ClearBindings();
  [[nodiscard]] Result<WriteStep> Step();
  [[nodiscard]] bool TryStepFast(WriteStep& out,
                                 std::span<const SqlValue>* row_out = nullptr) noexcept;
  [[nodiscard]] Status Reset();
  [[nodiscard]] bool TryResetFast() noexcept;
  [[nodiscard]] Status Finalize();

 private:
  friend class WriteSession;

  struct Impl;

  explicit WriteStatement(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
  bool finalized_ = false;
};

struct WritePrepareOutput {
  std::optional<WriteStatement> statement;
  ByteOffset next_offset;
};

struct WritePrepareOptions {
  bool allow_virtual_tables = true;
};

struct WriteSessionOptions {
  TemporaryStorageOptions temporary_storage{};
  bool read_only = false;
  bool create_if_missing = true;
};

class WriteSession final {
 public:
  enum class TransactionState : std::uint8_t {
    None = 0,
    Read = 1,
    Write = 2,
  };

  enum class CheckpointMode : std::uint8_t {
    Passive = 0,
    Full = 1,
    Restart = 2,
    Truncate = 3,
    NoOp = 4,
  };

  struct CheckpointResult {
    bool busy = false;
    std::uint32_t log_frames = 0;
    std::uint32_t checkpointed_frames = 0;

    constexpr bool operator==(const CheckpointResult&) const noexcept = default;
  };

  enum class LimitId : int {
    Length = 0,
    SqlLength = 1,
    Column = 2,
    ExprDepth = 3,
    CompoundSelect = 4,
    VdbeOp = 5,
    FunctionArg = 6,
    Attached = 7,
    LikePatternLength = 8,
    VariableNumber = 9,
    TriggerDepth = 10,
    WorkerThreads = 11,
  };

  using AuthorizerCallback = int (*)(void* user_data, int action_code, const char* arg1,
                                     const char* arg2, const char* db_name,
                                     const char* trigger_or_view);
  using ProgressCallback = int (*)(void* user_data);
  using CollationNeededCallback = void (*)(void* user_data, std::string_view collation_name);
  using CommitHookCallback = int (*)(void* user_data);
  using RollbackHookCallback = void (*)(void* user_data);
  using UpdateHookCallback = void (*)(void* user_data, int operation, const char* db_name,
                                      const char* table_name, std::int64_t rowid);
  using WalHookCallback = int (*)(void* user_data, const char* db_name, int page_count);

  struct CapturedDatabaseImage {
    ByteBuffer bytes{};
    std::uint32_t page_size = 4096U;
    std::uint32_t page_count = 0U;
  };

  struct BlobHandleState {
    std::string schema{};
    std::string table{};
    std::string column{};
    std::uint16_t database_index = 0U;
    std::size_t stored_slot = 0U;
    std::int64_t rowid = 0;
    std::uint32_t table_root_page = 0U;
    std::uint64_t catalog_generation = 0U;
    std::uint64_t mutation_generation = 0U;
    std::uint64_t invalidation_generation = 0U;
    ByteBuffer data{};
    bool is_text = false;
    bool writable = false;
    bool expired = false;
  };

  [[nodiscard]] static std::size_t SqlKeywordCount() noexcept;
  [[nodiscard]] static std::optional<std::string_view> SqlKeywordName(std::size_t index) noexcept;
  [[nodiscard]] static bool IsSqlKeyword(std::string_view text) noexcept;

  [[nodiscard]] static Result<WriteSession> Open(std::string_view path,
                                                 WriteSessionOptions options = {});
  [[nodiscard]] static Result<WriteSession> Open(std::unique_ptr<Vfs> vfs, std::string_view path,
                                                 WriteSessionOptions options = {});

  WriteSession(const WriteSession&) = delete;
  WriteSession& operator=(const WriteSession&) = delete;
  WriteSession(WriteSession&&) noexcept;
  WriteSession& operator=(WriteSession&&) noexcept;
  ~WriteSession();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool read_only() const noexcept;
  [[nodiscard]] bool in_memory() const noexcept;
  [[nodiscard]] std::string_view path() const noexcept;
  [[nodiscard]] Result<WritePrepareOutput> Prepare(Utf8View source,
                                                   WritePrepareOptions options = {});
  [[nodiscard]] std::uint64_t changes() const noexcept;
  [[nodiscard]] std::uint64_t total_changes() const noexcept;
  [[nodiscard]] std::int64_t last_insert_rowid() const noexcept;
  void SetLastInsertRowId(std::int64_t rowid) noexcept;
  [[nodiscard]] bool autocommit() const noexcept;
  [[nodiscard]] TransactionState transaction_state() const noexcept;
  [[nodiscard]] bool foreign_keys() const noexcept;
  [[nodiscard]] bool SetForeignKeys(bool enabled) noexcept;
  void SetBusyHandler(BusyHandler handler);
  void SetBusyTimeout(std::chrono::milliseconds timeout);
  void Interrupt() noexcept;
  [[nodiscard]] bool is_interrupted() const noexcept;
  [[nodiscard]] DatabaseLock database_lock() const noexcept;
  [[nodiscard]] bool wal_mode() const noexcept;
  [[nodiscard]] Result<bool> SetWalMode(bool enabled);
  [[nodiscard]] Result<CheckpointResult> CheckpointWal(
      CheckpointMode mode = CheckpointMode::Passive);
  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept;
  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept;
  void SetRecursiveTriggers(bool enabled) noexcept;
  [[nodiscard]] bool recursive_triggers() const noexcept;
  void SetReverseUnorderedSelects(bool enabled) noexcept;
  [[nodiscard]] bool reverse_unordered_selects() const noexcept;

  [[nodiscard]] Status RegisterScalarFunction(std::string name, FunctionArity arity,
                                              FunctionDeterminism determinism,
                                              CustomScalarFunctionCallback callback,
                                              std::shared_ptr<void> user_data = {});
  [[nodiscard]] Status RegisterAggregateFunction(std::string name, FunctionArity arity,
                                                 FunctionDeterminism determinism,
                                                 CustomAggregateHooks hooks,
                                                 std::shared_ptr<void> user_data = {});
  [[nodiscard]] Status RemoveFunction(std::string_view name,
                                      std::optional<FunctionArity> arity = std::nullopt);
  [[nodiscard]] bool HasFunction(std::string_view name, int arity) const noexcept;
  [[nodiscard]] Status RegisterCollation(std::shared_ptr<Collation> collation);
  [[nodiscard]] Status RemoveCollation(std::string_view name);
  void SetCollationNeededCallback(CollationNeededCallback callback, void* user_data) noexcept;
  [[nodiscard]] Status RegisterVirtualTableModule(std::shared_ptr<VirtualTableModule> module);
  [[nodiscard]] Status RemoveVirtualTableModule(std::string_view name);
  [[nodiscard]] Status DropVirtualTableModules(std::span<const std::string_view> keep_names);
  void DisconnectAllVirtualTables() noexcept;

  [[nodiscard]] int Limit(LimitId id, int new_value) noexcept;
  void SetProgressHandler(std::uint32_t interval, ProgressCallback callback,
                          void* user_data) noexcept;
  void SetAuthorizer(AuthorizerCallback callback, void* user_data) noexcept;
  void SetCommitHook(CommitHookCallback callback, void* user_data) noexcept;
  void SetRollbackHook(RollbackHookCallback callback, void* user_data) noexcept;
  void SetUpdateHook(UpdateHookCallback callback, void* user_data) noexcept;
  void SetWalHook(WalHookCallback callback, void* user_data) noexcept;

  struct DatabaseVersionStamp {
    std::uint64_t mutation_generation = 0U;
    std::uint64_t data_version = 0U;

    [[nodiscard]] constexpr bool operator==(const DatabaseVersionStamp&) const noexcept = default;
  };

  struct TableColumnMetadataInfo {
    std::optional<std::string> declared_type{};
    std::string collation = "BINARY";
    bool not_null = false;
    bool primary_key = false;
    bool autoincrement = false;
  };

  struct DatabaseStatusSnapshot {
    std::size_t cache_used_bytes = 0U;
    std::size_t cache_peak_bytes = 0U;
    std::size_t schema_used_bytes = 0U;
    std::int64_t deferred_fks = 0;
    std::uint64_t data_version = 0U;
    DatabaseLock lock_state = DatabaseLock::None;
  };

  [[nodiscard]] bool HasSchema(std::string_view schema) const noexcept;
  [[nodiscard]] std::optional<std::string_view> SchemaNameAt(std::size_t index) const noexcept;
  [[nodiscard]] std::optional<const char*> SchemaFilePath(std::string_view schema) const noexcept;
  [[nodiscard]] int SchemaReadOnly(std::string_view schema) const noexcept;
  [[nodiscard]] DatabaseVersionStamp DatabaseChangeStamp(std::string_view schema) const noexcept;
  [[nodiscard]] Result<TableColumnMetadataInfo> TableColumnMetadata(
      std::optional<std::string_view> schema, std::string_view table,
      std::optional<std::string_view> column);
  [[nodiscard]] DatabaseStatusSnapshot DatabaseStatus(
      std::string_view schema = "main") const noexcept;
  [[nodiscard]] Status FlushCache(std::string_view schema = "main");
  void ReleaseMemory() noexcept;

  [[nodiscard]] Result<CapturedDatabaseImage> SerializeDatabase(std::string_view schema = "main");
  [[nodiscard]] Status DeserializeDatabase(std::string_view schema, ByteView image,
                                           bool read_only = false,
                                           std::optional<std::uint64_t> max_bytes = std::nullopt);
  [[nodiscard]] Result<std::pair<std::uint32_t, std::uint32_t>> DatabasePageGeometry(
      std::string_view schema = "main");
  [[nodiscard]] Result<ByteBuffer> ReadDatabasePage(std::string_view schema,
                                                    std::uint32_t page_number);
  [[nodiscard]] Status ReplaceDatabaseFromPages(std::string_view schema,
                                                std::span<const ByteView> pages,
                                                std::uint32_t page_size);

  [[nodiscard]] Result<BlobHandleState> OpenBlob(std::string_view schema, std::string_view table,
                                                 std::string_view column, std::int64_t rowid,
                                                 bool writable);
  [[nodiscard]] bool IsBlobValid(const BlobHandleState& blob) const noexcept;
  [[nodiscard]] Status ReopenBlob(BlobHandleState& blob, std::int64_t rowid);
  [[nodiscard]] Status ReadBlob(BlobHandleState& blob, std::size_t offset, MutableByteView dst);
  [[nodiscard]] Status WriteBlob(BlobHandleState& blob, std::size_t offset, ByteView src);

 private:
  friend class WriteStatement;

  struct State;

  explicit WriteSession(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_
