#ifndef MODERN_SQLITE_TESTS_UNIT_LOWERING_PLAN_LOWERING_TEST_SUPPORT_HPP
#define MODERN_SQLITE_TESTS_UNIT_LOWERING_PLAN_LOWERING_TEST_SUPPORT_HPP

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/lowering/plan_lowering.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/planner/logical_plan.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "src/lowering/plan_lowering_internal.hpp"
#include "tests/unit/pager/write_pager_test_support.hpp"
#include "tests/unit/storage/btree/database_test_support.hpp"

namespace modern_sqlite::lowering_test_support {

static_assert(!std::is_copy_constructible_v<LowerPlanResult>);
static_assert(std::is_move_constructible_v<LowerPlanResult>);
static_assert(std::is_copy_constructible_v<PlanLoweringError>);
static_assert(sizeof(decltype(PlanLoweringError::cause)) <= sizeof(std::optional<ProgramError>));

extern std::size_t callback_count;
extern std::vector<std::string> callback_trace;

template <typename T>
[[nodiscard]] T TakeValue(Result<T> result) {
  if (!result.has_value()) {
    throw std::runtime_error(result.error().ToString());
  }
  return std::move(*result);
}

template <typename T>
[[nodiscard]] T TakeOptional(std::optional<T> value, std::string_view message) {
  if (!value.has_value()) {
    throw std::runtime_error{std::string{message}};
  }
  return *value;
}

[[nodiscard]] std::string_view TextBytes(const SqlValue& value);
[[nodiscard]] ByteView BlobBytes(const SqlValue& value);
void ExpectInteger(const SqlValue& value, std::int64_t expected);
void ExpectReal(const SqlValue& value, double expected);
void RequireStatus(Status status);
[[nodiscard]] SyntaxTree ParseTree(std::string_view sql);
[[nodiscard]] CatalogSnapshotPtr TestCatalog();
[[nodiscard]] ExpressionId ColumnDefaultExpression(const SyntaxTree& tree,
                                                   std::size_t column_index);
[[nodiscard]] CatalogSnapshotPtr MutationCatalog(
    std::string_view name_default_sql = "'seed'",
    std::shared_ptr<const SqlValue> name_missing_value =
        std::make_shared<const SqlValue>(SqlValue::Text("seed")));
[[nodiscard]] CatalogSnapshotPtr IndexedMutationCatalog(bool name_not_null = false,
                                                        bool has_stat1 = false);
[[nodiscard]] CatalogSnapshotPtr NameIndexedMutationCatalog();
[[nodiscard]] CatalogSnapshotPtr ScoreIndexedMutationCatalog();
[[nodiscard]] CatalogSnapshotPtr MissingRealCreateIndexCatalog(std::string_view default_sql,
                                                               SqlValue missing_value);
[[nodiscard]] CatalogSnapshotPtr CreateIndexCatalog();
[[nodiscard]] CatalogSnapshotPtr EmptyCatalog();
[[nodiscard]] PhysicalPlan OptimizeOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment = BindEnvironment::Core(),
                                           OptimizerOptions options = {});
[[nodiscard]] PhysicalMutationPlan OptimizeMutationOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core());
[[nodiscard]] BytecodeProgram LowerOrThrow(std::string_view sql, const CatalogSnapshotPtr& catalog,
                                           BindEnvironment environment = BindEnvironment::Core(),
                                           OptimizerOptions options = {});
[[nodiscard]] BytecodeProgram LowerMutationOrThrow(
    std::string_view sql, const CatalogSnapshotPtr& catalog,
    BindEnvironment environment = BindEnvironment::Core());
[[nodiscard]] std::vector<InstructionKind> InstructionKinds(const BytecodeProgram& program);
[[nodiscard]] std::vector<IndexSeekMode> IndexSeekModes(const BytecodeProgram& program);
[[nodiscard]] std::vector<IndexRangeEndMode> IndexRangeEndModes(const BytecodeProgram& program);
[[nodiscard]] std::filesystem::path FixturePath();
[[nodiscard]] std::filesystem::path IndexFixturePath();
[[nodiscard]] std::filesystem::path JoinedIndexFixturePath();
[[nodiscard]] std::filesystem::path ReadCompatibilityFixturePath();
[[nodiscard]] std::filesystem::path AlterDefaultsFixturePath();
[[nodiscard]] std::filesystem::path MembershipFixturePath();
[[nodiscard]] std::vector<std::vector<SqlValue>> ExecuteRows(
    const BytecodeProgram& program, BtreeDatabase& database, std::uint64_t catalog_generation,
    VmEnvironment environment = VmEnvironment::Core(),
    const TemporaryStorageFactory* temporary_storage = nullptr,
    std::span<const SqlValue> parameters = {});
[[nodiscard]] TransactionCoordinator OpenWriteCoordinator(test::WritePagerFixedVfs& vfs);
void InitializeMutationDatabase(test::WritePagerFixedVfs& vfs);
void InitializeIndexedMutationDatabase(test::WritePagerFixedVfs& vfs);
void InsertRawMutationRow(TransactionCoordinator& coordinator, std::int64_t rowid,
                          std::span<const SqlValue> fields);
void InsertRawMutationRow(test::WritePagerFixedVfs& vfs, std::int64_t rowid,
                          std::span<const SqlValue> fields);
struct MutationOutcome {
  std::uint64_t changes = 0;
  std::optional<std::int64_t> last_insert_rowid{};
};

[[nodiscard]] TransactionStatementOptions MutationStatementOptions(const BytecodeProgram& program);
[[nodiscard]] Result<MutationOutcome> ExecuteMutationProgram(
    const BytecodeProgram& program, test::WritePagerFixedVfs& vfs,
    std::span<const SqlValue> parameters = {}, VmEnvironment environment = VmEnvironment::Core());
[[nodiscard]] CatalogSnapshotPtr InitializeCorrelatedSourceDatabase(test::WritePagerFixedVfs& vfs);
[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    BtreeDatabase& database, PageNumber root_page = PageNumber{2});
[[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqlValue>>> ReadMutationRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page = PageNumber{2});
void ExpectMutationSchemaGuardRetainsPriorWork(std::string_view sql,
                                               const CatalogSnapshotPtr& catalog, bool indexed,
                                               bool named, bool retry, bool journaled);
[[nodiscard]] std::vector<std::vector<SqlValue>> ReadIndexRows(
    test::WritePagerFixedVfs& vfs, PageNumber root_page, std::span<const IndexColumnOrder> columns);
[[nodiscard]] Result<SqlValue> ReturnOne(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> ReturnTwo(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> CountCall(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> NumericRepresentative(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> TextRepresentative(const ScalarFunctionContext&,
                                                  std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> ReverseTextRepresentative(const ScalarFunctionContext&,
                                                         std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> FailCall(const ScalarFunctionContext&, std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> DeterministicFailCall(const ScalarFunctionContext&,
                                                     std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> FailAfterOne(const ScalarFunctionContext&,
                                            std::span<const SqlValue>);
[[nodiscard]] Result<SqlValue> TraceFilter(const ScalarFunctionContext&,
                                           std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TraceKey(const ScalarFunctionContext&,
                                        std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TraceArgument(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> DeterministicTrace(const ScalarFunctionContext&,
                                                  std::span<const SqlValue> arguments);
[[nodiscard]] Result<SqlValue> TraceZeroSign(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments);
struct CustomEnvironment {
  std::array<ScalarFunction, 16> functions{{
      ScalarFunction{"stable_guard", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnOne},
      ScalarFunction{"volatile_key", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, ReturnTwo},
      ScalarFunction{"volatile_counter", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None, CountCall},
      ScalarFunction{"numeric_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     NumericRepresentative},
      ScalarFunction{"text_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     TextRepresentative},
      ScalarFunction{"reverse_text_representative", FunctionArity::Exact(0),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     ReverseTextRepresentative},
      ScalarFunction{"failing", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, FailCall},
      ScalarFunction{"deterministic_failing", FunctionArity::Exact(0),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                     DeterministicFailCall},
      ScalarFunction{"deterministic_counter", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None, CountCall},
      ScalarFunction{"deterministic_trace", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                     DeterministicTrace},
      ScalarFunction{"fail_after_one", FunctionArity::Exact(1),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     FailAfterOne},
      ScalarFunction{"trace_filter", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, TraceFilter},
      ScalarFunction{"trace_key", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, TraceKey},
      ScalarFunction{"trace_argument", FunctionArity::Exact(1),
                     FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                     TraceArgument},
      ScalarFunction{"stable_trace_key", FunctionArity::Exact(1),
                     FunctionDeterminism::Deterministic, FunctionCollationUse::None, TraceKey},
      ScalarFunction{"trace_zero_sign", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, TraceZeroSign},
  }};
  FunctionRegistry registry{functions, CoreFunctionRegistry().aggregate_functions()};
  std::array<const Collation*, 3> collations{
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };

  [[nodiscard]] BindEnvironment Binder() const noexcept {
    return BindEnvironment{registry, collations, 29};
  }

  [[nodiscard]] VmEnvironment Vm() const noexcept { return VmEnvironment{registry, collations}; }
};

class ReadLoweringAggregateIntegration : public ::testing::Test {
 protected:
  void SetUp() override { OpenFixture(FixturePath()); }

  void OpenFixture(const std::filesystem::path& path) {
    database_ = TakeValue(BtreeDatabase::Open(vfs_, path.string()));
    pager_ = &database_->pager();
    RequireStatus(pager_->BeginRead());
    catalog_ = TakeValue(LoadCatalog(*database_, CatalogLoadOptions{.generation = 141}));
    UseTemporaryStorage(TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory});
    callback_count = 0;
  }

  [[nodiscard]] std::vector<std::vector<SqlValue>> Execute(
      std::string_view sql, BindEnvironment binding = BindEnvironment::Core(),
      VmEnvironment environment = VmEnvironment::Core(),
      std::span<const SqlValue> parameters = {}) {
    const BytecodeProgram program = LowerOrThrow(
        sql, catalog_, binding,
        OptimizerOptions{.allow_file_backed_automatic_indexes = temporary_->file_spill_enabled()});
    if (temporary_->file_spill_enabled()) {
      const bool uses_auto_lookup =
          !program.hash_joins().empty() ||
          std::ranges::any_of(program.relations(), [](const auto& relation) {
            return relation.relation_purpose == RelationPurpose::Lookup;
          });
      EXPECT_TRUE(uses_auto_lookup) << sql;
    }
    return Execute(program, environment, parameters);
  }

  [[nodiscard]] std::vector<std::vector<SqlValue>> Execute(
      const BytecodeProgram& program, VmEnvironment environment = VmEnvironment::Core(),
      std::span<const SqlValue> parameters = {}) {
    return ExecuteRows(program, *database_, catalog_->version().generation, environment,
                       &*temporary_, parameters);
  }

  void UseTemporaryStorage(TemporaryStorageOptions options) {
    temporary_.emplace(TakeValue(TemporaryStorageFactory::Create(vfs_, *pager_, options)));
  }

  [[nodiscard]] const CatalogSnapshotPtr& catalog() const noexcept { return catalog_; }

 private:
  NativeVfs vfs_;
  std::unique_ptr<BtreeDatabase> database_;
  Pager* pager_ = nullptr;
  CatalogSnapshotPtr catalog_;
  std::optional<TemporaryStorageFactory> temporary_;
};

class ReadLoweringJoin : public ReadLoweringAggregateIntegration {};

class ColumnOverrideBinary final : public Collation {
 public:
  [[nodiscard]] std::string_view name() const noexcept override { return BinaryCollation().name(); }
  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    return BinaryCollation().Compare(left, right);
  }
};

class ColumnOverrideProbe final {
 public:
  explicit ColumnOverrideProbe(const Collation& collation) noexcept { collation_ = &collation; }
  ColumnOverrideProbe(const ColumnOverrideProbe&) = delete;
  ColumnOverrideProbe& operator=(const ColumnOverrideProbe&) = delete;
  ~ColumnOverrideProbe() { collation_ = nullptr; }

  [[nodiscard]] static Result<SqlValue> Invoke(const ScalarFunctionContext& context,
                                               std::span<const SqlValue> arguments) {
    ++callback_count;
    if (&context.collation() != collation_ || arguments.size() != 1U ||
        !arguments[0].blob_value().has_value() || arguments[0].blob_value()->size() != 2'000U) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "column override received incomplete arguments"));
    }
    return SqlValue::Integer(static_cast<std::int64_t>(arguments[0].blob_value()->size()));
  }

 private:
  static inline const Collation* collation_ = nullptr;
};

class ReadLoweringAutomaticJoin : public ReadLoweringAggregateIntegration {
 protected:
  void SetUp() override {
    OpenFixture(ReadCompatibilityFixturePath());
    UseTemporaryStorage(TemporaryStorageOptions{.mode = TemporaryStoreMode::File,
                                                .sorter_memory_threshold = ByteCount{1024}});
  }
};

class ReadLoweringJoinedPhase : public ReadLoweringAggregateIntegration {
 protected:
  void SetUp() override { OpenFixture(JoinedIndexFixturePath()); }
};

void ExerciseJoinedIndexSuffixFailures(std::string_view predicate);

}  // namespace modern_sqlite::lowering_test_support

#endif  // MODERN_SQLITE_TESTS_UNIT_LOWERING_PLAN_LOWERING_TEST_SUPPORT_HPP
