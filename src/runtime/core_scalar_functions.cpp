#include "core_scalar_functions.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "function_registry_internal.hpp"
#include "like_match.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::core_scalar {
namespace {

using runtime_detail::BorrowedSqlText;
using runtime_detail::BorrowSqlText;
using runtime_detail::LengthResult;
using runtime_detail::TextRepresentation;
using runtime_detail::TruncateAtNulFast;
using runtime_detail::TypeofResult;

constexpr std::size_t kDefaultMaximumScalarBytes = 1'000'000'000U;
constexpr std::size_t kMaximumPatternBytes = 50'000U;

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

[[nodiscard]] std::int64_t ArgumentAsInteger(const SqlValue& value) noexcept {
  if (value.type() == SqlValueType::Integer) {
    return SqlValueAccess::Integer(value);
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

enum class TrimMode : std::uint8_t {
  Both,
  Left,
  Right,
};

[[nodiscard]] Result<SqlValue> TrimImpl(std::span<const SqlValue> arguments, TrimMode mode) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  const BorrowedSqlText borrowed_input = BorrowSqlText(arguments[0]);
  const std::string_view view = borrowed_input.bytes();
  std::optional<BorrowedSqlText> borrowed_chars;
  std::string_view chars = " ";
  if (arguments.size() == 2U) {
    borrowed_chars.emplace(BorrowSqlText(arguments[1]));
    chars = TruncateAtNulFast(borrowed_chars->bytes());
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
  if (mode == TrimMode::Both || mode == TrimMode::Left) {
    while (begin_byte < view.size()) {
      const std::size_t next = AdvanceUtf8Character(view, begin_byte);
      if (!is_trimmed(view.substr(begin_byte, next - begin_byte))) {
        break;
      }
      begin_byte = next;
    }
  }

  std::size_t end_byte = view.size();
  if (mode == TrimMode::Both || mode == TrimMode::Right) {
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

[[nodiscard]] std::string_view BorrowNulTruncatedText(const SqlValue& value, std::string& owned) {
  if (value.type() == SqlValueType::Text) [[likely]] {
    return TruncateAtNulFast(SqlValueAccess::Text(value).bytes());
  }
  owned = TextRepresentation(value);
  return TruncateAtNulFast(owned);
}

}  // namespace

Result<SqlValue> TypeofFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return TypeofResult(arguments.front().type());
}

Result<SqlValue> LengthFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments.front();
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue{};
    case SqlValueType::Blob:
      return LengthResult(SqlValueAccess::Blob(value).size());
    case SqlValueType::Text:
      return LengthResult(CountSqliteUtf8Characters(SqlValueAccess::Text(value).bytes()));
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return LengthResult(SqlValueAccess::Text(text).bytes().size());
    }
  }
  std::terminate();
}

Result<SqlValue> AbsFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments.front();
  if (value.type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (value.type() == SqlValueType::Integer) {
    const std::int64_t integer = SqlValueAccess::Integer(value);
    if (integer == std::numeric_limits<std::int64_t>::min()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "integer overflow"));
    }
    return SqlValue::Integer(integer < 0 ? -integer : integer);
  }
  const auto bits = std::bit_cast<std::uint64_t>(SqlValueAccess::RealNumber(value));
  const std::uint64_t mag = bits & 0x7fffffffffffffffULL;
  return SqlValue::Real(std::bit_cast<double>(mag != 0ULL ? mag : bits));
}

Result<SqlValue> LowerFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return ConvertAsciiCase(arguments, false);
}

Result<SqlValue> UpperFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return ConvertAsciiCase(arguments, true);
}

Result<SqlValue> SignFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  std::optional<SqlValue> converted;
  const SqlValue& numeric = SqlValueAccess::NumericOperand(
      arguments.front(), converted, SqlValueAccess::NumericOperandPolicy::Function);
  if (numeric.type() == SqlValueType::Integer) {
    const std::int64_t integer = SqlValueAccess::Integer(numeric);
    return SqlValue::Integer(integer < 0 ? -1 : integer > 0 ? 1 : 0);
  }
  if (numeric.type() == SqlValueType::Real) {
    const double real = SqlValueAccess::Real(numeric);
    return SqlValue::Integer(real < 0.0 ? -1 : real > 0.0 ? 1 : 0);
  }
  return SqlValue{};
}

Result<SqlValue> NullifFunction(const ScalarFunctionContext& context,
                                std::span<const SqlValue> arguments) {
  if (CompareSqlValues(arguments[0], arguments[1], context.collation()) ==
      std::weak_ordering::equivalent) {
    return SqlValue{};
  }
  return arguments[0].Clone();
}

Result<SqlValue> MinFunction(const ScalarFunctionContext& context,
                             std::span<const SqlValue> arguments) {
  return MinMaxFunction(context, arguments, true);
}

Result<SqlValue> MaxFunction(const ScalarFunctionContext& context,
                             std::span<const SqlValue> arguments) {
  return MinMaxFunction(context, arguments, false);
}

Result<SqlValue> SubstrFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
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
    const ByteView bytes = SqlValueAccess::Blob(arguments[0]);
    const auto [begin, end] = ComputeSubstrSlice(
        SubstrSliceArgs{.total_units = bytes.size(), .start = start, .length = length});
    return SqlValue::Blob(ByteBuffer::CopyOf(bytes.subspan(begin, end - begin)));
  }

  const BorrowedSqlText borrowed = BorrowSqlText(arguments[0]);
  const std::string_view text = TruncateAtNulFast(borrowed.bytes());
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

Result<SqlValue> TrimFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, TrimMode::Both);
}

Result<SqlValue> LtrimFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, TrimMode::Left);
}

Result<SqlValue> RtrimFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  return TrimImpl(arguments, TrimMode::Right);
}

Result<SqlValue> ReplaceFunction(const ScalarFunctionContext&,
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

Result<SqlValue> InstrFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  if (arguments[0].type() == SqlValueType::Blob && arguments[1].type() == SqlValueType::Blob) {
    const std::string_view haystack = AsStringView(SqlValueAccess::Blob(arguments[0]));
    const std::string_view needle = AsStringView(SqlValueAccess::Blob(arguments[1]));
    if (needle.empty()) {
      return SqlValue::Integer(1);
    }
    const std::size_t found = haystack.find(needle);
    if (found == std::string_view::npos) {
      return SqlValue::Integer(0);
    }
    return SqlValue::Integer(static_cast<std::int64_t>(found) + 1);
  }

  const BorrowedSqlText borrowed_haystack = BorrowSqlText(arguments[0]);
  const BorrowedSqlText borrowed_needle = BorrowSqlText(arguments[1]);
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

Result<SqlValue> RoundFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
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

Result<SqlValue> HexFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  if (value.type() == SqlValueType::Null) {
    return SqlValue::Text(std::string{});
  }
  if (value.type() == SqlValueType::Blob) {
    const ByteView bytes = SqlValueAccess::Blob(value);
    if (bytes.size() > kDefaultMaximumScalarBytes / 2U) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    return SqlValue::Text(EncodeUpperHex(AsStringView(bytes)));
  }
  const BorrowedSqlText borrowed = BorrowSqlText(value);
  const std::string_view text = borrowed.bytes();
  if (text.size() > kDefaultMaximumScalarBytes / 2U) {
    return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
  }
  return SqlValue::Text(EncodeUpperHex(text));
}

Result<SqlValue> QuoteFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue::Text(std::string{"NULL"});
    case SqlValueType::Integer:
      return SqlValue::Text(TextRepresentation(value));
    case SqlValueType::Real: {
      const double real = SqlValueAccess::Real(value);
      if (std::isinf(real)) {
        return SqlValue::Text(std::string{real < 0.0 ? "-9.0e+999" : "9.0e+999"});
      }
      if (std::isnan(real)) {
        return SqlValue::Text(std::string{"NULL"});
      }
      return SqlValue::Text(TextRepresentation(value));
    }
    case SqlValueType::Blob: {
      const ByteView bytes = SqlValueAccess::Blob(value);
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
      const std::string_view text = TruncateAtNulFast(SqlValueAccess::Text(value).bytes());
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

Result<SqlValue> ZeroblobFunction(const ScalarFunctionContext&,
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

Result<SqlValue> UnicodeFunction(const ScalarFunctionContext&,
                                 std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const std::string text = TextRepresentation(arguments[0]);
  if (text.empty() || text[0] == '\0') {
    return SqlValue{};
  }
  std::size_t offset = 0U;
  const std::uint32_t cp = runtime_detail::NextPatternCodepoint(text, offset);
  return SqlValue::Integer(cp <= 0x10FFFFU ? static_cast<std::int64_t>(cp) : 0xFFFD);
}

Result<SqlValue> CharFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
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

Result<SqlValue> OctetLengthFunction(const ScalarFunctionContext&,
                                     std::span<const SqlValue> arguments) {
  const SqlValue& value = arguments[0];
  switch (value.type()) {
    case SqlValueType::Null:
      return SqlValue{};
    case SqlValueType::Blob:
      return LengthResult(SqlValueAccess::Blob(value).size());
    case SqlValueType::Text:
      return LengthResult(SqlValueAccess::Text(value).bytes().size());
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      const SqlValue text = CastValue(value.Clone(), CastTarget::Text);
      return LengthResult(SqlValueAccess::Text(text).bytes().size());
    }
  }
  std::terminate();
}

Result<SqlValue> LikeFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  for (const SqlValue& argument : arguments) {
    if (argument.type() == SqlValueType::Null) {
      return SqlValue{};
    }
  }
  std::string owned_pattern;
  const std::string_view pattern_text = BorrowNulTruncatedText(arguments[0], owned_pattern);
  if (pattern_text.size() > kMaximumPatternBytes) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "LIKE or GLOB pattern too complex"));
  }
  std::optional<std::uint32_t> escape;
  if (arguments.size() == 3U) {
    std::string owned_escape;
    const std::string_view escape_text = BorrowNulTruncatedText(arguments[2], owned_escape);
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
  const std::string_view target_text = BorrowNulTruncatedText(arguments[1], owned_target);
  return SqlValue::Integer(runtime_detail::MatchLikeUtf8(pattern_text, target_text, escape) ? 1
                                                                                            : 0);
}

Result<SqlValue> GlobFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  if (arguments[0].type() == SqlValueType::Null || arguments[1].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  std::string owned_pattern;
  const std::string_view pattern_text = BorrowNulTruncatedText(arguments[0], owned_pattern);
  if (pattern_text.size() > kMaximumPatternBytes) {
    return std::unexpected(Error::Create(ErrorCode::Generic, "LIKE or GLOB pattern too complex"));
  }
  std::string owned_target;
  const std::string_view target_text = BorrowNulTruncatedText(arguments[1], owned_target);
  return SqlValue::Integer(runtime_detail::MatchGlobUtf8(pattern_text, target_text) ? 1 : 0);
}

}  // namespace modern_sqlite::core_scalar
