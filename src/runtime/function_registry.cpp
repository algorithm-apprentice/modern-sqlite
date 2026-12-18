#include "modern_sqlite/runtime/function_registry.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "datetime_internal.hpp"
#include "fts5_vtab.hpp"
#include "json1_internal.hpp"
#include "jsonb_codec.hpp"
#include "like_match.hpp"
#include "math_string_functions.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/instrumentation/counters.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"
#include "printf_internal.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

#ifndef MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
#define MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE 0
#endif

#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE != 0 && MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE != 1
#error "MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE must be 0 or 1"
#endif

namespace modern_sqlite {
namespace {

[[nodiscard]] std::string FunctionErrorMessage(std::string_view prefix, std::string_view name,
                                               std::string_view suffix = {}) {
  std::string message;
  message.reserve(prefix.size() + name.size() + suffix.size());
  message.append(prefix);
  message.append(name);
  message.append(suffix);
  return message;
}

[[nodiscard]] bool FunctionNamesEqual(std::string_view left, std::string_view right) noexcept {
  const std::size_t n = left.size();
  if (n != right.size()) {
    return false;
  }
  const char* const lp = left.data();
  const char* const rp = right.data();
  for (std::size_t i = 0U; i < n; ++i) {
    if (SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(lp[i]))) !=
        SqliteToLower(static_cast<std::uint8_t>(static_cast<unsigned char>(rp[i])))) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::int64_t RequiredInteger(const SqlValue& value) noexcept {
  const std::optional<std::int64_t> integer = value.integer_value();
  if (!integer.has_value()) {
    std::terminate();
  }
  return *integer;
}

[[nodiscard]] double RequiredReal(const SqlValue& value) noexcept {
  const std::optional<double> real = value.real_value();
  if (!real.has_value()) {
    std::terminate();
  }
  return *real;
}

[[nodiscard]] std::string_view RequiredText(const SqlValue& value) noexcept {
  const std::optional<Utf8View> text = value.text_value();
  if (!text.has_value()) {
    std::terminate();
  }
  return text->bytes();
}

[[nodiscard]] ByteView RequiredBlob(const SqlValue& value) noexcept {
  const std::optional<ByteView> blob = value.blob_value();
  if (!blob.has_value()) {
    std::terminate();
  }
  return *blob;
}

[[nodiscard]] Result<SqlValue> LengthResult(std::size_t length) {
  constexpr auto kMaximumLength =
      static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max());
  if (length > kMaximumLength) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  return SqlValue::Integer(static_cast<std::int64_t>(length));
}

[[nodiscard]] std::size_t CountSqliteUtf8Characters(std::string_view text) noexcept {
  std::size_t offset = 0;
  std::size_t count = 0;
  while (offset < text.size()) {
    const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
    if (first == 0U) {
      break;
    }
    ++offset;
    ++count;
    if (first >= 0x80U) {
      while (offset < text.size()) {
        const auto continuation =
            static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
        if ((continuation & 0xc0U) != 0x80U) {
          break;
        }
        ++offset;
      }
    }
  }
  return count;
}

[[nodiscard]] std::string TextRepresentation(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return {};
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return std::string{RequiredText(text)};
    }
    case SqlValueType::Text:
      return std::string{RequiredText(value)};
    case SqlValueType::Blob:
      return std::string{AsStringView(RequiredBlob(value))};
  }
  std::terminate();
}

struct AggregateTextRepresentation {
  const SqlValue* borrowed = nullptr;
  std::optional<std::string> owned;

  [[nodiscard]] std::string_view bytes() const noexcept {
    if (owned.has_value()) {
      return *owned;
    }
    if (borrowed == nullptr || borrowed->type() == SqlValueType::Null) {
      return {};
    }
    if (borrowed->type() == SqlValueType::Text) {
      return RequiredText(*borrowed);
    }
    if (borrowed->type() == SqlValueType::Blob) {
      return AsStringView(RequiredBlob(*borrowed));
    }
    std::terminate();
  }
};

[[nodiscard]] AggregateTextRepresentation AggregateText(const SqlValue& value) {
  if (value.type() == SqlValueType::Text || value.type() == SqlValueType::Blob ||
      value.type() == SqlValueType::Null) {
    return AggregateTextRepresentation{
        .borrowed = &value,
        .owned = std::nullopt,
    };
  }
  return AggregateTextRepresentation{
      .borrowed = nullptr,
      .owned = TextRepresentation(value),
  };
}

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
      const std::int64_t integer = RequiredInteger(value);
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
    KahanBabuskaNeumaierStepInt64(state, RequiredInteger(value));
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
    const AggregateTextRepresentation separator = AggregateText(arguments[1]);
    if (!first) {
      AppendAggregateText(state, separator.bytes(), context.maximum_value_bytes());
    }
  }

  const AggregateTextRepresentation value = AggregateText(arguments.front());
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

[[nodiscard]] Result<SqlValue> TypeofResult(SqlValueType type) {
  std::string_view type_name;
  switch (type) {
    case SqlValueType::Null:
      type_name = "null";
      break;
    case SqlValueType::Integer:
      type_name = "integer";
      break;
    case SqlValueType::Real:
      type_name = "real";
      break;
    case SqlValueType::Text:
      type_name = "text";
      break;
    case SqlValueType::Blob:
      type_name = "blob";
      break;
  }
  return SqlValue::Text(std::string{type_name});
}

[[nodiscard]] Result<SqlValue> TypeofFunction(const ScalarFunctionContext&,
                                              std::span<const SqlValue> arguments) {
  return TypeofResult(arguments.front().type());
}

[[nodiscard]] Result<SqlValue> LengthFunction(const ScalarFunctionContext&,
                                              std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments.front();
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue{};
    case SqlValueType::Blob:
      return LengthResult(RequiredBlob(value).size());
    case SqlValueType::Text:
      return LengthResult(CountSqliteUtf8Characters(RequiredText(value)));
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return LengthResult(RequiredText(text).size());
    }
  }
  std::terminate();
}

[[nodiscard]] Result<SqlValue> AbsFunction(const ScalarFunctionContext&,
                                           std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments.front();
  if (value.type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (value.type() == SqlValueType::Integer) {
    const std::int64_t integer = RequiredInteger(value);
    if (integer == std::numeric_limits<std::int64_t>::min()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
    }
    return SqlValue::Integer(integer < 0 ? -integer : integer);
  }

  const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::RealNumber(value));
  const std::uint64_t mag = bits & 0x7fffffffffffffffULL;
  return SqlValue::Real(std::bit_cast<double>(mag != 0ULL ? mag : bits));
}

[[nodiscard]] Result<SqlValue> ConvertAsciiCase(std::span<const SqlValue> arguments,
                                                bool uppercase) {
  if (arguments.front().type() == SqlValueType::Null) {
    return SqlValue{};
  }

  std::string text = TextRepresentation(arguments.front());
  for (char& character : text) {
    const auto byte = static_cast<std::uint8_t>(static_cast<unsigned char>(character));
    character = static_cast<char>(uppercase ? SqliteToUpper(byte) : SqliteToLower(byte));
  }
  return SqlValue::Text(std::move(text));
}

[[nodiscard]] Result<SqlValue> LowerFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  return ConvertAsciiCase(arguments, false);
}

[[nodiscard]] Result<SqlValue> UpperFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  return ConvertAsciiCase(arguments, true);
}

[[nodiscard]] Result<SqlValue> SignFunction(const ScalarFunctionContext&,
                                            std::span<const SqlValue> arguments) {
  std::optional<SqlValue> converted;
  const SqlValue& numeric = SqlValueAccess::NumericOperand(
      arguments.front(), converted, SqlValueAccess::NumericOperandPolicy::Function);
  if (numeric.type() == SqlValueType::Integer) {
    const std::int64_t integer = RequiredInteger(numeric);
    return SqlValue::Integer(integer < 0 ? -1 : integer > 0 ? 1 : 0);
  }
  if (numeric.type() == SqlValueType::Real) {
    const double real = RequiredReal(numeric);
    return SqlValue::Integer(real < 0.0 ? -1 : real > 0.0 ? 1 : 0);
  }
  return SqlValue{};
}

[[nodiscard]] Result<SqlValue> NullifFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments) {
  if (CompareSqlValues(arguments[0], arguments[1], context.collation()) ==
      std::weak_ordering::equivalent) {
    return SqlValue{};
  }
  return arguments[0].Clone();
}

[[nodiscard]] Result<SqlValue> MinMaxFunction(const ScalarFunctionContext& context,
                                              std::span<const SqlValue> arguments,
                                              bool select_minimum) {
  std::size_t best = 0;
  if (arguments.front().type() == SqlValueType::Null) {
    return SqlValue{};
  }
  for (std::size_t index = 1; index < arguments.size(); ++index) {
    if (arguments[index].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::weak_ordering ordering =
        CompareSqlValues(arguments[best], arguments[index], context.collation());
    const bool select_candidate = select_minimum ? ordering != std::weak_ordering::less
                                                 : ordering == std::weak_ordering::less;
    if (select_candidate) {
      best = index;
    }
  }
  return arguments[best].Clone();
}

[[nodiscard]] Result<SqlValue> MinFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments) {
  return MinMaxFunction(context, arguments, true);
}

[[nodiscard]] Result<SqlValue> MaxFunction(const ScalarFunctionContext& context,
                                           std::span<const SqlValue> arguments) {
  return MinMaxFunction(context, arguments, false);
}

constexpr std::size_t kDefaultMaximumScalarBytes = 1'000'000'000U;

[[nodiscard]] std::string_view TruncateAtNul(std::string_view text) noexcept {
  if (const std::size_t nul = text.find('\0'); nul != std::string_view::npos) {
    text.remove_suffix(text.size() - nul);
  }
  return text;
}

[[nodiscard]] std::int64_t ArgumentAsInteger(const SqlValue& value) noexcept {
  if (value.type() == SqlValueType::Integer) {
    return RequiredInteger(value);
  }
  if (value.type() == SqlValueType::Null) {
    return 0;
  }
  return CoerceIntegerForBitwise(value);
}

[[nodiscard]] std::size_t AdvanceUtf8Character(std::string_view text, std::size_t offset) noexcept {
  if (offset >= text.size()) {
    return text.size();
  }
  const auto first = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
  ++offset;
  if (first >= 0x80U) {
    while (offset < text.size()) {
      const auto continuation = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
      if ((continuation & 0xc0U) != 0x80U) {
        break;
      }
      ++offset;
    }
  }
  return offset;
}

struct DecodedUtf8Codepoint {
  std::uint32_t codepoint = 0;
  std::size_t byte_length = 1;
  bool valid = false;
};

[[nodiscard]] DecodedUtf8Codepoint DecodeNextUtf8(std::string_view text,
                                                  std::size_t offset) noexcept {
  const auto b0 = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset]));
  if (b0 < 0x80U) {
    return DecodedUtf8Codepoint{.codepoint = b0, .byte_length = 1U, .valid = true};
  }
  std::uint32_t cp = 0;
  std::size_t len = 1U;
  std::uint32_t min_cp = 0;
  if ((b0 & 0xE0U) == 0xC0U) {
    cp = b0 & 0x1FU;
    len = 2U;
    min_cp = 0x80U;
  } else if ((b0 & 0xF0U) == 0xE0U) {
    cp = b0 & 0x0FU;
    len = 3U;
    min_cp = 0x800U;
  } else if ((b0 & 0xF8U) == 0xF0U) {
    cp = b0 & 0x07U;
    len = 4U;
    min_cp = 0x10000U;
  } else {
    return DecodedUtf8Codepoint{.codepoint = b0, .byte_length = 1U, .valid = false};
  }
  if (offset + len > text.size()) {
    return DecodedUtf8Codepoint{.codepoint = b0, .byte_length = 1U, .valid = false};
  }
  for (std::size_t i = 1U; i < len; ++i) {
    const auto bx = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset + i]));
    if ((bx & 0xC0U) != 0x80U) {
      return DecodedUtf8Codepoint{.codepoint = b0, .byte_length = 1U, .valid = false};
    }
    cp = (cp << 6U) | (bx & 0x3FU);
  }
  if (cp < min_cp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
    return DecodedUtf8Codepoint{.codepoint = b0, .byte_length = 1U, .valid = false};
  }
  return DecodedUtf8Codepoint{.codepoint = cp, .byte_length = len, .valid = true};
}

struct SubstrSliceArgs {
  std::size_t total_units = 0;
  std::int64_t start = 0;
  std::optional<std::int64_t> length{};
};

[[nodiscard]] std::pair<std::size_t, std::size_t> ComputeSubstrSlice(
    SubstrSliceArgs args) noexcept {
  const auto total = static_cast<std::int64_t>(args.total_units);
  const auto clamp_pos = [total, total_units =
                                     args.total_units](std::int64_t pos) noexcept -> std::size_t {
    if (pos <= 0) {
      return 0;
    }
    if (pos >= total) {
      return total_units;
    }
    return static_cast<std::size_t>(pos);
  };

  const auto saturating_add = [](std::int64_t a, std::int64_t b) noexcept -> std::int64_t {
    if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) {
      return std::numeric_limits<std::int64_t>::max();
    }
    if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) {
      return std::numeric_limits<std::int64_t>::min();
    }
    return a + b;
  };

  std::int64_t anchor = 0;
  if (args.start < 0) {
    anchor = saturating_add(total, args.start);
  } else if (args.start > 0) {
    anchor = args.start - 1;
  } else {
    anchor = -1;
  }

  std::int64_t begin = 0;
  std::int64_t end = 0;
  if (args.length.has_value() && *args.length < 0) {
    end = anchor;
    begin = saturating_add(end, *args.length);
  } else {
    begin = anchor;
    end = args.length.has_value() ? saturating_add(begin, *args.length) : total;
  }

  const std::size_t clamped_begin = clamp_pos(begin);
  const std::size_t clamped_end = std::max(clamped_begin, clamp_pos(end));
  return {clamped_begin, clamped_end};
}

[[nodiscard]] Result<SqlValue> SubstrFunction(const ScalarFunctionContext&,
                                              std::span<const SqlValue> arguments) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  const std::int64_t start = ArgumentAsInteger(arguments[1]);
  const std::optional<std::int64_t> length =
      arguments.size() == 3U ? std::optional<std::int64_t>{ArgumentAsInteger(arguments[2])}
                             : std::nullopt;

  if (arguments[0].type() == SqlValueType::Blob) {
    const ByteView bytes = RequiredBlob(arguments[0]);
    const auto [begin, end] = ComputeSubstrSlice(
        SubstrSliceArgs{.total_units = bytes.size(), .start = start, .length = length});
    return SqlValue::Blob(ByteBuffer::CopyOf(bytes.subspan(begin, end - begin)));
  }

  const AggregateTextRepresentation borrowed = AggregateText(arguments[0]);
  const std::string_view text = TruncateAtNul(borrowed.bytes());
  if (start >= 1 && (!length.has_value() || *length >= 0)) {
    const auto skip = static_cast<std::uint64_t>(start - 1);
    if (skip >= text.size()) {
      return SqlValue::Text(std::string{});
    }
    std::size_t offset = 0;
    for (std::uint64_t i = 0; i < skip && offset < text.size(); ++i) {
      offset = AdvanceUtf8Character(text, offset);
    }
    const std::size_t begin_byte = offset;
    if (!length.has_value()) {
      return SqlValue::Text(std::string{text.substr(begin_byte)});
    }
    const auto take = static_cast<std::uint64_t>(*length);
    for (std::uint64_t i = 0; i < take && offset < text.size(); ++i) {
      offset = AdvanceUtf8Character(text, offset);
    }
    return SqlValue::Text(std::string{text.substr(begin_byte, offset - begin_byte)});
  }
  const std::size_t char_count = CountSqliteUtf8Characters(text);
  const auto [begin_char, end_char] = ComputeSubstrSlice(
      SubstrSliceArgs{.total_units = char_count, .start = start, .length = length});
  std::size_t offset = 0;
  std::size_t index = 0;
  while (index < begin_char && offset < text.size()) {
    offset = AdvanceUtf8Character(text, offset);
    ++index;
  }
  const std::size_t begin_byte = offset;
  while (index < end_char && offset < text.size()) {
    offset = AdvanceUtf8Character(text, offset);
    ++index;
  }
  return SqlValue::Text(std::string{text.substr(begin_byte, offset - begin_byte)});
}

[[nodiscard]] Result<SqlValue> TrimImpl(std::span<const SqlValue> arguments, bool trim_left,
                                        bool trim_right) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  const AggregateTextRepresentation borrowed_input = AggregateText(arguments[0]);
  const std::string_view view = borrowed_input.bytes();
  std::optional<AggregateTextRepresentation> borrowed_chars;
  std::string_view chars = " ";
  if (arguments.size() == 2U) {
    borrowed_chars.emplace(AggregateText(arguments[1]));
    chars = TruncateAtNul(borrowed_chars->bytes());
  }
  if (view.empty() || chars.empty()) {
    return SqlValue::Text(std::string{view});
  }

  std::vector<std::string_view> trim_units;
  for (std::size_t offset = 0; offset < chars.size();) {
    const std::size_t next = AdvanceUtf8Character(chars, offset);
    trim_units.emplace_back(chars.data() + offset, next - offset);
    offset = next;
  }

  const auto is_trimmed = [&trim_units](std::string_view unit) noexcept -> bool {
    return std::ranges::any_of(
        trim_units, [unit](std::string_view candidate) noexcept { return candidate == unit; });
  };

  std::size_t begin_byte = 0;
  if (trim_left) {
    while (begin_byte < view.size()) {
      const std::size_t next = AdvanceUtf8Character(view, begin_byte);
      if (!is_trimmed(view.substr(begin_byte, next - begin_byte))) {
        break;
      }
      begin_byte = next;
    }
  }

  std::size_t end_byte = view.size();
  if (trim_right) {
    std::size_t last_kept_end = begin_byte;
    std::size_t cursor = begin_byte;
    while (cursor < view.size()) {
      const std::size_t next = AdvanceUtf8Character(view, cursor);
      if (!is_trimmed(view.substr(cursor, next - cursor))) {
        last_kept_end = next;
      }
      cursor = next;
    }
    end_byte = last_kept_end;
  }

  return SqlValue::Text(std::string{view.substr(begin_byte, end_byte - begin_byte)});
}

[[nodiscard]] Result<SqlValue> TrimFunction(const ScalarFunctionContext&,
                                            std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, true, true);
}

[[nodiscard]] Result<SqlValue> LtrimFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, true, false);
}

[[nodiscard]] Result<SqlValue> RtrimFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, false, true);
}

[[nodiscard]] Result<SqlValue> ReplaceFunction(const ScalarFunctionContext&,
                                               std::span<const SqlValue> arguments) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  const std::string source = TextRepresentation(arguments[0]);
  const std::string pattern = TextRepresentation(arguments[1]);
  const std::string replacement = TextRepresentation(arguments[2]);
  if (pattern.empty() || pattern[0] == '\0' || source.empty()) {
    return SqlValue::Text(source);
  }

  std::string output;
  output.reserve(source.size());
  std::size_t position = 0;
  while (position < source.size()) {
    const std::size_t found = source.find(pattern, position);
    if (found == std::string::npos) {
      const std::size_t tail = source.size() - position;
      if (tail > kDefaultMaximumScalarBytes - output.size()) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      output.append(source, position, tail);
      break;
    }
    const std::size_t prefix = found - position;
    if (prefix > kDefaultMaximumScalarBytes - output.size() ||
        replacement.size() > kDefaultMaximumScalarBytes - output.size() - prefix) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    output.append(source, position, prefix);
    output.append(replacement);
    position = found + pattern.size();
  }
  return SqlValue::Text(std::move(output));
}

[[nodiscard]] Result<SqlValue> InstrFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob && arguments[1].type() == SqlValueType::Blob) {
    const std::string_view haystack = AsStringView(RequiredBlob(arguments[0]));
    const std::string_view needle = AsStringView(RequiredBlob(arguments[1]));
    if (needle.empty()) {
      return SqlValue::Integer(1);
    }
    const std::size_t found = haystack.find(needle);
    if (found == std::string_view::npos) {
      return SqlValue::Integer(0);
    }
    return SqlValue::Integer(static_cast<std::int64_t>(found) + 1);
  }

  const AggregateTextRepresentation borrowed_haystack = AggregateText(arguments[0]);
  const AggregateTextRepresentation borrowed_needle = AggregateText(arguments[1]);
  const std::string_view haystack = borrowed_haystack.bytes();
  const std::string_view needle = borrowed_needle.bytes();
  if (needle.empty()) {
    return SqlValue::Integer(1);
  }
  std::int64_t char_index = 1;
  std::size_t offset = 0;
  while (offset < haystack.size()) {
    const std::size_t found = haystack.find(needle, offset);
    if (found == std::string_view::npos) {
      return SqlValue::Integer(0);
    }
    while (offset < found) {
      offset = AdvanceUtf8Character(haystack, offset);
      ++char_index;
    }
    if (offset == found) {
      return SqlValue::Integer(char_index);
    }
  }
  return SqlValue::Integer(0);
}

[[nodiscard]] Result<SqlValue> RoundFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  int digits = 0;
  if (arguments.size() == 2U) {
    if (arguments[1].type() == SqlValueType::Null) {
      return SqlValue{};
    }
    const std::int64_t raw_digits = ArgumentAsInteger(arguments[1]);
    if (raw_digits > 30) {
      digits = 30;
    } else if (raw_digits > 0) {
      digits = static_cast<int>(raw_digits);
    }
  }

  const double value = SqlValueAccess::RealNumber(arguments[0]);
  return SqlValue::Real(
      internal::RoundSqliteReal(internal::SqliteRoundArgs{.value = value, .digits = digits}));
}

[[nodiscard]] std::string EncodeUpperHex(std::string_view bytes) {
  constexpr std::string_view kHexDigits = "0123456789ABCDEF";
  std::string output;
  output.resize(bytes.size() * 2U);
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto byte = static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[index]));
    output[index * 2U] = kHexDigits[byte >> 4U];
    output[index * 2U + 1U] = kHexDigits[byte & 0x0FU];
  }
  return output;
}

[[nodiscard]] Result<SqlValue> HexFunction(const ScalarFunctionContext&,
                                           std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  if (value.type() == SqlValueType::Null) {
    return SqlValue::Text(std::string{});
  }
  if (value.type() == SqlValueType::Blob) {
    const ByteView bytes = RequiredBlob(value);
    if (bytes.size() > kDefaultMaximumScalarBytes / 2U) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    return SqlValue::Text(EncodeUpperHex(AsStringView(bytes)));
  }
  const AggregateTextRepresentation borrowed = AggregateText(value);
  const std::string_view text = borrowed.bytes();
  if (text.size() > kDefaultMaximumScalarBytes / 2U) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  return SqlValue::Text(EncodeUpperHex(text));
}

[[nodiscard]] Result<SqlValue> QuoteFunction(const ScalarFunctionContext&,
                                             std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue::Text(std::string{"NULL"});
    case SqlValueType::Integer:
      return SqlValue::Text(TextRepresentation(value));
    case SqlValueType::Real: {
      const double real = RequiredReal(value);
      if (std::isinf(real)) {
        return SqlValue::Text(std::string{real < 0.0 ? "-9.0e+999" : "9.0e+999"});
      }
      if (std::isnan(real)) {
        return SqlValue::Text(std::string{"NULL"});
      }
      return SqlValue::Text(TextRepresentation(value));
    }
    case SqlValueType::Blob: {
      const ByteView bytes = RequiredBlob(value);
      if (bytes.size() > (kDefaultMaximumScalarBytes - 3U) / 2U) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      std::string output;
      output.reserve(bytes.size() * 2U + 3U);
      output.append("X'");
      output.append(EncodeUpperHex(AsStringView(bytes)));
      output.push_back('\'');
      return SqlValue::Text(std::move(output));
    }
    case SqlValueType::Text: {
      const std::string_view text = TruncateAtNul(RequiredText(value));
      std::size_t extra_quotes = 0;
      for (const char ch : text) {
        if (ch == '\'') {
          ++extra_quotes;
        }
      }
      if (text.size() > kDefaultMaximumScalarBytes - 2U ||
          extra_quotes > kDefaultMaximumScalarBytes - 2U - text.size()) {
        return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      }
      std::string output;
      output.reserve(text.size() + extra_quotes + 2U);
      output.push_back('\'');
      for (const char ch : text) {
        if (ch == '\'') {
          output.push_back('\'');
        }
        output.push_back(ch);
      }
      output.push_back('\'');
      return SqlValue::Text(std::move(output));
    }
  }
  std::terminate();
}

[[nodiscard]] Result<SqlValue> ZeroblobFunction(const ScalarFunctionContext&,
                                                std::span<const SqlValue> arguments) {
  const std::int64_t count = ArgumentAsInteger(arguments[0]);
  if (count <= 0) {
    return SqlValue::Blob(ByteBuffer{});
  }
  if (std::cmp_greater(count, kDefaultMaximumScalarBytes)) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  return SqlValue::Blob(ByteBuffer{ByteCount{static_cast<std::size_t>(count)}});
}

[[nodiscard]] Result<SqlValue> UnicodeFunction(const ScalarFunctionContext&,
                                               std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const std::string text = TextRepresentation(arguments[0]);
  if (text.empty() || text[0] == '\0') {
    return SqlValue{};
  }
  const DecodedUtf8Codepoint decoded = DecodeNextUtf8(text, 0U);
  return SqlValue::Integer(decoded.valid ? static_cast<std::int64_t>(decoded.codepoint) : 0xFFFD);
}

[[nodiscard]] Result<SqlValue> CharFunction(const ScalarFunctionContext&,
                                            std::span<const SqlValue> arguments) {
  std::string output;
  output.reserve(std::min(arguments.size() * 4U, kDefaultMaximumScalarBytes));
  for (const SqlValue& argument : arguments) {
    const std::int64_t raw = ArgumentAsInteger(argument);
    const std::uint32_t cp =
        (raw < 0 || raw > 0x10FFFF) ? 0xFFFDU : static_cast<std::uint32_t>(raw);
    const std::size_t bytes_needed = cp < 0x80U ? 1U : cp < 0x800U ? 2U : cp < 0x10000U ? 3U : 4U;
    if (bytes_needed > kDefaultMaximumScalarBytes - output.size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    if (cp < 0x80U) {
      output.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
      output.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
      output.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
      output.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
      output.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
      output.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
      output.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
  }
  return SqlValue::Text(std::move(output));
}

[[nodiscard]] Result<SqlValue> OctetLengthFunction(const ScalarFunctionContext&,
                                                   std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue{};
    case SqlValueType::Blob:
      return LengthResult(RequiredBlob(value).size());
    case SqlValueType::Text:
      return LengthResult(RequiredText(value).size());
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return LengthResult(RequiredText(text).size());
    }
  }
  std::terminate();
}

constexpr std::size_t kMaximumPatternBytes = 50'000U;

[[nodiscard]] Result<SqlValue> LikeFunction(const ScalarFunctionContext&,
                                            std::span<const SqlValue> arguments) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  std::string owned_pattern;
  std::string_view pattern_text;
  if (arguments[0].type() == SqlValueType::Text) [[likely]] {
    pattern_text = TruncateAtNul(SqlValueAccess::Text(arguments[0]).bytes());
  } else {
    owned_pattern = TextRepresentation(arguments[0]);
    pattern_text = TruncateAtNul(owned_pattern);
  }
  if (pattern_text.size() > kMaximumPatternBytes) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "LIKE or GLOB pattern too complex"));
  }
  std::optional<std::uint32_t> escape;
  if (arguments.size() == 3U) {
    std::string owned_escape;
    std::string_view escape_text;
    if (arguments[2].type() == SqlValueType::Text) {
      escape_text = TruncateAtNul(SqlValueAccess::Text(arguments[2]).bytes());
    } else {
      owned_escape = TextRepresentation(arguments[2]);
      escape_text = TruncateAtNul(owned_escape);
    }
    std::size_t esc_off = 0U;
    if (escape_text.empty()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "ESCAPE expression must be a single character"));
    }
    const std::uint32_t esc_cp = runtime_detail::NextPatternCodepoint(escape_text, esc_off);
    if (esc_off != escape_text.size()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "ESCAPE expression must be a single character"));
    }
    escape = esc_cp;
  }
  std::string owned_target;
  std::string_view target_text;
  if (arguments[1].type() == SqlValueType::Text) [[likely]] {
    target_text = TruncateAtNul(SqlValueAccess::Text(arguments[1]).bytes());
  } else {
    owned_target = TextRepresentation(arguments[1]);
    target_text = TruncateAtNul(owned_target);
  }
  return SqlValue::Integer(runtime_detail::MatchLikeUtf8(pattern_text, target_text, escape) ? 1
                                                                                            : 0);
}

[[nodiscard]] Result<SqlValue> GlobFunction(const ScalarFunctionContext&,
                                            std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  std::string owned_pattern;
  std::string_view pattern_text;
  if (arguments[0].type() == SqlValueType::Text) [[likely]] {
    pattern_text = TruncateAtNul(SqlValueAccess::Text(arguments[0]).bytes());
  } else {
    owned_pattern = TextRepresentation(arguments[0]);
    pattern_text = TruncateAtNul(owned_pattern);
  }
  if (pattern_text.size() > kMaximumPatternBytes) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "LIKE or GLOB pattern too complex"));
  }
  std::string owned_target;
  std::string_view target_text;
  if (arguments[1].type() == SqlValueType::Text) [[likely]] {
    target_text = TruncateAtNul(SqlValueAccess::Text(arguments[1]).bytes());
  } else {
    owned_target = TextRepresentation(arguments[1]);
    target_text = TruncateAtNul(owned_target);
  }
  return SqlValue::Integer(runtime_detail::MatchGlobUtf8(pattern_text, target_text) ? 1 : 0);
}

#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
[[nodiscard]] Result<SqlValue> InstrumentationProbe(const ScalarFunctionContext&,
                                                    std::span<const SqlValue> arguments) {
  const std::optional<std::int64_t> tag = arguments[0].integer_value();
  if (!tag.has_value() || *tag <= 0 ||
      std::cmp_greater_equal(*tag, instrumentation::kProbeTagCount)) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "modern_sqlite_probe tag is invalid"));
  }
  MODERN_SQLITE_RECORD_PROBE_CALL(static_cast<std::size_t>(*tag));
  return arguments[1].Clone();
}
#endif

constexpr std::array kCoreFunctions{
    ScalarFunction{"typeof", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, TypeofFunction},
    ScalarFunction{"length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LengthFunction},
    ScalarFunction{"abs", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, AbsFunction},
    ScalarFunction{"lower", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LowerFunction},
    ScalarFunction{"upper", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, UpperFunction},
    ScalarFunction{"sign", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, SignFunction},
    ScalarFunction{"nullif", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, NullifFunction},
    ScalarFunction{"min", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, MinFunction},
    ScalarFunction{"max", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::Required, MaxFunction},
    ScalarFunction{"substr", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, SubstrFunction},
    ScalarFunction{"substr", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, SubstrFunction},
    ScalarFunction{"substring", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, SubstrFunction},
    ScalarFunction{"substring", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, SubstrFunction},
    ScalarFunction{"trim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, TrimFunction},
    ScalarFunction{"trim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, TrimFunction},
    ScalarFunction{"ltrim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LtrimFunction},
    ScalarFunction{"ltrim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LtrimFunction},
    ScalarFunction{"rtrim", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, RtrimFunction},
    ScalarFunction{"rtrim", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, RtrimFunction},
    ScalarFunction{"replace", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, ReplaceFunction},
    ScalarFunction{"instr", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, InstrFunction},
    ScalarFunction{"round", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, RoundFunction},
    ScalarFunction{"round", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, RoundFunction},
    ScalarFunction{"hex", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, HexFunction},
    ScalarFunction{"quote", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, QuoteFunction},
    ScalarFunction{"zeroblob", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, ZeroblobFunction},
    ScalarFunction{"unicode", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, UnicodeFunction},
    ScalarFunction{"char", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, CharFunction},
    ScalarFunction{"octet_length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, OctetLengthFunction},
    ScalarFunction{"like", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LikeFunction},
    ScalarFunction{"like", FunctionArity::Exact(3), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, LikeFunction},
    ScalarFunction{"glob", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, GlobFunction},
    ScalarFunction{"json", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonFunction},
    ScalarFunction{"json_valid", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonValidFunction},
    ScalarFunction{"json_valid", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonValidFunction},
    ScalarFunction{"json_error_position", FunctionArity::Exact(1),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonErrorPositionFunction},
    ScalarFunction{"json_pretty", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPrettyFunction},
    ScalarFunction{"json_pretty", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPrettyFunction},
    ScalarFunction{"json_array", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayFunction},
    ScalarFunction{"json_object", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonObjectFunction},
    ScalarFunction{"json_array_length", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayLengthFunction},
    ScalarFunction{"json_array_length", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrayLengthFunction},
    ScalarFunction{"json_type", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonTypeFunction},
    ScalarFunction{"json_type", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonTypeFunction},
    ScalarFunction{"json_quote", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonQuoteFunction},
    ScalarFunction{"json_extract", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonExtractFunction},
    ScalarFunction{"->", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonArrowFunction},
    ScalarFunction{"->>", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonDoubleArrowFunction},
    ScalarFunction{"json_insert", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonInsertFunction},
    ScalarFunction{"json_replace", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonReplaceFunction},
    ScalarFunction{"json_set", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonSetFunction},
    ScalarFunction{"json_array_insert", FunctionArity::AtLeast(0),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonArrayInsertFunction},
    ScalarFunction{"json_remove", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonRemoveFunction},
    ScalarFunction{"json_patch", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonPatchFunction},
    ScalarFunction{"jsonb", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbFunction},
    ScalarFunction{"jsonb_array", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbArrayFunction},
    ScalarFunction{"jsonb_object", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbObjectFunction},
    ScalarFunction{"jsonb_extract", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbExtractFunction},
    ScalarFunction{"jsonb_insert", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbInsertFunction},
    ScalarFunction{"jsonb_replace", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbReplaceFunction},
    ScalarFunction{"jsonb_set", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbSetFunction},
    ScalarFunction{"jsonb_array_insert", FunctionArity::AtLeast(0),
                   FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                   json1::JsonbArrayInsertFunction},
    ScalarFunction{"jsonb_remove", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbRemoveFunction},
    ScalarFunction{"jsonb_patch", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, json1::JsonbPatchFunction},
    ScalarFunction{"printf", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, printf_fn::PrintfFunction},
    ScalarFunction{"format", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, printf_fn::PrintfFunction},
    ScalarFunction{"match", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5MatchFallbackFunction},
    ScalarFunction{"bm25", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5Bm25Function},
    ScalarFunction{"highlight", FunctionArity::Exact(4), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5HighlightFunction},
    ScalarFunction{"snippet", FunctionArity::Exact(6), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5SnippetFunction},
    ScalarFunction{"fts5_source_id", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, fts5_detail::Fts5SourceIdFunction},
    ScalarFunction{"date", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::DateFunction},
    ScalarFunction{"time", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::TimeFunction},
    ScalarFunction{"datetime", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::DateTimeFunction},
    ScalarFunction{"julianday", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::JulianDayFunction},
    ScalarFunction{"unixepoch", FunctionArity::AtLeast(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::UnixEpochFunction},
    ScalarFunction{"strftime", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::StrftimeFunction},
    ScalarFunction{"timediff", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, datetime::TimeDiffFunction},
    ScalarFunction{"ceil", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CeilFunction},
    ScalarFunction{"ceiling", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CeilFunction},
    ScalarFunction{"floor", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::FloorFunction},
    ScalarFunction{"trunc", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TruncFunction},
    ScalarFunction{"ln", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::LnFunction},
    ScalarFunction{"log", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log10Function},
    ScalarFunction{"log10", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log10Function},
    ScalarFunction{"log2", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Log2Function},
    ScalarFunction{"log", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::LogBaseFunction},
    ScalarFunction{"exp", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ExpFunction},
    ScalarFunction{"pow", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PowFunction},
    ScalarFunction{"power", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PowFunction},
    ScalarFunction{"mod", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ModFunction},
    ScalarFunction{"acos", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AcosFunction},
    ScalarFunction{"asin", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AsinFunction},
    ScalarFunction{"atan", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AtanFunction},
    ScalarFunction{"atan2", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::Atan2Function},
    ScalarFunction{"cos", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CosFunction},
    ScalarFunction{"sin", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SinFunction},
    ScalarFunction{"tan", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TanFunction},
    ScalarFunction{"cosh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::CoshFunction},
    ScalarFunction{"sinh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SinhFunction},
    ScalarFunction{"tanh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::TanhFunction},
    ScalarFunction{"acosh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AcoshFunction},
    ScalarFunction{"asinh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AsinhFunction},
    ScalarFunction{"atanh", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::AtanhFunction},
    ScalarFunction{"sqrt", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::SqrtFunction},
    ScalarFunction{"radians", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::RadiansFunction},
    ScalarFunction{"degrees", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::DegreesFunction},
    ScalarFunction{"pi", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::PiFunction},
    ScalarFunction{"concat", FunctionArity::AtLeast(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ConcatFunction},
    ScalarFunction{"concat_ws", FunctionArity::AtLeast(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::ConcatWsFunction},
    ScalarFunction{"unhex", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::UnhexFunction},
    ScalarFunction{"unhex", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                   FunctionCollationUse::None, math_string::UnhexFunction},
    ScalarFunction{"sqlite_version", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::SqliteVersionFunction},
    ScalarFunction{"sqlite_source_id", FunctionArity::Exact(0),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteSourceIdFunction},
    ScalarFunction{"sqlite_compileoption_used", FunctionArity::Exact(1),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteCompileOptionUsedFunction},
    ScalarFunction{"sqlite_compileoption_get", FunctionArity::Exact(1),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   math_string::SqliteCompileOptionGetFunction},
    ScalarFunction{"random", FunctionArity::Exact(0), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::RandomFunction},
    ScalarFunction{"randomblob", FunctionArity::Exact(1), FunctionDeterminism::NonDeterministic,
                   FunctionCollationUse::None, math_string::RandomBlobFunction},
#if MODERN_SQLITE_ENABLE_PERFORMANCE_PROBE
    ScalarFunction{"modern_sqlite_probe", FunctionArity::Exact(2),
                   FunctionDeterminism::NonDeterministic, FunctionCollationUse::None,
                   InstrumentationProbe},
#endif
};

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

Result<AggregateStepEffect> AggregateFunction::Step(AggregateState& state,
                                                    const AggregateFunctionContext& context,
                                                    std::span<const SqlValue> arguments) const {
  try {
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
    if (!arity_.Accepts(arguments.size())) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic,
          FunctionErrorMessage("wrong number of arguments to function ", name_, "()")));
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
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }

  try {
    Result<SqlValue> result = SqlValue{};
    if (state.impl_ == nullptr) {
      if (state.fast_.active) {
        switch (kind_) {
          case Kind::Count:
            result = SqlValue::Integer(state.fast_.count);
            break;
          case Kind::Sum:
            if (state.fast_.count == 0) {
              result = SqlValue{};
            } else if (state.fast_.approximate) {
              const double sum_val = std::isfinite(state.fast_.real_error)
                                         ? state.fast_.real_sum + state.fast_.real_error
                                         : state.fast_.real_sum;
              result = SqlValue::Real(sum_val);
            } else {
              result = SqlValue::Integer(state.fast_.value);
            }
            break;
          case Kind::Total: {
            const double total_val = state.fast_.count == 0 ? 0.0
                                     : state.fast_.approximate
                                         ? (std::isfinite(state.fast_.real_error)
                                                ? state.fast_.real_sum + state.fast_.real_error
                                                : state.fast_.real_sum)
                                         : static_cast<double>(state.fast_.value);
            result = SqlValue::Real(total_val);
            break;
          }
          case Kind::Average:
            if (state.fast_.count == 0) {
              result = SqlValue{};
            } else {
              const double total_val = state.fast_.approximate
                                           ? (std::isfinite(state.fast_.real_error)
                                                  ? state.fast_.real_sum + state.fast_.real_error
                                                  : state.fast_.real_sum)
                                           : static_cast<double>(state.fast_.value);
              result = SqlValue::Real(total_val / static_cast<double>(state.fast_.count));
            }
            break;
          case Kind::Minimum:
          case Kind::Maximum:
            result = state.fast_.has_value ? SqlValue::Integer(state.fast_.value) : SqlValue{};
            break;
          default:
            break;
        }
      } else if (kind_ == Kind::Count) {
        result = SqlValue::Integer(0);
      } else if (kind_ == Kind::Total) {
        result = SqlValue::Real(0.0);
      } else if (kind_ == Kind::JsonGroupArray || kind_ == Kind::JsonGroupObject) {
        SqlValue empty = SqlValue::Text(kind_ == Kind::JsonGroupObject ? "{}" : "[]");
        empty.set_subtype(kJsonSqlValueSubtype);
        result = std::move(empty);
      } else if (kind_ == Kind::JsonbGroupArray || kind_ == Kind::JsonbGroupObject) {
        const std::array<std::byte, 1> header{
            std::byte{kind_ == Kind::JsonbGroupObject ? json1::kJsonbObject : json1::kJsonbArray}};
        result = SqlValue::Blob(ByteBuffer::CopyOf(header));
      } else if (kind_ == Kind::Custom && custom_hooks_.finalize != nullptr) {
        std::optional<ByteBuffer> empty_storage;
        result = custom_hooks_.finalize(empty_storage, custom_hooks_.user_data);
      }
    } else {
      switch (kind_) {
        case Kind::Count: {
          const auto* payload = std::get_if<CountAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else {
            result = SqlValue::Integer(payload->count);
          }
          break;
        }
        case Kind::Sum:
        case Kind::Total:
        case Kind::Average: {
          const auto* payload = std::get_if<NumericAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
            break;
          }
          if (payload->count == 0 && (kind_ == Kind::Sum || kind_ == Kind::Average)) {
            result = SqlValue{};
          } else if (kind_ == Kind::Sum && payload->approximate && payload->overflow) {
            if (deferred_integer_overflow != nullptr) {
              *deferred_integer_overflow = true;
              result = SqlValue{};
            } else {
              result = std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
            }
          } else if (kind_ == Kind::Sum && !payload->approximate) {
            result = SqlValue::Integer(payload->integer_sum);
          } else {
            double numeric = NumericAggregateResult(*payload);
            if (kind_ == Kind::Average) {
              numeric /= static_cast<double>(payload->count);
            }
            result = SqlValue::Real(numeric);
          }
          break;
        }
        case Kind::Minimum:
        case Kind::Maximum: {
          auto* payload = std::get_if<MinMaxAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else if (payload->best.has_value()) {
            result = std::move(*payload->best);
          }
          break;
        }
        case Kind::GroupConcat: {
          auto* payload = std::get_if<GroupConcatAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else if (payload->error.has_value()) {
            result = std::unexpected(std::move(*payload->error));
          } else if (payload->has_value) {
            result = SqlValue::Text(std::move(payload->text));
          }
          break;
        }
        case Kind::JsonGroupArray:
        case Kind::JsonGroupObject: {
          const auto* payload = std::get_if<json1::JsonGroupAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else {
            result = json1::ValueJsonGroupAggregate(*payload, kind_ == Kind::JsonGroupObject);
          }
          break;
        }
        case Kind::JsonbGroupArray:
        case Kind::JsonbGroupObject: {
          const auto* payload = std::get_if<json1::JsonGroupAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else {
            result = json1::ValueJsonbGroupAggregate(*payload, kind_ == Kind::JsonbGroupObject);
          }
          break;
        }
        case Kind::Custom: {
          auto* payload = std::get_if<CustomAggregateState>(&state.impl_->payload);
          if (payload == nullptr) {
            result = std::unexpected(
                Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
          } else if (custom_hooks_.finalize != nullptr) {
            result = custom_hooks_.finalize(payload->storage, custom_hooks_.user_data);
          }
          break;
        }
      }
    }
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
    if (state.function_ == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "aggregate state is invalid"));
    }
    if (state.function_ != this) {
      return std::unexpected(
          Error::Create(ErrorCode::Misuse, "aggregate state belongs to another function"));
    }
    if (state.finalized_) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "aggregate state is finalized"));
    }
    if (state.impl_ == nullptr) {
      if (state.fast_.active) {
        switch (kind_) {
          case Kind::Count:
            return SqlValue::Integer(state.fast_.count);
          case Kind::Sum:
            if (state.fast_.count == 0) {
              return SqlValue{};
            }
            if (state.fast_.approximate) {
              const double sum_val = std::isfinite(state.fast_.real_error)
                                         ? state.fast_.real_sum + state.fast_.real_error
                                         : state.fast_.real_sum;
              return SqlValue::Real(sum_val);
            }
            return SqlValue::Integer(state.fast_.value);
          case Kind::Total: {
            const double total_val = state.fast_.count == 0 ? 0.0
                                     : state.fast_.approximate
                                         ? (std::isfinite(state.fast_.real_error)
                                                ? state.fast_.real_sum + state.fast_.real_error
                                                : state.fast_.real_sum)
                                         : static_cast<double>(state.fast_.value);
            return SqlValue::Real(total_val);
          }
          case Kind::Average: {
            if (state.fast_.count == 0) {
              return SqlValue{};
            }
            const double total_val = state.fast_.approximate
                                         ? (std::isfinite(state.fast_.real_error)
                                                ? state.fast_.real_sum + state.fast_.real_error
                                                : state.fast_.real_sum)
                                         : static_cast<double>(state.fast_.value);
            return SqlValue::Real(total_val / static_cast<double>(state.fast_.count));
          }
          case Kind::Minimum:
          case Kind::Maximum:
            return state.fast_.has_value ? SqlValue::Integer(state.fast_.value) : SqlValue{};
          default:
            break;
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
      if (kind_ == Kind::Custom && custom_hooks_.value != nullptr) {
        state.impl_ = std::make_unique<AggregateState::Impl>();
        auto& payload = state.impl_->payload.emplace<CustomAggregateState>();
        return custom_hooks_.value(payload.storage, custom_hooks_.user_data);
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
        const auto* payload = std::get_if<MinMaxAggregateState>(&state.impl_->payload);
        if (payload == nullptr) {
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
        }
        if (payload->best.has_value()) {
          return payload->best->Clone();
        }
        return SqlValue{};
      }
      case Kind::GroupConcat: {
        const auto* payload = std::get_if<GroupConcatAggregateState>(&state.impl_->payload);
        if (payload == nullptr) {
          return std::unexpected(
              Error::Create(ErrorCode::Internal, "aggregate state payload is invalid"));
        }
        if (payload->error.has_value()) {
          return std::unexpected(*payload->error);
        }
        if (payload->has_value) {
          return SqlValue::Text(payload->text);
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
        if (custom_hooks_.value != nullptr) {
          return custom_hooks_.value(payload->storage, custom_hooks_.user_data);
        }
        return SqlValue{};
      }
    }
    return SqlValue{};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::optional<SqlValue>> ScalarFunction::InvokeColumnMetadata(SqlValueType type,
                                                                     ByteCount size) const {
  switch (type) {
    case SqlValueType::Null:
    case SqlValueType::Integer:
    case SqlValueType::Real:
    case SqlValueType::Text:
    case SqlValueType::Blob:
      break;
    default:
      return std::unexpected(Error::Create(ErrorCode::Misuse, "invalid column storage class"));
  }
  const ColumnArgumentUse use = column_argument_use();
  if (use == ColumnArgumentUse::StorageType ||
      (use == ColumnArgumentUse::BlobLength && type == SqlValueType::Blob)) {
    auto result =
        use == ColumnArgumentUse::StorageType ? TypeofResult(type) : LengthResult(size.value());
    if (!result.has_value()) {
      return std::unexpected(std::move(result.error()));
    }
    return std::optional<SqlValue>{std::move(*result)};
  }
  return std::optional<SqlValue>{};
}

Result<SqlValue> ScalarFunction::Invoke(const ScalarFunctionContext& context,
                                        std::span<const SqlValue> arguments) const {
  try {
    if (!arity_.Accepts(arguments.size())) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic,
          FunctionErrorMessage("wrong number of arguments to function ", name_, "()")));
    }
    if (custom_callback_ != nullptr) {
      return custom_callback_(context, arguments, user_data_);
    }
    if (callback_ == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal,
                        FunctionErrorMessage("function has no scalar implementation: ", name_)));
    }
    return callback_(context, arguments);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

namespace {

constexpr std::size_t kCoreScalarBuckets = 256U;
constexpr std::size_t kMaxCoreScalars = 256U;
constexpr std::size_t kCoreAggBuckets = 64U;
constexpr std::size_t kMaxCoreAggs = 64U;
constexpr std::uint16_t kNoFuncEntry = 0xFFFFU;

[[nodiscard]] constexpr std::uint32_t HashFunctionName(std::string_view name) noexcept {
  std::uint32_t h = 2166136261U ^ static_cast<std::uint32_t>(name.size());
  for (const char ch : name) {
    h ^= static_cast<std::uint32_t>(SqliteToLower(static_cast<std::uint8_t>(ch)));
    h *= 16777619U;
  }
  return h;
}

struct CoreScalarIndex {
  std::array<std::uint16_t, kCoreScalarBuckets> heads{};
  std::array<std::uint16_t, kMaxCoreScalars> next{};
  bool valid = false;

  constexpr explicit CoreScalarIndex(std::span<const ScalarFunction> funcs) noexcept {
    heads.fill(kNoFuncEntry);
    next.fill(kNoFuncEntry);
    if (funcs.size() > kMaxCoreScalars) {
      return;
    }
    for (std::size_t i = funcs.size(); i > 0U; --i) {
      const std::size_t idx = i - 1U;
      const std::size_t b = HashFunctionName(funcs[idx].name()) & (kCoreScalarBuckets - 1U);
      next[idx] = heads[b];
      heads[b] = static_cast<std::uint16_t>(idx);
    }
    valid = true;
  }
};

struct CoreAggIndex {
  std::array<std::uint16_t, kCoreAggBuckets> heads{};
  std::array<std::uint16_t, kMaxCoreAggs> next{};
  bool valid = false;

  constexpr explicit CoreAggIndex(std::span<const std::string_view> names) noexcept {
    heads.fill(kNoFuncEntry);
    next.fill(kNoFuncEntry);
    if (names.size() > kMaxCoreAggs) {
      return;
    }
    for (std::size_t i = names.size(); i > 0U; --i) {
      const std::size_t idx = i - 1U;
      const std::size_t b = HashFunctionName(names[idx]) & (kCoreAggBuckets - 1U);
      next[idx] = heads[b];
      heads[b] = static_cast<std::uint16_t>(idx);
    }
    valid = true;
  }
};

constexpr std::array<std::string_view, 14> kCoreAggregateNames{
    "count",
    "count",
    "sum",
    "total",
    "avg",
    "min",
    "max",
    "group_concat",
    "group_concat",
    "string_agg",
    "json_group_array",
    "json_group_object",
    "jsonb_group_array",
    "jsonb_group_object",
};

constexpr CoreScalarIndex kCoreScalarIndex{std::span<const ScalarFunction>{kCoreFunctions}};
constexpr CoreAggIndex kCoreAggIndex{std::span<const std::string_view>{kCoreAggregateNames}};
static_assert(kCoreScalarIndex.valid);
static_assert(kCoreAggIndex.valid);

}  // namespace

FunctionLookupIndex FunctionLookupIndex::BuildScalars(std::span<const ScalarFunction> functions) {
  FunctionLookupIndex out;
  if (functions.empty() || functions.size() >= kEmpty) {
    return out;
  }
  std::size_t buckets = 256U;
  while (buckets < functions.size() * 2U && buckets < 32768U) {
    buckets <<= 1U;
  }
  out.heads_.assign(buckets, kEmpty);
  out.next_.assign(functions.size(), kEmpty);
  const std::size_t mask = buckets - 1U;
  for (std::size_t i = functions.size(); i > 0U; --i) {
    const std::size_t idx = i - 1U;
    const std::size_t bucket = HashFunctionName(functions[idx].name()) & mask;
    out.next_[idx] = out.heads_[bucket];
    out.heads_[bucket] = static_cast<std::uint16_t>(idx);
  }
  return out;
}

FunctionLookupIndex FunctionLookupIndex::BuildAggregates(
    std::span<const AggregateFunction* const> aggregates) {
  FunctionLookupIndex out;
  if (aggregates.empty() || aggregates.size() >= kEmpty) {
    return out;
  }
  std::size_t buckets = 64U;
  while (buckets < aggregates.size() * 2U && buckets < 8192U) {
    buckets <<= 1U;
  }
  out.heads_.assign(buckets, kEmpty);
  out.next_.assign(aggregates.size(), kEmpty);
  const std::size_t mask = buckets - 1U;
  for (std::size_t i = aggregates.size(); i > 0U; --i) {
    const std::size_t idx = i - 1U;
    if (aggregates[idx] == nullptr) {
      continue;
    }
    const std::size_t bucket = HashFunctionName(aggregates[idx]->name()) & mask;
    out.next_[idx] = out.heads_[bucket];
    out.heads_[bucket] = static_cast<std::uint16_t>(idx);
  }
  return out;
}

const ScalarFunction* FunctionRegistry::FindScalarWithHash(LookupKey key,
                                                           bool* name_found_out) const noexcept {
  const ScalarFunction* best = nullptr;
  bool name_found = false;
  const auto consider = [&](const ScalarFunction& function) noexcept {
    if (!FunctionNamesEqual(function.name(), key.name)) {
      return;
    }
    name_found = true;
    if (!function.arity().Accepts(key.argument_count)) {
      return;
    }
    if (best == nullptr || (!best->arity().is_exact() && function.arity().is_exact())) {
      best = &function;
    }
  };
  if (is_core_ || (scalar_index_ == nullptr && kCoreScalarIndex.valid &&
                   functions_.data() == CoreFunctionRegistry().functions().data() &&
                   functions_.size() == CoreFunctionRegistry().functions().size())) [[likely]] {
    for (std::uint16_t idx = kCoreScalarIndex.heads[key.hash & (kCoreScalarBuckets - 1U)];
         idx != kNoFuncEntry; idx = kCoreScalarIndex.next[idx]) {
      consider(functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else if (scalar_index_ != nullptr && scalar_index_->valid() &&
             scalar_index_->next().size() == functions_.size()) {
    const auto heads = scalar_index_->heads();
    const auto next = scalar_index_->next();
    for (std::uint16_t idx = heads[key.hash & (heads.size() - 1U)];
         idx != FunctionLookupIndex::kEmpty; idx = next[idx]) {
      consider(functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else {
    for (const ScalarFunction& function : functions_) {
      consider(function);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  }
  if (name_found_out != nullptr) {
    *name_found_out = name_found;
  }
  return best;
}

const ScalarFunction* FunctionRegistry::FindScalar(std::string_view name,
                                                   std::size_t argument_count,
                                                   bool* name_found_out) const noexcept {
  return FindScalarWithHash(
      LookupKey{.name = name, .argument_count = argument_count, .hash = HashFunctionName(name)},
      name_found_out);
}

Result<const ScalarFunction*> FunctionRegistry::Resolve(std::string_view name,
                                                        std::size_t argument_count) const {
  bool name_found = false;
  if (const ScalarFunction* best = FindScalar(name, argument_count, &name_found); best != nullptr) {
    return best;
  }
  if (name_found) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic,
                      FunctionErrorMessage("wrong number of arguments to function ", name, "()")));
  }
  return std::unexpected(
      Error::Create(ErrorCode::Generic, FunctionErrorMessage("no such function: ", name)));
}

const AggregateFunction* FunctionRegistry::FindAggregateWithHash(
    LookupKey key, bool* name_found_out) const noexcept {
  const AggregateFunction* best = nullptr;
  bool name_found = false;
  const auto consider = [&](const AggregateFunction& function) noexcept {
    if (!FunctionNamesEqual(function.name(), key.name)) {
      return;
    }
    name_found = true;
    if (!function.arity().Accepts(key.argument_count)) {
      return;
    }
    if (best == nullptr || (!best->arity().is_exact() && function.arity().is_exact())) {
      best = &function;
    }
  };
  if (is_core_ ||
      (aggregate_index_ == nullptr && kCoreAggIndex.valid && aggregate_pointers_.empty() &&
       aggregate_functions_.data() == CoreFunctionRegistry().aggregate_functions().data() &&
       aggregate_functions_.size() == CoreFunctionRegistry().aggregate_functions().size()))
      [[likely]] {
    for (std::uint16_t idx = kCoreAggIndex.heads[key.hash & (kCoreAggBuckets - 1U)];
         idx != kNoFuncEntry; idx = kCoreAggIndex.next[idx]) {
      consider(aggregate_functions_[idx]);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
  } else if (aggregate_index_ != nullptr && aggregate_index_->valid() &&
             aggregate_functions_.empty() &&
             aggregate_index_->next().size() == aggregate_pointers_.size()) {
    const auto heads = aggregate_index_->heads();
    const auto next = aggregate_index_->next();
    for (std::uint16_t idx = heads[key.hash & (heads.size() - 1U)];
         idx != FunctionLookupIndex::kEmpty; idx = next[idx]) {
      if (const AggregateFunction* fn = aggregate_pointers_[idx]; fn != nullptr) {
        consider(*fn);
        if (best != nullptr && best->arity().is_exact()) {
          break;
        }
      }
    }
  } else {
    for (const AggregateFunction& function : aggregate_functions_) {
      consider(function);
      if (best != nullptr && best->arity().is_exact()) {
        break;
      }
    }
    for (const AggregateFunction* function : aggregate_pointers_) {
      if (function != nullptr) {
        consider(*function);
        if (best != nullptr && best->arity().is_exact()) {
          break;
        }
      }
    }
  }
  if (name_found_out != nullptr) {
    *name_found_out = name_found;
  }
  return best;
}

const AggregateFunction* FunctionRegistry::FindAggregate(std::string_view name,
                                                         std::size_t argument_count,
                                                         bool* name_found_out) const noexcept {
  return FindAggregateWithHash(
      LookupKey{.name = name, .argument_count = argument_count, .hash = HashFunctionName(name)},
      name_found_out);
}

FunctionCallMatch FunctionRegistry::ResolveCall(std::string_view name,
                                                std::size_t argument_count) const noexcept {
  const LookupKey key{
      .name = name,
      .argument_count = argument_count,
      .hash = HashFunctionName(name),
  };
  const ScalarFunction* const scalar = FindScalarWithHash(key, nullptr);
  if (scalar != nullptr && scalar->arity().is_exact()) {
    return {.scalar = scalar, .aggregate = nullptr};
  }
  const AggregateFunction* const agg = FindAggregateWithHash(key, nullptr);
  if (agg != nullptr && (scalar == nullptr || agg->arity().is_exact())) {
    return {.scalar = nullptr, .aggregate = agg};
  }
  return {.scalar = scalar, .aggregate = nullptr};
}

Result<const AggregateFunction*> FunctionRegistry::ResolveAggregate(
    std::string_view name, std::size_t argument_count) const {
  bool name_found = false;
  if (const AggregateFunction* best = FindAggregate(name, argument_count, &name_found);
      best != nullptr) {
    return best;
  }
  if (name_found) {
    return std::unexpected(
        Error::Create(ErrorCode::Generic,
                      FunctionErrorMessage("wrong number of arguments to function ", name, "()")));
  }
  return std::unexpected(
      Error::Create(ErrorCode::Generic, FunctionErrorMessage("no such function: ", name)));
}

const FunctionRegistry& CoreFunctionRegistry() noexcept {
  static constexpr std::array kCoreAggregateFunctions{
      AggregateFunction{"count", FunctionArity::Exact(0), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Count},
      AggregateFunction{"count", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Count},
      AggregateFunction{"sum", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Sum},
      AggregateFunction{"total", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Total},
      AggregateFunction{"avg", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::Average},
      AggregateFunction{"min", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::Required, AggregateExtremumKind::Minimum,
                        AggregateFunction::Kind::Minimum},
      AggregateFunction{"max", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::Required, AggregateExtremumKind::Maximum,
                        AggregateFunction::Kind::Maximum},
      AggregateFunction{"group_concat", FunctionArity::Exact(1), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"group_concat", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"string_agg", FunctionArity::Exact(2), FunctionDeterminism::Deterministic,
                        FunctionCollationUse::None, AggregateExtremumKind::None,
                        AggregateFunction::Kind::GroupConcat},
      AggregateFunction{"json_group_array", FunctionArity::Exact(1),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonGroupArray},
      AggregateFunction{"json_group_object", FunctionArity::Exact(2),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonGroupObject},
      AggregateFunction{"jsonb_group_array", FunctionArity::Exact(1),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonbGroupArray},
      AggregateFunction{"jsonb_group_object", FunctionArity::Exact(2),
                        FunctionDeterminism::Deterministic, FunctionCollationUse::None,
                        AggregateExtremumKind::None, AggregateFunction::Kind::JsonbGroupObject},
  };
  static_assert(kCoreAggregateFunctions.size() == kCoreAggregateNames.size());
  static_assert([]() consteval {
    for (std::size_t i = 0U; i < kCoreAggregateFunctions.size(); ++i) {
      if (kCoreAggregateFunctions[i].name() != kCoreAggregateNames[i]) {
        return false;
      }
    }
    return true;
  }());
  static constexpr auto kAnnotatedCoreFunctions = []() consteval {
    auto arr = kCoreFunctions;
    for (ScalarFunction& fn : arr) {
      fn.is_library_builtin_ = true;
      const std::string_view n = fn.name_;
      if (n == "typeof") {
        fn.builtin_kind_ = BuiltinScalarKind::Typeof;
        fn.column_argument_use_ = ColumnArgumentUse::StorageType;
      } else if (n == "length") {
        fn.builtin_kind_ = BuiltinScalarKind::Length;
        fn.column_argument_use_ = ColumnArgumentUse::BlobLength;
      } else if (n == "octet_length") {
        fn.builtin_kind_ = BuiltinScalarKind::OctetLength;
      } else if (n == "substr" || n == "substring") {
        fn.builtin_kind_ = BuiltinScalarKind::Substr;
      } else if (n == "instr") {
        fn.builtin_kind_ = BuiltinScalarKind::Instr;
      } else if (n == "abs") {
        fn.builtin_kind_ = BuiltinScalarKind::Abs;
      } else if (n == "sqrt") {
        fn.builtin_kind_ = BuiltinScalarKind::Sqrt;
      } else if (n == "like") {
        fn.builtin_kind_ = BuiltinScalarKind::Like;
      } else if (n == "round") {
        fn.builtin_kind_ = BuiltinScalarKind::Round;
      }
    }
    return arr;
  }();
  static constexpr FunctionRegistry kCoreRegistry{
      FunctionRegistry::CoreTag{},
      std::span<const ScalarFunction>{kAnnotatedCoreFunctions},
      std::span<const AggregateFunction>{kCoreAggregateFunctions},
  };
  return kCoreRegistry;
}

bool MatchGlobUtf8Pattern(std::string_view pattern, std::string_view text) noexcept {
  return runtime_detail::MatchGlobUtf8(pattern, text);
}

bool MatchLikeUtf8Pattern(std::string_view pattern, std::string_view text,
                          std::optional<std::uint32_t> escape) noexcept {
  return runtime_detail::MatchLikeUtf8(pattern, text, escape);
}

}  // namespace modern_sqlite
