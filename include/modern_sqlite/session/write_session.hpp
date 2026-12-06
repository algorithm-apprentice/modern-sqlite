#ifndef MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_
#define MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite {

enum class WriteStep : std::uint8_t {
  kRow,
  kDone,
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
  [[nodiscard]] std::span<const SqlValue> row() const noexcept;

  [[nodiscard]] Status Bind(std::size_t parameter_index, const SqlValue& value);
  [[nodiscard]] Status BindInt64(std::size_t parameter_index, std::int64_t value);
  [[nodiscard]] bool TryBindInt64Fast(std::size_t parameter_index, std::int64_t value) noexcept;
  [[nodiscard]] bool TryBindTextFast(std::size_t parameter_index, std::string_view text) noexcept;
  [[nodiscard]] Status ClearBindings();
  [[nodiscard]] Result<WriteStep> Step();
  [[nodiscard]] bool TryStepFast(WriteStep& out) noexcept;
  [[nodiscard]] Status Reset();
  [[nodiscard]] bool TryResetFast() noexcept;
  [[nodiscard]] Status Finalize();

 private:
  friend class WriteSession;

  struct Impl;

  explicit WriteStatement(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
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
    kNone = 0,
    kRead = 1,
    kWrite = 2,
  };

  enum class CheckpointMode : std::uint8_t {
    kPassive = 0,
    kFull = 1,
    kRestart = 2,
    kTruncate = 3,
    kNoOp = 4,
  };

  struct CheckpointResult {
    bool busy = false;
    std::uint32_t log_frames = 0;
    std::uint32_t checkpointed_frames = 0;

    constexpr bool operator==(const CheckpointResult&) const noexcept = default;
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
      CheckpointMode mode = CheckpointMode::kPassive);
  void SetWalAutoCheckpoint(std::uint32_t frame_threshold) noexcept;
  [[nodiscard]] std::uint32_t wal_auto_checkpoint() const noexcept;
  void SetRecursiveTriggers(bool enabled) noexcept;
  [[nodiscard]] bool recursive_triggers() const noexcept;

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
  [[nodiscard]] Status RegisterCollation(std::shared_ptr<Collation> collation);
  [[nodiscard]] Status RemoveCollation(std::string_view name);
  [[nodiscard]] Status RegisterVirtualTableModule(std::shared_ptr<VirtualTableModule> module);
  [[nodiscard]] Status RemoveVirtualTableModule(std::string_view name);
  [[nodiscard]] Status DropVirtualTableModules(std::span<const std::string_view> keep_names);

 private:
  friend class WriteStatement;

  struct State;

  explicit WriteSession(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SESSION_WRITE_SESSION_HPP_
