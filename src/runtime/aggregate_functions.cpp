#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "function_registry_internal.hpp"
#include "json1_internal.hpp"
#include "jsonb_codec.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sql_value_access.hpp"

namespace modern_sqlite {
namespace {

using runtime_detail::BorrowedSqlText;
using runtime_detail::BorrowSqlText;
using runtime_detail::WrongArityError;

struct CountAggregateState {
  std::int64_t count = 0;
};

struct NumericAggregateState {
  double real_sum = 0.0;
  double error = 0.0;
  std::int64_t integer_sum = 0;
  std::int64_t count = 0;
  bool approximate = false;
  bool overflow = false;
};

struct MinMaxAggregateState {
  std::optional<SqlValue> best;
};

struct GroupConcatAggregateState {
  std::string text;
  std::optional<Error> error;
  bool has_value = false;
};

struct CustomAggregateState {
  std::optional<ByteBuffer> storage;
};

using AggregatePayload =
    std::variant<std::monostate, CountAggregateState, NumericAggregateState, MinMaxAggregateState,
                 GroupConcatAggregateState, json1::JsonGroupAggregateState, CustomAggregateState>;

[[nodiscard]] bool AddInt64(std::int64_t left, std::int64_t right, std::int64_t& result) noexcept {
  if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
      (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
    return false;
  }
  result = left + right;
  return true;
}

void KahanBabuskaNeumaierStep(NumericAggregateState& state, double value) noexcept {
  const double sum = state.real_sum;
  const double next = sum + value;
  if (std::fabs(sum) > std::fabs(value)) {
    state.error += (sum - next) + value;
  } else {
    state.error += (value - next) + sum;
  }
  state.real_sum = next;
}

void KahanBabuskaNeumaierStepInt64(NumericAggregateState& state, std::int64_t value) noexcept {
  constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
  if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
    const std::int64_t small = value % INT64_C(16384);
    const std::int64_t large = value - small;
    KahanBabuskaNeumaierStep(state, static_cast<double>(large));
    KahanBabuskaNeumaierStep(state, static_cast<double>(small));
    return;
  }
  KahanBabuskaNeumaierStep(state, static_cast<double>(value));
}

void InitializeKahanBabuskaNeumaier(NumericAggregateState& state, std::int64_t value) noexcept {
  constexpr std::int64_t kExactDoubleLimit = INT64_C(4503599627370496);
  if (value <= -kExactDoubleLimit || value >= kExactDoubleLimit) {
    const std::int64_t small = value % INT64_C(16384);
    state.real_sum = static_cast<double>(value - small);
    state.error = static_cast<double>(small);
    return;
  }
  state.real_sum = static_cast<double>(value);
  state.error = 0.0;
}

[[nodiscard]] Result<AggregateStepEffect> StepCount(CountAggregateState& state,
                                                    std::span<const SqlValue> arguments) {
  if (!arguments.empty() && arguments.front().type() == SqlValueType::Null) {
    return AggregateStepEffect::NoRepresentativePreference;
  }
  if (state.count == std::numeric_limits<std::int64_t>::max()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "count overflow"));
  }
  ++state.count;
  return AggregateStepEffect::NoRepresentativePreference;
}

[[nodiscard]] Result<AggregateStepEffect> StepNumeric(NumericAggregateState& state,
                                                      std::span<const SqlValue> arguments) {
  std::optional<SqlValue> converted;
  const SqlValue& value = SqlValueAccess::NumericOperand(
      arguments.front(), converted, SqlValueAccess::NumericOperandPolicy::Function);
  if (value.type() == SqlValueType::Null) {
    return AggregateStepEffect::NoRepresentativePreference;
  }
  if (state.count == std::numeric_limits<std::int64_t>::max()) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "aggregate count overflow"));
  }
  ++state.count;

  if (!state.approximate) {
    if (value.type() == SqlValueType::Integer) {
      const std::int64_t integer = SqlValueAccess::Integer(value);
      std::int64_t sum = 0;
      if (AddInt64(state.integer_sum, integer, sum)) {
        state.integer_sum = sum;
        return AggregateStepEffect::NoRepresentativePreference;
      }
      state.overflow = true;
      InitializeKahanBabuskaNeumaier(state, state.integer_sum);
      state.approximate = true;
      KahanBabuskaNeumaierStepInt64(state, integer);
      return AggregateStepEffect::NoRepresentativePreference;
    }
    InitializeKahanBabuskaNeumaier(state, state.integer_sum);
    state.approximate = true;
    KahanBabuskaNeumaierStep(state, SqlValueAccess::RealNumber(value));
    return AggregateStepEffect::NoRepresentativePreference;
  }

  if (value.type() == SqlValueType::Integer) {
    KahanBabuskaNeumaierStepInt64(state, SqlValueAccess::Integer(value));
  } else {
    state.overflow = false;
    KahanBabuskaNeumaierStep(state, SqlValueAccess::RealNumber(value));
  }
  return AggregateStepEffect::NoRepresentativePreference;
}

[[nodiscard]] Result<AggregateStepEffect> StepMinMax(MinMaxAggregateState& state,
                                                     const AggregateFunctionContext& context,
                                                     const SqlValue& value, bool select_minimum) {
  if (value.type() == SqlValueType::Null) {
    return state.best.has_value() ? AggregateStepEffect::KeepRepresentative
                                  : AggregateStepEffect::ReplaceRepresentative;
  }
  if (!state.best.has_value()) {
    state.best.emplace(value.Clone());
    return AggregateStepEffect::ReplaceRepresentative;
  }
  const std::weak_ordering ordering = CompareSqlValues(*state.best, value, context.collation());
  const bool replace = select_minimum ? ordering == std::weak_ordering::greater
                                      : ordering == std::weak_ordering::less;
  if (!replace) {
    return AggregateStepEffect::KeepRepresentative;
  }
  SqlValue replacement = value.Clone();
  state.best = std::move(replacement);
  return AggregateStepEffect::ReplaceRepresentative;
}

void LatchAggregateError(GroupConcatAggregateState& state, Error error) noexcept {
  if (!state.error.has_value()) {
    state.error.emplace(std::move(error));
  }
}

void LatchTooLarge(GroupConcatAggregateState& state) noexcept {
  if (state.error.has_value()) {
    return;
  }
  try {
    state.error.emplace(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  } catch (const std::bad_alloc&) {
    state.error.emplace(Error::OutOfMemory());
  } catch (const std::length_error&) {
    state.error.emplace(Error::OutOfMemory());
  }
}

void AppendAggregateText(GroupConcatAggregateState& state, std::string_view text,
                         ByteCount maximum_value_bytes) noexcept {
  if (state.error.has_value()) {
    return;
  }
  const std::size_t maximum = maximum_value_bytes.value();
  if (text.size() > maximum || state.text.size() > maximum - text.size()) {
    LatchTooLarge(state);
    return;
  }
  try {
    state.text.append(text);
  } catch (const std::bad_alloc&) {
    LatchAggregateError(state, Error::OutOfMemory());
  } catch (const std::length_error&) {
    LatchAggregateError(state, Error::OutOfMemory());
  }
}

[[nodiscard]] Result<AggregateStepEffect> StepGroupConcat(GroupConcatAggregateState& state,
                                                          const AggregateFunctionContext& context,
                                                          std::span<const SqlValue> arguments) {
  if (arguments.front().type() == SqlValueType::Null) {
    return AggregateStepEffect::NoRepresentativePreference;
  }
  const bool first = !state.has_value;
  if (arguments.size() == 1U) {
    if (!first) {
      AppendAggregateText(state, ",", context.maximum_value_bytes());
    }
  } else {
    const BorrowedSqlText separator = BorrowSqlText(arguments[1]);
    if (!first) {
      AppendAggregateText(state, separator.bytes(), context.maximum_value_bytes());
    }
  }
  const BorrowedSqlText value = BorrowSqlText(arguments.front());
  AppendAggregateText(state, value.bytes(), context.maximum_value_bytes());
  state.has_value = true;
  return AggregateStepEffect::NoRepresentativePreference;
}

[[nodiscard]] double NumericAggregateResult(const NumericAggregateState& state) noexcept {
  if (!state.approximate) {
    return static_cast<double>(state.integer_sum);
  }
  return std::isfinite(state.error) ? state.real_sum + state.error : state.real_sum;
}

}  // namespace

struct AggregateState::Impl {
  AggregatePayload payload;
};

AggregateState::AggregateState(const AggregateFunction& function) noexcept : function_(&function) {}

AggregateState::AggregateState(AggregateState&& other) noexcept
    : function_(std::exchange(other.function_, nullptr)),
      impl_(std::move(other.impl_)),
      fast_(std::exchange(other.fast_, FastAccum{})),
      finalized_(std::exchange(other.finalized_, false)) {}

AggregateState& AggregateState::operator=(AggregateState&& other) noexcept {
  if (this != &other) {
    function_ = std::exchange(other.function_, nullptr);
    impl_ = std::move(other.impl_);
    fast_ = std::exchange(other.fast_, FastAccum{});
    finalized_ = std::exchange(other.finalized_, false);
  }
  return *this;
}

AggregateState::~AggregateState() = default;

bool AggregateState::valid() const noexcept { return function_ != nullptr; }

bool AggregateState::initialized() const noexcept {
  return valid() && (impl_ != nullptr || fast_.active);
}

bool AggregateState::finalized() const noexcept { return valid() && finalized_; }

void AggregateState::Reset() noexcept {
  impl_.reset();
  fast_ = FastAccum{};
  finalized_ = false;
}

std::unique_ptr<AggregateFunction> AggregateFunction::CreateCustom(std::string_view name,
                                                                   FunctionArity arity,
                                                                   FunctionDeterminism determinism,
                                                                   CustomAggregateHooks hooks) {
  return std::unique_ptr<AggregateFunction>{new AggregateFunction{name, arity, determinism, hooks}};
}

AggregateState AggregateFunction::CreateState() const noexcept { return AggregateState{*this}; }

Status AggregateFunction::ValidateState(const AggregateState& state) const {
  if (!state.valid()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "aggregate state is invalid"));
  }
  if (state.function_ != this) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "aggregate state belongs to another function"));
  }
  if (state.finalized_) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "aggregate state is finalized"));
  }
  return {};
}

Result<SqlValue> AggregateFunction::ReadStateValue(AggregateState& state, bool consume,
                                                   bool* deferred_integer_overflow) const {
  if (state.impl_ == nullptr) {
    if (state.fast_.active) {
      const auto fast_real_total = [&]() noexcept {
        return state.fast_.approximate ? (std::isfinite(state.fast_.real_error)
                                              ? state.fast_.real_sum + state.fast_.real_error
                                              : state.fast_.real_sum)
                                       : static_cast<double>(state.fast_.value);
      };
      switch (kind_) {
        case Kind::Count:
          return SqlValue::Integer(state.fast_.count);
        case Kind::Sum:
          if (state.fast_.count == 0) {
            return SqlValue{};
          }
          if (state.fast_.approximate) {
            return SqlValue::Real(fast_real_total());
          }
          return SqlValue::Integer(state.fast_.value);
        case Kind::Total:
          return SqlValue::Real(state.fast_.count == 0 ? 0.0 : fast_real_total());
        case Kind::Average:
          if (state.fast_.count == 0) {
            return SqlValue{};
          }
          return SqlValue::Real(fast_real_total() / static_cast<double>(state.fast_.count));
        case Kind::Minimum:
        case Kind::Maximum:
          return state.fast_.has_value ? SqlValue::Integer(state.fast_.value) : SqlValue{};
        default:
          return SqlValue{};
      }
    }
    if (kind_ == Kind::Count) {
      return SqlValue::Integer(0);
    }
    if (kind_ == Kind::Total) {
      return SqlValue::Real(0.0);
    }
    if (kind_ == Kind::JsonGroupArray || kind_ == Kind::JsonGroupObject) {
      return json1::MakeJsonTextValue(kind_ == Kind::JsonGroupObject ? "{}" : "[]");
    }
    if (kind_ == Kind::JsonbGroupArray || kind_ == Kind::JsonbGroupObject) {
      const std::array<std::byte, 1> header{
          std::byte{kind_ == Kind::JsonbGroupObject ? json1::kJsonbObject : json1::kJsonbArray}};
      return SqlValue::Blob(ByteBuffer::CopyOf(header));
    }
    if (kind_ == Kind::Custom) {
      if (consume && custom_hooks_.finalize != nullptr) {
        std::optional<ByteBuffer> empty_storage;
        return custom_hooks_.finalize(empty_storage, custom_hooks_.user_data);
      }
      if (!consume && custom_hooks_.value != nullptr) {
        state.impl_ = std::make_unique<AggregateState::Impl>();
        auto& payload = state.impl_->payload.emplace<CustomAggregateState>();
        return custom_hooks_.value(payload.storage, custom_hooks_.user_data);
      }
    }
    return SqlValue{};
  }

  switch (kind_) {
    case Kind::Count: {
      const auto* payload = std::get_if<CountAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      return SqlValue::Integer(payload->count);
    }
    case Kind::Sum:
    case Kind::Total:
    case Kind::Average: {
      const auto* payload = std::get_if<NumericAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      if (payload->count == 0 && (kind_ == Kind::Sum || kind_ == Kind::Average)) {
        return SqlValue{};
      }
      if (kind_ == Kind::Sum && payload->approximate && payload->overflow) {
        if (deferred_integer_overflow != nullptr) {
          *deferred_integer_overflow = true;
          return SqlValue{};
        }
        return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
      }
      if (kind_ == Kind::Sum && !payload->approximate) {
        return SqlValue::Integer(payload->integer_sum);
      }
      double numeric = NumericAggregateResult(*payload);
      if (kind_ == Kind::Average) {
        numeric /= static_cast<double>(payload->count);
      }
      return SqlValue::Real(numeric);
    }
    case Kind::Minimum:
    case Kind::Maximum: {
      auto* payload = std::get_if<MinMaxAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      if (payload->best.has_value()) {
        return consume ? std::move(*payload->best) : payload->best->Clone();
      }
      return SqlValue{};
    }
    case Kind::GroupConcat: {
      auto* payload = std::get_if<GroupConcatAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      if (payload->error.has_value()) {
        return consume ? std::unexpected(std::move(*payload->error))
                       : std::unexpected(*payload->error);
      }
      if (payload->has_value) {
        return consume ? SqlValue::Text(std::move(payload->text)) : SqlValue::Text(payload->text);
      }
      return SqlValue{};
    }
    case Kind::JsonGroupArray:
    case Kind::JsonGroupObject: {
      const auto* payload = std::get_if<json1::JsonGroupAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      return json1::ValueJsonGroupAggregate(*payload, kind_ == Kind::JsonGroupObject);
    }
    case Kind::JsonbGroupArray:
    case Kind::JsonbGroupObject: {
      const auto* payload = std::get_if<json1::JsonGroupAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      return json1::ValueJsonbGroupAggregate(*payload, kind_ == Kind::JsonbGroupObject);
    }
    case Kind::Custom: {
      auto* payload = std::get_if<CustomAggregateState>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      const auto hook = consume ? custom_hooks_.finalize : custom_hooks_.value;
      if (hook != nullptr) {
        return hook(payload->storage, custom_hooks_.user_data);
      }
      return SqlValue{};
    }
  }
  return SqlValue{};
}

Result<AggregateStepEffect> AggregateFunction::Step(AggregateState& state,
                                                    const AggregateFunctionContext& context,
                                                    std::span<const SqlValue> arguments) const {
  try {
    if (auto valid = ValidateState(state); !valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    if (!arity_.Accepts(arguments.size())) {
      return std::unexpected(WrongArityError(name_));
    }
    if (kind_ == Kind::GroupConcat && arguments.front().type() == SqlValueType::Null) {
      return AggregateStepEffect::NoRepresentativePreference;
    }

    const auto ensure_state = [&state]<typename State>() -> Result<State*> {
      if (state.impl_ == nullptr) {
        auto impl = std::make_unique<AggregateState::Impl>();
        impl->payload.template emplace<State>();
        if (state.fast_.active) {
          if constexpr (std::is_same_v<State, CountAggregateState>) {
            std::get<CountAggregateState>(impl->payload).count = state.fast_.count;
          } else if constexpr (std::is_same_v<State, NumericAggregateState>) {
            auto& num = std::get<NumericAggregateState>(impl->payload);
            num.integer_sum = state.fast_.value;
            num.real_sum = state.fast_.real_sum;
            num.error = state.fast_.real_error;
            num.approximate = state.fast_.approximate;
            num.count = state.fast_.count;
          } else if constexpr (std::is_same_v<State, MinMaxAggregateState>) {
            if (state.fast_.has_value) {
              std::get<MinMaxAggregateState>(impl->payload)
                  .best.emplace(SqlValue::Integer(state.fast_.value));
            }
          }
          state.fast_ = AggregateState::FastAccum{};
        }
        state.impl_ = std::move(impl);
      }
      auto* const payload = std::get_if<State>(&state.impl_->payload);
      if (payload == nullptr) {
        return std::unexpected(
            Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
      }
      return payload;
    };

    switch (kind_) {
      case Kind::Count: {
        auto payload = ensure_state.template operator()<CountAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        return StepCount(**payload, arguments);
      }
      case Kind::Sum:
      case Kind::Total:
      case Kind::Average: {
        auto payload = ensure_state.template operator()<NumericAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        return StepNumeric(**payload, arguments);
      }
      case Kind::Minimum:
      case Kind::Maximum: {
        auto payload = ensure_state.template operator()<MinMaxAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        return StepMinMax(**payload, context, arguments.front(), kind_ == Kind::Minimum);
      }
      case Kind::GroupConcat: {
        auto payload = ensure_state.template operator()<GroupConcatAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        return StepGroupConcat(**payload, context, arguments);
      }
      case Kind::JsonGroupArray:
      case Kind::JsonGroupObject: {
        auto payload = ensure_state.template operator()<json1::JsonGroupAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        const Status st = kind_ == Kind::JsonGroupObject
                              ? json1::StepJsonGroupObject(**payload, context, arguments)
                              : json1::StepJsonGroupArray(**payload, context, arguments);
        if (!st.has_value()) {
          return std::unexpected(st.error());
        }
        return AggregateStepEffect::NoRepresentativePreference;
      }
      case Kind::JsonbGroupArray:
      case Kind::JsonbGroupObject: {
        auto payload = ensure_state.template operator()<json1::JsonGroupAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        const Status st = kind_ == Kind::JsonbGroupObject
                              ? json1::StepJsonbGroupObject(**payload, context, arguments)
                              : json1::StepJsonbGroupArray(**payload, context, arguments);
        if (!st.has_value()) {
          return std::unexpected(st.error());
        }
        return AggregateStepEffect::NoRepresentativePreference;
      }
      case Kind::Custom: {
        if (custom_hooks_.step == nullptr) {
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "custom aggregate has no step callback"));
        }
        auto payload = ensure_state.template operator()<CustomAggregateState>();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        if (auto st = custom_hooks_.step((*payload)->storage, context, arguments,
                                         custom_hooks_.user_data);
            !st.has_value()) {
          return std::unexpected(std::move(st.error()));
        }
        return AggregateStepEffect::NoRepresentativePreference;
      }
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
  return std::unexpected(Error::Create(ErrorCode::Internal, "aggregate function kind is invalid"));
}

Result<SqlValue> AggregateFunction::Finalize(AggregateState& state,
                                             bool* deferred_integer_overflow) const {
  try {
    if (auto valid = ValidateState(state); !valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }

  try {
    Result<SqlValue> result = ReadStateValue(state, true, deferred_integer_overflow);
    state.impl_.reset();
    state.fast_ = AggregateState::FastAccum{};
    state.finalized_ = true;
    return result;
  } catch (const std::bad_alloc&) {
    state.impl_.reset();
    state.fast_ = AggregateState::FastAccum{};
    state.finalized_ = true;
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    state.impl_.reset();
    state.fast_ = AggregateState::FastAccum{};
    state.finalized_ = true;
    return std::unexpected(Error::OutOfMemory());
  }
}

Status AggregateFunction::Inverse(AggregateState& state, const AggregateFunctionContext& context,
                                  std::span<const SqlValue> arguments) const {
  try {
    if (auto valid = ValidateState(state); !valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    if (!arity_.Accepts(arguments.size())) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "wrong number of arguments to function"));
    }
    if (kind_ != Kind::Custom || custom_hooks_.inverse == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "aggregate function has no inverse callback"));
    }
    if (state.impl_ == nullptr) {
      state.impl_ = std::make_unique<AggregateState::Impl>();
      state.impl_->payload.emplace<CustomAggregateState>();
    }
    auto* payload = std::get_if<CustomAggregateState>(&state.impl_->payload);
    if (payload == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
    }
    return custom_hooks_.inverse(payload->storage, context, arguments, custom_hooks_.user_data);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<SqlValue> AggregateFunction::CurrentValue(AggregateState& state) const {
  try {
    if (auto valid = ValidateState(state); !valid.has_value()) {
      return std::unexpected(std::move(valid.error()));
    }
    return ReadStateValue(state, false, nullptr);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
