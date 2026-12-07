#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/printf_core.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "printf_internal.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::printf_fn {
namespace {

[[nodiscard]] bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

[[nodiscard]] std::string ValueToText(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::Null:
      return {};
    case SqlValueType::Integer:
      return std::to_string(SqlValueAccess::Integer(value));
    case SqlValueType::Real:
      return internal::FormatSqliteReal(SqlValueAccess::Real(value));
    case SqlValueType::Text: {
      const std::string_view sv = SqlValueAccess::Text(value).bytes();
      return {sv.data(), sv.size()};
    }
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return {reinterpret_cast<const char*>(bv.data()), bv.size()};
    }
  }
  return {};
}

[[nodiscard]] std::int64_t ParseLeadingInt64(std::string_view text) noexcept {
  std::size_t pos = 0U;
  while (pos < text.size() && IsAsciiSpace(text[pos])) {
    ++pos;
  }
  if (pos >= text.size()) {
    return 0;
  }
  bool negative = false;
  if (text[pos] == '-') {
    negative = true;
    ++pos;
  } else if (text[pos] == '+') {
    ++pos;
  }
  while (pos < text.size() && text[pos] == '0') {
    ++pos;
  }
  std::uint64_t acc = 0U;
  bool overflow = false;
  constexpr auto kMaxPos = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  constexpr std::uint64_t kMaxNeg = kMaxPos + 1U;
  const std::uint64_t limit = negative ? kMaxNeg : kMaxPos;
  while (pos < text.size() && IsAsciiDigit(text[pos])) {
    const auto digit = static_cast<std::uint64_t>(text[pos] - '0');
    if (acc > (limit - digit) / 10U) {
      overflow = true;
    } else {
      acc = acc * 10U + digit;
    }
    ++pos;
  }
  if (overflow) {
    return negative ? std::numeric_limits<std::int64_t>::min()
                    : std::numeric_limits<std::int64_t>::max();
  }
  if (negative) {
    if (acc == kMaxNeg) {
      return std::numeric_limits<std::int64_t>::min();
    }
    return -static_cast<std::int64_t>(acc);
  }
  return static_cast<std::int64_t>(acc);
}

[[nodiscard]] double ParseLeadingDouble(std::string_view text) noexcept {
  std::size_t pos = 0U;
  while (pos < text.size() && IsAsciiSpace(text[pos])) {
    ++pos;
  }
  if (pos >= text.size()) {
    return 0.0;
  }
  const std::size_t start = pos;
  if (text[pos] == '+' || text[pos] == '-') {
    ++pos;
  }
  bool has_digits = false;
  while (pos < text.size() && IsAsciiDigit(text[pos])) {
    has_digits = true;
    ++pos;
  }
  if (pos < text.size() && text[pos] == '.') {
    ++pos;
    while (pos < text.size() && IsAsciiDigit(text[pos])) {
      has_digits = true;
      ++pos;
    }
  }
  if (!has_digits) {
    return 0.0;
  }
  if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
    const std::size_t exp_start = pos;
    ++pos;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
      ++pos;
    }
    bool exp_digits = false;
    while (pos < text.size() && IsAsciiDigit(text[pos])) {
      exp_digits = true;
      ++pos;
    }
    if (!exp_digits) {
      pos = exp_start;
    }
  }
  std::string_view token = text;
  token.remove_prefix(start);
  token.remove_suffix(text.size() - pos);
  const double parsed = internal::ParseSqliteReal(token);
  return std::isnan(parsed) ? 0.0 : parsed;
}

[[nodiscard]] std::int64_t ValueToInt64(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return 0;
    case SqlValueType::Integer:
      return SqlValueAccess::Integer(value);
    case SqlValueType::Real: {
      const double rv = SqlValueAccess::Real(value);
      if (std::isnan(rv)) {
        return 0;
      }
      if (rv >= 9223372036854775808.0) {
        return std::numeric_limits<std::int64_t>::max();
      }
      if (rv <= -9223372036854775808.0) {
        return std::numeric_limits<std::int64_t>::min();
      }
      return static_cast<std::int64_t>(rv);
    }
    case SqlValueType::Text:
      return ParseLeadingInt64(SqlValueAccess::Text(value).bytes());
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return ParseLeadingInt64(
          std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()});
    }
  }
  return 0;
}

[[nodiscard]] double ValueToReal(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return 0.0;
    case SqlValueType::Integer:
      return static_cast<double>(SqlValueAccess::Integer(value));
    case SqlValueType::Real:
      return SqlValueAccess::Real(value);
    case SqlValueType::Text:
      return ParseLeadingDouble(SqlValueAccess::Text(value).bytes());
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return ParseLeadingDouble(
          std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()});
    }
  }
  return 0.0;
}

[[nodiscard]] std::size_t LeadingUtf8CharLength(std::string_view s) noexcept {
  if (s.empty()) {
    return 0U;
  }
  const auto lead = static_cast<std::uint8_t>(static_cast<unsigned char>(s[0]));
  std::size_t step = 1U;
  if ((lead & 0x80U) == 0U) {
    step = 1U;
  } else if ((lead & 0xE0U) == 0xC0U) {
    step = 2U;
  } else if ((lead & 0xF0U) == 0xE0U) {
    step = 3U;
  } else if ((lead & 0xF8U) == 0xF0U) {
    step = 4U;
  }
  return std::min(step, s.size());
}

class SqlValuePrintfSource final : public PrintfArgSource {
 public:
  explicit SqlValuePrintfSource(std::span<const SqlValue> args) noexcept : args_(args) {}

  [[nodiscard]] std::int64_t NextInt64(PrintfIntLength) noexcept override {
    return ValueToInt64(NextArg());
  }

  [[nodiscard]] std::uint64_t NextUint64(PrintfIntLength) noexcept override {
    return std::bit_cast<std::uint64_t>(ValueToInt64(NextArg()));
  }

  [[nodiscard]] std::uint64_t NextPointer() noexcept override {
    return std::bit_cast<std::uint64_t>(ValueToInt64(NextArg()));
  }

  [[nodiscard]] double NextDouble() noexcept override { return ValueToReal(NextArg()); }

  [[nodiscard]] std::int64_t NextDynamicInt() noexcept override { return ValueToInt64(NextArg()); }

  [[nodiscard]] Result<PrintfStringArg> NextString(bool, std::optional<std::size_t>,
                                                   std::string& scratch) override {
    const SqlValue& arg = NextArg();
    if (arg.type() == SqlValueType::Null) {
      return PrintfStringArg{.value = {}, .is_null = true};
    }
    if (arg.type() == SqlValueType::Text) {
      return PrintfStringArg{.value = SqlValueAccess::Text(arg).bytes(), .is_null = false};
    }
    if (arg.type() == SqlValueType::Blob) {
      const ByteView bv = SqlValueAccess::Blob(arg);
      return PrintfStringArg{
          .value = std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()},
          .is_null = false,
      };
    }
    scratch = ValueToText(arg);
    return PrintfStringArg{.value = scratch, .is_null = false};
  }

  [[nodiscard]] Result<std::string_view> NextChar(std::string& scratch) override {
    scratch = ValueToText(NextArg());
    if (scratch.empty()) {
      scratch.assign(1U, '\0');
      return std::string_view{scratch};
    }
    return std::string_view{scratch}.substr(0U, LeadingUtf8CharLength(scratch));
  }

 private:
  [[nodiscard]] const SqlValue& NextArg() noexcept {
    if (index_ < args_.size()) {
      return args_[index_++];
    }
    return null_value_;
  }

  std::span<const SqlValue> args_;
  std::size_t index_ = 0U;
  SqlValue null_value_{};
};

}  // namespace

Result<SqlValue> PrintfFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  const std::string fmt_storage = ValueToText(arguments[0]);
  SqlValuePrintfSource source{arguments.subspan(1U)};
  auto formatted = FormatSqlitePrintfCore(fmt_storage, source,
                                          PrintfOptions{
                                              .max_bytes = 1'000'000'000U,
                                              .truncate_at_max = false,
                                              .nan_as_zero = true,
                                          });
  if (!formatted.has_value()) {
    return std::unexpected(std::move(formatted.error()));
  }
  return SqlValue::Text(std::move(*formatted));
}

}  // namespace modern_sqlite::printf_fn
