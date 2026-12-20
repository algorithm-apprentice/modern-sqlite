#ifndef MODERN_SQLITE_TESTS_UNIT_VM_VM_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_VM_VM_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "src/vm/invocation_epoch.hpp"
#include "tests/support/invocation_once_program.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite::vm_test_support {

static_assert(!std::is_copy_constructible_v<Vm>);
static_assert(!std::is_copy_assignable_v<Vm>);
static_assert(std::is_nothrow_move_constructible_v<Vm>);
static_assert(std::is_nothrow_move_assignable_v<Vm>);

inline constexpr std::uint64_t kCatalogGeneration = 17;
inline constexpr int kSqliteAbortRollback = 516;

[[nodiscard]] constexpr RegisterId Reg(std::uint32_t value) { return RegisterId(value); }

[[nodiscard]] constexpr CursorId Cursor(std::uint32_t value) { return CursorId(value); }

[[nodiscard]] constexpr WriteCursorId WriteCursor(std::uint32_t value) {
  return WriteCursorId(value);
}

[[nodiscard]] constexpr ParameterId Parameter(std::uint32_t value) { return ParameterId(value); }

[[nodiscard]] constexpr ConstantId Constant(std::uint32_t value) { return ConstantId(value); }

[[nodiscard]] constexpr SymbolId Symbol(std::uint32_t value) { return SymbolId(value); }

[[nodiscard]] constexpr CursorFieldId Field(std::uint32_t value) { return CursorFieldId(value); }

[[nodiscard]] constexpr RelationId Relation(std::uint32_t value) { return RelationId(value); }

[[nodiscard]] constexpr RecordComparisonId RecordComparison(std::uint32_t value) {
  return RecordComparisonId(value);
}

[[nodiscard]] constexpr InstructionAddress Address(std::uint32_t value) {
  return InstructionAddress(value);
}

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
void RequireProgramResult(const ProgramResult<T>& result) {
  if (!result.has_value()) {
    throw std::runtime_error("bytecode program construction failed: code=" +
                             std::to_string(static_cast<int>(result.error().code)) +
                             " instruction=" + std::to_string(result.error().instruction) +
                             " detail=" + std::to_string(result.error().detail));
  }
}

template <typename T>
[[nodiscard]] T TakeProgramValue(ProgramResult<T> result) {
  RequireProgramResult(result);
  return std::move(*result);
}

void RequireStatus(Status status);
[[nodiscard]] std::filesystem::path FixturePath();
[[nodiscard]] std::vector<std::byte> ReadBytes(const std::filesystem::path& path);
void Write32(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value);
[[nodiscard]] std::uint32_t Read32(const std::vector<std::byte>& bytes, std::size_t offset);
class TemporaryDatabase final {
 public:
  explicit TemporaryDatabase(const std::vector<std::byte>& bytes) {
    static std::atomic<std::uint64_t> sequence{0};
    const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("modern-sqlite-vm-" + std::to_string(timestamp) + "-" +
             std::to_string(sequence.fetch_add(1)) + ".db");
    journal_path_ = path_;
    journal_path_ += "-journal";
    wal_path_ = path_;
    wal_path_ += "-wal";
    Rewrite(bytes);
  }

  TemporaryDatabase(const TemporaryDatabase&) = delete;
  TemporaryDatabase& operator=(const TemporaryDatabase&) = delete;

  ~TemporaryDatabase() noexcept {
    std::error_code error;
    std::filesystem::remove(path_, error);
    std::filesystem::remove(journal_path_, error);
    std::filesystem::remove(wal_path_, error);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  void Rewrite(const std::vector<std::byte>& bytes) {
    std::ofstream stream(path_, std::ios::binary | std::ios::trunc);
    if (!stream) {
      throw std::runtime_error("unable to create temporary VM database");
    }
    if (!bytes.empty()) {
      stream.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    if (!stream) {
      throw std::runtime_error("unable to write temporary VM database");
    }
  }

 private:
  std::filesystem::path path_;
  std::filesystem::path journal_path_;
  std::filesystem::path wal_path_;
};

[[nodiscard]] ResultColumnMetadata ResultColumn(std::string name = "value",
                                                TypeAffinity affinity = TypeAffinity::None);
[[nodiscard]] SchemaVersionRequirement CurrentSchema(const Pager& pager,
                                                     std::uint64_t generation = kCatalogGeneration);
// The adjacent counts mirror ProgramInput and remain explicit at each test call site.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
[[nodiscard]] BytecodeProgram BuildProgram(
    const Pager& pager, std::uint32_t register_count, std::uint32_t parameter_count,
    std::vector<SqlValue> constants, std::vector<std::string> symbols,
    std::vector<ReadCursorDescriptor> cursors, std::vector<ResultColumnMetadata> result_columns,
    std::vector<Instruction> instructions,
    std::optional<SchemaVersionRequirement> schema = std::nullopt,
    bool requires_database_snapshot = false);
// NOLINTEND(bugprone-easily-swappable-parameters)
[[nodiscard]] const SqlValue& OnlyRowValue(const Vm& vm);
[[nodiscard]] Vm CreateAttachedVm(const BytecodeProgram& program, BtreeDatabase& database,
                                  std::uint64_t catalog_generation,
                                  VmEnvironment environment = VmEnvironment::Core(),
                                  VmLimits limits = {});
[[nodiscard]] OrderingRecordDescriptor SorterDescriptor(
    SymbolId collation = Symbol(0), BytecodeSortOrder order = BytecodeSortOrder::Ascending);
[[nodiscard]] AggregateDescriptor AggregateDescriptorFor(SymbolId function, SymbolId collation,
                                                         std::uint32_t argument_count);
[[nodiscard]] BytecodeProgram BuildAggregateSumProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildAggregateMinEffectProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildAggregateConcatErrorProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildSorterProgram(
    const Pager& pager, BytecodeSortOrder order = BytecodeSortOrder::Ascending);
[[nodiscard]] BytecodeProgram BuildTopNProgram(const Pager& pager, std::int64_t bound = 2);
void AppendReusableMembershipBody(ProgramInput& input, bool empty);
[[nodiscard]] ProgramInput ReusableMembershipProgramInput(const Pager& pager, bool empty = false,
                                                          bool coroutine = false);
[[nodiscard]] BytecodeProgram BuildLookupRelationProgram(const Pager& pager, bool empty = false);
[[nodiscard]] BytecodeProgram BuildRelationProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildRelationDrainProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildRecordComparisonProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram BuildReplaceBranchProgram(const Pager& pager);
[[nodiscard]] TransactionCoordinator OpenWriteCoordinator(test::WritePagerFixedVfs& vfs);
[[nodiscard]] ByteBuffer InitializedWriteDatabase(test::WritePagerFixedVfs& vfs);
[[nodiscard]] BytecodeProgram IndexRefillProgram(
    std::span<const std::array<SqlValue, 2>> records, bool unique = false,
    BytecodeSortOrder order = BytecodeSortOrder::Ascending);
[[nodiscard]] Result<VmStep> ExecuteIndexRefill(
    const BytecodeProgram& program, test::WritePagerFixedVfs& vfs,
    std::optional<TemporaryStorageOptions> temporary_options =
        TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory},
    VmLimits limits = {});
[[nodiscard]] BytecodeProgram TableInsertProgram(SqlValue rowid, SqlValue value,
                                                 bool not_null = true);
[[nodiscard]] BytecodeProgram TableDeleteProgram(SqlValue rowid);
[[nodiscard]] BytecodeProgram TableDeleteScanProgram();
[[nodiscard]] BytecodeProgram TableUpdateProgram(SqlValue old_rowid, SqlValue new_rowid,
                                                 SqlValue value);
[[nodiscard]] BytecodeProgram TableUpdateScanProgram(SqlValue record);
[[nodiscard]] BytecodeProgram CreateTablePrimitiveProgram(bool fail_after_cookie);
[[nodiscard]] BytecodeProgram TableSeekProgram(SqlValue key, RowIdSeekMode mode);
[[nodiscard]] std::optional<std::int64_t> ExecuteTableSeek(test::WritePagerFixedVfs& vfs,
                                                           SqlValue key, RowIdSeekMode mode);
void InsertDirectWriteRow(test::WritePagerFixedVfs& vfs, std::int64_t rowid, std::string value);
[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadWriteTableRows(
    test::WritePagerFixedVfs& vfs);
void ExpectInteger(const SqlValue& value, std::int64_t expected);
void ExpectReal(const SqlValue& value, double expected);
void ExpectText(const SqlValue& value, std::string_view expected);
[[nodiscard]] ReadCursorDescriptor TableDescriptor(std::vector<CursorFieldSource> fields,
                                                   std::uint32_t record_field_count = 7);
[[nodiscard]] ReadCursorDescriptor BinaryIndexDescriptor();
class VmTest : public ::testing::Test {
 protected:
  void SetUp() override {
    database_ = TakeValue(BtreeDatabase::Open(vfs_, FixturePath().string(),
                                              PagerOptions{.cache_capacity_pages = 256}));
    pager_ = &database_->pager();
    RequireStatus(pager_->BeginRead());
  }

  void TearDown() override {
    if (pager_ != nullptr && pager_->in_read_transaction()) {
      const Status ended = pager_->EndRead();
      EXPECT_TRUE(ended.has_value()) << ended.error().ToString();
    }
  }

  [[nodiscard]] Vm CreateCoreVm(const BytecodeProgram& program, VmLimits limits = {}) {
    return CreateAttachedVm(program, *database_, kCatalogGeneration, VmEnvironment::Core(), limits);
  }

  NativeVfs vfs_;
  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_ = nullptr;
};

[[nodiscard]] BytecodeProgram PrivateReadSubroutineProgram(const Pager& pager);
[[nodiscard]] SqlValue EvaluateUnary(BtreeDatabase& database, UnaryOperation operation,
                                     SqlValue input, RegisterId output = Reg(1));
[[nodiscard]] SqlValue EvaluateBinary(BtreeDatabase& database, BinaryOperation operation,
                                      SqlValue left, SqlValue right, RegisterId output = Reg(2));
[[nodiscard]] BytecodeProgram ValueCoroutineProgram(const Pager& pager, bool reinitialize);
[[nodiscard]] SqlValue EvaluateJump(BtreeDatabase& database, JumpCondition condition,
                                    SqlValue input);
class LengthCollation final : public Collation {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return "LENGTH"; }

  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    return left.bytes().size() <=> right.bytes().size();
  }
};

[[nodiscard]] BytecodeProgram TableScanProgram(const Pager& pager);
[[nodiscard]] BytecodeProgram SeekFieldProgram(const Pager& pager, CursorFieldSource source,
                                               std::uint32_t record_field_count = 7,
                                               std::vector<SqlValue> constants = {});
[[nodiscard]] BytecodeProgram RepeatedColumnProgram(const Pager& pager,
                                                    ReadCursorDescriptor descriptor,
                                                    std::vector<std::string> symbols = {});
class ColumnWriteCacheProbe final {
 public:
  ColumnWriteCacheProbe(Vm& vm, ByteView expected) noexcept {
    vm_ = &vm;
    expected_ = expected;
    nested_rejected_ = false;
    observed_ = false;
  }
  ColumnWriteCacheProbe(const ColumnWriteCacheProbe&) = delete;
  ColumnWriteCacheProbe& operator=(const ColumnWriteCacheProbe&) = delete;
  ~ColumnWriteCacheProbe() {
    vm_ = nullptr;
    expected_ = {};
  }

  [[nodiscard]] bool valid() const noexcept { return nested_rejected_ && observed_; }

  [[nodiscard]] static Result<SqlValue> Nested(const ScalarFunctionContext&,
                                               std::span<const SqlValue>) {
    if (vm_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "column cache probe is inactive"));
    }
    const auto nested = vm_->Step();
    nested_rejected_ = !nested.has_value() && nested.error().code() == ErrorCode::Misuse &&
                       vm_->state() == VmState::Running;
    return SqlValue::Integer(1);
  }

  [[nodiscard]] static Result<SqlValue> Observe(const ScalarFunctionContext&,
                                                std::span<const SqlValue> arguments) {
    if (arguments.size() != 3U) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "column cache probe width is invalid"));
    }
    const auto before = arguments[0].blob_value();
    const auto after = arguments[1].blob_value();
    const auto nested = arguments[2].blob_value();
    observed_ = before.has_value() && after.has_value() && nested.has_value() &&
                std::ranges::equal(*before, expected_) && std::ranges::equal(*after, expected_) &&
                std::ranges::equal(*nested, expected_) && before->data() != after->data() &&
                after->data() == nested->data();
    return SqlValue::Integer(1);
  }

 private:
  static inline Vm* vm_ = nullptr;
  static inline ByteView expected_{};
  static inline bool nested_rejected_ = false;
  static inline bool observed_ = false;
};

enum class IndexPeerMutation : std::uint8_t {
  Erase,
  MoveKey,
  ReplaceSameKey,
};

class IndexPeerMutationProbe final {
 public:
  IndexPeerMutationProbe(TableBtreeWriter& table, IndexBtreeWriter& index,
                         IndexPeerMutation mutation) noexcept {
    table_ = &table;
    index_ = &index;
    mutation_ = mutation;
    calls_ = 0U;
  }
  IndexPeerMutationProbe(const IndexPeerMutationProbe&) = delete;
  IndexPeerMutationProbe& operator=(const IndexPeerMutationProbe&) = delete;
  ~IndexPeerMutationProbe() {
    table_ = nullptr;
    index_ = nullptr;
  }

  [[nodiscard]] static std::size_t calls() noexcept { return calls_; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext&,
                                               std::span<const SqlValue>) {
    if (table_ == nullptr || index_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "index peer probe is not active"));
    }
    if (calls_++ != 0U) {
      return SqlValue::Integer(0);
    }
    auto removed = index_->Delete(std::array{SqlValue::Integer(2), SqlValue::Integer(1)});
    if (!removed.has_value()) {
      return std::unexpected(std::move(removed.error()));
    }
    if (!*removed) {
      return std::unexpected(Error::Create(ErrorCode::NotFound, "index peer key is absent"));
    }
    if (mutation_ == IndexPeerMutation::Erase) {
      auto erased = table_->Delete(1);
      if (!erased.has_value()) {
        return std::unexpected(std::move(erased.error()));
      }
      if (!*erased) {
        return std::unexpected(
            Error::Create(ErrorCode::NotFound, "index peer table row is absent"));
      }
    } else {
      const std::int64_t key = mutation_ == IndexPeerMutation::MoveKey ? 3 : 2;
      auto record =
          EncodeRecord(std::array{SqlValue{}, SqlValue::Integer(key), SqlValue::Integer(20)});
      if (!record.has_value()) {
        return std::unexpected(std::move(record.error()));
      }
      auto replaced = table_->Insert(1, record->view(), BtreeInsertMode::Replace);
      if (!replaced.has_value()) {
        return std::unexpected(std::move(replaced.error()));
      }
      auto inserted = index_->Insert(std::array{SqlValue::Integer(key), SqlValue::Integer(1)});
      if (!inserted.has_value()) {
        return std::unexpected(std::move(inserted.error()));
      }
    }
    return SqlValue::Integer(1);
  }

 private:
  static inline TableBtreeWriter* table_ = nullptr;
  static inline IndexBtreeWriter* index_ = nullptr;
  static inline IndexPeerMutation mutation_ = IndexPeerMutation::Erase;
  static inline std::size_t calls_ = 0U;
};

class CursorTripProbe final {
 public:
  explicit CursorTripProbe(BtreeDatabase& database) noexcept { database_ = &database; }
  CursorTripProbe(const CursorTripProbe&) = delete;
  CursorTripProbe& operator=(const CursorTripProbe&) = delete;
  ~CursorTripProbe() { database_ = nullptr; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext&,
                                               std::span<const SqlValue>) {
    if (database_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "cursor trip probe is not active"));
    }
    auto tripped = database_->TripCursors(BtreeCursorTripMode::All);
    if (!tripped.has_value()) {
      return std::unexpected(std::move(tripped.error()));
    }
    return SqlValue::Integer(1);
  }

 private:
  static inline BtreeDatabase* database_ = nullptr;
};

class TablePeerMutationProbe final {
 public:
  TablePeerMutationProbe(TableBtreeWriter& table, ByteView replacement,
                         bool erase = false) noexcept {
    table_ = &table;
    replacement_ = replacement;
    erase_ = erase;
  }
  TablePeerMutationProbe(const TablePeerMutationProbe&) = delete;
  TablePeerMutationProbe& operator=(const TablePeerMutationProbe&) = delete;
  ~TablePeerMutationProbe() { table_ = nullptr; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext&,
                                               std::span<const SqlValue>) {
    if (table_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "table peer probe is not active"));
    }
    if (erase_) {
      auto removed = table_->Delete(1);
      if (!removed.has_value()) {
        return std::unexpected(std::move(removed.error()));
      }
      if (!*removed) {
        return std::unexpected(
            Error::Create(ErrorCode::NotFound, "table peer probe row is absent"));
      }
    } else {
      auto replaced = table_->Insert(1, replacement_, BtreeInsertMode::Replace);
      if (!replaced.has_value()) {
        return std::unexpected(std::move(replaced.error()));
      }
    }
    return SqlValue::Integer(1);
  }

 private:
  static inline TableBtreeWriter* table_ = nullptr;
  static inline ByteView replacement_{};
  static inline bool erase_ = false;
};

void ExpectPeerSavedCurrentMutation(bool erase_current);
[[nodiscard]] Result<SqlValue> ThrowingFunction(const ScalarFunctionContext&,
                                                std::span<const SqlValue>);
class BindingMutationProbe final {
 public:
  enum class Operation { Bindings, Reset, Detach, Step };

  explicit BindingMutationProbe(Vm& vm, Operation operation = Operation::Bindings) noexcept {
    active_vm_ = &vm;
    operation_ = operation;
  }
  BindingMutationProbe(const BindingMutationProbe&) = delete;
  BindingMutationProbe& operator=(const BindingMutationProbe&) = delete;
  ~BindingMutationProbe() { active_vm_ = nullptr; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext&,
                                               std::span<const SqlValue>) {
    if (active_vm_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "binding probe has no VM"));
    }
    if (operation_ != Operation::Bindings) {
      if (operation_ == Operation::Step) {
        const auto stepped = active_vm_->Step();
        if (!stepped.has_value() && stepped.error().code() == ErrorCode::Misuse) {
          return SqlValue::Integer(1);
        }
      } else {
        const auto status = operation_ == Operation::Reset ? active_vm_->Reset()
                                                           : active_vm_->DetachExecutionContext();
        if (!status.has_value() && status.error().code() == ErrorCode::Misuse) {
          return SqlValue::Integer(1);
        }
      }
      return std::unexpected(
          Error::Create(ErrorCode::Aborted, "active callback mutation was not rejected"));
    }
    const SqlValue replacement = SqlValue::Text("changed");
    const auto bound = active_vm_->Bind(Parameter(0), replacement);
    const auto cleared = active_vm_->ClearBindings();
    const bool rejected = !bound.has_value() && bound.error().code() == ErrorCode::Misuse &&
                          !cleared.has_value() && cleared.error().code() == ErrorCode::Misuse;
    return SqlValue::Integer(rejected ? 1 : 0);
  }

 private:
  static inline Vm* active_vm_ = nullptr;
  static inline Operation operation_ = Operation::Bindings;
};

enum class EncodedOrderingInput {
  Valid,
  WrongType,
  Malformed,
};

[[nodiscard]] BytecodeProgram BuildEncodedOrderingProgram(
    const Pager& pager, bool bounded, EncodedOrderingInput input = EncodedOrderingInput::Valid);
[[nodiscard]] ProgramInput SharedInvocationRuntimeInput(const Pager& pager,
                                                        std::initializer_list<Instruction> body);

}  // namespace modern_sqlite::vm_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_VM_VM_TEST_SUPPORT_HPP
