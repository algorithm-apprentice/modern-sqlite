#include "modern_sqlite/runtime/function_registry.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/printf_core.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "runtime/like_match.hpp"

namespace modern_sqlite {
namespace {

static_assert(!std::is_copy_constructible_v<AggregateState>);
static_assert(!std::is_copy_assignable_v<AggregateState>);
static_assert(std::is_nothrow_move_constructible_v<AggregateState>);
static_assert(std::is_nothrow_move_assignable_v<AggregateState>);
static_assert(!std::is_copy_constructible_v<AggregateFunction>);
static_assert(!std::is_copy_assignable_v<AggregateFunction>);
static_assert(!std::is_move_constructible_v<AggregateFunction>);
static_assert(!std::is_move_assignable_v<AggregateFunction>);

[[nodiscard]] std::string TextFromBytes(std::initializer_list<std::uint8_t> bytes) {
  std::string result;
  result.reserve(bytes.size());
  for (const std::uint8_t byte : bytes) {
    result.push_back(static_cast<char>(byte));
  }
  return result;
}

[[nodiscard]] SqlValue TextValue(std::string_view text) {
  return SqlValue::Text(std::string{text});
}

[[nodiscard]] SqlValue BlobValue(std::string_view bytes) {
  return SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(bytes)));
}

[[nodiscard]] Result<SqlValue> InvokeCore(std::string_view name,
                                          std::span<const SqlValue> arguments,
                                          const Collation& collation = BinaryCollation()) {
  auto function = CoreFunctionRegistry().Resolve(name, arguments.size());
  if (!function.has_value()) {
    return std::unexpected(std::move(function.error()));
  }
  return (*function)->Invoke(ScalarFunctionContext{collation}, arguments);
}

[[nodiscard]] const AggregateFunction& ResolveAggregate(std::string_view name,
                                                        std::size_t argument_count) {
  auto function = CoreFunctionRegistry().ResolveAggregate(name, argument_count);
  if (!function.has_value()) {
    throw std::runtime_error(function.error().ToString());
  }
  return **function;
}

AggregateStepEffect StepAggregate(const AggregateFunction& function, AggregateState& state,
                                  std::span<const SqlValue> arguments,
                                  const Collation& collation = BinaryCollation(),
                                  ByteCount maximum_value_bytes = ByteCount{1'000'000'000}) {
  auto stepped =
      function.Step(state, AggregateFunctionContext{collation, maximum_value_bytes}, arguments);
  if (!stepped.has_value()) {
    throw std::runtime_error(stepped.error().ToString());
  }
  return *stepped;
}

AggregateStepEffect StepOne(const AggregateFunction& function, AggregateState& state,
                            SqlValue value, const Collation& collation = BinaryCollation(),
                            ByteCount maximum_value_bytes = ByteCount{1'000'000'000}) {
  const std::array arguments{std::move(value)};
  return StepAggregate(function, state, arguments, collation, maximum_value_bytes);
}

AggregateStepEffect StepTwo(const AggregateFunction& function, AggregateState& state,
                            SqlValue first, SqlValue second,
                            ByteCount maximum_value_bytes = ByteCount{1'000'000'000}) {
  const std::array arguments{std::move(first), std::move(second)};
  return StepAggregate(function, state, arguments, BinaryCollation(), maximum_value_bytes);
}

void ExpectNull(const Result<SqlValue>& result) {
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(SqlValueType::Null, result->type());
}

void ExpectInteger(const Result<SqlValue>& result, std::int64_t expected) {
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(SqlValueType::Integer, result->type());
  ASSERT_TRUE(result->integer_value().has_value());
  EXPECT_EQ(expected, *result->integer_value());
}

void ExpectReal(const Result<SqlValue>& result, double expected) {
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(SqlValueType::Real, result->type());
  ASSERT_TRUE(result->real_value().has_value());
  EXPECT_EQ(expected, *result->real_value());
}

void ExpectText(const Result<SqlValue>& result, std::string_view expected) {
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(SqlValueType::Text, result->type());
  ASSERT_TRUE(result->text_value().has_value());
  EXPECT_EQ(expected, result->text_value()->bytes());
}

[[nodiscard]] Result<SqlValue> ReturnExact(const ScalarFunctionContext&,
                                           std::span<const SqlValue>) {
  return SqlValue::Integer(20);
}

[[nodiscard]] Result<SqlValue> ReturnArgumentCount(const ScalarFunctionContext&,
                                                   std::span<const SqlValue> arguments) {
  return SqlValue::Integer(static_cast<std::int64_t>(arguments.size()));
}

[[nodiscard]] Result<SqlValue> ReturnNull(const ScalarFunctionContext&, std::span<const SqlValue>) {
  return SqlValue{};
}

TEST(FunctionRegistryTest, UsesResolvedCoreMetadataInsteadOfFunctionNames) {
  const auto type = CoreFunctionRegistry().Resolve("typeof", 1);
  const auto length = CoreFunctionRegistry().Resolve("length", 1);
  ASSERT_TRUE(type.has_value());
  ASSERT_TRUE(length.has_value());
  EXPECT_EQ(ColumnArgumentUse::StorageType, (*type)->column_argument_use());
  EXPECT_EQ(ColumnArgumentUse::BlobLength, (*length)->column_argument_use());
  const std::array expected{
      std::pair{SqlValueType::Null, "null"}, std::pair{SqlValueType::Integer, "integer"},
      std::pair{SqlValueType::Real, "real"}, std::pair{SqlValueType::Text, "text"},
      std::pair{SqlValueType::Blob, "blob"},
  };
  for (const auto& [storage, name] : expected) {
    auto result = (*type)->InvokeColumnMetadata(storage, ByteCount{2'000U});
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->has_value());
    ASSERT_TRUE((**result).text_value().has_value());
    EXPECT_EQ(name, (**result).text_value()->bytes());
    auto count = (*length)->InvokeColumnMetadata(storage, ByteCount{2'000U});
    ASSERT_TRUE(count.has_value());
    EXPECT_EQ(storage == SqlValueType::Blob, count->has_value());
    if (count->has_value()) {
      EXPECT_EQ(2'000, (**count).integer_value());
    }
  }
  for (const std::string_view name : {"typeof", "length"}) {
    const ScalarFunction custom{name, FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                                FunctionCollationUse::None, ReturnExact};
    EXPECT_EQ(ColumnArgumentUse::FullValue, custom.column_argument_use());
    const auto metadata = custom.InvokeColumnMetadata(SqlValueType::Blob, ByteCount{2'000U});
    ASSERT_TRUE(metadata.has_value());
    EXPECT_FALSE(metadata->has_value());
  }
}

TEST(FunctionRegistryTest, ResolvesNamesAndPrefersExactArity) {
  const std::array functions{
      ScalarFunction{"mixed", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnArgumentCount},
      ScalarFunction{"mixed", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnExact},
  };
  const FunctionRegistry registry{std::span<const ScalarFunction>{functions}};

  const auto exact = registry.Resolve("MiXeD", 2);
  const auto variadic = registry.Resolve("MIXED", 3);

  ASSERT_TRUE(exact.has_value());
  ASSERT_TRUE(variadic.has_value());
  EXPECT_TRUE((*exact)->arity().is_exact());
  EXPECT_FALSE((*variadic)->arity().is_exact());

  const std::array exact_arguments{SqlValue{}, SqlValue{}};
  const std::array variadic_arguments{SqlValue{}, SqlValue{}, SqlValue{}};
  ExpectInteger((*exact)->Invoke(ScalarFunctionContext{BinaryCollation()}, exact_arguments), 20);
  ExpectInteger((*variadic)->Invoke(ScalarFunctionContext{BinaryCollation()}, variadic_arguments),
                3);
}

TEST(FunctionRegistryTest, FoldsOnlyAsciiBytesInFunctionNames) {
  const std::string registered_name = TextFromBytes({0x46, 0xc0});
  const std::string folded_ascii_name = TextFromBytes({0x66, 0xc0});
  const std::string different_high_byte = TextFromBytes({0x66, 0xe0});
  const std::array functions{
      ScalarFunction{registered_name, FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnNull},
  };
  const FunctionRegistry registry{std::span<const ScalarFunction>{functions}};

  EXPECT_TRUE(registry.Resolve(folded_ascii_name, 0).has_value());
  const auto different = registry.Resolve(different_high_byte, 0);
  ASSERT_FALSE(different.has_value());
  EXPECT_EQ(ErrorCode::Generic, different.error().code());
}

TEST(FunctionRegistryTest, ReportsUnknownNamesWrongArityAndDirectMisuse) {
  const std::array functions{
      ScalarFunction{"known", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                     FunctionCollationUse::None, ReturnNull},
  };
  const FunctionRegistry registry{std::span<const ScalarFunction>{functions}};

  const auto missing = registry.Resolve("absent", 1);
  const auto wrong_arity = registry.Resolve("KNOWN", 2);
  const auto known = registry.Resolve("known", 1);

  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(ErrorCode::Generic, missing.error().code());
  EXPECT_EQ("no such function: absent", missing.error().message());
  ASSERT_FALSE(wrong_arity.has_value());
  EXPECT_EQ(ErrorCode::Generic, wrong_arity.error().code());
  EXPECT_EQ("wrong number of arguments to function KNOWN()", wrong_arity.error().message());
  ASSERT_TRUE(known.has_value());

  const auto misuse =
      (*known)->Invoke(ScalarFunctionContext{BinaryCollation()}, std::span<const SqlValue>{});
  ASSERT_FALSE(misuse.has_value());
  EXPECT_EQ(ErrorCode::Generic, misuse.error().code());
  EXPECT_EQ("wrong number of arguments to function known()", misuse.error().message());
}

TEST(FunctionRegistryTest, ExposesDeterminismCollationAndArityMetadata) {
  struct ExpectedFunction {
    std::string_view name;
    std::size_t argument_count;
    bool exact;
    bool uses_collation;
  };
  constexpr std::array expected{
      ExpectedFunction{
          .name = "typeof",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "length",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "abs",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "lower",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "upper",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "sign",
          .argument_count = 1,
          .exact = true,
          .uses_collation = false,
      },
      ExpectedFunction{
          .name = "nullif",
          .argument_count = 2,
          .exact = true,
          .uses_collation = true,
      },
      ExpectedFunction{
          .name = "min",
          .argument_count = 2,
          .exact = false,
          .uses_collation = true,
      },
      ExpectedFunction{
          .name = "max",
          .argument_count = 2,
          .exact = false,
          .uses_collation = true,
      },
  };

  for (const ExpectedFunction& expected_function : expected) {
    SCOPED_TRACE(expected_function.name);
    const auto function =
        CoreFunctionRegistry().Resolve(expected_function.name, expected_function.argument_count);
    ASSERT_TRUE(function.has_value());
    EXPECT_TRUE((*function)->is_deterministic());
    EXPECT_EQ(expected_function.exact, (*function)->arity().is_exact());
    EXPECT_EQ(expected_function.argument_count, (*function)->arity().minimum_argument_count());
    EXPECT_EQ(expected_function.uses_collation, (*function)->uses_collation());
  }

  const std::array functions{
      ScalarFunction{"volatile", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                     FunctionCollationUse::None, ReturnNull},
  };
  const FunctionRegistry registry{std::span<const ScalarFunction>{functions}};
  const auto volatile_function = registry.Resolve("volatile", 0);
  ASSERT_TRUE(volatile_function.has_value());
  EXPECT_FALSE((*volatile_function)->is_deterministic());
}

TEST(FunctionRegistryTest, KeepsLazySpecialFormsOutOfEagerScalarDispatch) {
  for (const std::string_view name :
       {"coalesce", "ifnull", "iif", "if", "likely", "likelihood", "unlikely"}) {
    SCOPED_TRACE(name);
    const auto function = CoreFunctionRegistry().Resolve(name, 2);
    ASSERT_FALSE(function.has_value());
    EXPECT_EQ(ErrorCode::Generic, function.error().code());
    EXPECT_EQ("no such function: " + std::string{name}, function.error().message());
  }
}

TEST(FunctionRegistryTest, KeepsInstrumentationProbeOutOfOrdinaryRegistry) {
  const auto function = CoreFunctionRegistry().Resolve("modern_sqlite_probe", 2);

  ASSERT_FALSE(function.has_value());
  EXPECT_EQ(ErrorCode::Generic, function.error().code());
  EXPECT_EQ("no such function: modern_sqlite_probe", function.error().message());
}

TEST(AggregateFunctionRegistryTest, ResolvesCountAndOwnsLazyState) {
  const auto function = CoreFunctionRegistry().ResolveAggregate("COUNT", 0);
  ASSERT_TRUE(function.has_value());
  EXPECT_EQ("count", (*function)->name());
  EXPECT_TRUE((*function)->is_deterministic());
  EXPECT_FALSE((*function)->uses_collation());
  EXPECT_EQ(AggregateExtremumKind::None, (*function)->extremum_kind());

  AggregateState state = (*function)->CreateState();
  EXPECT_TRUE(state.valid());
  EXPECT_FALSE(state.initialized());
  EXPECT_FALSE(state.finalized());

  const auto stepped =
      (*function)->Step(state, AggregateFunctionContext{BinaryCollation(), ByteCount{1024}},
                        std::span<const SqlValue>{});
  ASSERT_TRUE(stepped.has_value());
  EXPECT_EQ(AggregateStepEffect::NoRepresentativePreference, *stepped);
  EXPECT_TRUE(state.initialized());

  ExpectInteger((*function)->Finalize(state), 1);
  EXPECT_TRUE(state.finalized());
  state.Reset();
  EXPECT_FALSE(state.initialized());
  EXPECT_FALSE(state.finalized());
}

TEST(AggregateFunctionRegistryTest, PublishesCoreMetadataAndSeparateScalarResolution) {
  struct ExpectedAggregate {
    std::string_view name;
    std::size_t argument_count;
    bool uses_collation;
    AggregateExtremumKind extremum;
  };
  constexpr std::array expected{
      ExpectedAggregate{.name = "count",
                        .argument_count = 0,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "count",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "sum",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "total",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "avg",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "min",
                        .argument_count = 1,
                        .uses_collation = true,
                        .extremum = AggregateExtremumKind::Minimum},
      ExpectedAggregate{.name = "max",
                        .argument_count = 1,
                        .uses_collation = true,
                        .extremum = AggregateExtremumKind::Maximum},
      ExpectedAggregate{.name = "group_concat",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "group_concat",
                        .argument_count = 2,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "string_agg",
                        .argument_count = 2,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "json_group_array",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "json_group_object",
                        .argument_count = 2,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "jsonb_group_array",
                        .argument_count = 1,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
      ExpectedAggregate{.name = "jsonb_group_object",
                        .argument_count = 2,
                        .uses_collation = false,
                        .extremum = AggregateExtremumKind::None},
  };

  EXPECT_EQ(expected.size(), CoreFunctionRegistry().aggregate_functions().size());
  for (const ExpectedAggregate& expected_function : expected) {
    SCOPED_TRACE(expected_function.name);
    const auto resolved = CoreFunctionRegistry().ResolveAggregate(expected_function.name,
                                                                  expected_function.argument_count);
    ASSERT_TRUE(resolved.has_value());
    EXPECT_TRUE((*resolved)->arity().is_exact());
    EXPECT_TRUE((*resolved)->is_deterministic());
    EXPECT_EQ(expected_function.uses_collation, (*resolved)->uses_collation());
    EXPECT_EQ(expected_function.extremum, (*resolved)->extremum_kind());
  }

  EXPECT_TRUE(CoreFunctionRegistry().Resolve("min", 2).has_value());
  EXPECT_TRUE(CoreFunctionRegistry().ResolveAggregate("min", 1).has_value());
  const auto scalar_min = CoreFunctionRegistry().Resolve("min", 1);
  const auto aggregate_min = CoreFunctionRegistry().ResolveAggregate("min", 2);
  ASSERT_FALSE(scalar_min.has_value());
  ASSERT_FALSE(aggregate_min.has_value());
  EXPECT_EQ("wrong number of arguments to function min()", scalar_min.error().message());
  EXPECT_EQ("wrong number of arguments to function min()", aggregate_min.error().message());

  const auto missing = CoreFunctionRegistry().ResolveAggregate("missing", 1);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ("no such function: missing", missing.error().message());
}

TEST(AggregateFunctionStateTest, EnforcesMoveDescriptorAndFinalizationLifecycle) {
  const AggregateFunction& count = ResolveAggregate("count", 0);
  const AggregateFunction& sum = ResolveAggregate("sum", 1);
  AggregateState state = count.CreateState();
  AggregateState moved{std::move(state)};
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_FALSE(state.valid());
  EXPECT_TRUE(moved.valid());

  const auto invalid_step =
      count.Step(state, AggregateFunctionContext{BinaryCollation(), ByteCount{1024}},
                 std::span<const SqlValue>{});
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  ASSERT_FALSE(invalid_step.has_value());
  EXPECT_EQ(ErrorCode::Misuse, invalid_step.error().code());

  const std::array one{SqlValue::Integer(1)};
  const auto wrong_function =
      sum.Step(moved, AggregateFunctionContext{BinaryCollation(), ByteCount{1024}}, one);
  ASSERT_FALSE(wrong_function.has_value());
  EXPECT_EQ(ErrorCode::Misuse, wrong_function.error().code());

  EXPECT_EQ(AggregateStepEffect::NoRepresentativePreference,
            StepAggregate(count, moved, std::span<const SqlValue>{}));
  ExpectInteger(count.Finalize(moved), 1);
  const auto finalized_step =
      count.Step(moved, AggregateFunctionContext{BinaryCollation(), ByteCount{1024}},
                 std::span<const SqlValue>{});
  const auto finalized_again = count.Finalize(moved);
  ASSERT_FALSE(finalized_step.has_value());
  ASSERT_FALSE(finalized_again.has_value());
  EXPECT_EQ(ErrorCode::Misuse, finalized_step.error().code());
  EXPECT_EQ(ErrorCode::Misuse, finalized_again.error().code());

  moved.Reset();
  EXPECT_FALSE(moved.initialized());
  EXPECT_FALSE(moved.finalized());
  ExpectInteger(count.Finalize(moved), 0);

  AggregateState wrong_arity_state = count.CreateState();
  const auto wrong_arity = count.Step(
      wrong_arity_state, AggregateFunctionContext{BinaryCollation(), ByteCount{1024}}, one);
  ASSERT_FALSE(wrong_arity.has_value());
  EXPECT_EQ(ErrorCode::Generic, wrong_arity.error().code());
}

TEST(CoreAggregateTest, CountHandlesEmptyNullAndZeroArgumentInputs) {
  const AggregateFunction& count_all = ResolveAggregate("count", 0);
  const AggregateFunction& count_value = ResolveAggregate("count", 1);

  AggregateState empty = count_all.CreateState();
  ExpectInteger(count_all.Finalize(empty), 0);

  AggregateState all = count_all.CreateState();
  StepAggregate(count_all, all, std::span<const SqlValue>{});
  StepAggregate(count_all, all, std::span<const SqlValue>{});
  ExpectInteger(count_all.Finalize(all), 2);

  AggregateState values = count_value.CreateState();
  EXPECT_FALSE(values.initialized());
  StepOne(count_value, values, SqlValue{});
  EXPECT_TRUE(values.initialized());
  StepOne(count_value, values, SqlValue::Integer(1));
  StepOne(count_value, values, TextValue("x"));
  ExpectInteger(count_value.Finalize(values), 2);
}

TEST(CoreAggregateTest, NumericTextClassificationUsesFirstNullAndFullIntegerFallback) {
  const AggregateFunction& sum = ResolveAggregate("sum", 1);

  AggregateState small = sum.CreateState();
  StepOne(sum, small, TextValue(std::string_view{"1\0e2", 4}));
  ExpectInteger(sum.Finalize(small), 1);

  AggregateState large = sum.CreateState();
  StepOne(sum, large, TextValue(std::string_view{"9007199254740992\0x", 18}));
  ExpectReal(sum.Finalize(large), 9007199254740992.0);
}

TEST(CoreAggregateTest, NumericTextClassificationPreservesAndClearsOverflowLatch) {
  const AggregateFunction& sum = ResolveAggregate("sum", 1);
  for (const bool negative : {false, true}) {
    SCOPED_TRACE(negative);
    const std::int64_t first = negative ? std::numeric_limits<std::int64_t>::min()
                                        : std::numeric_limits<std::int64_t>::max();
    const std::int64_t second = negative ? -1 : 1;

    AggregateState retained = sum.CreateState();
    StepOne(sum, retained, SqlValue::Integer(first));
    StepOne(sum, retained, SqlValue::Integer(second));
    StepOne(sum, retained, TextValue(std::string_view{"1\0e2", 4}));
    const auto overflow = sum.Finalize(retained);
    EXPECT_FALSE(overflow.has_value());
    if (!overflow.has_value()) {
      EXPECT_EQ(ErrorCode::Generic, overflow.error().code());
      EXPECT_EQ("integer overflow", overflow.error().message());
    }
    EXPECT_TRUE(retained.finalized());
    EXPECT_FALSE(retained.initialized());

    AggregateState cleared = sum.CreateState();
    StepOne(sum, cleared, SqlValue::Integer(first));
    StepOne(sum, cleared, SqlValue::Integer(second));
    StepOne(sum, cleared, TextValue(std::string_view{"2251799813685248\0x", 18}));
    const auto real = sum.Finalize(cleared);
    ExpectReal(real, static_cast<double>(first) + 2251799813685248.0);
    EXPECT_TRUE(cleared.finalized());
    EXPECT_FALSE(cleared.initialized());
    cleared.Reset();
    StepOne(sum, cleared, SqlValue::Integer(2));
    ExpectInteger(sum.Finalize(cleared), 2);
  }
}

TEST(CoreAggregateTest, NumericAggregatesMatchSQLiteTypesOverflowAndCompensation) {
  const AggregateFunction& sum = ResolveAggregate("sum", 1);
  const AggregateFunction& total = ResolveAggregate("total", 1);
  const AggregateFunction& average = ResolveAggregate("avg", 1);

  AggregateState empty_sum = sum.CreateState();
  AggregateState empty_total = total.CreateState();
  AggregateState empty_average = average.CreateState();
  ExpectNull(sum.Finalize(empty_sum));
  ExpectReal(total.Finalize(empty_total), 0.0);
  ExpectNull(average.Finalize(empty_average));

  AggregateState null_sum = sum.CreateState();
  StepOne(sum, null_sum, SqlValue{});
  EXPECT_TRUE(null_sum.initialized());
  ExpectNull(sum.Finalize(null_sum));

  AggregateState integer_sum = sum.CreateState();
  StepOne(sum, integer_sum, TextValue("1"));
  StepOne(sum, integer_sum, TextValue("2"));
  ExpectInteger(sum.Finalize(integer_sum), 3);

  AggregateState decimal_text = sum.CreateState();
  StepOne(sum, decimal_text, TextValue("1.0"));
  ExpectReal(sum.Finalize(decimal_text), 1.0);

  AggregateState mixed_sum = sum.CreateState();
  StepOne(sum, mixed_sum, TextValue("1"));
  StepOne(sum, mixed_sum, TextValue("2.5"));
  StepOne(sum, mixed_sum, TextValue("bad"));
  StepOne(sum, mixed_sum, BlobValue("3"));
  ExpectReal(sum.Finalize(mixed_sum), 6.5);

  AggregateState overflow = sum.CreateState();
  StepOne(sum, overflow, SqlValue::Integer(std::numeric_limits<std::int64_t>::max()));
  StepOne(sum, overflow, SqlValue::Integer(1));
  const auto overflow_result = sum.Finalize(overflow);
  ASSERT_FALSE(overflow_result.has_value());
  EXPECT_EQ(ErrorCode::Generic, overflow_result.error().code());
  EXPECT_EQ("integer overflow", overflow_result.error().message());
  EXPECT_TRUE(overflow.finalized());
  EXPECT_FALSE(overflow.initialized());
  overflow.Reset();

  AggregateState cleared = sum.CreateState();
  StepOne(sum, cleared, SqlValue::Integer(std::numeric_limits<std::int64_t>::max()));
  StepOne(sum, cleared, SqlValue::Integer(1));
  StepOne(sum, cleared, SqlValue::Real(0.0));
  const auto cleared_result = sum.Finalize(cleared);
  ASSERT_TRUE(cleared_result.has_value());
  ASSERT_TRUE(cleared_result->real_value().has_value());
  EXPECT_DOUBLE_EQ(9.2233720368547758e+18, *cleared_result->real_value());

  AggregateState text_cleared = sum.CreateState();
  StepOne(sum, text_cleared, SqlValue::Integer(std::numeric_limits<std::int64_t>::max()));
  StepOne(sum, text_cleared, SqlValue::Integer(1));
  StepOne(sum, text_cleared, TextValue("1e0"));
  const auto text_cleared_result = sum.Finalize(text_cleared);
  ASSERT_TRUE(text_cleared_result.has_value());
  EXPECT_EQ(SqlValueType::Real, text_cleared_result->type());

  AggregateState total_overflow = total.CreateState();
  AggregateState average_overflow = average.CreateState();
  for (const std::int64_t value : {std::numeric_limits<std::int64_t>::max(), INT64_C(1)}) {
    StepOne(total, total_overflow, SqlValue::Integer(value));
    StepOne(average, average_overflow, SqlValue::Integer(value));
  }
  ExpectReal(total.Finalize(total_overflow), 9.2233720368547758e+18);
  ExpectReal(average.Finalize(average_overflow), 4.6116860184273879e+18);

  AggregateState compensated = sum.CreateState();
  StepOne(sum, compensated, SqlValue::Real(1e16));
  StepOne(sum, compensated, SqlValue::Real(1.0));
  StepOne(sum, compensated, SqlValue::Real(-1e16));
  ExpectReal(sum.Finalize(compensated), 1.0);

  AggregateState positive_infinity = sum.CreateState();
  StepOne(sum, positive_infinity, SqlValue::Real(std::numeric_limits<double>::infinity()));
  const auto positive_result = sum.Finalize(positive_infinity);
  ASSERT_TRUE(positive_result.has_value());
  ASSERT_TRUE(positive_result->real_value().has_value());
  EXPECT_TRUE(std::isinf(*positive_result->real_value()));

  AggregateState opposite_infinities = total.CreateState();
  StepOne(total, opposite_infinities, SqlValue::Real(std::numeric_limits<double>::infinity()));
  StepOne(total, opposite_infinities, SqlValue::Real(-std::numeric_limits<double>::infinity()));
  ExpectNull(total.Finalize(opposite_infinities));
}

TEST(CoreAggregateTest, MinMaxPreserveFirstTiesCollationAndRepresentativeEffects) {
  const AggregateFunction& minimum = ResolveAggregate("min", 1);
  const AggregateFunction& maximum = ResolveAggregate("max", 1);

  AggregateState all_null = minimum.CreateState();
  EXPECT_EQ(AggregateStepEffect::ReplaceRepresentative, StepOne(minimum, all_null, SqlValue{}));
  EXPECT_TRUE(all_null.initialized());
  EXPECT_EQ(AggregateStepEffect::ReplaceRepresentative, StepOne(minimum, all_null, SqlValue{}));
  ExpectNull(minimum.Finalize(all_null));

  AggregateState text_minimum = minimum.CreateState();
  EXPECT_EQ(AggregateStepEffect::ReplaceRepresentative,
            StepOne(minimum, text_minimum, TextValue("b"), NoCaseCollation()));
  EXPECT_EQ(AggregateStepEffect::KeepRepresentative,
            StepOne(minimum, text_minimum, TextValue("B"), NoCaseCollation()));
  EXPECT_EQ(AggregateStepEffect::ReplaceRepresentative,
            StepOne(minimum, text_minimum, TextValue("a"), NoCaseCollation()));
  EXPECT_EQ(AggregateStepEffect::KeepRepresentative,
            StepOne(minimum, text_minimum, SqlValue{}, NoCaseCollation()));
  ExpectText(minimum.Finalize(text_minimum), "a");

  AggregateState numeric_tie = maximum.CreateState();
  EXPECT_EQ(AggregateStepEffect::ReplaceRepresentative,
            StepOne(maximum, numeric_tie, SqlValue::Integer(1)));
  EXPECT_EQ(AggregateStepEffect::KeepRepresentative,
            StepOne(maximum, numeric_tie, SqlValue::Real(1.0)));
  ExpectInteger(maximum.Finalize(numeric_tie), 1);

  const std::string payload(128, 'x');
  SqlValue argument = TextValue(payload);
  const std::optional<Utf8View> argument_text = argument.text_value();
  ASSERT_TRUE(argument_text.has_value());
  const char* const argument_data = argument_text->data();
  AggregateState cloned = minimum.CreateState();
  StepOne(minimum, cloned, std::move(argument));
  const auto result = minimum.Finalize(cloned);
  ExpectText(result, payload);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->text_value().has_value());
  EXPECT_NE(argument_data, result->text_value()->data());
}

TEST(CoreAggregateTest, GroupConcatMatchesSQLiteSeparatorsTypesLimitsAndLazyState) {
  const AggregateFunction& one_argument = ResolveAggregate("group_concat", 1);
  const AggregateFunction& two_arguments = ResolveAggregate("group_concat", 2);
  const AggregateFunction& string_agg = ResolveAggregate("string_agg", 2);

  AggregateState empty = one_argument.CreateState();
  ExpectNull(one_argument.Finalize(empty));

  AggregateState lazy = one_argument.CreateState();
  StepOne(one_argument, lazy, SqlValue{});
  EXPECT_FALSE(lazy.initialized());
  lazy.Reset();

  AggregateState default_separator = one_argument.CreateState();
  StepOne(one_argument, default_separator, TextValue("a"));
  StepOne(one_argument, default_separator, SqlValue{});
  StepOne(one_argument, default_separator, TextValue("b"));
  StepOne(one_argument, default_separator, TextValue(""));
  ExpectText(one_argument.Finalize(default_separator), "a,b,");

  AggregateState row_separators = two_arguments.CreateState();
  StepTwo(two_arguments, row_separators, TextValue("a"), TextValue("/"));
  StepTwo(two_arguments, row_separators, SqlValue{}, TextValue("ignored"));
  StepTwo(two_arguments, row_separators, TextValue("b"), SqlValue{});
  StepTwo(two_arguments, row_separators, TextValue(""), TextValue(":"));
  ExpectText(two_arguments.Finalize(row_separators), "ab:");

  AggregateState alias = string_agg.CreateState();
  StepTwo(string_agg, alias, TextValue("a"), TextValue("/"));
  StepTwo(string_agg, alias, TextValue("b"), TextValue("|"));
  ExpectText(string_agg.Finalize(alias), "a|b");

  AggregateState converted = two_arguments.CreateState();
  StepTwo(two_arguments, converted, SqlValue::Integer(1), TextValue("|"));
  StepTwo(two_arguments, converted, SqlValue::Real(1.25), TextValue("|"));
  StepTwo(two_arguments, converted, BlobValue(TextFromBytes({0x41, 0x00, 0x42})), TextValue("|"));
  ExpectText(two_arguments.Finalize(converted),
             TextFromBytes({0x31, 0x7c, 0x31, 0x2e, 0x32, 0x35, 0x7c, 0x41, 0x00, 0x42}));

  AggregateState exact_limit = one_argument.CreateState();
  StepOne(one_argument, exact_limit, TextValue("a"), BinaryCollation(), ByteCount{3});
  StepOne(one_argument, exact_limit, TextValue("b"), BinaryCollation(), ByteCount{3});
  ExpectText(one_argument.Finalize(exact_limit), "a,b");

  AggregateState unused_separator = two_arguments.CreateState();
  StepTwo(two_arguments, unused_separator, TextValue("a"), TextValue("oversized"), ByteCount{1});
  ExpectText(two_arguments.Finalize(unused_separator), "a");

  AggregateState empty_at_zero_limit = one_argument.CreateState();
  StepOne(one_argument, empty_at_zero_limit, TextValue(""), BinaryCollation(), ByteCount{0});
  ExpectText(one_argument.Finalize(empty_at_zero_limit), "");

  AggregateState exceeded = one_argument.CreateState();
  EXPECT_EQ(AggregateStepEffect::NoRepresentativePreference,
            StepOne(one_argument, exceeded, TextValue("a"), BinaryCollation(), ByteCount{2}));
  EXPECT_EQ(AggregateStepEffect::NoRepresentativePreference,
            StepOne(one_argument, exceeded, TextValue("b"), BinaryCollation(), ByteCount{2}));
  const auto too_large = one_argument.Finalize(exceeded);
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, too_large.error().code());
  EXPECT_EQ("string or blob too big", too_large.error().message());
}

TEST(CoreFunctionTest, TypeofReturnsSQLiteStorageClassNames) {
  const std::array null_argument{SqlValue{}};
  const std::array integer_argument{SqlValue::Integer(7)};
  const std::array real_argument{SqlValue::Real(1.5)};
  const std::array text_argument{TextValue("value")};
  const std::array blob_argument{BlobValue("value")};

  ExpectText(InvokeCore("typeof", null_argument), "null");
  ExpectText(InvokeCore("typeof", integer_argument), "integer");
  ExpectText(InvokeCore("typeof", real_argument), "real");
  ExpectText(InvokeCore("typeof", text_argument), "text");
  ExpectText(InvokeCore("typeof", blob_argument), "blob");
}

TEST(CoreFunctionTest, LengthMatchesSQLiteTextBlobAndNumericRules) {
  const std::array null_argument{SqlValue{}};
  const std::array integer_argument{SqlValue::Integer(123)};
  const std::array real_argument{SqlValue::Real(1.25)};
  const std::array blob_argument{BlobValue(TextFromBytes({0x61, 0x00, 0x62}))};
  const std::array text_with_null{TextValue(TextFromBytes({0x61, 0x00, 0x62}))};
  const std::array valid_utf8{TextValue(TextFromBytes({0x41, 0xc3, 0xa4, 0xf0, 0x9f, 0x98, 0x80}))};
  const std::array ascii_then_continuation{TextValue(TextFromBytes({0x41, 0x80}))};
  const std::array continuation_run{TextValue(TextFromBytes({0x80, 0x80}))};
  const std::array malformed_lead{TextValue(TextFromBytes({0xc0, 0x80}))};
  const std::array out_of_range_lead{TextValue(TextFromBytes({0xff, 0x80}))};

  ExpectNull(InvokeCore("length", null_argument));
  ExpectInteger(InvokeCore("length", integer_argument), 3);
  ExpectInteger(InvokeCore("length", real_argument), 4);
  ExpectInteger(InvokeCore("length", blob_argument), 3);
  ExpectInteger(InvokeCore("length", text_with_null), 1);
  ExpectInteger(InvokeCore("length", valid_utf8), 3);
  ExpectInteger(InvokeCore("length", ascii_then_continuation), 2);
  ExpectInteger(InvokeCore("length", continuation_run), 1);
  ExpectInteger(InvokeCore("length", malformed_lead), 1);
  ExpectInteger(InvokeCore("length", out_of_range_lead), 1);
}

TEST(CoreFunctionTest, AbsPropagatesNullConvertsInputsAndReportsOverflow) {
  const std::array null_argument{SqlValue{}};
  const std::array integer_argument{SqlValue::Integer(-7)};
  const std::array real_argument{SqlValue::Real(-1.25)};
  const std::array text_argument{TextValue("  -2.5x")};
  const std::array blob_argument{BlobValue("2")};
  const std::array invalid_argument{TextValue("not numeric")};
  const std::array negative_zero_argument{SqlValue::Real(-0.0)};
  const std::array overflow_argument{SqlValue::Integer(std::numeric_limits<std::int64_t>::min())};

  ExpectNull(InvokeCore("abs", null_argument));
  ExpectInteger(InvokeCore("abs", integer_argument), 7);
  ExpectReal(InvokeCore("abs", real_argument), 1.25);
  ExpectReal(InvokeCore("abs", text_argument), 2.5);
  ExpectReal(InvokeCore("abs", blob_argument), 2.0);
  ExpectReal(InvokeCore("abs", invalid_argument), 0.0);

  const auto negative_zero = InvokeCore("abs", negative_zero_argument);
  ASSERT_TRUE(negative_zero.has_value());
  ASSERT_TRUE(negative_zero->real_value().has_value());
  EXPECT_TRUE(std::signbit(*negative_zero->real_value()));

  const auto overflow = InvokeCore("abs", overflow_argument);
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(ErrorCode::Generic, overflow.error().code());
  EXPECT_EQ("integer overflow", overflow.error().message());
}

TEST(CoreFunctionTest, LowerAndUpperUseAsciiOnlyAndReturnText) {
  const std::array null_argument{SqlValue{}};
  const std::array lower_argument{TextValue(TextFromBytes({0x41, 0x00, 0x42, 0xc3, 0x84, 0xff}))};
  const std::array upper_argument{TextValue(TextFromBytes({0x61, 0x00, 0x62, 0xc3, 0xa4, 0xff}))};
  const std::array integer_argument{SqlValue::Integer(123)};
  const std::array real_argument{SqlValue::Real(1.25)};
  const std::array blob_argument{BlobValue("AB")};

  ExpectNull(InvokeCore("lower", null_argument));
  ExpectNull(InvokeCore("upper", null_argument));
  ExpectText(InvokeCore("lower", lower_argument),
             TextFromBytes({0x61, 0x00, 0x62, 0xc3, 0x84, 0xff}));
  ExpectText(InvokeCore("upper", upper_argument),
             TextFromBytes({0x41, 0x00, 0x42, 0xc3, 0xa4, 0xff}));
  ExpectText(InvokeCore("lower", integer_argument), "123");
  ExpectText(InvokeCore("upper", real_argument), "1.25");
  ExpectText(InvokeCore("lower", blob_argument), "ab");
}

TEST(CoreFunctionTest, SignUsesLosslessNumericAffinity) {
  const std::array null_argument{SqlValue{}};
  const std::array negative_argument{SqlValue::Integer(-2)};
  const std::array negative_zero_argument{SqlValue::Real(-0.0)};
  const std::array numeric_text{TextValue("2.0")};
  const std::array invalid_text{TextValue("2x")};
  const std::array numeric_blob{BlobValue("2")};

  ExpectNull(InvokeCore("sign", null_argument));
  ExpectInteger(InvokeCore("sign", negative_argument), -1);
  ExpectInteger(InvokeCore("sign", negative_zero_argument), 0);
  ExpectInteger(InvokeCore("sign", numeric_text), 1);
  ExpectNull(InvokeCore("sign", invalid_text));
  ExpectNull(InvokeCore("sign", numeric_blob));
}

TEST(CoreFunctionTest, NullifUsesSelectedCollationAndClonesReturnedValues) {
  const std::array binary_arguments{TextValue("a"), TextValue("A")};
  const std::array numeric_arguments{SqlValue::Integer(1), SqlValue::Real(1.0)};
  const std::array null_arguments{SqlValue{}, SqlValue{}};
  const std::string payload(128, 'x');
  const std::array clone_arguments{TextValue(payload), TextValue("different")};
  const auto argument_text = clone_arguments[0].text_value();
  ASSERT_TRUE(argument_text.has_value());
  const char* const argument_data = argument_text->data();

  ExpectText(InvokeCore("nullif", binary_arguments), "a");
  ExpectNull(InvokeCore("nullif", binary_arguments, NoCaseCollation()));
  ExpectNull(InvokeCore("nullif", numeric_arguments));
  ExpectNull(InvokeCore("nullif", null_arguments));

  const auto cloned = InvokeCore("nullif", clone_arguments);
  ExpectText(cloned, payload);
  ASSERT_TRUE(cloned.has_value());
  ASSERT_TRUE(cloned->text_value().has_value());
  EXPECT_NE(argument_data, cloned->text_value()->data());
}

TEST(CoreFunctionTest, ScalarMinAndMaxMatchSQLiteNullTieAndCollationRules) {
  const std::array minimum_arguments{SqlValue::Integer(2), SqlValue::Integer(1),
                                     SqlValue::Real(1.0)};
  const std::array maximum_arguments{SqlValue::Integer(1), SqlValue::Integer(2),
                                     SqlValue::Real(2.0)};
  const std::array null_arguments{SqlValue::Integer(1), SqlValue{}, SqlValue::Integer(2)};
  const std::array text_arguments{TextValue("b"), TextValue("A"), TextValue("a")};
  const std::array equivalent_maximum{TextValue("a"), TextValue("A")};

  ExpectReal(InvokeCore("min", minimum_arguments), 1.0);
  ExpectInteger(InvokeCore("max", maximum_arguments), 2);
  ExpectNull(InvokeCore("min", null_arguments));
  ExpectNull(InvokeCore("max", null_arguments));
  ExpectText(InvokeCore("min", text_arguments, NoCaseCollation()), "a");
  ExpectText(InvokeCore("max", equivalent_maximum, NoCaseCollation()), "a");

  const auto one_argument = CoreFunctionRegistry().Resolve("min", 1);
  ASSERT_FALSE(one_argument.has_value());
  EXPECT_EQ("wrong number of arguments to function min()", one_argument.error().message());
}

TEST(CoreFunctionTest, SubstrAndSubstringMatchSQLiteTextUtf8AndBlobRules) {
  ExpectText(InvokeCore("substr", std::array{TextValue("abcdef"), SqlValue::Integer(2),
                                             SqlValue::Integer(3)}),
             "bcd");
  ExpectText(InvokeCore("substring", std::array{TextValue("abcdef"), SqlValue::Integer(0),
                                                SqlValue::Integer(2)}),
             "a");
  ExpectText(InvokeCore("substr", std::array{TextValue("abcdef"), SqlValue::Integer(-2)}), "ef");
  ExpectText(InvokeCore("substr", std::array{TextValue("abcdef"), SqlValue::Integer(-2),
                                             SqlValue::Integer(-2)}),
             "cd");
  ExpectText(InvokeCore("substr", std::array{TextValue("abcdef"), SqlValue::Integer(4),
                                             SqlValue::Integer(-2)}),
             "bc");
  ExpectText(InvokeCore("substr", std::array{TextValue("abcdef"), SqlValue::Integer(0),
                                             SqlValue::Integer(-2)}),
             "");
  ExpectText(InvokeCore("substr", std::array{TextValue("abc"), SqlValue::Integer(-10),
                                             SqlValue::Integer(12)}),
             "abc");
  ExpectText(InvokeCore("substr",
                        std::array{TextValue("abc"), SqlValue::Integer(5), SqlValue::Integer(-3)}),
             "bc");
  ExpectText(InvokeCore("substr", std::array{TextValue("\xE2\x82\xAC\xC2\xA3$"),
                                             SqlValue::Integer(2), SqlValue::Integer(1)}),
             "\xC2\xA3");
  const auto blob_slice =
      InvokeCore("substr", std::array{BlobValue(std::string{"\x01\x02\x03\x04", 4}),
                                      SqlValue::Integer(2), SqlValue::Integer(2)});
  ASSERT_TRUE(blob_slice.has_value());
  ASSERT_EQ(SqlValueType::Blob, blob_slice->type());
  EXPECT_EQ((std::string{"\x02\x03", 2}), AsStringView(*blob_slice->blob_value()));
  ExpectNull(InvokeCore("substr", std::array{TextValue("abc"), SqlValue{}, SqlValue::Integer(1)}));
}

TEST(CoreFunctionTest, TrimLtrimRtrimMatchSQLiteDefaultSpaceAndUtf8Charsets) {
  ExpectText(InvokeCore("trim", std::array{TextValue("  hi  ")}), "hi");
  ExpectText(InvokeCore("ltrim", std::array{TextValue("  hi  ")}), "hi  ");
  ExpectText(InvokeCore("rtrim", std::array{TextValue("  hi  ")}), "  hi");
  ExpectText(InvokeCore("trim", std::array{TextValue(" \t\n\rhi \t\n\r")}), "\t\n\rhi \t\n\r");
  ExpectText(InvokeCore("trim", std::array{TextValue("xyxhiyxy"), TextValue("xy")}), "hi");
  ExpectText(InvokeCore("trim", std::array{TextValue("\xE2\x82\xAC\xC2\xA3hi\xC2\xA3\xE2\x82\xAC"),
                                           TextValue("\xE2\x82\xAC\xC2\xA3")}),
             "hi");
  ExpectNull(InvokeCore("trim", std::array{SqlValue{}}));
  ExpectNull(InvokeCore("trim", std::array{TextValue("hi"), SqlValue{}}));
}

TEST(CoreFunctionTest, ReplaceAndInstrMatchSQLiteSemantics) {
  ExpectText(InvokeCore("replace", std::array{TextValue("aba"), TextValue("a"), TextValue("xy")}),
             "xybxy");
  ExpectText(InvokeCore("replace", std::array{TextValue("aba"), TextValue(""), TextValue("xy")}),
             "aba");
  ExpectText(InvokeCore("replace", std::array{TextValue("aba"), TextValue("a"), TextValue("")}),
             "b");
  ExpectNull(InvokeCore("replace", std::array{TextValue("aba"), TextValue("a"), SqlValue{}}));

  ExpectInteger(InvokeCore("instr", std::array{TextValue("abcdef"), TextValue("cd")}), 3);
  ExpectInteger(InvokeCore("instr", std::array{TextValue("abcdef"), TextValue("")}), 1);
  ExpectInteger(InvokeCore("instr", std::array{TextValue(""), TextValue("")}), 1);
  ExpectInteger(InvokeCore("instr", std::array{TextValue("abcdef"), TextValue("zz")}), 0);
  ExpectInteger(
      InvokeCore("instr", std::array{TextValue("\xE2\x82\xAC\xC2\xA3$"), TextValue("\xC2\xA3")}),
      2);
  ExpectInteger(InvokeCore("instr", std::array{BlobValue(std::string{"\x01\x02\x03\x04", 4}),
                                               BlobValue(std::string{"\x02\x03", 2})}),
                2);
  ExpectNull(InvokeCore("instr", std::array{SqlValue{}, TextValue("a")}));
}

TEST(CoreFunctionTest, RoundHexQuoteZeroblobUnicodeCharAndOctetLength) {
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(2.5)}), 3.0);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(-2.5)}), -3.0);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(3.14159), SqlValue::Integer(2)}), 3.14);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(3.14159), SqlValue::Integer(-1)}), 3.0);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Integer(5)}), 5.0);
  ExpectNull(InvokeCore("round", std::array{SqlValue{}}));
  ExpectNull(InvokeCore("round", std::array{SqlValue::Real(1.5), SqlValue{}}));

  ExpectText(InvokeCore("hex", std::array{SqlValue{}}), "");
  ExpectText(InvokeCore("hex", std::array{BlobValue(std::string{"\x00\xAB\xFF", 3})}), "00ABFF");
  ExpectText(InvokeCore("hex", std::array{TextValue("ABC")}), "414243");
  ExpectText(InvokeCore("hex", std::array{SqlValue::Integer(123)}), "313233");

  ExpectText(InvokeCore("quote", std::array{SqlValue{}}), "NULL");
  ExpectText(InvokeCore("quote", std::array{SqlValue::Integer(42)}), "42");
  ExpectText(InvokeCore("quote", std::array{SqlValue::Real(1.0)}), "1.0");
  ExpectText(InvokeCore("quote", std::array{TextValue("a'b")}), "'a''b'");
  ExpectText(InvokeCore("quote", std::array{BlobValue(std::string{"\x0A\xFF", 2})}), "X'0AFF'");
  ExpectText(
      InvokeCore("quote", std::array{SqlValue::Real(std::numeric_limits<double>::infinity())}),
      "9.0e+999");

  const auto zeros = InvokeCore("zeroblob", std::array{SqlValue::Integer(3)});
  ASSERT_TRUE(zeros.has_value());
  ASSERT_EQ(SqlValueType::Blob, zeros->type());
  EXPECT_EQ((std::string{"\0\0\0", 3}), AsStringView(*zeros->blob_value()));
  const auto empty_zeros = InvokeCore("zeroblob", std::array{SqlValue::Integer(-5)});
  ASSERT_TRUE(empty_zeros.has_value());
  ASSERT_EQ(SqlValueType::Blob, empty_zeros->type());
  EXPECT_TRUE(empty_zeros->blob_value()->empty());

  ExpectInteger(InvokeCore("unicode", std::array{TextValue("A")}), 65);
  ExpectInteger(InvokeCore("unicode", std::array{TextValue("\xE2\x82\xAC")}), 8364);
  ExpectNull(InvokeCore("unicode", std::array{TextValue("")}));
  ExpectNull(InvokeCore("unicode", std::array{SqlValue{}}));

  ExpectText(InvokeCore("char", std::array{SqlValue::Integer(65), SqlValue::Integer(66),
                                           SqlValue::Integer(8364)}),
             "AB\xE2\x82\xAC");
  ExpectText(InvokeCore("char", std::span<const SqlValue>{}), "");
  ExpectText(InvokeCore("char", std::array{SqlValue::Integer(-1)}), "\xEF\xBF\xBD");

  ExpectInteger(InvokeCore("octet_length", std::array{TextValue("\xE2\x82\xAC")}), 3);
  ExpectInteger(InvokeCore("octet_length", std::array{BlobValue(std::string{"\x01\x02\x03", 3})}),
                3);
  ExpectInteger(InvokeCore("octet_length", std::array{SqlValue::Integer(12345)}), 5);
  ExpectNull(InvokeCore("octet_length", std::array{SqlValue{}}));
}

TEST(CoreFunctionTest, ReviewRegressionsRoundNulUtf8InstrGlobAndLike) {
  // Exact decimal rounding matching SQLite roundFunc + sign bit normalization.
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(0.15), SqlValue::Integer(1)}), 0.1);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(1.15), SqlValue::Integer(1)}), 1.1);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(0.145), SqlValue::Integer(2)}), 0.14);
  ExpectReal(InvokeCore("round", std::array{SqlValue::Real(2.555), SqlValue::Integer(2)}), 2.56);
  ExpectReal(
      InvokeCore("round", std::array{SqlValue::Real(500000000000000.25), SqlValue::Integer(1)}),
      500000000000000.3);
  const auto neg_zero_int = InvokeCore("round", std::array{SqlValue::Real(-0.1)});
  ASSERT_TRUE(neg_zero_int.has_value());
  EXPECT_EQ(0.0, *neg_zero_int->real_value());
  EXPECT_FALSE(std::signbit(*neg_zero_int->real_value()));

  // Embedded NUL behavior matching SQLite.
  const std::string a_nul_bc{"a\0bc", 4};
  const std::string nul_a_nul{"\0a\0", 3};
  const std::string nul_only{"\0", 1};
  ExpectText(InvokeCore("substr", std::array{TextValue(a_nul_bc), SqlValue::Integer(1),
                                             SqlValue::Integer(4)}),
             "a");
  ExpectText(InvokeCore("substr", std::array{TextValue(a_nul_bc), SqlValue::Integer(-1)}), "a");
  ExpectNull(InvokeCore("unicode", std::array{TextValue(nul_only)}));
  ExpectText(
      InvokeCore("replace", std::array{TextValue(a_nul_bc), TextValue(nul_only), TextValue("X")}),
      a_nul_bc);
  ExpectText(InvokeCore("trim", std::array{TextValue(nul_a_nul), TextValue(nul_only)}), nul_a_nul);
  ExpectInteger(InvokeCore("like", std::array{TextValue("%b"), TextValue(a_nul_bc)}), 0);
  ExpectInteger(
      InvokeCore("like", std::array{TextValue(std::string{"a\0c", 3}), TextValue(a_nul_bc)}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("*b"), TextValue(a_nul_bc)}), 0);
  EXPECT_FALSE(InvokeCore("like", std::array{TextValue("a"), TextValue("a"), TextValue(nul_only)})
                   .has_value());

  // UTF-8 character boundary in instr() and overlong/surrogate rejection.
  ExpectInteger(
      InvokeCore("instr", std::array{TextValue("\xC3\xA9"), BlobValue(std::string{"\xA9", 1})}), 0);
  ExpectInteger(InvokeCore("unicode", std::array{BlobValue(std::string{"\xC0\x80", 2})}), 65533);
  ExpectInteger(InvokeCore("unicode", std::array{BlobValue(std::string{"\xC1\x81", 2})}), 65533);
  ExpectInteger(InvokeCore("unicode", std::array{BlobValue(std::string{"\xED\xA0\x80", 3})}),
                65533);
  ExpectInteger(
      InvokeCore("like", std::array{TextValue("a"), BlobValue(std::string{"\xC1\x81", 2})}), 0);

  // Glob character-class edge cases.
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[z-a]"), TextValue("z")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[a--z]"), TextValue("a")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[]-a]"), TextValue("^")}), 0);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[]a]"), TextValue("]")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[^]a]"), TextValue("]")}), 0);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[a-]"), TextValue("-")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[-a]"), TextValue("-")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[abc"), TextValue("a")}), 0);

  // Oversized limits return typed errors cleanly.
  const auto huge_zero = InvokeCore("zeroblob", std::array{SqlValue::Integer(2'000'000'000)});
  ASSERT_FALSE(huge_zero.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, huge_zero.error().code());
  const auto huge_like =
      InvokeCore("like", std::array{TextValue(std::string(50'001U, 'a')), TextValue("a")});
  ASSERT_FALSE(huge_like.has_value());
}

TEST(CoreFunctionTest, LikeAndGlobZeroAllocPrefixWildcardsUtf8AndNulEdges) {
  // ASCII prefix + '_' wildcard matching both ASCII and multi-byte UTF-8 codepoints.
  ExpectInteger(InvokeCore("like", std::array{TextValue("user_01%"), TextValue("user_01000@x")}),
                1);
  ExpectInteger(InvokeCore("like", std::array{TextValue("USER_01%"), TextValue("userX01tail")}), 1);
  ExpectInteger(InvokeCore("like", std::array{TextValue("user_01%"), TextValue("user_00000@x")}),
                0);
  // Multi-byte UTF-8 codepoint (U+00E9, 2 bytes) consumed by '_' wildcard.
  ExpectInteger(InvokeCore("like", std::array{TextValue("user_01%"), TextValue("user\xC3\xA9"
                                                                               "01@x")}),
                1);
  // Multi-byte UTF-8 3-byte CJK codepoint (U+4E2D) consumed by '_'.
  ExpectInteger(InvokeCore("like", std::array{TextValue("a_b%"), TextValue("a\xE4\xB8\xAD"
                                                                           "bxyz")}),
                1);
  // Non-ASCII case remains case-sensitive in SQLite LIKE ('É' U+00C9 vs 'é' U+00E9).
  ExpectInteger(InvokeCore("like", std::array{TextValue("\xC3\x89%"), TextValue("\xC3\xA9"
                                                                                "tail")}),
                0);
  ExpectInteger(InvokeCore("like", std::array{TextValue("\xC3\xA9%"), TextValue("\xC3\xA9"
                                                                                "tail")}),
                1);

  // Trailing repeated '%' and match-all '%'.
  ExpectInteger(InvokeCore("like", std::array{TextValue("abc%%%"), TextValue("ABCDEF")}), 1);
  ExpectInteger(InvokeCore("like", std::array{TextValue("%%%"), TextValue("")}), 1);

  // Embedded NUL terminates pattern and subject per SQLite LIKE semantics.
  ExpectInteger(InvokeCore("like", std::array{TextValue("user_01%"), TextValue(std::string{"user\0"
                                                                                           "01@x",
                                                                                           10})}),
                0);
  ExpectInteger(InvokeCore("like", std::array{TextValue("user_01%"),
                                              TextValue(std::string{"user_01\0tail", 12})}),
                1);
  ExpectInteger(
      InvokeCore("like", std::array{TextValue(std::string{"ab\0cd", 5}), TextValue("AB")}), 1);

  // ESCAPE handling disables literal-prefix shortcut properly.
  ExpectInteger(InvokeCore("like", std::array{TextValue("user\\_01%"), TextValue("user_01@x"),
                                              TextValue("\\")}),
                1);
  ExpectInteger(InvokeCore("like", std::array{TextValue("user\\_01%"), TextValue("userX01@x"),
                                              TextValue("\\")}),
                0);
  ExpectInteger(
      InvokeCore("like", std::array{TextValue("100\\%"), TextValue("100%"), TextValue("\\")}), 1);
  ExpectInteger(
      InvokeCore("like", std::array{TextValue("100\\%"), TextValue("1000"), TextValue("\\")}), 0);

  // GLOB with UTF-8 single-char '?', '*', and character classes.
  ExpectInteger(InvokeCore("glob", std::array{TextValue("a?b*"), TextValue("a\xC3\xA9"
                                                                           "b123")}),
                1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("a?b*"), TextValue("a\xC3\xA9"
                                                                           "c123")}),
                0);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[A-Z]*[0-9]"), TextValue("Hello9")}), 1);
  ExpectInteger(InvokeCore("glob", std::array{TextValue("[A-Z]*[0-9]"), TextValue("hello9")}), 0);
}

TEST(CoreFunctionTest, PrintfAndFormatCoverSpecifiersFlagsEdgeCasesAndLimits) {
  // 0 args or NULL format returns NULL.
  ExpectNull(InvokeCore("printf", {}));
  ExpectNull(InvokeCore("format", {}));
  ExpectNull(InvokeCore("printf", std::array{SqlValue{}}));
  ExpectNull(InvokeCore("printf", std::array{SqlValue{}, SqlValue::Integer(1)}));

  // Integer / unsigned / octal / hex / pointer / commas / sign / padding.
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%d %i %u %o %x %X %p"), SqlValue::Integer(-5),
                                      SqlValue::Integer(42), SqlValue::Integer(-1),
                                      SqlValue::Integer(63), SqlValue::Integer(255),
                                      SqlValue::Integer(255), SqlValue::Integer(255)}),
      "-5 42 18446744073709551615 77 ff FF FF");
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%,d %,d %,f"), SqlValue::Integer(1234567),
                                      SqlValue::Integer(-1234567), SqlValue::Real(1234567.89)}),
      "1,234,567 -1,234,567 1,234,567.890000");
  ExpectText(InvokeCore("printf", std::array{TextValue("%05d|%-5d|%+5d|% 5d"), SqlValue::Integer(7),
                                             SqlValue::Integer(7), SqlValue::Integer(7),
                                             SqlValue::Integer(7)}),
             "00007|7    |   +7|    7");
  ExpectText(InvokeCore("printf", std::array{TextValue("%#06x|%#6x|%#x|%#o"), SqlValue::Integer(15),
                                             SqlValue::Integer(15), SqlValue::Integer(0),
                                             SqlValue::Integer(0)}),
             "0x00000f|   0xf|0|0");
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%d %d"),
                                      SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
                                      SqlValue::Integer(std::numeric_limits<std::int64_t>::max())}),
      "-9223372036854775808 9223372036854775807");

  // SQL quoting (%q, %Q, %w), NULL handling, missing args, and format() alias.
  ExpectText(InvokeCore("printf", std::array{TextValue("%q|%Q|%w"), TextValue("a'b"),
                                             TextValue("a'b"), TextValue("a\"b")}),
             "a''b|'a''b'|a\"\"b");
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%q|%Q|%w"), SqlValue{}, SqlValue{}, SqlValue{}}),
      "(NULL)|NULL|(NULL)");
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%s|%d|%f"), SqlValue{}, SqlValue{}, SqlValue{}}),
      "|0|0.000000");
  ExpectText(InvokeCore("printf", std::array{TextValue("%d|%s"), SqlValue::Integer(1)}), "1|");
  ExpectText(InvokeCore("format", std::array{TextValue("hello %s #%d%%"), TextValue("world"),
                                             SqlValue::Integer(42)}),
             "hello world #42%");

  // UTF-8 '!' flag, dynamic '*' width/precision (including negative), and '%.*c' repeat.
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%!5s|%!5.2s"), TextValue("\xC3\xA9\xC3\xA9"),
                                      TextValue("\xC3\xA9\xC3\xA9\xC3\xA9")}),
      "   \xC3\xA9\xC3\xA9|   \xC3\xA9\xC3\xA9");
  ExpectText(InvokeCore("printf",
                        std::array{TextValue("%.*c"), SqlValue::Integer(4), TextValue("\xC3\xA9")}),
             "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9");
  ExpectText(InvokeCore("printf", std::array{TextValue("%*.*f|%*d|%.*s"), SqlValue::Integer(10),
                                             SqlValue::Integer(2), SqlValue::Real(3.14159),
                                             SqlValue::Integer(-5), SqlValue::Integer(42),
                                             SqlValue::Integer(-3), TextValue("abcdef")}),
             "      3.14|42   |abc");
  ExpectText(
      InvokeCore("printf", std::array{TextValue("%f|%f|%k"),
                                      SqlValue::Real(std::numeric_limits<double>::infinity()),
                                      SqlValue::Real(-std::numeric_limits<double>::infinity()),
                                      SqlValue::Integer(123)}),
      "Inf|-Inf|");
  ExpectText(
      InvokeCore("printf",
                 std::array{TextValue("%08.2f|%#p|%#p|%.0d|%.0x|%z|%td"), SqlValue::Real(-3.5),
                            SqlValue::Integer(255), SqlValue::Integer(0), SqlValue::Integer(0),
                            SqlValue::Integer(0), TextValue("hi"), SqlValue::Integer(-9)}),
      "-0003.50|0xFF|0|0|0|hi|-9");
  // SQLite 3.54.1 parity: trailing '%', comma+0pad, 0pad+prec/-, #o, NULL prec, -0.0, sign order.
  ExpectText(InvokeCore("printf", std::array{TextValue("abc%")}), "abc%");
  ExpectText(InvokeCore("printf", std::array{TextValue("%")}), "%");
  ExpectText(InvokeCore("printf", std::array{TextValue("%,010d|%,010d|%,010d|%,010u"),
                                             SqlValue::Integer(5), SqlValue::Integer(-5),
                                             SqlValue::Integer(1234), SqlValue::Integer(5)}),
             "0,000,000,005|-000,000,005|0,000,001,234|0,000,000,005");
  ExpectText(InvokeCore("printf", std::array{TextValue("%05.3d|%05.0d|%-05d|%0*d|%03.5d"),
                                             SqlValue::Integer(7), SqlValue::Integer(0),
                                             SqlValue::Integer(7), SqlValue::Integer(-5),
                                             SqlValue::Integer(42), SqlValue::Integer(7)}),
             "00007|00000|00007|00042|00007");
  ExpectText(InvokeCore("printf", std::array{TextValue("%#.5o|%#06o|%#6o|%#06o"),
                                             SqlValue::Integer(8), SqlValue::Integer(8),
                                             SqlValue::Integer(8), SqlValue::Integer(0)}),
             "000010|0000010|   010|000000");
  ExpectText(InvokeCore("printf", std::array{TextValue("%.2q|%.2Q|%.2w|%5.2Q"), SqlValue{},
                                             SqlValue{}, SqlValue{}, SqlValue{}}),
             "(N|NU|(N|   NU");
  ExpectText(InvokeCore("printf", std::array{TextValue("%f|%+f|%e|%g"), SqlValue::Real(-0.0),
                                             SqlValue::Real(-0.0), SqlValue::Real(-0.0),
                                             SqlValue::Real(-0.0)}),
             "0.000000|+0.000000|0.000000e+00|0");
  ExpectText(InvokeCore("printf",
                        std::array{TextValue("%+ d|% +d|%+ f|% +f"), SqlValue::Integer(5),
                                   SqlValue::Integer(5), SqlValue::Real(5.0), SqlValue::Real(5.0)}),
             " 5|+5| 5.000000|+5.000000");

  // FormatSqlitePrintfCore must still drain and free subsequent %z arguments after TooLarge.
  struct DrainProbeSource final : public PrintfArgSource {
    int z_freed_count = 0;
    bool saw_zero_scan_limit = false;

    std::int64_t NextInt64(PrintfIntLength) noexcept override { return 42; }
    std::uint64_t NextUint64(PrintfIntLength) noexcept override { return 42U; }
    std::uint64_t NextPointer() noexcept override { return 0U; }
    double NextDouble() noexcept override { return 0.0; }
    std::int64_t NextDynamicInt() noexcept override { return 0; }
    Result<PrintfStringArg> NextString(bool free_after_use, std::optional<std::size_t> max_scan_len,
                                       std::string&) override {
      if (free_after_use) {
        ++z_freed_count;
        if (max_scan_len.has_value() && *max_scan_len == 0U) {
          saw_zero_scan_limit = true;
        }
      }
      return PrintfStringArg{.value = {}, .is_null = false};
    }
    Result<std::string_view> NextChar(std::string& scratch) override {
      scratch.assign(1U, 'x');
      return std::string_view{scratch};
    }
  };
  DrainProbeSource probe;
  const auto overflow = FormatSqlitePrintfCore(
      "%100d%z%z", probe, PrintfOptions{.max_bytes = 32U, .truncate_at_max = false});
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(ErrorCode::TooLarge, overflow.error().code());
  EXPECT_EQ(2, probe.z_freed_count);
  EXPECT_TRUE(probe.saw_zero_scan_limit);
}

TEST(CoreFunctionTest, DateTimeStrftimeAndTimeDiffMatchSqliteSemantics) {
  // Basic parsing, ISO-8601 + timezone, time-only, and current UTC time (0 args).
  const auto now_date = InvokeCore("date", {});
  ASSERT_TRUE(now_date.has_value());
  ASSERT_TRUE(now_date->text_value().has_value());
  EXPECT_EQ(now_date->text_value()->bytes().size(), 10U);

  ExpectText(InvokeCore("date", std::array{TextValue("2024-02-29")}), "2024-02-29");
  ExpectText(InvokeCore("time", std::array{TextValue("12:34:56")}), "12:34:56");
  ExpectText(InvokeCore("datetime", std::array{TextValue("12:34:56")}), "2000-01-01 12:34:56");
  ExpectText(InvokeCore("datetime", std::array{TextValue("2024-06-15T14:30:45+02:00")}),
             "2024-06-15 12:30:45");
  ExpectText(InvokeCore("datetime", std::array{TextValue("2024-06-15T14:30:45Z")}),
             "2024-06-15 14:30:45");

  // Modifiers: years/months/days/hours/minutes/seconds, floor/ceiling, start of, weekday, subsec.
  ExpectText(InvokeCore("date", std::array{TextValue("2024-02-29"), TextValue("+1 year")}),
             "2025-03-01");
  ExpectText(InvokeCore("date", std::array{TextValue("2024-01-31"), TextValue("+1 month")}),
             "2024-03-02");
  ExpectText(InvokeCore("date", std::array{TextValue("2024-01-31"), TextValue("+1 month"),
                                           TextValue("floor")}),
             "2024-02-29");
  ExpectText(InvokeCore("date", std::array{TextValue("2024-01-31"), TextValue("floor"),
                                           TextValue("+1 month")}),
             "2024-03-02");
  ExpectText(InvokeCore("date", std::array{TextValue("2024-01-01"), TextValue("weekday 0")}),
             "2024-01-07");
  ExpectText(InvokeCore("date", std::array{TextValue("2024-06-15"), TextValue("start of month")}),
             "2024-06-01");
  ExpectText(
      InvokeCore("datetime", std::array{TextValue("2024-03-15 10:20:30.456"), TextValue("subsec")}),
      "2024-03-15 10:20:30.456");

  // Numeric inputs: julianday, unixepoch, auto.
  ExpectReal(InvokeCore("julianday", std::array{TextValue("2000-01-01 12:00:00")}), 2451545.0);
  ExpectInteger(InvokeCore("unixepoch", std::array{TextValue("2024-01-01 00:00:00")}), 1704067200);
  ExpectReal(InvokeCore("unixepoch",
                        std::array{TextValue("1969-12-31 23:59:59.500"), TextValue("subsec")}),
             -0.5);
  ExpectInteger(InvokeCore("unixepoch", std::array{TextValue("1969-12-31 23:59:59.500")}), -1);
  ExpectText(InvokeCore("datetime", std::array{SqlValue::Integer(1700000000), TextValue("auto")}),
             "2023-11-14 22:13:20");
  ExpectText(InvokeCore("datetime", std::array{SqlValue::Real(2460000.5), TextValue("auto")}),
             "2023-02-25 00:00:00");
  ExpectText(InvokeCore("datetime", std::array{TextValue("2024-01-01 00:00:00"),
                                               TextValue("localtime"), TextValue("utc")}),
             "2024-01-01 00:00:00");

  // strftime specifiers (including ISO weeks, 12h clock, AM/PM, subsec %s, %J, %%).
  ExpectText(
      InvokeCore("strftime",
                 std::array{TextValue("%Y-%m-%d %H:%M:%S.%f %j %w %W %U %u %G-%g-%V %e %k %l %I "
                                      "%p %P %s %%"),
                            TextValue("2024-01-05 09:05:03.125")}),
      "2024-01-05 09:05:03.03.125 005 5 01 00 5 2024-24-01  5  9  9 09 AM am 1704445503 %");
  ExpectText(InvokeCore("strftime",
                        std::array{TextValue("%U %W %G %g %V %u %w"), TextValue("2024-12-30")}),
             "52 53 2025 25 01 1 1");
  ExpectText(
      InvokeCore("strftime", std::array{TextValue("%s"), TextValue("2024-01-01 00:00:00.500"),
                                        TextValue("subsec")}),
      "1704067200.500");

  // timediff + roundtrip as shift modifier.
  ExpectText(InvokeCore("timediff", std::array{TextValue("2024-03-01 10:00:00"),
                                               TextValue("2023-01-15 08:30:15.500")}),
             "+0001-01-15 01:29:44.500");
  ExpectText(InvokeCore("timediff", std::array{TextValue("2023-01-15 08:30:15.500"),
                                               TextValue("2024-03-01 10:00:00")}),
             "-0001-01-17 01:29:44.500");
  ExpectText(InvokeCore("timediff", std::array{TextValue("2024-03-01"), TextValue("2024-01-31")}),
             "+0000-00-30 00:00:00.000");
  ExpectText(InvokeCore("datetime",
                        std::array{TextValue("2023-01-15 08:30:15.500"),
                                   TextValue("+0001-01-15 01:29:44.500"), TextValue("subsec")}),
             "2024-03-01 10:00:00.000");

  // Invalid / NULL / out-of-range inputs return NULL cleanly.
  ExpectNull(InvokeCore("date", std::array{SqlValue{}}));
  ExpectNull(InvokeCore("date", std::array{TextValue("not-a-date")}));
  ExpectNull(InvokeCore("date", std::array{TextValue("2024-01-01"), TextValue("invalid-mod")}));
  ExpectNull(InvokeCore("date", std::array{TextValue("2024-01-01"), SqlValue{}}));
  ExpectNull(InvokeCore("datetime", std::array{SqlValue::Real(5373484.5)}));
  ExpectNull(InvokeCore("datetime", std::array{SqlValue::Real(-0.1)}));
  ExpectNull(InvokeCore("strftime", std::array{SqlValue{}, TextValue("2024-01-01")}));
  ExpectNull(InvokeCore("strftime", std::array{TextValue("%Q"), TextValue("2024-01-01")}));
  ExpectNull(InvokeCore("timediff", std::array{SqlValue{}, TextValue("2024-01-01")}));
}

TEST(CoreFunctionTest, CompiledLikePatternMatchesReferenceAcrossKindsUtf8AndEmbeddedNul) {
  const auto check = [](std::string_view pat, std::string_view tgt, bool expected,
                        runtime_detail::CompiledLikePattern::Kind expected_kind) {
    SCOPED_TRACE(std::string(pat) + " vs " + std::string(tgt));
    const auto compiled = runtime_detail::CompileLikePattern(pat);
    EXPECT_EQ(expected_kind, compiled.kind);
    EXPECT_EQ(expected, runtime_detail::EvalCompiledLike(compiled, pat, tgt));
    EXPECT_EQ(expected, runtime_detail::MatchLikeUtf8(runtime_detail::TruncateAtNulFast(pat),
                                                      runtime_detail::TruncateAtNulFast(tgt)));
  };

  using K = runtime_detail::CompiledLikePattern::Kind;
  check("%", "", true, K::MatchAll);
  check("%%%", "anything", true, K::MatchAll);
  check("", "", true, K::Exact);
  check("", "x", false, K::Exact);
  check("AbC", "abc", true, K::Exact);
  check("AbC", "abcd", false, K::Exact);
  check("inv_00%", "INV-00123", true, K::Prefix);
  check("inv_00%",
        "inv\xC3\xA9"
        "00123",
        true, K::Prefix);  // Multi-byte UTF-8 matched by '_'
  check("inv_00%", "inv-01123", false, K::Prefix);
  check("abc%", "ABCxyz", true, K::Prefix);
  check("abc%", "ab", false, K::Prefix);
  check("%99%", "row_0099_end", true, K::Contains);
  check("%99%", "row_0098_end", false, K::Contains);
  check("%AbC%", "xxaBcYy", true, K::Contains);
  check("%AbC%", "xxabdyy", false, K::Contains);
  check("%a_c%", "xxabcYy", true, K::Fallback);
  check("%\xC3\xA9%", "caf\xC3\xA9!", true, K::Fallback);

  // Embedded NUL truncation in both pattern and target.
  const std::string pat_nul("abc%\0ignored", 12U);
  const std::string tgt_nul("ab\0cdef", 7U);
  const auto c_nul = runtime_detail::CompileLikePattern(pat_nul);
  EXPECT_EQ(K::Prefix, c_nul.kind);
  EXPECT_FALSE(runtime_detail::EvalCompiledLike(c_nul, pat_nul, tgt_nul));
  EXPECT_TRUE(runtime_detail::EvalCompiledLike(c_nul, pat_nul, "ABC123"));

  // Core LikeFunction exposes BuiltinScalarKind::Like.
  const auto fn = CoreFunctionRegistry().Resolve("like", 2U);
  ASSERT_TRUE(fn.has_value());
  EXPECT_EQ(BuiltinScalarKind::Like, (*fn)->builtin_kind());
}

TEST(CoreFunctionTest, CompiledLikeSwarContainsCoversAlignmentEmbeddedNulAndCaseBoundaries) {
  using K = runtime_detail::CompiledLikePattern::Kind;
  const auto verify = [](std::string_view pat, std::string_view tgt) {
    const auto compiled = runtime_detail::CompileLikePattern(pat);
    ASSERT_EQ(K::Contains, compiled.kind);
    const bool ref = runtime_detail::MatchLikeUtf8(runtime_detail::TruncateAtNulFast(pat),
                                                   runtime_detail::TruncateAtNulFast(tgt));
    EXPECT_EQ(ref, runtime_detail::EvalCompiledLike(compiled, pat, tgt))
        << "pat=" << pat << " tgt_len=" << tgt.size();
  };

  // Sweep target lengths and match offsets across all 8-byte SWAR lanes and tails.
  const auto build = [](std::string_view pre, std::string_view mid, std::string_view suf) {
    std::string out;
    out.reserve(pre.size() + mid.size() + suf.size());
    out.append(pre);
    out.append(mid);
    out.append(suf);
    return out;
  };
  for (std::size_t prefix_len = 0U; prefix_len <= 24U; ++prefix_len) {
    for (std::size_t suffix_len = 0U; suffix_len <= 10U; suffix_len += 3U) {
      const std::string pre(prefix_len, 'x');
      const std::string suf(suffix_len, 'y');
      verify("%aBc%", build(pre, "AbC", suf));
      verify("%aBc%", build(pre, "AbD", suf));
      verify("%9%", build(pre, "9", suf));
      verify("%9%", build(pre, "8", suf));
      verify("%ababc%", build(pre, "abababc", suf));
      verify("%ababc%", build(pre, "abababd", suf));

      // Embedded NUL before match in every byte lane must terminate the subject.
      std::string nul_before = build(pre, "AbC", suf);
      nul_before[prefix_len > 0U ? prefix_len - 1U : 0U] = '\0';
      verify("%aBc%", nul_before);
      verify("%9%", build(pre,
                          std::string_view("\0"
                                           "9",
                                           2U),
                          suf));
      // Embedded NUL after match must still report match.
      verify("%aBc%", build(pre, std::string_view("AbC\0", 4U), suf));
      verify("%9%", build(pre, std::string_view("9\0", 2U), suf));
    }
  }

  // ASCII case-folding boundaries: '@' (0x40) vs '`' (0x60), '[' (0x5B) vs '{' (0x7B).
  verify("%@%", "01234567`89abcdef");
  verify("%@%", "01234567@89abcdef");
  verify("%[%", "01234567{89abcdef");
  verify("%[%", "01234567[89abcdef");
  verify("%a%", "01234567@89abcdef");
  verify("%a%", "01234567A89abcdef");
  verify("%z%", "01234567{89abcdef");
  verify("%z%", "01234567Z89abcdef");
}

TEST(FunctionRegistryTest, LookupIndexAndFindScalarAggregatePreservePrecedenceAndBuiltinFlags) {
  const auto custom_cb = [](const ScalarFunctionContext&,
                            std::span<const SqlValue>) -> Result<SqlValue> {
    return SqlValue::Integer(42);
  };
  std::vector<ScalarFunction> scalars(CoreFunctionRegistry().functions().begin(),
                                      CoreFunctionRegistry().functions().end());
  scalars.emplace_back("my_udf", FunctionArity::AtLeast(1U), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, custom_cb);
  scalars.emplace_back("my_udf", FunctionArity::Exact(2U), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, custom_cb);

  const FunctionLookupIndex scalar_index = FunctionLookupIndex::BuildScalars(scalars);
  ASSERT_TRUE(scalar_index.valid());

  std::vector<const AggregateFunction*> agg_ptrs;
  for (const AggregateFunction& agg : CoreFunctionRegistry().aggregate_functions()) {
    agg_ptrs.push_back(&agg);
  }
  const FunctionLookupIndex agg_index = FunctionLookupIndex::BuildAggregates(agg_ptrs);
  ASSERT_TRUE(agg_index.valid());

  const FunctionRegistry indexed{scalars, agg_ptrs, &scalar_index, &agg_index};

  // Exact arity beats variadic arity; case-insensitive lookup works.
  bool found = false;
  const ScalarFunction* exact = indexed.FindScalar("MY_UDF", 2U, &found);
  ASSERT_NE(nullptr, exact);
  EXPECT_TRUE(found);
  EXPECT_TRUE(exact->arity().is_exact());
  EXPECT_FALSE(exact->is_library_builtin());
  EXPECT_EQ(BuiltinScalarKind::Other, exact->builtin_kind());

  const ScalarFunction* variadic = indexed.FindScalar("my_udf", 3U, &found);
  ASSERT_NE(nullptr, variadic);
  EXPECT_TRUE(found);
  EXPECT_FALSE(variadic->arity().is_exact());

  // Wrong arity reports name_found = true with nullptr return (zero error formatting).
  found = false;
  EXPECT_EQ(nullptr, indexed.FindScalar("my_udf", 0U, &found));
  EXPECT_TRUE(found);

  // Missing function reports name_found = false.
  found = true;
  EXPECT_EQ(nullptr, indexed.FindScalar("no_such_fn", 1U, &found));
  EXPECT_FALSE(found);

  // Copied core builtins retain consteval library-builtin and column-argument metadata.
  const ScalarFunction* len = indexed.FindScalar("LENGTH", 1U, &found);
  ASSERT_NE(nullptr, len);
  EXPECT_TRUE(len->is_library_builtin());
  EXPECT_EQ(BuiltinScalarKind::Length, len->builtin_kind());
  EXPECT_EQ(ColumnArgumentUse::BlobLength, len->column_argument_use());

  const ScalarFunction* ty = indexed.FindScalar("typeof", 1U, &found);
  ASSERT_NE(nullptr, ty);
  EXPECT_TRUE(ty->is_library_builtin());
  EXPECT_EQ(BuiltinScalarKind::Typeof, ty->builtin_kind());
  EXPECT_EQ(ColumnArgumentUse::StorageType, ty->column_argument_use());

  // Indexed aggregate lookup works with case folding and miss distinction.
  found = false;
  const AggregateFunction* sum_fn = indexed.FindAggregate("SUM", 1U, &found);
  ASSERT_NE(nullptr, sum_fn);
  EXPECT_TRUE(found);
  EXPECT_EQ(BuiltinAggregateKind::Sum, sum_fn->builtin_kind());

  found = false;
  EXPECT_EQ(nullptr, indexed.FindAggregate("sum", 2U, &found));
  EXPECT_TRUE(found);
}

TEST(FunctionRegistryTest, AggregateFastStepCountStarAndFinalizeMatchCanonicalSemantics) {
  const FunctionRegistry& core = CoreFunctionRegistry();
  const auto count_star_res = core.ResolveAggregate("count", 0U);
  const auto count_one_res = core.ResolveAggregate("count", 1U);
  const auto sum_res = core.ResolveAggregate("sum", 1U);
  const auto total_res = core.ResolveAggregate("total", 1U);
  const auto avg_res = core.ResolveAggregate("avg", 1U);
  const auto min_res = core.ResolveAggregate("min", 1U);
  const auto max_res = core.ResolveAggregate("max", 1U);
  const auto gc_res = core.ResolveAggregate("group_concat", 1U);
  ASSERT_TRUE(count_star_res.has_value() && count_one_res.has_value() && sum_res.has_value() &&
              total_res.has_value() && avg_res.has_value() && min_res.has_value() &&
              max_res.has_value() && gc_res.has_value());

  const AggregateFunction& count_star = **count_star_res;
  const AggregateFunction& count_one = **count_one_res;
  const AggregateFunction& sum_fn = **sum_res;
  const AggregateFunction& total_fn = **total_res;
  const AggregateFunction& avg_fn = **avg_res;
  const AggregateFunction& min_fn = **min_res;
  const AggregateFunction& max_fn = **max_res;
  const AggregateFunction& gc_fn = **gc_res;

  // Empty-group defaults via TryFinalizeFast match canonical Finalize.
  {
    SqlValue out = SqlValue::Integer(999);
    AggregateState st = count_star.CreateState();
    ASSERT_TRUE(count_star.TryFinalizeFast(st, out));
    EXPECT_EQ(SqlValueType::Integer, out.type());
    EXPECT_EQ(0, *out.integer_value());
    EXPECT_TRUE(st.finalized());
    EXPECT_FALSE(st.initialized());
    EXPECT_FALSE(count_star.TryFinalizeFast(st, out));
    EXPECT_FALSE(count_star.TryStepCountStarFast(st));
  }
  {
    SqlValue out = SqlValue::Integer(999);
    AggregateState st = total_fn.CreateState();
    ASSERT_TRUE(total_fn.TryFinalizeFast(st, out));
    EXPECT_EQ(SqlValueType::Real, out.type());
    EXPECT_EQ(0.0, *out.real_value());
    EXPECT_TRUE(st.finalized());
  }
  for (const AggregateFunction* fn : {&sum_fn, &avg_fn, &min_fn, &max_fn}) {
    SqlValue out = SqlValue::Integer(1);
    AggregateState st = fn->CreateState();
    ASSERT_TRUE(fn->TryFinalizeFast(st, out));
    EXPECT_EQ(SqlValueType::Null, out.type());
    EXPECT_TRUE(st.finalized());
  }

  // COUNT(*) inline stepping + guards against wrong arity/function.
  {
    AggregateState st = count_star.CreateState();
    EXPECT_FALSE(count_one.TryStepCountStarFast(st));
    EXPECT_FALSE(sum_fn.TryStepCountStarFast(st));
    ASSERT_TRUE(count_star.TryStepCountStarFast(st));
    ASSERT_TRUE(count_star.TryStepCountStarFast(st));
    ASSERT_TRUE(count_star.TryStepCountStarFast(st));
    EXPECT_TRUE(st.initialized());
    SqlValue out;
    ASSERT_TRUE(count_star.TryFinalizeFast(st, out));
    EXPECT_EQ(3, *out.integer_value());
    EXPECT_FALSE(st.initialized());
    EXPECT_TRUE(st.finalized());
  }
  {
    AggregateState st = count_one.CreateState();
    EXPECT_FALSE(count_one.TryStepCountStarFast(st));
  }

  // Active integer + approximate real sums/totals/averages/min/max.
  {
    AggregateState sum_st = sum_fn.CreateState();
    AggregateState tot_st = total_fn.CreateState();
    AggregateState avg_st = avg_fn.CreateState();
    AggregateState min_st = min_fn.CreateState();
    AggregateState max_st = max_fn.CreateState();
    AggregateStepEffect eff = AggregateStepEffect::NoRepresentativePreference;
    const std::array vals{SqlValue::Integer(10), SqlValue::Integer(-4), SqlValue::Integer(6)};
    for (const SqlValue& v : vals) {
      const std::span<const SqlValue> args{&v, 1U};
      ASSERT_TRUE(sum_fn.TryStepFast(sum_st, args, eff));
      ASSERT_TRUE(total_fn.TryStepFast(tot_st, args, eff));
      ASSERT_TRUE(avg_fn.TryStepFast(avg_st, args, eff));
      ASSERT_TRUE(min_fn.TryStepFast(min_st, args, eff));
      ASSERT_TRUE(max_fn.TryStepFast(max_st, args, eff));
    }
    SqlValue out;
    ASSERT_TRUE(sum_fn.TryFinalizeFast(sum_st, out));
    EXPECT_EQ(12, *out.integer_value());
    ASSERT_TRUE(total_fn.TryFinalizeFast(tot_st, out));
    EXPECT_DOUBLE_EQ(12.0, *out.real_value());
    ASSERT_TRUE(avg_fn.TryFinalizeFast(avg_st, out));
    EXPECT_DOUBLE_EQ(4.0, *out.real_value());
    ASSERT_TRUE(min_fn.TryFinalizeFast(min_st, out));
    EXPECT_EQ(-4, *out.integer_value());
    ASSERT_TRUE(max_fn.TryFinalizeFast(max_st, out));
    EXPECT_EQ(10, *out.integer_value());
  }
  {
    AggregateState sum_st = sum_fn.CreateState();
    AggregateState avg_st = avg_fn.CreateState();
    AggregateStepEffect eff = AggregateStepEffect::NoRepresentativePreference;
    const std::array vals{SqlValue::Integer(2), SqlValue::Real(0.5)};
    for (const SqlValue& v : vals) {
      const std::span<const SqlValue> args{&v, 1U};
      ASSERT_TRUE(sum_fn.TryStepFast(sum_st, args, eff));
      ASSERT_TRUE(avg_fn.TryStepFast(avg_st, args, eff));
    }
    SqlValue out;
    ASSERT_TRUE(sum_fn.TryFinalizeFast(sum_st, out));
    EXPECT_DOUBLE_EQ(2.5, *out.real_value());
    ASSERT_TRUE(avg_fn.TryFinalizeFast(avg_st, out));
    EXPECT_DOUBLE_EQ(1.25, *out.real_value());
  }

  // Non-numeric builtin (group_concat) declines TryFinalizeFast cleanly.
  {
    AggregateState gc_st = gc_fn.CreateState();
    SqlValue out;
    EXPECT_FALSE(gc_fn.TryFinalizeFast(gc_st, out));
    EXPECT_FALSE(gc_st.finalized());
  }
}

TEST(FunctionRegistryTest, ResolveCallMatchesCoreAndCustomPrecedence) {
  const FunctionRegistry& core = CoreFunctionRegistry();
  // Exact scalar short-circuits without returning an aggregate.
  {
    const FunctionCallMatch m = core.ResolveCall("ABS", 1U);
    ASSERT_NE(nullptr, m.scalar);
    EXPECT_EQ(nullptr, m.aggregate);
    EXPECT_EQ("abs", m.scalar->name());
  }
  // Exact aggregates (case-insensitive uppercase/mixed-case) resolve cleanly.
  for (const auto& [name, arity, canonical] :
       std::array<std::tuple<const char*, std::size_t, const char*>, 5>{
           std::tuple{"COUNT", 0U, "count"},
           std::tuple{"Count", 1U, "count"},
           std::tuple{"SUM", 1U, "sum"},
           std::tuple{"AvG", 1U, "avg"},
           std::tuple{"TOTAL", 1U, "total"},
       }) {
    const FunctionCallMatch m = core.ResolveCall(name, arity);
    EXPECT_EQ(nullptr, m.scalar) << name;
    ASSERT_NE(nullptr, m.aggregate) << name;
    EXPECT_EQ(canonical, m.aggregate->name());
  }
  // MIN/MAX arity disambiguation: 1 arg -> exact aggregate, >=2 args -> variadic scalar.
  {
    const FunctionCallMatch agg_min = core.ResolveCall("MIN", 1U);
    EXPECT_EQ(nullptr, agg_min.scalar);
    ASSERT_NE(nullptr, agg_min.aggregate);
    EXPECT_EQ("min", agg_min.aggregate->name());

    const FunctionCallMatch scalar_min = core.ResolveCall("MIN", 2U);
    ASSERT_NE(nullptr, scalar_min.scalar);
    EXPECT_EQ(nullptr, scalar_min.aggregate);
    EXPECT_EQ("min", scalar_min.scalar->name());

    const FunctionCallMatch agg_max = core.ResolveCall("mAx", 1U);
    EXPECT_EQ(nullptr, agg_max.scalar);
    ASSERT_NE(nullptr, agg_max.aggregate);
    EXPECT_EQ("max", agg_max.aggregate->name());

    const FunctionCallMatch scalar_max = core.ResolveCall("MAX", 3U);
    ASSERT_NE(nullptr, scalar_max.scalar);
    EXPECT_EQ(nullptr, scalar_max.aggregate);
    EXPECT_EQ("max", scalar_max.scalar->name());
  }
  // Missing name or wrong arity returns {nullptr, nullptr}.
  {
    const FunctionCallMatch bad_arity = core.ResolveCall("COUNT", 2U);
    EXPECT_EQ(nullptr, bad_arity.scalar);
    EXPECT_EQ(nullptr, bad_arity.aggregate);

    const FunctionCallMatch missing = core.ResolveCall("no_such_fn_p31", 1U);
    EXPECT_EQ(nullptr, missing.scalar);
    EXPECT_EQ(nullptr, missing.aggregate);
  }
  // Manually constructed registry sharing core spans (is_core_ == false) matches core behavior.
  {
    const FunctionRegistry manual_copy{core.functions(), core.aggregate_functions()};
    const FunctionCallMatch agg = manual_copy.ResolveCall("SUM", 1U);
    EXPECT_EQ(nullptr, agg.scalar);
    ASSERT_NE(nullptr, agg.aggregate);
    EXPECT_EQ("sum", agg.aggregate->name());

    const FunctionCallMatch sc = manual_copy.ResolveCall("LENGTH", 1U);
    ASSERT_NE(nullptr, sc.scalar);
    EXPECT_EQ(nullptr, sc.aggregate);
    EXPECT_EQ("length", sc.scalar->name());
  }
  // Custom indexed registry: exact aggregate overrides variadic scalar, but variadic scalar wins
  // over variadic aggregate.
  {
    const auto noop_scalar = [](const ScalarFunctionContext&, std::span<const SqlValue>,
                                void*) -> Result<SqlValue> { return SqlValue::Integer(1); };
    const auto noop_step = [](std::optional<ByteBuffer>&, const AggregateFunctionContext&,
                              std::span<const SqlValue>, void*) -> Status { return {}; };
    const auto noop_fin = [](std::optional<ByteBuffer>&, void*) -> Result<SqlValue> {
      return SqlValue::Integer(2);
    };
    const std::array scalars{
        ScalarFunction{"hybrid", FunctionArity::AtLeast(1U), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, noop_scalar, nullptr},
        ScalarFunction{"var_both", FunctionArity::AtLeast(1U), FunctionDeterminism::Deterministic,
                       FunctionCollationUse::None, noop_scalar, nullptr},
    };
    const auto exact_agg = AggregateFunction::CreateCustom(
        "hybrid", FunctionArity::Exact(1U), FunctionDeterminism::Deterministic,
        CustomAggregateHooks{.step = noop_step, .finalize = noop_fin});
    const auto var_agg = AggregateFunction::CreateCustom(
        "var_both", FunctionArity::AtLeast(1U), FunctionDeterminism::Deterministic,
        CustomAggregateHooks{.step = noop_step, .finalize = noop_fin});
    ASSERT_NE(nullptr, exact_agg);
    ASSERT_NE(nullptr, var_agg);
    const std::array<const AggregateFunction*, 2> agg_ptrs{exact_agg.get(), var_agg.get()};
    const FunctionLookupIndex scalar_idx = FunctionLookupIndex::BuildScalars(scalars);
    const FunctionLookupIndex agg_idx = FunctionLookupIndex::BuildAggregates(agg_ptrs);
    const FunctionRegistry custom{scalars, agg_ptrs, &scalar_idx, &agg_idx};

    const FunctionCallMatch h1 = custom.ResolveCall("HYBRID", 1U);
    EXPECT_EQ(nullptr, h1.scalar);
    EXPECT_EQ(exact_agg.get(), h1.aggregate);

    const FunctionCallMatch h2 = custom.ResolveCall("hybrid", 2U);
    EXPECT_EQ(&scalars[0], h2.scalar);
    EXPECT_EQ(nullptr, h2.aggregate);

    const FunctionCallMatch vb = custom.ResolveCall("VAR_BOTH", 1U);
    EXPECT_EQ(&scalars[1], vb.scalar);
    EXPECT_EQ(nullptr, vb.aggregate);
  }
}

}  // namespace
}  // namespace modern_sqlite
