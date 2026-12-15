#ifndef MODERN_SQLITE_VM_VM_HPP_
#define MODERN_SQLITE_VM_VM_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/program.hpp"

namespace modern_sqlite {

class Collation;
class FunctionRegistry;
class VirtualTableRegistry;
class Pager;
class BtreeDatabase;
class TemporaryStorageFactory;
class TransactionWriter;

enum class VmState : std::uint8_t {
  Ready,
  Running,
  Row,
  Done,
  Error,
  Invalid,
};

enum class VmStep : std::uint8_t {
  Row,
  Done,
};

enum class VmFailureAction : std::uint8_t {
  Abort,
  Rollback,
  Fail,
  Ignore,
};

struct VmLimits {
  std::size_t maximum_value_bytes = 1'000'000'000;
  std::uint64_t maximum_instructions_per_step = std::numeric_limits<std::uint64_t>::max();
};

class VmEnvironment final {
 public:
  VmEnvironment(const FunctionRegistry& functions, std::span<const Collation* const> collations,
                const VirtualTableRegistry* virtual_tables = nullptr) noexcept
      : functions_(&functions), collations_(collations), virtual_tables_(virtual_tables) {}

  [[nodiscard]] static VmEnvironment Core() noexcept;

 private:
  friend class Vm;

  const FunctionRegistry* functions_;
  std::span<const Collation* const> collations_;
  const VirtualTableRegistry* virtual_tables_;
};

struct VmAttachedDatabase {
  std::uint16_t database_index = 0;
  BtreeDatabase* database = nullptr;
  Pager* pager = nullptr;
  TransactionWriter* writer = nullptr;
};

struct VmProgressHandler {
  int (*callback)(void*) = nullptr;
  void* user_data = nullptr;
  std::uint32_t interval = 0;
};

struct VmUpdateHook {
  void (*callback)(void* user_data, int op, const char* db_name, const char* table_name,
                   std::int64_t rowid) = nullptr;
  void* user_data = nullptr;
};

class VmExecutionContext final {
 public:
  // Every referenced capability must outlive the attached VM execution context.
  VmExecutionContext(BtreeDatabase& database, std::optional<std::uint64_t> catalog_generation,
                     const std::atomic<bool>* interrupt_flag = nullptr) noexcept;
  VmExecutionContext(BtreeDatabase& database, std::optional<std::uint64_t> catalog_generation,
                     const TemporaryStorageFactory& temporary_storage,
                     const std::atomic<bool>* interrupt_flag = nullptr) noexcept;

  VmExecutionContext(TransactionWriter& writer, std::optional<std::uint64_t> catalog_generation,
                     const std::atomic<bool>* interrupt_flag = nullptr) noexcept;
  VmExecutionContext(TransactionWriter& writer, std::optional<std::uint64_t> catalog_generation,
                     const TemporaryStorageFactory& temporary_storage,
                     const std::atomic<bool>* interrupt_flag = nullptr) noexcept;

  [[nodiscard]] static VmExecutionContext ForReadFast(
      BtreeDatabase& database, Pager& pager, std::optional<std::uint64_t> catalog_generation,
      const TemporaryStorageFactory& temporary_storage,
      const std::atomic<bool>* interrupt_flag = nullptr) noexcept {
    VmExecutionContext ctx;
    ctx.database_ = &database;
    ctx.pager_ = &pager;
    ctx.catalog_generation_ = catalog_generation;
    ctx.temporary_storage_ = &temporary_storage;
    ctx.interrupt_flag_ = interrupt_flag;
    return ctx;
  }

  [[nodiscard]] static VmExecutionContext ForWriteFast(
      BtreeDatabase& database, Pager& pager, TransactionWriter& writer,
      std::optional<std::uint64_t> catalog_generation,
      const TemporaryStorageFactory& temporary_storage,
      const std::atomic<bool>* interrupt_flag = nullptr) noexcept {
    VmExecutionContext ctx;
    ctx.database_ = &database;
    ctx.pager_ = &pager;
    ctx.catalog_generation_ = catalog_generation;
    ctx.writer_ = &writer;
    ctx.temporary_storage_ = &temporary_storage;
    ctx.interrupt_flag_ = interrupt_flag;
    return ctx;
  }

  VmExecutionContext& WithExtraDatabases(
      std::span<const VmAttachedDatabase> extra_databases) noexcept {
    extra_databases_ = extra_databases;
    return *this;
  }

  VmExecutionContext& WithProgressHandler(const VmProgressHandler* progress_handler) noexcept {
    progress_handler_ = progress_handler;
    return *this;
  }

  VmExecutionContext& WithUpdateHook(const VmUpdateHook* update_hook) noexcept {
    update_hook_ = update_hook;
    return *this;
  }

 private:
  friend class Vm;

  VmExecutionContext() noexcept = default;

  BtreeDatabase* database_ = nullptr;
  Pager* pager_ = nullptr;
  std::optional<std::uint64_t> catalog_generation_;
  TransactionWriter* writer_ = nullptr;
  const TemporaryStorageFactory* temporary_storage_ = nullptr;
  const std::atomic<bool>* interrupt_flag_ = nullptr;
  const VmProgressHandler* progress_handler_ = nullptr;
  const VmUpdateHook* update_hook_ = nullptr;
  std::span<const VmAttachedDatabase> extra_databases_{};
};

class Vm final {
 private:
  struct Impl;

 public:
  // Opaque reusable VM allocation detached from any BytecodeProgram or database snapshot.
  class RecycledStorage final {
   public:
    RecycledStorage() noexcept;
    RecycledStorage(const RecycledStorage&) = delete;
    RecycledStorage& operator=(const RecycledStorage&) = delete;
    RecycledStorage(RecycledStorage&&) noexcept;
    RecycledStorage& operator=(RecycledStorage&&) noexcept;
    ~RecycledStorage();

    [[nodiscard]] bool empty() const noexcept { return impl_ == nullptr; }
    void Reset() noexcept;

   private:
    friend class Vm;

    explicit RecycledStorage(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_{};
  };

  [[nodiscard]] static Result<Vm> Create(const BytecodeProgram& program, VmEnvironment environment,
                                         VmLimits limits = {});
  [[nodiscard]] static Result<Vm> CreateReusing(RecycledStorage& storage,
                                                const BytecodeProgram& program,
                                                VmEnvironment environment, VmLimits limits = {});
  static Result<Vm> Create(BytecodeProgram&& program, VmEnvironment environment,
                           VmLimits limits = {}) = delete;
  static Result<Vm> Create(const BytecodeProgram&& program, VmEnvironment environment,
                           VmLimits limits = {}) = delete;

  Vm(const Vm&) = delete;
  Vm& operator=(const Vm&) = delete;
  Vm(Vm&&) noexcept;
  Vm& operator=(Vm&&) noexcept;
  ~Vm();

  // Detaches the VM from its current program and transfers its reusable storage.
  [[nodiscard]] RecycledStorage ReleaseStorageForReuse() && noexcept;

  [[nodiscard]] Status Bind(ParameterId parameter, const SqlValue& value);
  [[nodiscard]] Status BindInt64(ParameterId parameter, std::int64_t value);
  [[nodiscard]] bool TryBindInt64Fast(ParameterId parameter, std::int64_t value) noexcept;
  [[nodiscard]] bool TryBindTextFast(ParameterId parameter, std::string_view text) noexcept;
  // Transfers owned values between distinct detached ready VMs, leaving source bindings NULL.
  [[nodiscard]] Status TransferBindingsFrom(Vm& source);
  [[nodiscard]] Status ClearBindings();
  [[nodiscard]] Status AttachExecutionContext(VmExecutionContext context);
  [[nodiscard]] bool TryAttachExecutionContextFast(VmExecutionContext context) noexcept;
  [[nodiscard]] Status DetachExecutionContext();
  [[nodiscard]] bool TryDetachExecutionContextFast() noexcept;
  [[nodiscard]] Result<VmStep> Step();
  [[nodiscard]] bool TryStepFast(VmStep& out,
                                 std::span<const SqlValue>* row_out = nullptr) noexcept;
  [[nodiscard]] bool has_pending_fast_error() const noexcept;
  [[nodiscard]] Error TakePendingFastError();
  [[nodiscard]] Status Reset();
  [[nodiscard]] bool TryResetFast() noexcept;

  [[nodiscard]] VmState state() const noexcept;
  [[nodiscard]] bool has_execution_context() const noexcept;
  [[nodiscard]] bool schema_expired() const noexcept;
  [[nodiscard]] std::span<const SqlValue> row() const noexcept;
  [[nodiscard]] std::span<const SqlValue> bindings() const noexcept;
  [[nodiscard]] std::uint64_t executed_instruction_count() const noexcept;
  [[nodiscard]] std::uint64_t change_count() const noexcept;
  [[nodiscard]] std::optional<std::int64_t> last_insert_rowid_event() const noexcept;
  [[nodiscard]] VmFailureAction failure_action() const noexcept;

 private:
  explicit Vm(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_VM_VM_HPP_
