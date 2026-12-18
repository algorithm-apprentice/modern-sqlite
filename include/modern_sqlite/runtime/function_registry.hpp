#ifndef MODERN_SQLITE_RUNTIME_FUNCTION_REGISTRY_HPP_
#define MODERN_SQLITE_RUNTIME_FUNCTION_REGISTRY_HPP_

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"

namespace modern_sqlite {

enum class FunctionArityKind : std::uint8_t {
  Exact,
  AtLeast,
};

class FunctionArity final {
 public:
  [[nodiscard]] static constexpr FunctionArity Exact(std::size_t argument_count) noexcept {
    return FunctionArity{FunctionArityKind::Exact, argument_count};
  }

  [[nodiscard]] static constexpr FunctionArity AtLeast(
      std::size_t minimum_argument_count) noexcept {
    return FunctionArity{FunctionArityKind::AtLeast, minimum_argument_count};
  }

  [[nodiscard]] constexpr FunctionArityKind kind() const noexcept { return kind_; }
  [[nodiscard]] constexpr bool is_exact() const noexcept {
    return kind_ == FunctionArityKind::Exact;
  }
  [[nodiscard]] constexpr std::size_t minimum_argument_count() const noexcept {
    return minimum_argument_count_;
  }
  [[nodiscard]] constexpr bool Accepts(std::size_t argument_count) const noexcept {
    return is_exact() ? argument_count == minimum_argument_count_
                      : argument_count >= minimum_argument_count_;
  }

 private:
  constexpr FunctionArity(FunctionArityKind kind, std::size_t minimum_argument_count) noexcept
      : kind_(kind), minimum_argument_count_(minimum_argument_count) {}

  FunctionArityKind kind_;
  std::size_t minimum_argument_count_;
};

enum class FunctionDeterminism : std::uint8_t {
  Deterministic,
  NonDeterministic,
};

enum class FunctionCollationUse : std::uint8_t {
  None,
  Required,
};

enum class ColumnArgumentUse : std::uint8_t {
  FullValue,
  StorageType,
  BlobLength,
};

enum class BuiltinScalarKind : std::uint8_t {
  Other = 0,
  Length,
  OctetLength,
  Typeof,
  Substr,
  Instr,
  Abs,
  Sqrt,
  Like,
  Round,
};

[[nodiscard]] double RoundSqliteReal(double value, int digits) noexcept;

static_assert(ColumnArgumentUse{} == ColumnArgumentUse::FullValue);

class ScalarFunctionContext final {
 public:
  explicit ScalarFunctionContext(const Collation& collation,
                                 ByteCount maximum_value_bytes = ByteCount{1'000'000'000U}) noexcept
      : collation_(collation), maximum_value_bytes_(maximum_value_bytes) {}

  [[nodiscard]] const Collation& collation() const noexcept { return collation_; }
  [[nodiscard]] ByteCount maximum_value_bytes() const noexcept { return maximum_value_bytes_; }

 private:
  const Collation& collation_;
  ByteCount maximum_value_bytes_;
};

using ScalarFunctionCallback = Result<SqlValue> (*)(const ScalarFunctionContext&,
                                                    std::span<const SqlValue>);
using CustomScalarFunctionCallback = Result<SqlValue> (*)(const ScalarFunctionContext&,
                                                          std::span<const SqlValue>,
                                                          void* user_data);

class FunctionRegistry;

class ScalarFunction final {
 public:
  constexpr ScalarFunction(std::string_view name, FunctionArity arity,
                           FunctionDeterminism determinism, FunctionCollationUse collation_use,
                           ScalarFunctionCallback callback) noexcept
      : name_(name),
        arity_(arity),
        determinism_(determinism),
        collation_use_(collation_use),
        callback_(callback) {}

  constexpr ScalarFunction(std::string_view name, FunctionArity arity,
                           FunctionDeterminism determinism, FunctionCollationUse collation_use,
                           CustomScalarFunctionCallback custom_callback, void* user_data) noexcept
      : name_(name),
        arity_(arity),
        determinism_(determinism),
        collation_use_(collation_use),
        custom_callback_(custom_callback),
        user_data_(user_data),
        is_builtin_(false) {}

  [[nodiscard]] constexpr std::string_view name() const noexcept { return name_; }
  [[nodiscard]] constexpr FunctionArity arity() const noexcept { return arity_; }
  [[nodiscard]] constexpr bool is_deterministic() const noexcept {
    return determinism_ == FunctionDeterminism::Deterministic;
  }
  [[nodiscard]] constexpr bool uses_collation() const noexcept {
    return collation_use_ == FunctionCollationUse::Required;
  }
  [[nodiscard]] constexpr bool is_builtin() const noexcept { return is_builtin_; }
  [[nodiscard]] constexpr bool is_library_builtin() const noexcept { return is_library_builtin_; }
  [[nodiscard]] constexpr ColumnArgumentUse column_argument_use() const noexcept {
    return column_argument_use_;
  }
  [[nodiscard]] constexpr BuiltinScalarKind builtin_kind() const noexcept { return builtin_kind_; }

  [[nodiscard]] Result<SqlValue> Invoke(const ScalarFunctionContext& context,
                                        std::span<const SqlValue> arguments) const;
  [[nodiscard]] Result<std::optional<SqlValue>> InvokeColumnMetadata(SqlValueType type,
                                                                     ByteCount size) const;

 private:
  friend const FunctionRegistry& CoreFunctionRegistry() noexcept;

  std::string_view name_;
  FunctionArity arity_;
  FunctionDeterminism determinism_;
  FunctionCollationUse collation_use_;
  ScalarFunctionCallback callback_ = nullptr;
  CustomScalarFunctionCallback custom_callback_ = nullptr;
  void* user_data_ = nullptr;
  bool is_builtin_ = true;
  bool is_library_builtin_ = false;
  BuiltinScalarKind builtin_kind_ = BuiltinScalarKind::Other;
  ColumnArgumentUse column_argument_use_ = ColumnArgumentUse::FullValue;
};

enum class AggregateStepEffect : std::uint8_t {
  NoRepresentativePreference,
  KeepRepresentative,
  ReplaceRepresentative,
};

enum class BuiltinAggregateKind : std::uint8_t {
  Other = 0,
  Count,
  Sum,
  Total,
  Average,
  Minimum,
  Maximum,
};

class AggregateFunctionContext final {
 public:
  AggregateFunctionContext(const Collation& collation, ByteCount maximum_value_bytes) noexcept
      : collation_(collation), maximum_value_bytes_(maximum_value_bytes) {}

  [[nodiscard]] const Collation& collation() const noexcept { return collation_; }
  [[nodiscard]] ByteCount maximum_value_bytes() const noexcept { return maximum_value_bytes_; }

 private:
  const Collation& collation_;
  ByteCount maximum_value_bytes_;
};

class AggregateFunction;
class FunctionRegistry;

class AggregateState final {
 public:
  AggregateState(const AggregateState&) = delete;
  AggregateState& operator=(const AggregateState&) = delete;
  AggregateState(AggregateState&& other) noexcept;
  AggregateState& operator=(AggregateState&& other) noexcept;
  ~AggregateState();

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool initialized() const noexcept;
  [[nodiscard]] bool finalized() const noexcept;
  void Reset() noexcept;

 private:
  friend class AggregateFunction;

  struct Impl;
  struct FastAccum {
    std::int64_t count = 0;
    std::int64_t value = 0;
    double real_sum = 0.0;
    double real_error = 0.0;
    bool active = false;
    bool has_value = false;
    bool approximate = false;
  };

  explicit AggregateState(const AggregateFunction& function) noexcept;

  const AggregateFunction* function_;
  std::unique_ptr<Impl> impl_;
  FastAccum fast_{};
  bool finalized_ = false;
};

struct CustomAggregateHooks {
  Status (*step)(std::optional<ByteBuffer>& storage, const AggregateFunctionContext& context,
                 std::span<const SqlValue> arguments, void* user_data) = nullptr;
  Result<SqlValue> (*finalize)(std::optional<ByteBuffer>& storage, void* user_data) = nullptr;
  Result<SqlValue> (*value)(std::optional<ByteBuffer>& storage, void* user_data) = nullptr;
  Status (*inverse)(std::optional<ByteBuffer>& storage, const AggregateFunctionContext& context,
                    std::span<const SqlValue> arguments, void* user_data) = nullptr;
  void* user_data = nullptr;
};

struct FastAggregateAccum {
  std::int64_t count = 0;
  std::int64_t value = 0;
  bool has_value = false;
  bool active = false;
};

class AggregateFunction final {
 public:
  [[nodiscard]] static std::unique_ptr<AggregateFunction> CreateCustom(
      std::string_view name, FunctionArity arity, FunctionDeterminism determinism,
      CustomAggregateHooks hooks);

  AggregateFunction(const AggregateFunction&) = delete;
  AggregateFunction& operator=(const AggregateFunction&) = delete;
  AggregateFunction(AggregateFunction&&) = delete;
  AggregateFunction& operator=(AggregateFunction&&) = delete;

  [[nodiscard]] constexpr std::string_view name() const noexcept { return name_; }
  [[nodiscard]] constexpr FunctionArity arity() const noexcept { return arity_; }
  [[nodiscard]] constexpr bool is_deterministic() const noexcept {
    return determinism_ == FunctionDeterminism::Deterministic;
  }
  [[nodiscard]] constexpr bool uses_collation() const noexcept {
    return collation_use_ == FunctionCollationUse::Required;
  }
  [[nodiscard]] constexpr AggregateExtremumKind extremum_kind() const noexcept {
    return extremum_kind_;
  }
  [[nodiscard]] constexpr bool supports_window() const noexcept {
    return kind_ != Kind::Custom || custom_hooks_.value != nullptr;
  }
  [[nodiscard]] constexpr bool has_inverse() const noexcept {
    return kind_ == Kind::Custom && custom_hooks_.inverse != nullptr;
  }
  [[nodiscard]] constexpr bool is_custom() const noexcept { return kind_ == Kind::Custom; }
  [[nodiscard]] constexpr BuiltinAggregateKind builtin_kind() const noexcept {
    switch (kind_) {
      case Kind::Count:
        return BuiltinAggregateKind::Count;
      case Kind::Sum:
        return BuiltinAggregateKind::Sum;
      case Kind::Total:
        return BuiltinAggregateKind::Total;
      case Kind::Average:
        return BuiltinAggregateKind::Average;
      case Kind::Minimum:
        return BuiltinAggregateKind::Minimum;
      case Kind::Maximum:
        return BuiltinAggregateKind::Maximum;
      default:
        return BuiltinAggregateKind::Other;
    }
  }
  [[nodiscard]] bool TryReadFastAccum(const AggregateState& state,
                                      FastAggregateAccum& out) const noexcept {
    if (state.function_ != this || state.finalized_ || state.impl_ != nullptr ||
        state.fast_.approximate) {
      return false;
    }
    out = FastAggregateAccum{
        .count = state.fast_.count,
        .value = state.fast_.value,
        .has_value = state.fast_.has_value,
        .active = state.fast_.active,
    };
    return true;
  }
  [[nodiscard]] bool TryCommitFastAccum(AggregateState& state,
                                        FastAggregateAccum accum) const noexcept {
    if (state.function_ != this || state.finalized_ || state.impl_ != nullptr ||
        state.fast_.approximate) {
      return false;
    }
    state.fast_.count = accum.count;
    state.fast_.value = accum.value;
    state.fast_.has_value = accum.has_value;
    state.fast_.active = accum.active;
    return true;
  }

  [[nodiscard]] AggregateState CreateState() const noexcept;
  [[nodiscard]] bool TryStepCountStarFast(AggregateState& state) const noexcept {
    if (kind_ != Kind::Count || state.function_ != this || state.finalized_ ||
        state.impl_ != nullptr || !arity_.Accepts(0U) ||
        state.fast_.count == std::numeric_limits<std::int64_t>::max()) [[unlikely]] {
      return false;
    }
    state.fast_.active = true;
    ++state.fast_.count;
    return true;
  }
  [[nodiscard]] bool TryFinalizeFast(AggregateState& state, SqlValue& out) const noexcept {
    if (state.function_ != this || state.finalized_ || state.impl_ != nullptr) [[unlikely]] {
      return false;
    }
    const auto fast_real_sum = [&]() noexcept {
      return std::isfinite(state.fast_.real_error) ? (state.fast_.real_sum + state.fast_.real_error)
                                                   : state.fast_.real_sum;
    };
    switch (kind_) {
      case Kind::Count:
        out = SqlValue::Integer(state.fast_.active ? state.fast_.count : 0);
        break;
      case Kind::Sum:
        if (!state.fast_.active || state.fast_.count == 0) {
          out = SqlValue{};
        } else if (state.fast_.approximate) {
          out = SqlValue::Real(fast_real_sum());
        } else {
          out = SqlValue::Integer(state.fast_.value);
        }
        break;
      case Kind::Total:
        if (!state.fast_.active || state.fast_.count == 0) {
          out = SqlValue::Real(0.0);
        } else {
          out = SqlValue::Real(state.fast_.approximate ? fast_real_sum()
                                                       : static_cast<double>(state.fast_.value));
        }
        break;
      case Kind::Average:
        if (!state.fast_.active || state.fast_.count == 0) {
          out = SqlValue{};
        } else {
          const double total_val =
              state.fast_.approximate ? fast_real_sum() : static_cast<double>(state.fast_.value);
          out = SqlValue::Real(total_val / static_cast<double>(state.fast_.count));
        }
        break;
      case Kind::Minimum:
      case Kind::Maximum:
        out = (state.fast_.active && state.fast_.has_value) ? SqlValue::Integer(state.fast_.value)
                                                            : SqlValue{};
        break;
      default:
        return false;
    }
    state.fast_ = AggregateState::FastAccum{};
    state.finalized_ = true;
    return true;
  }
  [[nodiscard]] bool TryStepFast(AggregateState& state, std::span<const SqlValue> arguments,
                                 AggregateStepEffect& effect_out) const noexcept {
    if (state.function_ != this || state.finalized_ || state.impl_ != nullptr ||
        !arity_.Accepts(arguments.size())) {
      return false;
    }
    switch (kind_) {
      case Kind::Count:
        if (!arguments.empty() && arguments.front().type() == SqlValueType::Null) {
          state.fast_.active = true;
          effect_out = AggregateStepEffect::NoRepresentativePreference;
          return true;
        }
        if (state.fast_.count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        state.fast_.active = true;
        ++state.fast_.count;
        effect_out = AggregateStepEffect::NoRepresentativePreference;
        return true;
      case Kind::Sum:
      case Kind::Total:
      case Kind::Average: {
        const SqlValue& arg = arguments.front();
        const SqlValueType arg_type = arg.type();
        if (arg_type == SqlValueType::Null) {
          state.fast_.active = true;
          effect_out = AggregateStepEffect::NoRepresentativePreference;
          return true;
        }
        if (state.fast_.count == std::numeric_limits<std::int64_t>::max()) {
          return false;
        }
        const auto kbn_step = [&](double rhs) noexcept {
          const double sum = state.fast_.real_sum;
          const double next = sum + rhs;
          if (std::fabs(sum) > std::fabs(rhs)) {
            state.fast_.real_error += (sum - next) + rhs;
          } else {
            state.fast_.real_error += (rhs - next) + sum;
          }
          state.fast_.real_sum = next;
        };
        const auto kbn_step_int64 = [&](std::int64_t rhs) noexcept {
          constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
          if (rhs <= -kExactDoubleLimit || rhs >= kExactDoubleLimit) {
            const std::int64_t small = rhs % INT64_C(16384);
            kbn_step(static_cast<double>(rhs - small));
            kbn_step(static_cast<double>(small));
            return;
          }
          kbn_step(static_cast<double>(rhs));
        };
        if (!state.fast_.approximate) {
          if (const auto rhs_opt = arg.integer_value(); rhs_opt.has_value()) {
            const std::int64_t rhs = *rhs_opt;
            const std::int64_t lhs = state.fast_.value;
            if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
                (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
              return false;
            }
            state.fast_.active = true;
            ++state.fast_.count;
            state.fast_.value = lhs + rhs;
            effect_out = AggregateStepEffect::NoRepresentativePreference;
            return true;
          }
          if (const auto rhs_opt = arg.real_value(); rhs_opt.has_value()) {
            constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
            const std::int64_t prev = state.fast_.value;
            if (prev <= -kExactDoubleLimit || prev >= kExactDoubleLimit) {
              const std::int64_t small = prev % INT64_C(16384);
              state.fast_.real_sum = static_cast<double>(prev - small);
              state.fast_.real_error = static_cast<double>(small);
            } else {
              state.fast_.real_sum = static_cast<double>(prev);
              state.fast_.real_error = 0.0;
            }
            state.fast_.approximate = true;
            state.fast_.active = true;
            ++state.fast_.count;
            kbn_step(*rhs_opt);
            effect_out = AggregateStepEffect::NoRepresentativePreference;
            return true;
          }
          return false;
        }
        if (const auto rhs_opt = arg.real_value(); rhs_opt.has_value()) {
          state.fast_.active = true;
          ++state.fast_.count;
          kbn_step(*rhs_opt);
          effect_out = AggregateStepEffect::NoRepresentativePreference;
          return true;
        }
        if (const auto rhs_opt = arg.integer_value(); rhs_opt.has_value()) {
          state.fast_.active = true;
          ++state.fast_.count;
          kbn_step_int64(*rhs_opt);
          effect_out = AggregateStepEffect::NoRepresentativePreference;
          return true;
        }
        return false;
      }
      case Kind::Minimum:
      case Kind::Maximum: {
        const SqlValue& arg = arguments.front();
        const SqlValueType arg_type = arg.type();
        if (arg_type == SqlValueType::Null) {
          state.fast_.active = true;
          effect_out = state.fast_.has_value ? AggregateStepEffect::KeepRepresentative
                                             : AggregateStepEffect::ReplaceRepresentative;
          return true;
        }
        const auto rhs_opt = arg.integer_value();
        if (!rhs_opt.has_value()) {
          return false;
        }
        const std::int64_t rhs = *rhs_opt;
        state.fast_.active = true;
        if (!state.fast_.has_value) {
          state.fast_.has_value = true;
          state.fast_.value = rhs;
          effect_out = AggregateStepEffect::ReplaceRepresentative;
          return true;
        }
        const bool replace =
            (kind_ == Kind::Minimum) ? (rhs < state.fast_.value) : (rhs > state.fast_.value);
        if (replace) {
          state.fast_.value = rhs;
          effect_out = AggregateStepEffect::ReplaceRepresentative;
        } else {
          effect_out = AggregateStepEffect::KeepRepresentative;
        }
        return true;
      }
      default:
        return false;
    }
  }
  [[nodiscard]] Result<AggregateStepEffect> Step(AggregateState& state,
                                                 const AggregateFunctionContext& context,
                                                 std::span<const SqlValue> arguments) const;
  [[nodiscard]] Status Inverse(AggregateState& state, const AggregateFunctionContext& context,
                               std::span<const SqlValue> arguments) const;
  [[nodiscard]] Result<SqlValue> CurrentValue(AggregateState& state) const;
  [[nodiscard]] Result<SqlValue> Finalize(AggregateState& state,
                                          bool* deferred_integer_overflow = nullptr) const;

 private:
  friend const FunctionRegistry& CoreFunctionRegistry() noexcept;

  enum class Kind : std::uint8_t {
    Count,
    Sum,
    Total,
    Average,
    Minimum,
    Maximum,
    GroupConcat,
    JsonGroupArray,
    JsonGroupObject,
    JsonbGroupArray,
    JsonbGroupObject,
    Custom,
  };

  constexpr AggregateFunction(std::string_view name, FunctionArity arity,
                              FunctionDeterminism determinism, FunctionCollationUse collation_use,
                              AggregateExtremumKind extremum_kind, Kind kind) noexcept
      : name_(name),
        arity_(arity),
        determinism_(determinism),
        collation_use_(collation_use),
        extremum_kind_(extremum_kind),
        kind_(kind) {}

  constexpr AggregateFunction(std::string_view name, FunctionArity arity,
                              FunctionDeterminism determinism, CustomAggregateHooks hooks) noexcept
      : name_(name),
        arity_(arity),
        determinism_(determinism),
        collation_use_(FunctionCollationUse::None),
        extremum_kind_(AggregateExtremumKind::None),
        kind_(Kind::Custom),
        custom_hooks_(hooks) {}

  [[nodiscard]] Status ValidateState(const AggregateState& state) const;
  [[nodiscard]] Result<SqlValue> ReadStateValue(AggregateState& state, bool consume,
                                                bool* deferred_integer_overflow) const;

  std::string_view name_;
  FunctionArity arity_;
  FunctionDeterminism determinism_;
  FunctionCollationUse collation_use_;
  AggregateExtremumKind extremum_kind_;
  Kind kind_;
  CustomAggregateHooks custom_hooks_{};
};

class FunctionLookupIndex final {
 public:
  static constexpr std::uint16_t kEmpty = 0xFFFFU;

  FunctionLookupIndex() = default;

  [[nodiscard]] static FunctionLookupIndex BuildScalars(std::span<const ScalarFunction> functions);
  [[nodiscard]] static FunctionLookupIndex BuildAggregates(
      std::span<const AggregateFunction* const> aggregates);

  [[nodiscard]] bool valid() const noexcept { return !heads_.empty(); }
  [[nodiscard]] std::span<const std::uint16_t> heads() const noexcept { return heads_; }
  [[nodiscard]] std::span<const std::uint16_t> next() const noexcept { return next_; }

 private:
  std::vector<std::uint16_t> heads_;
  std::vector<std::uint16_t> next_;
};

struct FunctionCallMatch {
  const ScalarFunction* scalar = nullptr;
  const AggregateFunction* aggregate = nullptr;
};

class FunctionRegistry final {
 public:
  constexpr explicit FunctionRegistry(std::span<const ScalarFunction> functions,
                                      std::span<const AggregateFunction> aggregate_functions = {},
                                      const FunctionLookupIndex* scalar_index = nullptr) noexcept
      : functions_(functions),
        aggregate_functions_(aggregate_functions),
        scalar_index_(scalar_index) {}

  constexpr FunctionRegistry(std::span<const ScalarFunction> functions,
                             std::span<const AggregateFunction* const> aggregate_pointers,
                             const FunctionLookupIndex* scalar_index = nullptr,
                             const FunctionLookupIndex* aggregate_index = nullptr) noexcept
      : functions_(functions),
        aggregate_pointers_(aggregate_pointers),
        scalar_index_(scalar_index),
        aggregate_index_(aggregate_index) {}

  [[nodiscard]] const ScalarFunction* FindScalar(std::string_view name, std::size_t argument_count,
                                                 bool* name_found_out = nullptr) const noexcept;
  [[nodiscard]] const AggregateFunction* FindAggregate(
      std::string_view name, std::size_t argument_count,
      bool* name_found_out = nullptr) const noexcept;
  [[nodiscard]] FunctionCallMatch ResolveCall(std::string_view name,
                                              std::size_t argument_count) const noexcept;
  [[nodiscard]] Result<const ScalarFunction*> Resolve(std::string_view name,
                                                      std::size_t argument_count) const;
  [[nodiscard]] Result<const AggregateFunction*> ResolveAggregate(std::string_view name,
                                                                  std::size_t argument_count) const;
  [[nodiscard]] constexpr std::span<const ScalarFunction> functions() const noexcept {
    return functions_;
  }
  [[nodiscard]] constexpr std::span<const AggregateFunction> aggregate_functions() const noexcept {
    return aggregate_functions_;
  }
  [[nodiscard]] constexpr std::span<const AggregateFunction* const> aggregate_pointers()
      const noexcept {
    return aggregate_pointers_;
  }

 private:
  friend const FunctionRegistry& CoreFunctionRegistry() noexcept;

  struct CoreTag {};
  constexpr FunctionRegistry(CoreTag, std::span<const ScalarFunction> functions,
                             std::span<const AggregateFunction> aggregate_functions) noexcept
      : functions_(functions), aggregate_functions_(aggregate_functions), is_core_(true) {}

  struct LookupKey {
    std::string_view name;
    std::size_t argument_count;
    std::uint32_t hash;
  };

  [[nodiscard]] const ScalarFunction* FindScalarWithHash(LookupKey key,
                                                         bool* name_found_out) const noexcept;
  [[nodiscard]] const AggregateFunction* FindAggregateWithHash(LookupKey key,
                                                               bool* name_found_out) const noexcept;

  std::span<const ScalarFunction> functions_;
  std::span<const AggregateFunction> aggregate_functions_;
  std::span<const AggregateFunction* const> aggregate_pointers_;
  const FunctionLookupIndex* scalar_index_ = nullptr;
  const FunctionLookupIndex* aggregate_index_ = nullptr;
  bool is_core_ = false;
};

[[nodiscard]] const FunctionRegistry& CoreFunctionRegistry() noexcept;

[[nodiscard]] std::span<const char* const> CompiledOptions() noexcept;
[[nodiscard]] const char* CompileOptionGet(int index) noexcept;
[[nodiscard]] bool CompileOptionUsed(std::string_view option_name) noexcept;

[[nodiscard]] bool MatchGlobUtf8Pattern(std::string_view pattern, std::string_view text) noexcept;
[[nodiscard]] bool MatchLikeUtf8Pattern(
    std::string_view pattern, std::string_view text,
    std::optional<std::uint32_t> escape = std::nullopt) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_RUNTIME_FUNCTION_REGISTRY_HPP_
