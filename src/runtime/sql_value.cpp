#include "modern_sqlite/runtime/sql_value.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite {

void SqlValueAccess::Subtract(SqlValue& output, const SqlValue& left, const SqlValue& right) {
  if (left.type() == SqlValueType::kNull || right.type() == SqlValueType::kNull) {
    SetNull(output);
    return;
  }
  std::optional<SqlValue> converted_left;
  std::optional<SqlValue> converted_right;
  const SqlValue& numeric_left =
      NumericOperand(left, converted_left, NumericOperandPolicy::Arithmetic);
  const SqlValue& numeric_right =
      NumericOperand(right, converted_right, NumericOperandPolicy::Arithmetic);
  const auto left_integer = numeric_left.integer_value();
  const auto right_integer = numeric_right.integer_value();
  if (left_integer.has_value() && right_integer.has_value()) {
    const auto difference = CheckedSubtract(*left_integer, *right_integer);
    if (difference.has_value()) {
      SetInteger(output, *difference);
      return;
    }
  }
  const double difference = RealNumber(numeric_left) - RealNumber(numeric_right);
  SetReal(output, difference);
}

Status SqlValueAccess::CopyText(SqlValue& value, Utf8View source) noexcept {
  return CopyByteValue(value, AsBytes(source.bytes()), SqlValueType::kText);
}

Status SqlValueAccess::CopyBlob(SqlValue& value, ByteView source) noexcept {
  return CopyByteValue(value, source, SqlValueType::kBlob);
}

Result<MutableByteView> SqlValueAccess::PrepareBytes(SqlValue& value, ByteCount size) noexcept {
  SetNull(value);
  if (value.storage_kind_ == SqlValue::StorageKind::kRetained) {
    return RetainStorage(value.storage_.bytes, size, kTerminatorBytes, std::nullopt);
  }
  ByteBuffer replacement;
  auto retained = RetainStorage(replacement, size, kTerminatorBytes, std::nullopt);
  if (!retained.has_value()) {
    return std::unexpected(std::move(retained.error()));
  }
  std::construct_at(&value.storage_.bytes, std::move(replacement));
  value.storage_kind_ = SqlValue::StorageKind::kRetained;
  return value.storage_.bytes.mutable_view().first(size.value());
}

void SqlValueAccess::CommitBytes(SqlValue& value, ByteCount size, SqlValueType type) noexcept {
  if (value.storage_kind_ != SqlValue::StorageKind::kRetained ||
      value.storage_.bytes.size().value() < size.value() ||
      value.storage_.bytes.size().value() - size.value() < kTerminatorBytes.value()) {
    std::terminate();
  }
  const ByteView bytes = value.storage_.bytes.view().first(size.value());
  if (type == SqlValueType::kText) {
    const std::string_view sv = AsStringView(bytes);
    value.data_.text = sv.data();
    value.size_ = sv.size();
    value.type_ = SqlValueType::kText;
    value.flags_ = 0U;
  } else if (type == SqlValueType::kBlob) {
    value.data_.blob = bytes.data();
    value.size_ = bytes.size();
    value.type_ = SqlValueType::kBlob;
    value.flags_ = 0U;
  } else {
    std::terminate();
  }
}

void SqlValueAccess::ShareColumnBytes(SqlValue& value, std::shared_ptr<const ByteBuffer> storage,
                                      ByteCount size, SqlValueType type) noexcept {
  if (storage == nullptr || size.value() > storage->size().value()) {
    std::terminate();
  }
  if (storage->size().value() - size.value() < kSharedColumnTerminatorBytes.value()) {
    std::terminate();
  }
  const ByteView bytes = storage->view().first(size.value());
  Release(value);
  std::construct_at(&value.storage_.shared, std::move(storage));
  value.storage_kind_ = SqlValue::StorageKind::kShared;
  if (type == SqlValueType::kText) {
    const std::string_view sv = AsStringView(bytes);
    value.data_.text = sv.data();
    value.size_ = sv.size();
    value.type_ = SqlValueType::kText;
    value.flags_ = SqlValue::kFlagNeedsRelease;
  } else if (type == SqlValueType::kBlob) {
    value.data_.blob = bytes.data();
    value.size_ = bytes.size();
    value.type_ = SqlValueType::kBlob;
    value.flags_ = SqlValue::kFlagNeedsRelease;
  } else {
    std::terminate();
  }
}

Status SqlValueAccess::Copy(SqlValue& destination, const SqlValue& source) noexcept {
  if (&destination == &source) {
    return {};
  }
  if (IsStaticBorrow(source)) {
    BorrowStable(destination, source);
    return {};
  }
  switch (source.type()) {
    case SqlValueType::kNull:
      SetNull(destination);
      return {};
    case SqlValueType::kInteger:
      SetInteger(destination, Integer(source));
      return {};
    case SqlValueType::kReal:
      SetReal(destination, Real(source));
      return {};
    case SqlValueType::kText: {
      const std::uint8_t st = source.subtype();
      Status status = CopyText(destination, Text(source));
      if (status.has_value() && st != 0U) {
        destination.set_subtype(st);
      }
      return status;
    }
    case SqlValueType::kBlob:
      return CopyBlob(destination, Blob(source));
  }
  std::terminate();
}

Status SqlValueAccess::CopyByteValue(SqlValue& value, ByteView source, SqlValueType type) noexcept {
  if (value.storage_kind_ == SqlValue::StorageKind::kRetained &&
      source.size() <= std::numeric_limits<std::size_t>::max() - kTerminatorBytes.value() &&
      value.storage_.bytes.size().value() >= source.size() + kTerminatorBytes.value()) {
    const MutableByteView dst = value.storage_.bytes.mutable_view();
    if (!source.empty()) {
      std::memmove(dst.data(), source.data(), source.size());
    }
    dst[source.size()] = std::byte{0};
    dst[source.size() + 1U] = std::byte{0};
    const ByteView view = value.storage_.bytes.view().first(source.size());
    if (type == SqlValueType::kText) {
      const std::string_view sv = AsStringView(view);
      value.data_.text = sv.data();
      value.size_ = sv.size();
      value.type_ = SqlValueType::kText;
    } else {
      value.data_.blob = view.data();
      value.size_ = view.size();
      value.type_ = SqlValueType::kBlob;
    }
    value.flags_ = 0U;
    return {};
  }
  const bool is_retained = value.storage_kind_ == SqlValue::StorageKind::kRetained;
  ByteBuffer replacement;
  ByteBuffer& buffer = is_retained ? value.storage_.bytes : replacement;
  auto copied = RetainBytes(buffer, source, kTerminatorBytes);
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  if (!is_retained) {
    if (value.storage_kind_ > SqlValue::StorageKind::kInlineText) {
      value.DestroyStorage();
    }
    std::construct_at(&value.storage_.bytes, std::move(replacement));
    value.storage_kind_ = SqlValue::StorageKind::kRetained;
  }
  const ByteView view = value.storage_.bytes.view().first(source.size());
  if (type == SqlValueType::kText) {
    const std::string_view sv = AsStringView(view);
    value.data_.text = sv.data();
    value.size_ = sv.size();
    value.type_ = SqlValueType::kText;
  } else {
    value.data_.blob = view.data();
    value.size_ = view.size();
    value.type_ = SqlValueType::kBlob;
  }
  value.flags_ = 0U;
  return {};
}

namespace {

constexpr double kInt64LowerBound = -9223372036854775808.0;
constexpr double kInt64UpperBound = 9223372036854775808.0;
constexpr std::int64_t kExactNumericLowerBound = -2251799813685248LL;
constexpr std::int64_t kExactNumericUpperBound = 2251799813685248LL;

struct IntegerPrefix {
  std::int64_t value = 0;
  std::size_t end = 0;
  bool has_digits = false;
  bool overflow = false;
};

struct DecimalPrefix {
  std::size_t begin = 0;
  std::size_t end = 0;
  bool has_digits = false;
  bool has_real_syntax = false;
};

enum class NumericTextConversion : std::uint8_t {
  kNumericAffinity,
  kRealAffinity,
  kFunctionNumericType,
};

[[nodiscard]] constexpr bool IsDigit(char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] std::size_t SkipSqliteSpaces(std::string_view input, std::size_t offset) noexcept {
  while (offset < input.size() && IsSqliteSpace(static_cast<std::uint8_t>(input[offset]))) {
    ++offset;
  }
  return offset;
}

[[nodiscard]] std::string_view BeforeFirstNull(std::string_view input) noexcept {
  const std::size_t null_offset = input.find('\0');
  if (null_offset != std::string_view::npos) {
    input.remove_suffix(input.size() - null_offset);
  }
  return input;
}

[[nodiscard]] IntegerPrefix ParseIntegerPrefix(std::string_view input) noexcept {
  std::size_t position = SkipSqliteSpaces(input, 0);
  bool negative = false;
  if (position < input.size() && (input[position] == '+' || input[position] == '-')) {
    negative = input[position] == '-';
    ++position;
  }

  const std::uint64_t limit =
      negative ? (std::uint64_t{1} << 63U)
               : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  std::uint64_t magnitude = 0;
  bool overflow = false;
  const std::size_t digit_begin = position;
  while (position < input.size() && IsDigit(input[position])) {
    const auto digit = static_cast<std::uint64_t>(input[position] - '0');
    if (magnitude > (limit - digit) / 10U) {
      overflow = true;
    } else if (!overflow) {
      magnitude = (magnitude * 10U) + digit;
    }
    ++position;
  }

  if (position == digit_begin) {
    return IntegerPrefix{.end = position};
  }
  if (overflow) {
    return IntegerPrefix{
        .value = negative ? std::numeric_limits<std::int64_t>::min()
                          : std::numeric_limits<std::int64_t>::max(),
        .end = position,
        .has_digits = true,
        .overflow = true,
    };
  }

  std::int64_t value = 0;
  if (negative && magnitude == (std::uint64_t{1} << 63U)) {
    value = std::numeric_limits<std::int64_t>::min();
  } else if (negative) {
    value = -static_cast<std::int64_t>(magnitude);
  } else {
    value = static_cast<std::int64_t>(magnitude);
  }
  return IntegerPrefix{
      .value = value,
      .end = position,
      .has_digits = true,
      .overflow = false,
  };
}

[[nodiscard]] DecimalPrefix ScanDecimalPrefix(std::string_view input) noexcept {
  std::size_t position = SkipSqliteSpaces(input, 0);
  const std::size_t begin = position;
  if (position < input.size() && (input[position] == '+' || input[position] == '-')) {
    ++position;
  }

  std::size_t digit_count = 0;
  while (position < input.size() && IsDigit(input[position])) {
    ++digit_count;
    ++position;
  }

  bool has_real_syntax = false;
  if (position < input.size() && input[position] == '.') {
    has_real_syntax = true;
    ++position;
    while (position < input.size() && IsDigit(input[position])) {
      ++digit_count;
      ++position;
    }
  }
  if (digit_count == 0) {
    return DecimalPrefix{.begin = begin, .end = begin};
  }

  if (position < input.size() && (input[position] == 'e' || input[position] == 'E')) {
    std::size_t exponent_position = position + 1U;
    if (exponent_position < input.size() &&
        (input[exponent_position] == '+' || input[exponent_position] == '-')) {
      ++exponent_position;
    }
    const std::size_t exponent_digits = exponent_position;
    while (exponent_position < input.size() && IsDigit(input[exponent_position])) {
      ++exponent_position;
    }
    if (exponent_position != exponent_digits) {
      has_real_syntax = true;
      position = exponent_position;
    }
  }

  return DecimalPrefix{
      .begin = begin,
      .end = position,
      .has_digits = true,
      .has_real_syntax = has_real_syntax,
  };
}

[[nodiscard]] double ParseDouble(std::string_view input, const DecimalPrefix& prefix) noexcept {
  input.remove_prefix(prefix.begin);
  input.remove_suffix(input.size() - (prefix.end - prefix.begin));
  return internal::ParseSqliteReal(input);
}

[[nodiscard]] double ParseRealPrefix(std::string_view bytes) noexcept {
  const std::string_view numeric_input = BeforeFirstNull(bytes);
  const DecimalPrefix prefix = ScanDecimalPrefix(numeric_input);
  return prefix.has_digits ? ParseDouble(numeric_input, prefix) : 0.0;
}

[[nodiscard]] std::int64_t TruncateRealToInteger(double value) noexcept {
  if (value <= kInt64LowerBound) {
    return std::numeric_limits<std::int64_t>::min();
  }
  if (value >= kInt64UpperBound) {
    return std::numeric_limits<std::int64_t>::max();
  }
  return static_cast<std::int64_t>(value);
}

[[nodiscard]] std::optional<std::int64_t> AffinityInteger(double value) noexcept {
  const std::int64_t integer = TruncateRealToInteger(value);
  if (integer == std::numeric_limits<std::int64_t>::min() ||
      integer == std::numeric_limits<std::int64_t>::max()) {
    return std::nullopt;
  }
  if (value == static_cast<double>(integer)) {
    return integer;
  }
  return std::nullopt;
}

[[nodiscard]] bool RealSameAsInteger(double real, std::int64_t integer) noexcept {
  return real == 0.0 || (real == static_cast<double>(integer) &&
                         integer >= kExactNumericLowerBound && integer < kExactNumericUpperBound);
}

[[nodiscard]] bool IsCompleteDecimal(std::string_view input, const DecimalPrefix& prefix) noexcept {
  return prefix.has_digits && SkipSqliteSpaces(input, prefix.end) == input.size();
}

[[nodiscard]] std::optional<SqlValue> TryApplyNumericTextAffinity(
    std::string_view bytes, NumericTextConversion conversion) {
  const bool force_real = conversion == NumericTextConversion::kRealAffinity;
  const IntegerPrefix integer = ParseIntegerPrefix(bytes);
  if (integer.has_digits && !integer.overflow &&
      SkipSqliteSpaces(bytes, integer.end) == bytes.size()) {
    return force_real ? SqlValue::Real(static_cast<double>(integer.value))
                      : SqlValue::Integer(integer.value);
  }

  const std::string_view numeric_input = BeforeFirstNull(bytes);
  const DecimalPrefix prefix = ScanDecimalPrefix(numeric_input);
  if (!IsCompleteDecimal(numeric_input, prefix)) {
    return std::nullopt;
  }
  const double real = ParseDouble(numeric_input, prefix);
  if (conversion == NumericTextConversion::kFunctionNumericType) {
    const std::int64_t exact_integer = TruncateRealToInteger(real);
    if (!prefix.has_real_syntax && RealSameAsInteger(real, exact_integer)) {
      return SqlValue::Integer(exact_integer);
    }
  } else if (const auto exact_integer = AffinityInteger(real); exact_integer.has_value()) {
    return force_real ? SqlValue::Real(static_cast<double>(*exact_integer))
                      : SqlValue::Integer(*exact_integer);
  }
  return SqlValue::Real(real);
}

[[nodiscard]] SqlValue ParseForcedNumeric(std::string_view bytes) {
  const std::string_view numeric_input = BeforeFirstNull(bytes);
  const DecimalPrefix prefix = ScanDecimalPrefix(numeric_input);
  if (!prefix.has_digits) {
    return SqlValue::Integer(0);
  }

  const double real = ParseDouble(numeric_input, prefix);
  if (!prefix.has_real_syntax) {
    const IntegerPrefix integer = ParseIntegerPrefix(bytes);
    if (integer.has_digits && !integer.overflow) {
      return SqlValue::Integer(integer.value);
    }
  }

  const std::int64_t integer = TruncateRealToInteger(real);
  if (RealSameAsInteger(real, integer)) {
    return SqlValue::Integer(integer);
  }
  return SqlValue::Real(real);
}

[[nodiscard]] std::string FormatInteger(std::int64_t value) {
  std::array<char, 32> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (result.ec != std::errc{}) {
    std::terminate();
  }
  return {buffer.data(), result.ptr};
}

[[nodiscard]] std::string FormatReal(double value) { return internal::FormatSqliteReal(value); }

[[nodiscard]] std::string FormatNumericValue(const SqlValue& value) {
  if (value.type() == SqlValueType::kInteger) {
    return FormatInteger(SqlValueAccess::Integer(value));
  }
  return FormatReal(SqlValueAccess::Real(value));
}

[[nodiscard]] std::strong_ordering CompareIntegers(std::int64_t left, std::int64_t right) noexcept {
  if (left < right) {
    return std::strong_ordering::less;
  }
  if (left > right) {
    return std::strong_ordering::greater;
  }
  return std::strong_ordering::equal;
}

[[nodiscard]] std::strong_ordering CompareReals(double left, double right) noexcept {
  if (left < right) {
    return std::strong_ordering::less;
  }
  if (left > right) {
    return std::strong_ordering::greater;
  }
  return std::strong_ordering::equal;
}

[[nodiscard]] std::strong_ordering CompareIntegerAndReal(std::int64_t integer,
                                                         double real) noexcept {
  if (real < kInt64LowerBound) {
    return std::strong_ordering::greater;
  }
  if (real >= kInt64UpperBound) {
    return std::strong_ordering::less;
  }

  const auto truncated = static_cast<std::int64_t>(real);
  const std::strong_ordering integer_order = CompareIntegers(integer, truncated);
  if (integer_order != std::strong_ordering::equal) {
    return integer_order;
  }
  return CompareReals(static_cast<double>(integer), real);
}

[[nodiscard]] std::strong_ordering Reverse(std::strong_ordering ordering) noexcept {
  if (ordering == std::strong_ordering::less) {
    return std::strong_ordering::greater;
  }
  if (ordering == std::strong_ordering::greater) {
    return std::strong_ordering::less;
  }
  return std::strong_ordering::equal;
}

[[nodiscard]] int StorageClassRank(SqlValueType type) noexcept {
  switch (type) {
    case SqlValueType::kNull:
      return 0;
    case SqlValueType::kInteger:
    case SqlValueType::kReal:
      return 1;
    case SqlValueType::kText:
      return 2;
    case SqlValueType::kBlob:
      return 3;
  }
  std::terminate();
}

[[nodiscard]] std::strong_ordering CompareBytes(ByteView left, ByteView right) noexcept {
  const std::size_t common_size = std::min(left.size(), right.size());
  if (common_size != 0) {
    const int comparison = std::memcmp(left.data(), right.data(), common_size);
    if (comparison < 0) {
      return std::strong_ordering::less;
    }
    if (comparison > 0) {
      return std::strong_ordering::greater;
    }
  }
  return left.size() <=> right.size();
}

[[nodiscard]] SqlTruthValue ToTruthValue(bool value) noexcept {
  return value ? SqlTruthValue::kTrue : SqlTruthValue::kFalse;
}

}  // namespace

std::strong_ordering CompareSqlIntegers(std::int64_t left, std::int64_t right) noexcept {
  return CompareIntegers(left, right);
}

std::strong_ordering CompareSqlIntegerAndReal(std::int64_t left, double right) noexcept {
  return CompareIntegerAndReal(left, right);
}

std::strong_ordering CompareSqlRealAndInteger(double left, std::int64_t right) noexcept {
  return Reverse(CompareIntegerAndReal(right, left));
}

std::strong_ordering CompareSqlReals(double left, double right) noexcept {
  return CompareReals(left, right);
}

void SqlValue::DestroyStorage() noexcept {
  switch (storage_kind_) {
    case StorageKind::kNone:
    case StorageKind::kInlineText:
      break;
    case StorageKind::kHeapString:
      std::destroy_at(&storage_.heap_string);
      break;
    case StorageKind::kByteBuffer:
    case StorageKind::kRetained:
      std::destroy_at(&storage_.bytes);
      break;
    case StorageKind::kShared:
      std::destroy_at(&storage_.shared);
      break;
  }
}

void SqlValue::ReleaseNonRetainedStorage() noexcept {
  if (storage_kind_ > StorageKind::kInlineText) {
    DestroyStorage();
  }
  storage_kind_ = StorageKind::kNone;
}

void SqlValue::MoveStorageFrom(SqlValue& other) noexcept {
  switch (other.storage_kind_) {
    case StorageKind::kNone:
      break;
    case StorageKind::kInlineText:
      std::construct_at(&storage_.inline_text, other.storage_.inline_text);
      if (type_ == SqlValueType::kText && (flags_ & kFlagStaticBorrow) == 0U) {
        data_.text = storage_.inline_text.data();
      }
      break;
    case StorageKind::kHeapString:
      std::construct_at(&storage_.heap_string, std::move(other.storage_.heap_string));
      std::destroy_at(&other.storage_.heap_string);
      break;
    case StorageKind::kByteBuffer:
    case StorageKind::kRetained:
      std::construct_at(&storage_.bytes, std::move(other.storage_.bytes));
      std::destroy_at(&other.storage_.bytes);
      break;
    case StorageKind::kShared:
      std::construct_at(&storage_.shared, std::move(other.storage_.shared));
      std::destroy_at(&other.storage_.shared);
      break;
  }
  other.type_ = SqlValueType::kNull;
  other.flags_ = 0U;
  other.storage_kind_ = StorageKind::kNone;
}

SqlValue SqlValue::Text(std::string value) {
  SqlValue result;
  if (value.size() <= kInlineTextCapacity && value.capacity() <= kInlineTextCapacity) {
    std::construct_at(&result.storage_.inline_text);
    if (!value.empty()) {
      std::memcpy(result.storage_.inline_text.data(), value.data(), value.size());
    }
    result.storage_.inline_text[value.size()] = '\0';
    result.data_.text = result.storage_.inline_text.data();
    result.size_ = value.size();
    result.type_ = SqlValueType::kText;
    result.flags_ = kFlagNeedsRelease;
    result.storage_kind_ = StorageKind::kInlineText;
    return result;
  }
  auto heap = std::make_unique<std::string>(std::move(value));
  result.data_.text = heap->data();
  result.size_ = heap->size();
  std::construct_at(&result.storage_.heap_string, std::move(heap));
  result.type_ = SqlValueType::kText;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::kHeapString;
  return result;
}

SqlValue SqlValue::Blob(ByteBuffer value) noexcept {
  SqlValue result;
  std::construct_at(&result.storage_.bytes, std::move(value));
  const ByteView view = result.storage_.bytes.view();
  result.data_.blob = view.data();
  result.size_ = view.size();
  result.type_ = SqlValueType::kBlob;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::kByteBuffer;
  return result;
}

SqlValue SqlValue::Clone() const {
  SqlValue result;
  switch (type()) {
    case SqlValueType::kNull:
      break;
    case SqlValueType::kInteger:
      result = Integer(SqlValueAccess::Integer(*this));
      break;
    case SqlValueType::kReal:
      result = Real(SqlValueAccess::Real(*this));
      break;
    case SqlValueType::kText:
      result = Text(std::string{SqlValueAccess::Text(*this).bytes()});
      if (subtype() == kJsonSqlValueSubtype) {
        result.set_subtype(kJsonSqlValueSubtype);
      }
      break;
    case SqlValueType::kBlob:
      result = Blob(ByteBuffer::CopyOf(SqlValueAccess::Blob(*this)));
      break;
  }
  return result;
}

std::size_t SqlValue::owned_capacity_bytes() const noexcept {
  switch (storage_kind_) {
    case StorageKind::kNone:
      return 0U;
    case StorageKind::kInlineText:
      return kInlineTextCapacity;
    case StorageKind::kHeapString:
      return storage_.heap_string->capacity();
    case StorageKind::kByteBuffer:
    case StorageKind::kRetained:
      return storage_.bytes.capacity().value();
    case StorageKind::kShared:
      return storage_.shared->capacity().value();
  }
  return 0U;
}

SqlValue ApplyAffinity(SqlValue value, TypeAffinity affinity) {
  if (affinity == TypeAffinity::kNone || affinity == TypeAffinity::kBlob ||
      value.type() == SqlValueType::kNull || value.type() == SqlValueType::kBlob) {
    return value;
  }

  if (affinity == TypeAffinity::kText) {
    if (value.type() == SqlValueType::kInteger || value.type() == SqlValueType::kReal) {
      return SqlValue::Text(FormatNumericValue(value));
    }
    return value;
  }

  if (value.type() == SqlValueType::kText) {
    auto converted = TryApplyNumericTextAffinity(SqlValueAccess::Text(value).bytes(),
                                                 affinity == TypeAffinity::kReal
                                                     ? NumericTextConversion::kRealAffinity
                                                     : NumericTextConversion::kNumericAffinity);
    if (converted.has_value()) {
      return std::move(*converted);
    }
    return value;
  }
  if (value.type() == SqlValueType::kInteger && affinity == TypeAffinity::kReal) {
    return SqlValue::Real(static_cast<double>(SqlValueAccess::Integer(value)));
  }
  if (value.type() == SqlValueType::kReal && affinity != TypeAffinity::kReal) {
    if (const auto integer = AffinityInteger(SqlValueAccess::Real(value)); integer.has_value()) {
      return SqlValue::Integer(*integer);
    }
  }
  return value;
}

SqlValue ApplyNumericType(SqlValue value) {
  if (value.type() != SqlValueType::kText) {
    return value;
  }
  auto converted = TryApplyNumericTextAffinity(SqlValueAccess::Text(value).bytes(),
                                               NumericTextConversion::kFunctionNumericType);
  if (converted.has_value()) {
    return std::move(*converted);
  }
  return value;
}

std::optional<SqlValue> SqlValueAccess::ConvertNumericOperand(const SqlValue& value,
                                                              NumericOperandPolicy policy) {
  switch (policy) {
    case NumericOperandPolicy::Arithmetic:
      return CoerceNumericForArithmetic(value);
    case NumericOperandPolicy::Function:
      if (value.type() == SqlValueType::kText) {
        return TryApplyNumericTextAffinity(Text(value).bytes(),
                                           NumericTextConversion::kFunctionNumericType);
      }
      return std::nullopt;
  }
  std::terminate();
}

double SqlValueAccess::RealNumber(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::kNull:
      return 0.0;
    case SqlValueType::kInteger:
      return static_cast<double>(Integer(value));
    case SqlValueType::kReal:
      return Real(value);
    case SqlValueType::kText:
      return ParseRealPrefix(Text(value).bytes());
    case SqlValueType::kBlob:
      return ParseRealPrefix(AsStringView(Blob(value)));
  }
  std::terminate();
}

SqlValue CastValue(SqlValue value, CastTarget target) {
  if (value.type() == SqlValueType::kNull) {
    return value;
  }

  if (target == CastTarget::kText) {
    if (value.type() == SqlValueType::kText) {
      return value;
    }
    if (value.type() == SqlValueType::kBlob) {
      return SqlValue::Text(std::string{AsStringView(SqlValueAccess::Blob(value))});
    }
    return SqlValue::Text(FormatNumericValue(value));
  }
  if (target == CastTarget::kBlob) {
    if (value.type() == SqlValueType::kBlob) {
      return value;
    }
    const SqlValue text = CastValue(std::move(value), CastTarget::kText);
    return SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(SqlValueAccess::Text(text).bytes())));
  }
  if (target == CastTarget::kInteger) {
    if (value.type() == SqlValueType::kInteger) {
      return value;
    }
    if (value.type() == SqlValueType::kReal) {
      return SqlValue::Integer(TruncateRealToInteger(SqlValueAccess::Real(value)));
    }
    const std::string_view bytes = value.type() == SqlValueType::kText
                                       ? SqlValueAccess::Text(value).bytes()
                                       : AsStringView(SqlValueAccess::Blob(value));
    return SqlValue::Integer(ParseIntegerPrefix(bytes).value);
  }
  if (target == CastTarget::kReal) {
    if (value.type() == SqlValueType::kReal) {
      return value;
    }
    if (value.type() == SqlValueType::kInteger) {
      return SqlValue::Real(static_cast<double>(SqlValueAccess::Integer(value)));
    }
    const std::string_view bytes = value.type() == SqlValueType::kText
                                       ? SqlValueAccess::Text(value).bytes()
                                       : AsStringView(SqlValueAccess::Blob(value));
    return SqlValue::Real(ParseRealPrefix(bytes));
  }

  if (value.type() == SqlValueType::kInteger || value.type() == SqlValueType::kReal) {
    return value;
  }
  const std::string_view bytes = value.type() == SqlValueType::kText
                                     ? SqlValueAccess::Text(value).bytes()
                                     : AsStringView(SqlValueAccess::Blob(value));
  return ParseForcedNumeric(bytes);
}

SqlValue CoerceNumericForArithmetic(const SqlValue& value) {
  if (value.type() == SqlValueType::kNull || value.type() == SqlValueType::kInteger ||
      value.type() == SqlValueType::kReal) {
    return value.Clone();
  }

  const std::string_view bytes = value.type() == SqlValueType::kText
                                     ? SqlValueAccess::Text(value).bytes()
                                     : AsStringView(SqlValueAccess::Blob(value));
  const std::string_view numeric_input = BeforeFirstNull(bytes);
  const DecimalPrefix prefix = ScanDecimalPrefix(numeric_input);
  if (!prefix.has_digits) {
    return SqlValue::Integer(0);
  }
  if (!prefix.has_real_syntax) {
    const IntegerPrefix integer = ParseIntegerPrefix(bytes);
    if (integer.has_digits && !integer.overflow) {
      return SqlValue::Integer(integer.value);
    }
  }
  return SqlValue::Real(ParseDouble(numeric_input, prefix));
}

std::int64_t CoerceIntegerForBitwise(const SqlValue& value) noexcept {
  if (value.type() == SqlValueType::kInteger) {
    return SqlValueAccess::Integer(value);
  }
  if (value.type() == SqlValueType::kReal) {
    return TruncateRealToInteger(SqlValueAccess::Real(value));
  }
  if (value.type() == SqlValueType::kText) {
    return ParseIntegerPrefix(SqlValueAccess::Text(value).bytes()).value;
  }
  if (value.type() == SqlValueType::kBlob) {
    return ParseIntegerPrefix(AsStringView(SqlValueAccess::Blob(value))).value;
  }
  return 0;
}

std::uint64_t HashSqlValueForMembership(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::kNull:
      return 0;
    case SqlValueType::kInteger:
    case SqlValueType::kReal:
      return static_cast<std::uint64_t>(CoerceIntegerForBitwise(value));
    case SqlValueType::kText:
    case SqlValueType::kBlob:
      break;
    default:
      std::terminate();
  }
  const bool text = value.type() == SqlValueType::kText;
  const ByteView bytes =
      text ? AsBytes(SqlValueAccess::Text(value).bytes()) : SqlValueAccess::Blob(value);
  auto hash = static_cast<std::uint64_t>(bytes.size());
  std::uint64_t word = 0;
  const std::size_t prefix_size = std::min(bytes.size(), sizeof(word));
  if (prefix_size != 0U) {
    std::memcpy(&word, bytes.data(), prefix_size);
    hash += word;
  }
  if (text && bytes.size() >= sizeof(word)) {
    std::memcpy(&word, bytes.last(sizeof(word)).data(), sizeof(word));
    hash += word;
  }
  return hash;
}

SqlTruthValue EvaluateSqlTruth(const SqlValue& value) noexcept {
  if (value.type() == SqlValueType::kNull) {
    return SqlTruthValue::kNull;
  }
  if (value.type() == SqlValueType::kInteger) {
    return SqlValueAccess::Integer(value) == 0 ? SqlTruthValue::kFalse : SqlTruthValue::kTrue;
  }
  if (value.type() == SqlValueType::kReal) {
    return SqlValueAccess::Real(value) == 0.0 ? SqlTruthValue::kFalse : SqlTruthValue::kTrue;
  }

  const std::string_view bytes = value.type() == SqlValueType::kText
                                     ? SqlValueAccess::Text(value).bytes()
                                     : AsStringView(SqlValueAccess::Blob(value));
  const double numeric = ParseRealPrefix(bytes);
  return numeric == 0.0 ? SqlTruthValue::kFalse : SqlTruthValue::kTrue;
}

std::strong_ordering CompareSqlValues(const SqlValue& left, const SqlValue& right) noexcept {
  const int left_rank = StorageClassRank(left.type());
  const int right_rank = StorageClassRank(right.type());
  if (left_rank != right_rank) {
    return left_rank <=> right_rank;
  }

  if (left.type() == SqlValueType::kNull) {
    return std::strong_ordering::equal;
  }
  if (left_rank == 1) {
    if (left.type() == SqlValueType::kInteger && right.type() == SqlValueType::kInteger) {
      return CompareSqlIntegers(SqlValueAccess::Integer(left), SqlValueAccess::Integer(right));
    }
    if (left.type() == SqlValueType::kReal && right.type() == SqlValueType::kReal) {
      return CompareSqlReals(SqlValueAccess::Real(left), SqlValueAccess::Real(right));
    }
    if (left.type() == SqlValueType::kInteger) {
      return CompareSqlIntegerAndReal(SqlValueAccess::Integer(left), SqlValueAccess::Real(right));
    }
    return CompareSqlRealAndInteger(SqlValueAccess::Real(left), SqlValueAccess::Integer(right));
  }
  if (left.type() == SqlValueType::kText) {
    return CompareBytes(AsBytes(SqlValueAccess::Text(left).bytes()),
                        AsBytes(SqlValueAccess::Text(right).bytes()));
  }
  return CompareBytes(SqlValueAccess::Blob(left), SqlValueAccess::Blob(right));
}

SqlTruthValue EvaluateSqlComparison(const SqlValue& left, const SqlValue& right,
                                    SqlComparison comparison) noexcept {
  const bool has_null = left.type() == SqlValueType::kNull || right.type() == SqlValueType::kNull;
  if (comparison == SqlComparison::kIs || comparison == SqlComparison::kIsNot) {
    const bool equal = has_null ? left.type() == right.type()
                                : CompareSqlValues(left, right) == std::strong_ordering::equal;
    return ToTruthValue(comparison == SqlComparison::kIs ? equal : !equal);
  }
  if (has_null) {
    return SqlTruthValue::kNull;
  }

  const std::strong_ordering ordering = CompareSqlValues(left, right);
  switch (comparison) {
    case SqlComparison::kEqual:
      return ToTruthValue(ordering == std::strong_ordering::equal);
    case SqlComparison::kNotEqual:
      return ToTruthValue(ordering != std::strong_ordering::equal);
    case SqlComparison::kLess:
      return ToTruthValue(ordering == std::strong_ordering::less);
    case SqlComparison::kLessEqual:
      return ToTruthValue(ordering != std::strong_ordering::greater);
    case SqlComparison::kGreater:
      return ToTruthValue(ordering == std::strong_ordering::greater);
    case SqlComparison::kGreaterEqual:
      return ToTruthValue(ordering != std::strong_ordering::less);
    case SqlComparison::kIs:
    case SqlComparison::kIsNot:
      break;
  }
  std::terminate();
}

}  // namespace modern_sqlite
