#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "printf_internal.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::printf_fn {
namespace {

inline constexpr std::size_t kMaxFormatWidth = 10000000U;

[[nodiscard]] bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

[[nodiscard]] std::string ValueToText(const SqlValue& value) {
  switch (value.type()) {
    case SqlValueType::kNull:
      return {};
    case SqlValueType::kInteger:
      return std::to_string(SqlValueAccess::Integer(value));
    case SqlValueType::kReal:
      return internal::FormatSqliteReal(SqlValueAccess::Real(value));
    case SqlValueType::kText: {
      const std::string_view sv = SqlValueAccess::Text(value).bytes();
      return {sv.data(), sv.size()};
    }
    case SqlValueType::kBlob: {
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
    case SqlValueType::kNull:
      return 0;
    case SqlValueType::kInteger:
      return SqlValueAccess::Integer(value);
    case SqlValueType::kReal: {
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
    case SqlValueType::kText:
      return ParseLeadingInt64(SqlValueAccess::Text(value).bytes());
    case SqlValueType::kBlob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return ParseLeadingInt64(
          std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()});
    }
  }
  return 0;
}

[[nodiscard]] double ValueToReal(const SqlValue& value) noexcept {
  switch (value.type()) {
    case SqlValueType::kNull:
      return 0.0;
    case SqlValueType::kInteger:
      return static_cast<double>(SqlValueAccess::Integer(value));
    case SqlValueType::kReal:
      return SqlValueAccess::Real(value);
    case SqlValueType::kText:
      return ParseLeadingDouble(SqlValueAccess::Text(value).bytes());
    case SqlValueType::kBlob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return ParseLeadingDouble(
          std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()});
    }
  }
  return 0.0;
}

[[nodiscard]] std::size_t Utf8CharLength(std::string_view s, std::size_t pos) noexcept {
  if (pos >= s.size()) {
    return 0U;
  }
  const auto lead = static_cast<std::uint8_t>(static_cast<unsigned char>(s[pos]));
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
  return std::min(step, s.size() - pos);
}

[[nodiscard]] std::size_t CountUtf8Codepoints(std::string_view s) noexcept {
  std::size_t count = 0U;
  std::size_t pos = 0U;
  while (pos < s.size()) {
    pos += Utf8CharLength(s, pos);
    ++count;
  }
  return count;
}

[[nodiscard]] std::string_view TruncateUtf8Codepoints(std::string_view s,
                                                      std::size_t max_chars) noexcept {
  std::size_t pos = 0U;
  std::size_t count = 0U;
  while (pos < s.size() && count < max_chars) {
    pos += Utf8CharLength(s, pos);
    ++count;
  }
  s.remove_suffix(s.size() - pos);
  return s;
}

[[nodiscard]] std::string InsertCommas(std::string_view digits) {
  if (digits.size() <= 3U) {
    return std::string(digits);
  }
  std::string out;
  out.reserve(digits.size() + (digits.size() - 1U) / 3U);
  const std::size_t rem = digits.size() % 3U;
  for (std::size_t i = 0U; i < digits.size(); ++i) {
    if (i > 0U && (i % 3U) == rem) {
      out.push_back(',');
    }
    out.push_back(digits[i]);
  }
  return out;
}

struct PrintfSink {
  std::string out;
  std::size_t max_bytes = 1'000'000'000U;

  [[nodiscard]] Status Append(std::string_view piece) {
    if (piece.size() > max_bytes || out.size() > max_bytes - piece.size()) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "string or blob too big"));
    }
    out.append(piece.data(), piece.size());
    return {};
  }

  [[nodiscard]] Status AppendChars(std::size_t count, char ch) {
    if (count > max_bytes || out.size() > max_bytes - count) {
      return std::unexpected(Error::Create(ErrorCode::kTooLarge, "string or blob too big"));
    }
    out.append(count, ch);
    return {};
  }
};

struct FormatSpec {
  bool left_justify = false;
  bool plus_sign = false;
  bool space_sign = false;
  bool zero_pad = false;
  bool alt_form = false;
  bool alt_form2 = false;  // '!' flag (UTF-8 character count)
  bool thousands = false;  // ',' flag
  bool has_width = false;
  bool has_precision = false;
  std::size_t width = 0U;
  std::size_t precision = 0U;
};

[[nodiscard]] std::string FormatUnsignedBase(std::uint64_t val, unsigned base, bool uppercase) {
  if (val == 0U) {
    return "0";
  }
  const char* const digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
  std::array<char, 64> buf{};
  std::size_t idx = buf.size();
  while (val > 0U) {
    --idx;
    buf[idx] = digits[val % base];
    val /= base;
  }
  return {buf.data() + idx, buf.size() - idx};
}

[[nodiscard]] Status EmitPaddedText(PrintfSink& sink, std::string_view body, const FormatSpec& spec,
                                    std::size_t visual_len) {
  const std::size_t pad =
      (spec.has_width && spec.width > visual_len) ? (spec.width - visual_len) : 0U;
  if (!spec.left_justify && pad > 0U) {
    auto st = sink.AppendChars(pad, ' ');
    if (!st.has_value()) {
      return st;
    }
  }
  auto st = sink.Append(body);
  if (!st.has_value()) {
    return st;
  }
  if (spec.left_justify && pad > 0U) {
    st = sink.AppendChars(pad, ' ');
    if (!st.has_value()) {
      return st;
    }
  }
  return {};
}

struct FloatFormatArgs {
  double value = 0.0;
  char type = 'f';
};

[[nodiscard]] Status FormatFloat(PrintfSink& sink, FloatFormatArgs args, const FormatSpec& spec) {
  double value = args.value;
  const char type = args.type;
  if (std::isnan(value)) {
    value = 0.0;
  }
  if (std::isinf(value)) {
    const std::string_view inf_str =
        std::signbit(value) ? "-Inf"
                            : (spec.plus_sign ? "+Inf" : (spec.space_sign ? " Inf" : "Inf"));
    return EmitPaddedText(sink, inf_str, spec, inf_str.size());
  }
  const bool neg = std::signbit(value);
  const double abs_val = std::fabs(value);
  const std::size_t prec = spec.has_precision ? std::min<std::size_t>(spec.precision, 350U) : 6U;

  const auto format_with_literal = [&](char* dst, std::size_t cap) noexcept -> int {
    const auto iprec = static_cast<int>(prec);
    switch (type) {
      case 'f':
        return spec.alt_form ? std::snprintf(dst, cap, "%#.*f", iprec, abs_val)
                             : std::snprintf(dst, cap, "%.*f", iprec, abs_val);
      case 'e':
        return spec.alt_form ? std::snprintf(dst, cap, "%#.*e", iprec, abs_val)
                             : std::snprintf(dst, cap, "%.*e", iprec, abs_val);
      case 'E':
        return spec.alt_form ? std::snprintf(dst, cap, "%#.*E", iprec, abs_val)
                             : std::snprintf(dst, cap, "%.*E", iprec, abs_val);
      case 'g':
        return spec.alt_form ? std::snprintf(dst, cap, "%#.*g", iprec, abs_val)
                             : std::snprintf(dst, cap, "%.*g", iprec, abs_val);
      case 'G':
        return spec.alt_form ? std::snprintf(dst, cap, "%#.*G", iprec, abs_val)
                             : std::snprintf(dst, cap, "%.*G", iprec, abs_val);
      default:
        return -1;
    }
  };

  const int needed = format_with_literal(nullptr, 0U);
  if (needed < 0) {
    return std::unexpected(Error::Create(ErrorCode::kInternal, "printf float formatting failed"));
  }
  std::string body(static_cast<std::size_t>(needed) + 1U, '\0');
  (void)format_with_literal(body.data(), body.size());
  body.resize(static_cast<std::size_t>(needed));

  // Normalize Windows 3-digit exponents like e+004 -> e+04 to match POSIX & SQLite.
  const std::size_t exp_pos = body.find_first_of("eE");
  if (exp_pos != std::string::npos && exp_pos + 4U < body.size() &&
      (body[exp_pos + 1U] == '+' || body[exp_pos + 1U] == '-') && body[exp_pos + 2U] == '0' &&
      body.size() - (exp_pos + 2U) == 3U) {
    body.erase(exp_pos + 2U, 1U);
  }

  if (spec.thousands && (type == 'f' || type == 'g' || type == 'G')) {
    const std::size_t end_int = body.find_first_of(".eE");
    const std::size_t int_len = end_int == std::string::npos ? body.size() : end_int;
    if (int_len > 3U) {
      std::string grouped = InsertCommas(std::string_view(body).substr(0U, int_len));
      grouped.append(body.substr(int_len));
      body = std::move(grouped);
    }
  }

  std::string prefix;
  if (neg) {
    prefix.push_back('-');
  } else if (spec.plus_sign) {
    prefix.push_back('+');
  } else if (spec.space_sign) {
    prefix.push_back(' ');
  }

  const std::size_t total_len = prefix.size() + body.size();
  const std::size_t pad =
      (spec.has_width && spec.width > total_len) ? (spec.width - total_len) : 0U;
  if (spec.zero_pad && !spec.left_justify) {
    auto st = sink.Append(prefix);
    if (!st.has_value()) {
      return st;
    }
    st = sink.AppendChars(pad, '0');
    if (!st.has_value()) {
      return st;
    }
    return sink.Append(body);
  }
  std::string combined;
  combined.reserve(total_len);
  combined.append(prefix);
  combined.append(body);
  return EmitPaddedText(sink, combined, spec, combined.size());
}

}  // namespace

Result<SqlValue> PrintfFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments[0].type() == SqlValueType::kNull) {
    return SqlValue{};
  }
  const std::string fmt_storage = ValueToText(arguments[0]);
  const std::string_view fmt = fmt_storage;
  constexpr std::size_t max_bytes = 1'000'000'000U;
  std::size_t arg_index = 1U;
  const SqlValue null_val{};
  const auto next_arg = [&]() noexcept -> const SqlValue& {
    if (arg_index < arguments.size()) {
      return arguments[arg_index++];
    }
    return null_val;
  };

  PrintfSink sink{.out = {}, .max_bytes = max_bytes};
  sink.out.reserve(std::min<std::size_t>(fmt.size() + 32U, max_bytes));

  std::size_t pos = 0U;
  while (pos < fmt.size()) {
    const std::size_t pct = fmt.find('%', pos);
    if (pct == std::string_view::npos) {
      auto st = sink.Append(fmt.substr(pos));
      if (!st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      break;
    }
    if (pct > pos) {
      auto st = sink.Append(fmt.substr(pos, pct - pos));
      if (!st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
    }
    pos = pct + 1U;
    if (pos >= fmt.size()) {
      break;
    }
    if (fmt[pos] == '%') {
      auto st = sink.AppendChars(1U, '%');
      if (!st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      ++pos;
      continue;
    }

    FormatSpec spec{};
    while (pos < fmt.size()) {
      const char ch = fmt[pos];
      if (ch == '-') {
        spec.left_justify = true;
      } else if (ch == '+') {
        spec.plus_sign = true;
      } else if (ch == ' ') {
        spec.space_sign = true;
      } else if (ch == '0') {
        spec.zero_pad = true;
      } else if (ch == '#') {
        spec.alt_form = true;
      } else if (ch == '!') {
        spec.alt_form2 = true;
      } else if (ch == ',') {
        spec.thousands = true;
      } else {
        break;
      }
      ++pos;
    }

    if (pos < fmt.size() && fmt[pos] == '*') {
      ++pos;
      const std::int64_t w = ValueToInt64(next_arg());
      spec.has_width = true;
      if (w < 0) {
        spec.left_justify = true;
        const std::uint64_t mag = w == std::numeric_limits<std::int64_t>::min()
                                      ? kMaxFormatWidth
                                      : static_cast<std::uint64_t>(-w);
        spec.width = static_cast<std::size_t>(std::min<std::uint64_t>(mag, kMaxFormatWidth));
      } else {
        spec.width = static_cast<std::size_t>(
            std::min<std::uint64_t>(static_cast<std::uint64_t>(w), kMaxFormatWidth));
      }
    } else if (pos < fmt.size() && IsAsciiDigit(fmt[pos])) {
      spec.has_width = true;
      std::uint64_t w = 0U;
      while (pos < fmt.size() && IsAsciiDigit(fmt[pos])) {
        if (w < kMaxFormatWidth) {
          w = w * 10U + static_cast<std::uint64_t>(fmt[pos] - '0');
        }
        ++pos;
      }
      spec.width = static_cast<std::size_t>(std::min<std::uint64_t>(w, kMaxFormatWidth));
    }

    if (pos < fmt.size() && fmt[pos] == '.') {
      ++pos;
      spec.has_precision = true;
      if (pos < fmt.size() && fmt[pos] == '*') {
        ++pos;
        const std::int64_t p = ValueToInt64(next_arg());
        const std::uint64_t mag = p == std::numeric_limits<std::int64_t>::min()
                                      ? kMaxFormatWidth
                                      : static_cast<std::uint64_t>(p < 0 ? -p : p);
        spec.precision = static_cast<std::size_t>(std::min<std::uint64_t>(mag, kMaxFormatWidth));
      } else {
        std::uint64_t p = 0U;
        while (pos < fmt.size() && IsAsciiDigit(fmt[pos])) {
          if (p < kMaxFormatWidth) {
            p = p * 10U + static_cast<std::uint64_t>(fmt[pos] - '0');
          }
          ++pos;
        }
        spec.precision = static_cast<std::size_t>(std::min<std::uint64_t>(p, kMaxFormatWidth));
      }
    }

    while (pos < fmt.size() &&
           (fmt[pos] == 'l' || fmt[pos] == 'h' || fmt[pos] == 'L' || fmt[pos] == 'j')) {
      ++pos;
    }
    if (pos >= fmt.size()) {
      break;
    }
    const char conv = fmt[pos++];

    Status step_st{};
    switch (conv) {
      case 'd':
      case 'i': {
        const std::int64_t iv = ValueToInt64(next_arg());
        const bool neg = iv < 0;
        const std::uint64_t mag = neg ? (std::uint64_t{0} - std::bit_cast<std::uint64_t>(iv))
                                      : static_cast<std::uint64_t>(iv);
        std::string digits = FormatUnsignedBase(mag, 10U, false);
        if (spec.has_precision && spec.precision > digits.size()) {
          digits.insert(0U, spec.precision - digits.size(), '0');
        }
        if (spec.thousands) {
          digits = InsertCommas(digits);
        }
        std::string prefix;
        if (neg) {
          prefix.push_back('-');
        } else if (spec.plus_sign) {
          prefix.push_back('+');
        } else if (spec.space_sign) {
          prefix.push_back(' ');
        }
        if (spec.zero_pad && !spec.left_justify && !spec.has_precision) {
          const std::size_t total = prefix.size() + digits.size();
          const std::size_t pad =
              (spec.has_width && spec.width > total) ? (spec.width - total) : 0U;
          step_st = sink.Append(prefix);
          if (step_st.has_value()) {
            step_st = sink.AppendChars(pad, '0');
          }
          if (step_st.has_value()) {
            step_st = sink.Append(digits);
          }
        } else {
          const std::string combined = prefix + digits;
          step_st = EmitPaddedText(sink, combined, spec, combined.size());
        }
        break;
      }
      case 'u':
      case 'o':
      case 'x':
      case 'X':
      case 'p': {
        const auto uv = std::bit_cast<std::uint64_t>(ValueToInt64(next_arg()));
        const unsigned base = (conv == 'u') ? 10U : (conv == 'o' ? 8U : 16U);
        const bool upper = (conv == 'X' || conv == 'p');
        std::string digits = FormatUnsignedBase(uv, base, upper);
        if (spec.has_precision && spec.precision > digits.size()) {
          digits.insert(0U, spec.precision - digits.size(), '0');
        }
        if (conv == 'u' && spec.thousands) {
          digits = InsertCommas(digits);
        }
        std::string prefix;
        if (spec.alt_form && uv != 0U) {
          if (conv == 'o') {
            if (digits.empty() || digits[0] != '0') {
              prefix = "0";
            }
          } else if (conv == 'x') {
            prefix = "0x";
          } else if (conv == 'X' || conv == 'p') {
            prefix = "0X";
          }
        }
        if (spec.zero_pad && !spec.left_justify && !spec.has_precision) {
          // SQLite pads hex/octal digits with zeros up to width when '#0' is combined.
          const std::size_t ref_len = (spec.alt_form && (conv == 'x' || conv == 'X' || conv == 'p'))
                                          ? digits.size()
                                          : (prefix.size() + digits.size());
          const std::size_t pad =
              (spec.has_width && spec.width > ref_len) ? (spec.width - ref_len) : 0U;
          step_st = sink.Append(prefix);
          if (step_st.has_value()) {
            step_st = sink.AppendChars(pad, '0');
          }
          if (step_st.has_value()) {
            step_st = sink.Append(digits);
          }
        } else {
          const std::string combined = prefix + digits;
          step_st = EmitPaddedText(sink, combined, spec, combined.size());
        }
        break;
      }
      case 'f':
      case 'e':
      case 'E':
      case 'g':
      case 'G': {
        const double dv = ValueToReal(next_arg());
        step_st = FormatFloat(sink, FloatFormatArgs{.value = dv, .type = conv}, spec);
        break;
      }
      case 'c': {
        const std::string txt = ValueToText(next_arg());
        std::string_view ch_piece;
        const char nul_ch = '\0';
        if (txt.empty()) {
          ch_piece = std::string_view(&nul_ch, 1U);
        } else {
          ch_piece = std::string_view(txt).substr(0U, Utf8CharLength(txt, 0U));
        }
        const std::size_t repeat =
            (spec.has_precision && spec.precision > 1U) ? spec.precision : 1U;
        if (repeat > max_bytes || ch_piece.size() > max_bytes / repeat) {
          return std::unexpected(Error::Create(ErrorCode::kTooLarge, "string or blob too big"));
        }
        std::string repeated;
        repeated.reserve(ch_piece.size() * repeat);
        for (std::size_t r = 0U; r < repeat; ++r) {
          repeated.append(ch_piece);
        }
        const std::size_t visual = spec.alt_form2 ? repeat : repeated.size();
        step_st = EmitPaddedText(sink, repeated, spec, visual);
        break;
      }
      case 's':
      case 'z': {
        const std::string txt = ValueToText(next_arg());
        std::string_view slice = txt;
        if (spec.has_precision) {
          slice = spec.alt_form2 ? TruncateUtf8Codepoints(slice, spec.precision)
                                 : slice.substr(0U, std::min(slice.size(), spec.precision));
        }
        const std::size_t visual = spec.alt_form2 ? CountUtf8Codepoints(slice) : slice.size();
        step_st = EmitPaddedText(sink, slice, spec, visual);
        break;
      }
      case 'q':
      case 'Q':
      case 'w': {
        const SqlValue& arg = next_arg();
        if (arg.type() == SqlValueType::kNull) {
          const std::string_view null_txt = (conv == 'Q') ? "NULL" : "(NULL)";
          step_st = EmitPaddedText(sink, null_txt, spec, null_txt.size());
          break;
        }
        const std::string txt = ValueToText(arg);
        std::string_view slice = txt;
        if (spec.has_precision) {
          slice = spec.alt_form2 ? TruncateUtf8Codepoints(slice, spec.precision)
                                 : slice.substr(0U, std::min(slice.size(), spec.precision));
        }
        const char quote = (conv == 'w') ? '"' : '\'';
        std::string escaped;
        escaped.reserve(slice.size() + 4U);
        if (conv == 'Q') {
          escaped.push_back('\'');
        }
        for (const char ch : slice) {
          escaped.push_back(ch);
          if (ch == quote) {
            escaped.push_back(quote);
          }
        }
        if (conv == 'Q') {
          escaped.push_back('\'');
        }
        const std::size_t visual = spec.alt_form2 ? CountUtf8Codepoints(escaped) : escaped.size();
        step_st = EmitPaddedText(sink, escaped, spec, visual);
        break;
      }
      default:
        // Unknown conversion specifier produces no output in SQLite printf().
        break;
    }
    if (!step_st.has_value()) {
      return std::unexpected(std::move(step_st.error()));
    }
  }
  return SqlValue::Text(std::move(sink.out));
}

}  // namespace modern_sqlite::printf_fn
