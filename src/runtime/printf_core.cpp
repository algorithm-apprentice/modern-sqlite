#include "modern_sqlite/runtime/printf_core.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/base/result.hpp"

namespace modern_sqlite {
namespace {

inline constexpr std::size_t kMaxFormatWidth = 10'000'000U;

[[nodiscard]] bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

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
    return std::string{digits};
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
  bool truncate_at_max = false;
  bool discard = false;
  std::optional<Error> latched_error{};

  [[nodiscard]] bool is_full_or_discarding() const noexcept {
    return discard || (truncate_at_max && out.size() >= max_bytes);
  }

  void LatchError(Error err) noexcept {
    if (!latched_error.has_value()) {
      latched_error = std::move(err);
    }
    discard = true;
    out.clear();
  }

  void Append(std::string_view piece) {
    if (discard || piece.empty()) {
      return;
    }
    if (truncate_at_max) {
      if (out.size() >= max_bytes) {
        return;
      }
      const std::size_t take = std::min(piece.size(), max_bytes - out.size());
      out.append(piece.substr(0U, take));
      return;
    }
    if (piece.size() > max_bytes || out.size() > max_bytes - piece.size()) {
      LatchError(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      return;
    }
    out.append(piece);
  }

  void AppendChars(std::size_t count, char ch) {
    if (discard || count == 0U) {
      return;
    }
    if (truncate_at_max) {
      if (out.size() >= max_bytes) {
        return;
      }
      const std::size_t take = std::min(count, max_bytes - out.size());
      out.append(take, ch);
      return;
    }
    if (count > max_bytes || out.size() > max_bytes - count) {
      LatchError(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
      return;
    }
    out.append(count, ch);
  }
};

struct FormatSpec {
  bool left_justify = false;
  char sign_char = '\0';  // '\0', '+', or ' ' (last flag wins, matching SQLite)
  bool zero_pad = false;
  bool alt_form = false;
  bool alt_form2 = false;  // '!' flag (UTF-8 character count)
  bool thousands = false;  // ',' flag
  bool has_width = false;
  bool has_precision = false;
  std::size_t width = 0U;
  std::size_t precision = 0U;
  PrintfIntLength int_length = PrintfIntLength::Default;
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

void EmitPaddedText(PrintfSink& sink, std::string_view body, const FormatSpec& spec,
                    std::size_t visual_len) {
  if (sink.is_full_or_discarding()) {
    return;
  }
  const std::size_t pad =
      (spec.has_width && spec.width > visual_len) ? (spec.width - visual_len) : 0U;
  if (!spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
  sink.Append(body);
  if (spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
}

void EmitPaddedRepeatedChar(PrintfSink& sink, std::string_view ch_piece, std::size_t repeat,
                            const FormatSpec& spec) {
  if (sink.is_full_or_discarding()) {
    return;
  }
  const std::size_t visual =
      spec.alt_form2
          ? repeat
          : (repeat > 0U && ch_piece.size() > std::numeric_limits<std::size_t>::max() / repeat
                 ? std::numeric_limits<std::size_t>::max()
                 : ch_piece.size() * repeat);
  if (!sink.truncate_at_max && repeat > 0U &&
      (repeat > sink.max_bytes || ch_piece.size() > sink.max_bytes / repeat)) {
    sink.LatchError(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    return;
  }
  const std::size_t pad = (spec.has_width && spec.width > visual) ? (spec.width - visual) : 0U;
  if (!spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
  for (std::size_t r = 0U; r < repeat; ++r) {
    if (sink.is_full_or_discarding()) {
      break;
    }
    sink.Append(ch_piece);
  }
  if (spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
}

struct FloatFormatArgs {
  double value = 0.0;
  char type = 'f';
  bool nan_as_zero = false;
};

void FormatFloat(PrintfSink& sink, FloatFormatArgs args, const FormatSpec& spec) {
  if (sink.is_full_or_discarding()) {
    return;
  }
  double value = args.value;
  const char type = args.type;
  if (std::isnan(value)) {
    if (!args.nan_as_zero) {
      EmitPaddedText(sink, "NaN", spec, 3U);
      return;
    }
    value = 0.0;
  }
  if (std::isinf(value)) {
    const std::string_view inf_str =
        std::signbit(value)
            ? "-Inf"
            : (spec.sign_char == '+' ? "+Inf" : (spec.sign_char == ' ' ? " Inf" : "Inf"));
    EmitPaddedText(sink, inf_str, spec, inf_str.size());
    return;
  }
  // Match SQLite 3.54.1: -0.0 formats without a minus sign.
  const bool neg = value < 0.0;
  const double abs_val = neg ? -value : (value == 0.0 ? 0.0 : value);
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
    sink.LatchError(Error::Create(ErrorCode::Internal, "printf float formatting failed"));
    return;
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

  std::string_view prefix;
  if (neg) {
    prefix = "-";
  } else if (spec.sign_char == '+') {
    prefix = "+";
  } else if (spec.sign_char == ' ') {
    prefix = " ";
  }

  const std::size_t total_len = prefix.size() + body.size();
  const std::size_t pad =
      (spec.has_width && spec.width > total_len) ? (spec.width - total_len) : 0U;
  if (spec.zero_pad && !spec.left_justify) {
    sink.Append(prefix);
    sink.AppendChars(pad, '0');
    sink.Append(body);
    return;
  }
  if (!spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
  sink.Append(prefix);
  sink.Append(body);
  if (spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
}

struct IntegerFormatInput {
  std::string_view prefix{};
  std::string_view digits{};
  bool is_signed = false;
  bool group_thousands = false;
};

void EmitFormattedInteger(PrintfSink& sink, IntegerFormatInput input, const FormatSpec& spec) {
  if (sink.is_full_or_discarding()) {
    return;
  }
  // Match SQLite 3.54.1 printf.c: for integer conversions, '0' promotes width to minimum digits
  // (subtracting sign prefix length for signed conversions, but not '#' prefix for hex/octal/ptr),
  // even when precision or '-' is also specified.
  std::size_t min_digits = spec.has_precision ? spec.precision : 0U;
  if (spec.zero_pad && spec.has_width) {
    const std::size_t zero_target =
        input.is_signed ? (spec.width > input.prefix.size() ? spec.width - input.prefix.size() : 0U)
                        : spec.width;
    min_digits = std::max(min_digits, zero_target);
  }

  const std::size_t total_digits = std::max(input.digits.size(), min_digits);
  const std::size_t leading_zeros = total_digits - input.digits.size();
  const std::size_t comma_count =
      (input.group_thousands && total_digits > 3U) ? (total_digits - 1U) / 3U : 0U;
  const std::size_t logical_len = input.prefix.size() + total_digits + comma_count;

  if (!sink.truncate_at_max &&
      (logical_len > sink.max_bytes || sink.out.size() > sink.max_bytes - logical_len)) {
    sink.LatchError(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    return;
  }

  const std::size_t pad =
      (spec.has_width && spec.width > logical_len) ? (spec.width - logical_len) : 0U;
  if (!spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
  sink.Append(input.prefix);
  if (!input.group_thousands || total_digits <= 3U) {
    sink.AppendChars(leading_zeros, '0');
    sink.Append(input.digits);
  } else {
    // Stream leading zeros and digits with thousands commas directly into sink (O(1) memory).
    const std::size_t rem = total_digits % 3U;
    std::size_t pos = 0U;
    for (std::size_t z = 0U; z < leading_zeros; ++z, ++pos) {
      if (sink.is_full_or_discarding()) {
        return;
      }
      if (pos > 0U && (pos % 3U) == rem) {
        sink.AppendChars(1U, ',');
        if (sink.is_full_or_discarding()) {
          return;
        }
      }
      sink.AppendChars(1U, '0');
    }
    for (const char ch : input.digits) {
      if (sink.is_full_or_discarding()) {
        return;
      }
      if (pos > 0U && (pos % 3U) == rem) {
        sink.AppendChars(1U, ',');
        if (sink.is_full_or_discarding()) {
          return;
        }
      }
      sink.AppendChars(1U, ch);
      ++pos;
    }
  }
  if (spec.left_justify && pad > 0U) {
    sink.AppendChars(pad, ' ');
  }
}

[[nodiscard]] std::size_t ComputeEscapedVisualLength(std::string_view slice, char conv,
                                                     bool count_utf8,
                                                     std::size_t stop_at) noexcept {
  const char quote = (conv == 'w') ? '"' : '\'';
  std::size_t len = (conv == 'Q') ? 2U : 0U;
  if (len >= stop_at) {
    return len;
  }
  if (!count_utf8) {
    for (const char ch : slice) {
      len += (ch == quote) ? 2U : 1U;
      if (len >= stop_at) {
        return len;
      }
    }
    return len;
  }
  std::size_t pos = 0U;
  while (pos < slice.size()) {
    const std::size_t step = Utf8CharLength(slice, pos);
    len += (step == 1U && slice[pos] == quote) ? 2U : 1U;
    if (len >= stop_at) {
      return len;
    }
    pos += step;
  }
  return len;
}

void StreamQuotedEscaped(PrintfSink& sink, std::string_view slice, char conv,
                         const FormatSpec& spec) {
  if (sink.is_full_or_discarding()) {
    return;
  }
  const char quote = (conv == 'w') ? '"' : '\'';
  std::size_t pad = 0U;
  if (spec.has_width && !spec.left_justify) {
    const std::size_t vis = ComputeEscapedVisualLength(slice, conv, spec.alt_form2, spec.width);
    if (spec.width > vis) {
      pad = spec.width - vis;
    }
    if (pad > 0U) {
      sink.AppendChars(pad, ' ');
    }
  }

  std::size_t emitted_visual = 0U;
  if (conv == 'Q') {
    sink.AppendChars(1U, '\'');
    ++emitted_visual;
  }
  if (spec.has_width && spec.left_justify && spec.alt_form2) {
    std::size_t pos = 0U;
    while (pos < slice.size() && !sink.is_full_or_discarding()) {
      const std::size_t step = Utf8CharLength(slice, pos);
      const std::string_view unit = slice.substr(pos, step);
      sink.Append(unit);
      ++emitted_visual;
      if (step == 1U && slice[pos] == quote) {
        sink.AppendChars(1U, quote);
        ++emitted_visual;
      }
      pos += step;
    }
  } else {
    for (const char ch : slice) {
      if (sink.is_full_or_discarding()) {
        break;
      }
      sink.AppendChars(1U, ch);
      ++emitted_visual;
      if (ch == quote) {
        sink.AppendChars(1U, quote);
        ++emitted_visual;
      }
    }
  }
  if (conv == 'Q' && !sink.is_full_or_discarding()) {
    sink.AppendChars(1U, '\'');
    ++emitted_visual;
  }
  if (spec.has_width && spec.left_justify && spec.width > emitted_visual &&
      !sink.is_full_or_discarding()) {
    sink.AppendChars(spec.width - emitted_visual, ' ');
  }
}

}  // namespace

Result<std::string> FormatSqlitePrintfCore(std::string_view fmt, PrintfArgSource& args,
                                           PrintfOptions options) {
  PrintfSink sink{
      .out = {},
      .max_bytes = options.max_bytes,
      .truncate_at_max = options.truncate_at_max,
  };
  try {
    sink.out.reserve(std::min<std::size_t>(fmt.size() + 32U, options.max_bytes));
  } catch (const std::bad_alloc&) {
    sink.LatchError(Error::OutOfMemory());
  } catch (const std::length_error&) {
    sink.LatchError(Error::OutOfMemory());
  }
  std::string scratch;

  std::size_t pos = 0U;
  while (pos < fmt.size()) {
    const std::size_t pct = fmt.find('%', pos);
    if (pct == std::string_view::npos) {
      try {
        sink.Append(fmt.substr(pos));
      } catch (const std::bad_alloc&) {
        sink.LatchError(Error::OutOfMemory());
      } catch (const std::length_error&) {
        sink.LatchError(Error::OutOfMemory());
      }
      break;
    }
    if (pct > pos) {
      try {
        sink.Append(fmt.substr(pos, pct - pos));
      } catch (const std::bad_alloc&) {
        sink.LatchError(Error::OutOfMemory());
      } catch (const std::length_error&) {
        sink.LatchError(Error::OutOfMemory());
      }
    }
    pos = pct + 1U;
    if (pos >= fmt.size()) {
      // Match SQLite 3.54.1: a trailing bare '%' emits literal '%'.
      try {
        sink.AppendChars(1U, '%');
      } catch (const std::bad_alloc&) {
        sink.LatchError(Error::OutOfMemory());
      } catch (const std::length_error&) {
        sink.LatchError(Error::OutOfMemory());
      }
      break;
    }
    if (fmt[pos] == '%') {
      try {
        sink.AppendChars(1U, '%');
      } catch (const std::bad_alloc&) {
        sink.LatchError(Error::OutOfMemory());
      } catch (const std::length_error&) {
        sink.LatchError(Error::OutOfMemory());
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
        spec.sign_char = '+';
      } else if (ch == ' ') {
        spec.sign_char = ' ';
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
      const std::int64_t w = args.NextDynamicInt();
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
        const std::int64_t p = args.NextDynamicInt();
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

    int long_count = 0;
    bool is_ptrdiff = false;
    bool is_intmax = false;
    while (pos < fmt.size() && (fmt[pos] == 'l' || fmt[pos] == 'h' || fmt[pos] == 'L' ||
                                fmt[pos] == 'j' || fmt[pos] == 't')) {
      if (fmt[pos] == 'l') {
        if (long_count < 2) {
          ++long_count;
        }
      } else if (fmt[pos] == 't') {
        is_ptrdiff = true;
      } else if (fmt[pos] == 'j') {
        is_intmax = true;
      }
      ++pos;
    }
    if (is_intmax) {
      spec.int_length = PrintfIntLength::IntMax;
    } else if (is_ptrdiff) {
      spec.int_length = PrintfIntLength::PtrDiff;
    } else if (long_count >= 2) {
      spec.int_length = PrintfIntLength::LongLong;
    } else if (long_count == 1) {
      spec.int_length = PrintfIntLength::Long;
    }

    if (pos >= fmt.size()) {
      break;
    }
    const char conv = fmt[pos++];

    // Always consume conversion arguments (especially '%z' which transfers heap ownership) even
    // when the sink is already full or has latched an error.
    try {
      switch (conv) {
        case 'd':
        case 'i': {
          const std::int64_t iv = args.NextInt64(spec.int_length);
          if (sink.is_full_or_discarding()) {
            break;
          }
          const bool neg = iv < 0;
          const std::uint64_t mag = neg ? (std::uint64_t{0} - std::bit_cast<std::uint64_t>(iv))
                                        : static_cast<std::uint64_t>(iv);
          const std::string digits = FormatUnsignedBase(mag, 10U, false);
          std::string_view prefix;
          if (neg) {
            prefix = "-";
          } else if (spec.sign_char == '+') {
            prefix = "+";
          } else if (spec.sign_char == ' ') {
            prefix = " ";
          }
          EmitFormattedInteger(sink,
                               IntegerFormatInput{
                                   .prefix = prefix,
                                   .digits = digits,
                                   .is_signed = true,
                                   .group_thousands = spec.thousands,
                               },
                               spec);
          break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X':
        case 'p': {
          const std::uint64_t uv =
              (conv == 'p') ? args.NextPointer() : args.NextUint64(spec.int_length);
          if (sink.is_full_or_discarding()) {
            break;
          }
          const unsigned base = (conv == 'u') ? 10U : (conv == 'o' ? 8U : 16U);
          const bool upper = (conv == 'X' || conv == 'p');
          const std::string digits = FormatUnsignedBase(uv, base, upper);
          std::string_view prefix;
          if (spec.alt_form && uv != 0U) {
            if (conv == 'o') {
              prefix = "0";
            } else if (conv == 'x' || conv == 'p') {
              prefix = "0x";
            } else if (conv == 'X') {
              prefix = "0X";
            }
          }
          EmitFormattedInteger(sink,
                               IntegerFormatInput{
                                   .prefix = prefix,
                                   .digits = digits,
                                   .is_signed = false,
                                   .group_thousands = (conv == 'u' && spec.thousands),
                               },
                               spec);
          break;
        }
        case 'f':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
          const double dv = args.NextDouble();
          FormatFloat(
              sink, FloatFormatArgs{.value = dv, .type = conv, .nan_as_zero = options.nan_as_zero},
              spec);
          break;
        }
        case 'c': {
          auto ch_res = args.NextChar(scratch);
          if (!ch_res.has_value()) {
            sink.LatchError(std::move(ch_res.error()));
            break;
          }
          const std::size_t repeat =
              (spec.has_precision && spec.precision > 1U) ? spec.precision : 1U;
          EmitPaddedRepeatedChar(sink, *ch_res, repeat, spec);
          break;
        }
        case 's':
        case 'z': {
          const std::optional<std::size_t> scan_limit =
              sink.is_full_or_discarding()
                  ? std::optional<std::size_t>{0U}
                  : ((spec.has_precision && !spec.alt_form2) ? std::optional{spec.precision}
                                                             : std::nullopt);
          auto str_res = args.NextString(/*free_after_use=*/conv == 'z', scan_limit, scratch);
          if (!str_res.has_value()) {
            sink.LatchError(std::move(str_res.error()));
            break;
          }
          if (sink.is_full_or_discarding()) {
            break;
          }
          std::string_view slice = str_res->is_null ? std::string_view{} : str_res->value;
          if (spec.has_precision) {
            slice = spec.alt_form2 ? TruncateUtf8Codepoints(slice, spec.precision)
                                   : slice.substr(0U, std::min(slice.size(), spec.precision));
          }
          const std::size_t visual = spec.alt_form2 ? CountUtf8Codepoints(slice) : slice.size();
          EmitPaddedText(sink, slice, spec, visual);
          break;
        }
        case 'q':
        case 'Q':
        case 'w': {
          const std::optional<std::size_t> scan_limit =
              sink.is_full_or_discarding()
                  ? std::optional<std::size_t>{0U}
                  : ((spec.has_precision && !spec.alt_form2) ? std::optional{spec.precision}
                                                             : std::nullopt);
          auto str_res = args.NextString(/*free_after_use=*/false, scan_limit, scratch);
          if (!str_res.has_value()) {
            sink.LatchError(std::move(str_res.error()));
            break;
          }
          if (sink.is_full_or_discarding()) {
            break;
          }
          if (str_res->is_null) {
            std::string_view null_txt = (conv == 'Q') ? "NULL" : "(NULL)";
            if (spec.has_precision) {
              null_txt = spec.alt_form2
                             ? TruncateUtf8Codepoints(null_txt, spec.precision)
                             : null_txt.substr(0U, std::min(null_txt.size(), spec.precision));
            }
            const std::size_t visual =
                spec.alt_form2 ? CountUtf8Codepoints(null_txt) : null_txt.size();
            EmitPaddedText(sink, null_txt, spec, visual);
            break;
          }
          std::string_view slice = str_res->value;
          if (spec.has_precision) {
            slice = spec.alt_form2 ? TruncateUtf8Codepoints(slice, spec.precision)
                                   : slice.substr(0U, std::min(slice.size(), spec.precision));
          }
          StreamQuotedEscaped(sink, slice, conv, spec);
          break;
        }
        default:
          // Unknown conversion specifier produces no output in SQLite printf().
          break;
      }
    } catch (const std::bad_alloc&) {
      sink.LatchError(Error::OutOfMemory());
    } catch (const std::length_error&) {
      sink.LatchError(Error::OutOfMemory());
    }
  }
  if (sink.latched_error.has_value()) {
    return std::unexpected(std::move(*sink.latched_error));
  }
  return sink.out;
}

}  // namespace modern_sqlite
