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
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "modern_sqlite/base/coding.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite {

void SqlValueAccess::Subtract(SqlValue& output, const SqlValue& left, const SqlValue& right) {
  if (left.type() == SqlValueType::Null || right.type() == SqlValueType::Null) {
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
  return CopyByteValue(value, AsBytes(source.bytes()), SqlValueType::Text);
}

Status SqlValueAccess::CopyBlob(SqlValue& value, ByteView source) noexcept {
  return CopyByteValue(value, source, SqlValueType::Blob);
}

Result<MutableByteView> SqlValueAccess::PrepareBytes(SqlValue& value, ByteCount size) noexcept try {
  SetNull(value);
  if (size.value() > std::numeric_limits<std::uint32_t>::max() - kTerminatorBytes.value()) {
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "retained byte length exceeds the size limit"));
  }
  if (value.storage_kind_ == SqlValue::StorageKind::Retained) {
    return RetainStorage(value.storage_.scalar.owner.bytes, size, kTerminatorBytes, std::nullopt);
  }
  ByteBuffer replacement;
  auto retained = RetainStorage(replacement, size, kTerminatorBytes, std::nullopt);
  if (!retained.has_value()) {
    return std::unexpected(std::move(retained.error()));
  }
  value.storage_.scalar.owner.bytes = std::move(replacement);
  value.storage_kind_ = SqlValue::StorageKind::Retained;
  return value.storage_.scalar.owner.bytes.mutable_view().first(size.value());
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

void SqlValueAccess::CommitBytes(SqlValue& value, ByteCount size, SqlValueType type) noexcept {
  if (value.storage_kind_ != SqlValue::StorageKind::Retained ||
      size.value() > std::numeric_limits<std::uint32_t>::max() ||
      value.storage_.scalar.owner.bytes.size().value() < size.value() ||
      value.storage_.scalar.owner.bytes.size().value() - size.value() < kTerminatorBytes.value()) {
    std::terminate();
  }
  const ByteView bytes = value.storage_.scalar.owner.bytes.view().first(size.value());
  if (type == SqlValueType::Text) {
    const std::string_view sv = AsStringView(bytes);
    value.storage_.scalar.data.text = sv.data();
    value.size_ = static_cast<std::uint32_t>(sv.size());
    value.type_ = SqlValueType::Text;
    value.flags_ = 0U;
    value.subtype_ = 0U;
  } else if (type == SqlValueType::Blob) {
    value.storage_.scalar.data.blob = bytes.data();
    value.size_ = static_cast<std::uint32_t>(bytes.size());
    value.type_ = SqlValueType::Blob;
    value.flags_ = 0U;
    value.subtype_ = 0U;
  } else {
    std::terminate();
  }
}

void SqlValueAccess::ShareColumnBytes(SqlValue& value, SharedByteBuffer storage, ByteCount size,
                                      SqlValueType type) noexcept {
  if (!storage || size.value() > storage.size().value() ||
      size.value() > std::numeric_limits<std::uint32_t>::max()) {
    std::terminate();
  }
  if (storage.size().value() - size.value() < kSharedColumnTerminatorBytes.value()) {
    std::terminate();
  }
  if (type != SqlValueType::Text && type != SqlValueType::Blob) {
    std::terminate();
  }
  const ByteView bytes = storage.view().first(size.value());
  Release(value);
  std::destroy_at(&value.storage_.scalar.owner.bytes);
  std::construct_at(&value.storage_.scalar.owner.shared, std::move(storage));
  value.storage_kind_ = SqlValue::StorageKind::Shared;
  if (type == SqlValueType::Text) {
    value.storage_.scalar.data.text = AsStringView(bytes).data();
  } else {
    value.storage_.scalar.data.blob = bytes.data();
  }
  value.size_ = static_cast<std::uint32_t>(size.value());
  value.type_ = type;
  value.flags_ = SqlValue::kFlagNeedsRelease;
  value.subtype_ = 0U;
}

Status SqlValueAccess::Copy(SqlValue& destination, const SqlValue& source) noexcept {
  if (&destination == &source && !IsEphemeralBorrow(source)) {
    return {};
  }
  if (IsStaticBorrow(source)) {
    BorrowStable(destination, source);
    return {};
  }
  const std::uint8_t st = source.subtype();
  switch (source.type()) {
    case SqlValueType::Null:
      if (source.storage_kind_ == SqlValue::StorageKind::Pointer &&
          source.storage_.pointer != nullptr) {
        Release(destination);
        std::destroy_at(&destination.storage_.scalar);
        std::construct_at(&destination.storage_.pointer, source.storage_.pointer);
        destination.storage_kind_ = SqlValue::StorageKind::Pointer;
        destination.flags_ = SqlValue::kFlagNeedsRelease;
      } else {
        SetNull(destination);
      }
      destination.set_subtype(st);
      return {};
    case SqlValueType::Integer:
      SetInteger(destination, Integer(source));
      destination.set_subtype(st);
      return {};
    case SqlValueType::Real:
      SetReal(destination, Real(source));
      destination.set_subtype(st);
      return {};
    case SqlValueType::Text: {
      Status status = CopyText(destination, Text(source));
      if (status.has_value() && st != 0U) {
        destination.set_subtype(st);
      }
      return status;
    }
    case SqlValueType::Blob: {
      Status status = CopyBlob(destination, Blob(source));
      if (status.has_value() && st != 0U) {
        destination.set_subtype(st);
      }
      return status;
    }
  }
  std::terminate();
}

Status SqlValueAccess::CopyByteValue(SqlValue& value, ByteView source, SqlValueType type) noexcept
    try {
  if (value.storage_kind_ == SqlValue::StorageKind::Retained) {
    if (source.size() > std::numeric_limits<std::uint32_t>::max() - kTerminatorBytes.value()) {
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "retained byte length exceeds the size limit"));
    }
    if (value.storage_.scalar.owner.bytes.size().value() >=
        source.size() + kTerminatorBytes.value()) {
      const MutableByteView dst = value.storage_.scalar.owner.bytes.mutable_view();
      if (!source.empty()) {
        std::memmove(dst.data(), source.data(), source.size());
      }
      dst[source.size()] = std::byte{0};
      dst[source.size() + 1U] = std::byte{0};
      const ByteView view = value.storage_.scalar.owner.bytes.view().first(source.size());
      if (type == SqlValueType::Text) {
        const std::string_view sv = AsStringView(view);
        value.storage_.scalar.data.text = sv.data();
        value.size_ = static_cast<std::uint32_t>(sv.size());
        value.type_ = SqlValueType::Text;
      } else {
        value.storage_.scalar.data.blob = view.data();
        value.size_ = static_cast<std::uint32_t>(view.size());
        value.type_ = SqlValueType::Blob;
      }
      value.flags_ = 0U;
      value.subtype_ = 0U;
      return {};
    }
    auto copied = RetainBytes(value.storage_.scalar.owner.bytes, source, kTerminatorBytes);
    if (!copied.has_value()) {
      return std::unexpected(std::move(copied.error()));
    }
    const ByteView view = value.storage_.scalar.owner.bytes.view().first(source.size());
    if (type == SqlValueType::Text) {
      const std::string_view sv = AsStringView(view);
      value.storage_.scalar.data.text = sv.data();
      value.size_ = static_cast<std::uint32_t>(sv.size());
      value.type_ = SqlValueType::Text;
    } else {
      value.storage_.scalar.data.blob = view.data();
      value.size_ = static_cast<std::uint32_t>(view.size());
      value.type_ = SqlValueType::Blob;
    }
    value.flags_ = 0U;
    value.subtype_ = 0U;
    return {};
  }

  if (source.size() <= SqlValue::kInlineCapacity) {
    // Stage into a small stack buffer first so aliased self-copies (e.g. CopyBlob(v, suffix(v)))
    // remain valid while old storage is released.
    std::array<char, SqlValue::kInlineCapacity + 1U> staged{};
    if (!source.empty()) {
      std::memcpy(staged.data(), source.data(), source.size());
    }
    staged[source.size()] = '\0';
    if (value.storage_kind_ == SqlValue::StorageKind::Inline) {
      value.storage_.inline_bytes = staged;
    } else {
      if (value.storage_kind_ != SqlValue::StorageKind::None) {
        value.ReleaseAllStorage();
      }
      std::destroy_at(&value.storage_.scalar);
      std::construct_at(&value.storage_.inline_bytes, staged);
      value.storage_kind_ = SqlValue::StorageKind::Inline;
    }
    value.size_ = static_cast<std::uint32_t>(source.size());
    value.type_ = type;
    value.flags_ = SqlValue::kFlagNeedsRelease;
    value.subtype_ = 0U;
    return {};
  }

  if (source.size() > std::numeric_limits<std::uint32_t>::max() - kTerminatorBytes.value()) {
    return std::unexpected(
        Error::Create(ErrorCode::TooLarge, "retained byte length exceeds the size limit"));
  }
  ByteBuffer replacement;
  auto copied = RetainBytes(replacement, source, kTerminatorBytes);
  if (!copied.has_value()) {
    return std::unexpected(std::move(copied.error()));
  }
  if (value.storage_kind_ != SqlValue::StorageKind::None) {
    value.ReleaseAllStorage();
  }
  value.storage_.scalar.owner.bytes = std::move(replacement);
  value.storage_kind_ = SqlValue::StorageKind::Retained;
  const ByteView view = value.storage_.scalar.owner.bytes.view().first(source.size());
  if (type == SqlValueType::Text) {
    const std::string_view sv = AsStringView(view);
    value.storage_.scalar.data.text = sv.data();
    value.size_ = static_cast<std::uint32_t>(sv.size());
    value.type_ = SqlValueType::Text;
  } else {
    value.storage_.scalar.data.blob = view.data();
    value.size_ = static_cast<std::uint32_t>(view.size());
    value.type_ = SqlValueType::Blob;
  }
  value.flags_ = 0U;
  value.subtype_ = 0U;
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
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
  NumericAffinity,
  RealAffinity,
  FunctionNumericType,
};

[[nodiscard]] constexpr bool IsDigit(char value) noexcept { return IsAsciiDigit(value); }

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
  const bool force_real = conversion == NumericTextConversion::RealAffinity;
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
  if (conversion == NumericTextConversion::FunctionNumericType) {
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

[[nodiscard]] SqlValue FormatNumericSqlValue(const SqlValue& value) {
  if (value.type() == SqlValueType::Integer) {
    std::array<char, 32> buffer{};
    const auto result =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), SqlValueAccess::Integer(value));
    if (result.ec != std::errc{}) {
      std::terminate();
    }
    return SqlValue::Text(Utf8View{
        std::string_view{buffer.data(), static_cast<std::size_t>(result.ptr - buffer.data())}});
  }
  std::array<char, 64> buffer{};
  return SqlValue::Text(
      Utf8View{internal::FormatSqliteRealToBuffer(SqlValueAccess::Real(value), buffer)});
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
    case SqlValueType::Null:
      return 0;
    case SqlValueType::Integer:
    case SqlValueType::Real:
      return 1;
    case SqlValueType::Text:
      return 2;
    case SqlValueType::Blob:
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
  return value ? SqlTruthValue::True : SqlTruthValue::False;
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
    case StorageKind::None:
    case StorageKind::Inline:
      break;
    case StorageKind::Retained:
    case StorageKind::ByteBuffer:
      std::destroy_at(&storage_.scalar.owner.bytes);
      break;
    case StorageKind::Shared:
      std::destroy_at(&storage_.scalar.owner.shared);
      break;
    case StorageKind::Pointer:
      std::destroy_at(&storage_.pointer);
      break;
  }
}

void SqlValue::ReleaseNonRetainedStorage() noexcept {
  switch (storage_kind_) {
    case StorageKind::None:
    case StorageKind::Retained:
      return;
    case StorageKind::Inline:
      std::destroy_at(&storage_.inline_bytes);
      std::construct_at(&storage_.scalar);
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::ByteBuffer:
      storage_.scalar.owner.bytes = ByteBuffer{};
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::Shared:
      std::destroy_at(&storage_.scalar.owner.shared);
      std::construct_at(&storage_.scalar.owner.bytes);
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::Pointer:
      std::destroy_at(&storage_.pointer);
      std::construct_at(&storage_.scalar);
      storage_kind_ = StorageKind::None;
      return;
  }
}

void SqlValue::ReleaseAllStorage() noexcept {
  switch (storage_kind_) {
    case StorageKind::None:
      return;
    case StorageKind::Inline:
      std::destroy_at(&storage_.inline_bytes);
      std::construct_at(&storage_.scalar);
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::Retained:
    case StorageKind::ByteBuffer:
      storage_.scalar.owner.bytes = ByteBuffer{};
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::Shared:
      std::destroy_at(&storage_.scalar.owner.shared);
      std::construct_at(&storage_.scalar.owner.bytes);
      storage_kind_ = StorageKind::None;
      return;
    case StorageKind::Pointer:
      std::destroy_at(&storage_.pointer);
      std::construct_at(&storage_.scalar);
      storage_kind_ = StorageKind::None;
      return;
  }
}

void SqlValue::MoveStorageFrom(SqlValue& other) noexcept {
  switch (other.storage_kind_) {
    case StorageKind::None:
    case StorageKind::Inline:
      break;
    case StorageKind::Retained:
    case StorageKind::ByteBuffer:
      storage_.scalar.data = other.storage_.scalar.data;
      storage_.scalar.owner.bytes = std::move(other.storage_.scalar.owner.bytes);
      break;
    case StorageKind::Shared:
      storage_.scalar.data = other.storage_.scalar.data;
      std::destroy_at(&storage_.scalar.owner.bytes);
      std::construct_at(&storage_.scalar.owner.shared,
                        std::move(other.storage_.scalar.owner.shared));
      std::destroy_at(&other.storage_.scalar.owner.shared);
      std::construct_at(&other.storage_.scalar.owner.bytes);
      break;
    case StorageKind::Pointer:
      std::destroy_at(&storage_.scalar);
      std::construct_at(&storage_.pointer, std::move(other.storage_.pointer));
      std::destroy_at(&other.storage_.pointer);
      std::construct_at(&other.storage_.scalar);
      break;
  }
  other.size_ = 0U;
  other.type_ = SqlValueType::Null;
  other.flags_ = 0U;
  other.storage_kind_ = StorageKind::None;
  other.subtype_ = 0U;
}

SqlValue SqlValue::Text(std::string value) {
  if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::length_error("SqlValue text exceeds 4 GiB limit");
  }
  SqlValue result;
  const std::size_t sso_cap = std::string{}.capacity();
  if (value.size() <= kInlineCapacity && value.capacity() <= sso_cap) {
    std::destroy_at(&result.storage_.scalar);
    std::construct_at(&result.storage_.inline_bytes);
    if (!value.empty()) {
      std::memcpy(result.storage_.inline_bytes.data(), value.data(), value.size());
    }
    result.storage_.inline_bytes[value.size()] = '\0';
    result.size_ = static_cast<std::uint32_t>(value.size());
    result.type_ = SqlValueType::Text;
    result.flags_ = kFlagNeedsRelease;
    result.storage_kind_ = StorageKind::Inline;
    return result;
  }
  const std::size_t cap = std::max(value.capacity(), value.size());
  if (cap > std::numeric_limits<std::size_t>::max() - 1U) {
    throw std::length_error("SqlValue text capacity overflow");
  }
  ByteBuffer owned{ByteCount{cap + 1U}};
  if (!value.empty()) {
    std::memcpy(owned.mutable_view().data(), value.data(), value.size());
  }
  result.storage_.scalar.owner.bytes = std::move(owned);
  result.storage_.scalar.data.text = AsStringView(result.storage_.scalar.owner.bytes.view()).data();
  result.size_ = static_cast<std::uint32_t>(value.size());
  result.type_ = SqlValueType::Text;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::ByteBuffer;
  return result;
}

SqlValue SqlValue::Text(Utf8View value) {
  const std::string_view bytes = value.bytes();
  if (bytes.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::length_error("SqlValue text exceeds 4 GiB limit");
  }
  SqlValue result;
  if (bytes.size() <= kInlineCapacity) {
    std::destroy_at(&result.storage_.scalar);
    std::construct_at(&result.storage_.inline_bytes);
    if (!bytes.empty()) {
      std::memcpy(result.storage_.inline_bytes.data(), bytes.data(), bytes.size());
    }
    result.storage_.inline_bytes[bytes.size()] = '\0';
    result.size_ = static_cast<std::uint32_t>(bytes.size());
    result.type_ = SqlValueType::Text;
    result.flags_ = kFlagNeedsRelease;
    result.storage_kind_ = StorageKind::Inline;
    return result;
  }
  if (bytes.size() > std::numeric_limits<std::size_t>::max() - 1U) {
    throw std::length_error("SqlValue text capacity overflow");
  }
  ByteBuffer owned{ByteCount{bytes.size() + 1U}};
  std::memcpy(owned.mutable_view().data(), bytes.data(), bytes.size());
  result.storage_.scalar.owner.bytes = std::move(owned);
  result.storage_.scalar.data.text = AsStringView(result.storage_.scalar.owner.bytes.view()).data();
  result.size_ = static_cast<std::uint32_t>(bytes.size());
  result.type_ = SqlValueType::Text;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::ByteBuffer;
  return result;
}

SqlValue SqlValue::Blob(ByteBuffer value) noexcept {
  if (value.size().value() > std::numeric_limits<std::uint32_t>::max()) {
    std::terminate();
  }
  SqlValue result;
  if (value.empty()) {
    result.storage_.scalar.data.blob = nullptr;
    result.size_ = 0U;
    result.type_ = SqlValueType::Blob;
    return result;
  }
  result.storage_.scalar.owner.bytes = std::move(value);
  const ByteView view = result.storage_.scalar.owner.bytes.view();
  result.storage_.scalar.data.blob = view.data();
  result.size_ = static_cast<std::uint32_t>(view.size());
  result.type_ = SqlValueType::Blob;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::ByteBuffer;
  return result;
}

SqlValue SqlValue::Pointer(void* ptr, const char* type_name, void (*destructor)(void*)) {
  SqlValue result;
  if (ptr == nullptr) {
    return result;
  }
  auto payload = std::make_shared<PointerPayload>();
  payload->ptr = ptr;
  payload->type_name = type_name;
  payload->destructor = destructor;
  std::destroy_at(&result.storage_.scalar);
  std::construct_at(&result.storage_.pointer, std::move(payload));
  result.type_ = SqlValueType::Null;
  result.flags_ = kFlagNeedsRelease;
  result.storage_kind_ = StorageKind::Pointer;
  return result;
}

void* SqlValue::pointer_value(const char* type_name) const noexcept {
  if (type_ != SqlValueType::Null || storage_kind_ != StorageKind::Pointer ||
      storage_.pointer == nullptr || type_name == nullptr ||
      storage_.pointer->type_name == nullptr) {
    return nullptr;
  }
  return std::strcmp(storage_.pointer->type_name, type_name) == 0 ? storage_.pointer->ptr : nullptr;
}

SqlValue SqlValue::Clone() const {
  SqlValue result;
  switch (type()) {
    case SqlValueType::Null:
      if (storage_kind_ == StorageKind::Pointer && storage_.pointer != nullptr) {
        std::destroy_at(&result.storage_.scalar);
        std::construct_at(&result.storage_.pointer, storage_.pointer);
        result.flags_ = kFlagNeedsRelease;
        result.storage_kind_ = StorageKind::Pointer;
      }
      break;
    case SqlValueType::Integer:
      result = Integer(SqlValueAccess::Integer(*this));
      break;
    case SqlValueType::Real:
      result = Real(SqlValueAccess::Real(*this));
      break;
    case SqlValueType::Text: {
      const std::string_view bytes = SqlValueAccess::Text(*this).bytes();
      if (bytes.size() <= kInlineCapacity) {
        std::destroy_at(&result.storage_.scalar);
        std::construct_at(&result.storage_.inline_bytes);
        if (!bytes.empty()) {
          std::memcpy(result.storage_.inline_bytes.data(), bytes.data(), bytes.size());
        }
        result.storage_.inline_bytes[bytes.size()] = '\0';
        result.size_ = static_cast<std::uint32_t>(bytes.size());
        result.type_ = SqlValueType::Text;
        result.flags_ = kFlagNeedsRelease;
        result.storage_kind_ = StorageKind::Inline;
      } else {
        if (bytes.size() > std::numeric_limits<std::size_t>::max() - 1U) {
          throw std::length_error("SqlValue text capacity overflow");
        }
        ByteBuffer owned{ByteCount{bytes.size() + 1U}};
        std::memcpy(owned.mutable_view().data(), bytes.data(), bytes.size());
        result.storage_.scalar.owner.bytes = std::move(owned);
        result.storage_.scalar.data.text =
            AsStringView(result.storage_.scalar.owner.bytes.view()).data();
        result.size_ = static_cast<std::uint32_t>(bytes.size());
        result.type_ = SqlValueType::Text;
        result.flags_ = kFlagNeedsRelease;
        result.storage_kind_ = StorageKind::ByteBuffer;
      }
      break;
    }
    case SqlValueType::Blob: {
      const ByteView bytes = SqlValueAccess::Blob(*this);
      if (bytes.size() <= kInlineCapacity) {
        std::destroy_at(&result.storage_.scalar);
        std::construct_at(&result.storage_.inline_bytes);
        if (!bytes.empty()) {
          std::memcpy(result.storage_.inline_bytes.data(), bytes.data(), bytes.size());
        }
        result.storage_.inline_bytes[bytes.size()] = '\0';
        result.size_ = static_cast<std::uint32_t>(bytes.size());
        result.type_ = SqlValueType::Blob;
        result.flags_ = kFlagNeedsRelease;
        result.storage_kind_ = StorageKind::Inline;
      } else {
        result = Blob(ByteBuffer::CopyOf(bytes));
      }
      break;
    }
  }
  if (subtype_ != 0U) {
    result.set_subtype(subtype_);
  }
  return result;
}

std::size_t SqlValue::owned_capacity_bytes() const noexcept {
  switch (storage_kind_) {
    case StorageKind::None:
    case StorageKind::Inline:
      return 0U;
    case StorageKind::Retained:
    case StorageKind::ByteBuffer:
      return storage_.scalar.owner.bytes.capacity().value();
    case StorageKind::Shared:
      return storage_.scalar.owner.shared.capacity().value();
    case StorageKind::Pointer:
      return sizeof(PointerPayload);
  }
  return 0U;
}

SqlValue ApplyAffinity(SqlValue value, TypeAffinity affinity) {
  if (affinity == TypeAffinity::None || affinity == TypeAffinity::Blob ||
      value.type() == SqlValueType::Null || value.type() == SqlValueType::Blob) {
    return value;
  }

  if (affinity == TypeAffinity::Text) {
    if (value.type() == SqlValueType::Integer || value.type() == SqlValueType::Real) {
      return FormatNumericSqlValue(value);
    }
    return value;
  }

  if (value.type() == SqlValueType::Text) {
    auto converted = TryApplyNumericTextAffinity(SqlValueAccess::Text(value).bytes(),
                                                 affinity == TypeAffinity::Real
                                                     ? NumericTextConversion::RealAffinity
                                                     : NumericTextConversion::NumericAffinity);
    if (converted.has_value()) {
      return std::move(*converted);
    }
    return value;
  }
  if (value.type() == SqlValueType::Integer && affinity == TypeAffinity::Real) {
    return SqlValue::Real(static_cast<double>(SqlValueAccess::Integer(value)));
  }
  if (value.type() == SqlValueType::Real && affinity != TypeAffinity::Real) {
    if (const auto integer = AffinityInteger(SqlValueAccess::Real(value)); integer.has_value()) {
      return SqlValue::Integer(*integer);
    }
  }
  return value;
}

SqlValue ApplyNumericType(SqlValue value) {
  if (value.type() != SqlValueType::Text) {
    return value;
  }
  auto converted = TryApplyNumericTextAffinity(SqlValueAccess::Text(value).bytes(),
                                               NumericTextConversion::FunctionNumericType);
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
      if (value.type() == SqlValueType::Text) {
        return TryApplyNumericTextAffinity(Text(value).bytes(),
                                           NumericTextConversion::FunctionNumericType);
      }
      return std::nullopt;
  }
  std::terminate();
}

double SqlValueAccess::RealNumber(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return 0.0;
    case SqlValueType::Integer:
      return static_cast<double>(Integer(value));
    case SqlValueType::Real:
      return Real(value);
    case SqlValueType::Text:
      return ParseRealPrefix(Text(value).bytes());
    case SqlValueType::Blob:
      return ParseRealPrefix(AsStringView(Blob(value)));
  }
  std::terminate();
}

SqlValue CastValue(SqlValue value, CastTarget target) {
  if (value.type() == SqlValueType::Null) {
    return value;
  }

  if (target == CastTarget::Text) {
    if (value.type() == SqlValueType::Text) {
      return value;
    }
    if (value.type() == SqlValueType::Blob) {
      return SqlValue::Text(Utf8View{AsStringView(SqlValueAccess::Blob(value))});
    }
    return FormatNumericSqlValue(value);
  }
  if (target == CastTarget::Blob) {
    if (value.type() == SqlValueType::Blob) {
      return value;
    }
    const SqlValue text = CastValue(std::move(value), CastTarget::Text);
    return SqlValue::Blob(ByteBuffer::CopyOf(AsBytes(SqlValueAccess::Text(text).bytes())));
  }
  if (target == CastTarget::Integer) {
    if (value.type() == SqlValueType::Integer) {
      return value;
    }
    if (value.type() == SqlValueType::Real) {
      return SqlValue::Integer(TruncateRealToInteger(SqlValueAccess::Real(value)));
    }
    const std::string_view bytes = value.type() == SqlValueType::Text
                                       ? SqlValueAccess::Text(value).bytes()
                                       : AsStringView(SqlValueAccess::Blob(value));
    return SqlValue::Integer(ParseIntegerPrefix(bytes).value);
  }
  if (target == CastTarget::Real) {
    if (value.type() == SqlValueType::Real) {
      return value;
    }
    if (value.type() == SqlValueType::Integer) {
      return SqlValue::Real(static_cast<double>(SqlValueAccess::Integer(value)));
    }
    const std::string_view bytes = value.type() == SqlValueType::Text
                                       ? SqlValueAccess::Text(value).bytes()
                                       : AsStringView(SqlValueAccess::Blob(value));
    return SqlValue::Real(ParseRealPrefix(bytes));
  }

  if (value.type() == SqlValueType::Integer || value.type() == SqlValueType::Real) {
    return value;
  }
  const std::string_view bytes = value.type() == SqlValueType::Text
                                     ? SqlValueAccess::Text(value).bytes()
                                     : AsStringView(SqlValueAccess::Blob(value));
  return ParseForcedNumeric(bytes);
}

SqlValue CoerceNumericForArithmetic(const SqlValue& value) {
  if (value.type() == SqlValueType::Null || value.type() == SqlValueType::Integer ||
      value.type() == SqlValueType::Real) {
    return value.Clone();
  }

  const std::string_view bytes = value.type() == SqlValueType::Text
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
  if (value.type() == SqlValueType::Integer) {
    return SqlValueAccess::Integer(value);
  }
  if (value.type() == SqlValueType::Real) {
    return TruncateRealToInteger(SqlValueAccess::Real(value));
  }
  if (value.type() == SqlValueType::Text) {
    return ParseIntegerPrefix(SqlValueAccess::Text(value).bytes()).value;
  }
  if (value.type() == SqlValueType::Blob) {
    return ParseIntegerPrefix(AsStringView(SqlValueAccess::Blob(value))).value;
  }
  return 0;
}

std::uint64_t HashSqlValueForMembership(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return 0;
    case SqlValueType::Integer:
    case SqlValueType::Real:
      return static_cast<std::uint64_t>(CoerceIntegerForBitwise(value));
    case SqlValueType::Text:
    case SqlValueType::Blob:
      break;
    default:
      std::terminate();
  }
  const bool text = value.type() == SqlValueType::Text;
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
  if (value.type() == SqlValueType::Null) {
    return SqlTruthValue::Null;
  }
  if (value.type() == SqlValueType::Integer) {
    return SqlValueAccess::Integer(value) == 0 ? SqlTruthValue::False : SqlTruthValue::True;
  }
  if (value.type() == SqlValueType::Real) {
    return SqlValueAccess::Real(value) == 0.0 ? SqlTruthValue::False : SqlTruthValue::True;
  }

  const std::string_view bytes = value.type() == SqlValueType::Text
                                     ? SqlValueAccess::Text(value).bytes()
                                     : AsStringView(SqlValueAccess::Blob(value));
  const double numeric = ParseRealPrefix(bytes);
  return numeric == 0.0 ? SqlTruthValue::False : SqlTruthValue::True;
}

std::strong_ordering CompareSqlValues(const SqlValue& left, const SqlValue& right) noexcept {
  const int left_rank = StorageClassRank(left.type());
  const int right_rank = StorageClassRank(right.type());
  if (left_rank != right_rank) {
    return left_rank <=> right_rank;
  }

  if (left.type() == SqlValueType::Null) {
    return std::strong_ordering::equal;
  }
  if (left_rank == 1) {
    if (left.type() == SqlValueType::Integer && right.type() == SqlValueType::Integer) {
      return CompareSqlIntegers(SqlValueAccess::Integer(left), SqlValueAccess::Integer(right));
    }
    if (left.type() == SqlValueType::Real && right.type() == SqlValueType::Real) {
      return CompareSqlReals(SqlValueAccess::Real(left), SqlValueAccess::Real(right));
    }
    if (left.type() == SqlValueType::Integer) {
      return CompareSqlIntegerAndReal(SqlValueAccess::Integer(left), SqlValueAccess::Real(right));
    }
    return CompareSqlRealAndInteger(SqlValueAccess::Real(left), SqlValueAccess::Integer(right));
  }
  if (left.type() == SqlValueType::Text) {
    return CompareBytes(AsBytes(SqlValueAccess::Text(left).bytes()),
                        AsBytes(SqlValueAccess::Text(right).bytes()));
  }
  return CompareBytes(SqlValueAccess::Blob(left), SqlValueAccess::Blob(right));
}

SqlTruthValue EvaluateSqlComparison(const SqlValue& left, const SqlValue& right,
                                    SqlComparison comparison) noexcept {
  const bool has_null = left.type() == SqlValueType::Null || right.type() == SqlValueType::Null;
  if (comparison == SqlComparison::Is || comparison == SqlComparison::IsNot) {
    const bool equal = has_null ? left.type() == right.type()
                                : CompareSqlValues(left, right) == std::strong_ordering::equal;
    return ToTruthValue(comparison == SqlComparison::Is ? equal : !equal);
  }
  if (has_null) {
    return SqlTruthValue::Null;
  }

  const std::strong_ordering ordering = CompareSqlValues(left, right);
  switch (comparison) {
    case SqlComparison::Equal:
      return ToTruthValue(ordering == std::strong_ordering::equal);
    case SqlComparison::NotEqual:
      return ToTruthValue(ordering != std::strong_ordering::equal);
    case SqlComparison::Less:
      return ToTruthValue(ordering == std::strong_ordering::less);
    case SqlComparison::LessEqual:
      return ToTruthValue(ordering != std::strong_ordering::greater);
    case SqlComparison::Greater:
      return ToTruthValue(ordering == std::strong_ordering::greater);
    case SqlComparison::GreaterEqual:
      return ToTruthValue(ordering != std::strong_ordering::less);
    case SqlComparison::Is:
    case SqlComparison::IsNot:
      break;
  }
  std::terminate();
}

}  // namespace modern_sqlite
