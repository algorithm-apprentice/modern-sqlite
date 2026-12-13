#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "datetime_internal.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sql_value_access.hpp"
#include "sqlite_float.hpp"

namespace modern_sqlite::datetime {
namespace {

inline constexpr std::int64_t kMsPerSecond = 1000LL;
inline constexpr std::int64_t kMsPerMinute = 60LL * kMsPerSecond;
inline constexpr std::int64_t kMsPerHour = 60LL * kMsPerMinute;
inline constexpr std::int64_t kMsPerDay = 24LL * kMsPerHour;
inline constexpr std::int64_t kHalfDayMs = 12LL * kMsPerHour;
inline constexpr std::int64_t kUnixEpochJdDays = 2440588LL;
inline constexpr std::int64_t kUnixEpochJdMs = 210866760000000LL;  // 2440587.5 * 86400000
inline constexpr std::int64_t kMaxValidJdMs = 464269060800000LL;   // 5373484.5 * 86400000
inline constexpr double kMaxValidJdDouble = 5373484.5;

[[nodiscard]] bool AsciiEqualsNoCase(std::string_view a, std::string_view b) noexcept {
  return EqualAsciiCaseInsensitive(a, b);
}

[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept { return TrimAsciiSpace(s); }

[[nodiscard]] bool IsLeapYear(int year) noexcept {
  return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

[[nodiscard]] int DaysInMonth(int year, int month) noexcept {
  static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) {
    return 30;
  }
  if (month == 2 && IsLeapYear(year)) {
    return 29;
  }
  return kDays[static_cast<std::size_t>(month - 1)];
}

[[nodiscard]] std::int64_t FloorDiv(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  const std::int64_t r = a % b;
  return (r != 0 && ((r < 0) != (b < 0))) ? (q - 1) : q;
}

struct CivilYmd {
  int year = 2000;
  int month = 1;
  int day = 1;
};

[[nodiscard]] std::int64_t CivilDaysFromYmd(CivilYmd ymd) noexcept {
  const std::chrono::sys_days base{std::chrono::year{ymd.year} /
                                   std::chrono::month{static_cast<unsigned>(ymd.month)} /
                                   std::chrono::day{1U}};
  return (base + std::chrono::days{ymd.day - 1}).time_since_epoch().count();
}

[[nodiscard]] CivilYmd YmdFromCivilDays(std::int64_t civil_days) noexcept {
  const std::chrono::sys_days sd{std::chrono::days{civil_days}};
  const std::chrono::year_month_day ymd{sd};
  return CivilYmd{
      .year = static_cast<int>(ymd.year()),
      .month = static_cast<int>(static_cast<unsigned>(ymd.month())),
      .day = static_cast<int>(static_cast<unsigned>(ymd.day())),
  };
}

struct DateTime {
  std::int64_t jd_ms = 0;  // Julian Day * 86,400,000 ms
  int year = 2000;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  double second = 0.0;
  int tz_minutes = 0;
  bool valid_jd = false;
  bool valid_ymd = false;
  bool valid_hms = false;
  bool valid_tz = false;
  bool raw_s = false;       // Input was numeric (eligible for unixepoch/auto/julianday)
  bool use_subsec = false;  // 'subsec'/'subsecond' modifier active
  int month_overflow_days = 0;
};

[[nodiscard]] bool IsValidJdMs(std::int64_t jd_ms) noexcept {
  return jd_ms >= 0 && jd_ms < kMaxValidJdMs;
}

void ComputeJd(DateTime& dt) noexcept {
  if (dt.valid_jd) {
    return;
  }
  int y = dt.valid_ymd ? dt.year : 2000;
  int m = dt.valid_ymd ? dt.month : 1;
  const int d = dt.valid_ymd ? dt.day : 1;
  if (m < 1 || m > 12) {
    const std::int64_t total_m = static_cast<std::int64_t>(y) * 12LL + (m - 1);
    y = static_cast<int>(FloorDiv(total_m, 12LL));
    m = static_cast<int>(total_m - static_cast<std::int64_t>(y) * 12LL) + 1;
  }
  const std::int64_t civil = CivilDaysFromYmd(CivilYmd{.year = y, .month = m, .day = d});
  const std::int64_t jd_day_midnight = civil + kUnixEpochJdDays;
  std::int64_t ms = jd_day_midnight * kMsPerDay - kHalfDayMs;
  if (dt.valid_hms) {
    ms += static_cast<std::int64_t>(dt.hour) * kMsPerHour +
          static_cast<std::int64_t>(dt.minute) * kMsPerMinute +
          static_cast<std::int64_t>(std::llround(dt.second * 1000.0));
  }
  if (dt.valid_tz) {
    ms -= static_cast<std::int64_t>(dt.tz_minutes) * kMsPerMinute;
  }
  dt.jd_ms = ms;
  dt.valid_jd = true;
}

void ComputeYmd(DateTime& dt) noexcept {
  if (dt.valid_ymd) {
    return;
  }
  ComputeJd(dt);
  const std::int64_t z = FloorDiv(dt.jd_ms + kHalfDayMs, kMsPerDay);
  const CivilYmd ymd = YmdFromCivilDays(z - kUnixEpochJdDays);
  dt.year = ymd.year;
  dt.month = ymd.month;
  dt.day = ymd.day;
  dt.valid_ymd = true;
}

void ComputeHms(DateTime& dt) noexcept {
  if (dt.valid_hms) {
    return;
  }
  ComputeJd(dt);
  std::int64_t s = (dt.jd_ms + kHalfDayMs) % kMsPerDay;
  if (s < 0) {
    s += kMsPerDay;
  }
  dt.hour = static_cast<int>(s / kMsPerHour);
  s -= static_cast<std::int64_t>(dt.hour) * kMsPerHour;
  dt.minute = static_cast<int>(s / kMsPerMinute);
  s -= static_cast<std::int64_t>(dt.minute) * kMsPerMinute;
  dt.second = static_cast<double>(s) / 1000.0;
  dt.valid_hms = true;
}

void ComputeYmdHms(DateTime& dt) noexcept {
  ComputeYmd(dt);
  ComputeHms(dt);
}

void ClearYmdHmsTz(DateTime& dt) noexcept {
  dt.valid_ymd = false;
  dt.valid_hms = false;
  dt.valid_tz = false;
  dt.tz_minutes = 0;
}

[[nodiscard]] bool ParseFixedDigits(std::string_view s, std::size_t& pos, std::size_t count,
                                    int& out) noexcept {
  if (pos + count > s.size()) {
    return false;
  }
  int val = 0;
  for (std::size_t i = 0U; i < count; ++i) {
    const char c = s[pos + i];
    if (!IsAsciiDigit(c)) {
      return false;
    }
    val = val * 10 + (c - '0');
  }
  pos += count;
  out = val;
  return true;
}

struct ParsedTimezone {
  int minutes = 0;
  bool present = false;
};

[[nodiscard]] bool ParseTimezone(std::string_view s, std::size_t& pos,
                                 ParsedTimezone& out) noexcept {
  while (pos < s.size() && IsAsciiSpace(s[pos])) {
    ++pos;
  }
  if (pos >= s.size()) {
    out = ParsedTimezone{.minutes = 0, .present = false};
    return true;
  }
  if (s[pos] == 'Z' || s[pos] == 'z') {
    ++pos;
    while (pos < s.size() && IsAsciiSpace(s[pos])) {
      ++pos;
    }
    if (pos != s.size()) {
      return false;
    }
    out = ParsedTimezone{.minutes = 0, .present = true};
    return true;
  }
  if (s[pos] == '+' || s[pos] == '-') {
    const int sign = (s[pos] == '-') ? -1 : 1;
    ++pos;
    int tzh = 0;
    int tzm = 0;
    if (!ParseFixedDigits(s, pos, 2U, tzh)) {
      return false;
    }
    if (pos < s.size() && s[pos] == ':') {
      ++pos;
    }
    if (!ParseFixedDigits(s, pos, 2U, tzm) || tzh > 23 || tzm > 59) {
      return false;
    }
    while (pos < s.size() && IsAsciiSpace(s[pos])) {
      ++pos;
    }
    if (pos != s.size()) {
      return false;
    }
    out = ParsedTimezone{.minutes = sign * (tzh * 60 + tzm), .present = true};
    return true;
  }
  return false;
}

[[nodiscard]] bool ParseHhMmSs(std::string_view s, std::size_t& pos, DateTime& dt) noexcept {
  int h = 0;
  int m = 0;
  if (!ParseFixedDigits(s, pos, 2U, h) || pos >= s.size() || s[pos] != ':') {
    return false;
  }
  ++pos;
  if (!ParseFixedDigits(s, pos, 2U, m)) {
    return false;
  }
  double sec = 0.0;
  if (pos < s.size() && s[pos] == ':') {
    ++pos;
    int sec_int = 0;
    if (!ParseFixedDigits(s, pos, 2U, sec_int)) {
      return false;
    }
    sec = static_cast<double>(sec_int);
    if (pos < s.size() && s[pos] == '.') {
      ++pos;
      if (pos >= s.size() || !IsAsciiDigit(s[pos])) {
        return false;
      }
      double frac = 0.0;
      double scale = 0.1;
      while (pos < s.size() && IsAsciiDigit(s[pos])) {
        frac += static_cast<double>(s[pos] - '0') * scale;
        scale *= 0.1;
        ++pos;
      }
      sec += frac;
    }
  }
  if (h > 23 || m > 59 || sec >= 60.0) {
    return false;
  }
  ParsedTimezone tz{};
  if (!ParseTimezone(s, pos, tz)) {
    return false;
  }
  dt.hour = h;
  dt.minute = m;
  dt.second = sec;
  dt.valid_hms = true;
  dt.tz_minutes = tz.minutes;
  dt.valid_tz = tz.present;
  return true;
}

[[nodiscard]] bool ParseYyyyMmDd(std::string_view s, std::size_t& pos, DateTime& dt) noexcept {
  int y = 0;
  int m = 0;
  int d = 0;
  if (!ParseFixedDigits(s, pos, 4U, y) || pos >= s.size() || s[pos] != '-') {
    return false;
  }
  ++pos;
  if (!ParseFixedDigits(s, pos, 2U, m) || pos >= s.size() || s[pos] != '-') {
    return false;
  }
  ++pos;
  if (!ParseFixedDigits(s, pos, 2U, d)) {
    return false;
  }
  if (m < 1 || m > 12 || d < 1 || d > 31) {
    return false;
  }
  dt.year = y;
  dt.month = m;
  dt.day = d;
  dt.valid_ymd = true;
  if (pos < s.size() && (s[pos] == 'T' || s[pos] == 't' || IsAsciiSpace(s[pos]))) {
    const char sep = s[pos];
    ++pos;
    if (sep != 'T' && sep != 't') {
      while (pos < s.size() && IsAsciiSpace(s[pos])) {
        ++pos;
      }
    }
    if (pos < s.size()) {
      return ParseHhMmSs(s, pos, dt);
    }
    if (sep == 'T' || sep == 't') {
      return false;
    }
  }
  if (pos != s.size()) {
    return false;
  }
  dt.hour = 0;
  dt.minute = 0;
  dt.second = 0.0;
  dt.valid_hms = true;
  return true;
}

[[nodiscard]] bool ParsePureNumber(std::string_view s, double& out) noexcept {
  s = TrimAscii(s);
  if (s.empty()) {
    return false;
  }
  std::size_t pos = 0U;
  if (s[pos] == '+' || s[pos] == '-') {
    ++pos;
  }
  bool has_digit = false;
  while (pos < s.size() && IsAsciiDigit(s[pos])) {
    has_digit = true;
    ++pos;
  }
  if (pos < s.size() && s[pos] == '.') {
    ++pos;
    while (pos < s.size() && IsAsciiDigit(s[pos])) {
      has_digit = true;
      ++pos;
    }
  }
  if (!has_digit) {
    return false;
  }
  if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
    ++pos;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
      ++pos;
    }
    bool exp_digit = false;
    while (pos < s.size() && IsAsciiDigit(s[pos])) {
      exp_digit = true;
      ++pos;
    }
    if (!exp_digit) {
      return false;
    }
  }
  if (pos != s.size()) {
    return false;
  }
  const double v = internal::ParseSqliteReal(s);
  if (std::isnan(v) || std::isinf(v)) {
    return false;
  }
  out = v;
  return true;
}

void SetCurrentUtcTime(DateTime& dt) noexcept {
  const auto now = std::chrono::system_clock::now();
  const auto ms_since_epoch =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  dt = DateTime{};
  dt.jd_ms = kUnixEpochJdMs + ms_since_epoch;
  dt.valid_jd = true;
}

[[nodiscard]] bool ParseDateTimeValue(const SqlValue& value, DateTime& dt) noexcept {
  dt = DateTime{};
  if (value.type() == SqlValueType::Null) {
    return false;
  }
  if (value.type() == SqlValueType::Integer || value.type() == SqlValueType::Real) {
    const double r = (value.type() == SqlValueType::Integer)
                         ? static_cast<double>(SqlValueAccess::Integer(value))
                         : SqlValueAccess::Real(value);
    if (std::isnan(r) || std::isinf(r)) {
      return false;
    }
    dt.second = r;
    dt.raw_s = true;
    if (r >= 0.0 && r < kMaxValidJdDouble) {
      dt.jd_ms = static_cast<std::int64_t>(std::llround(r * static_cast<double>(kMsPerDay)));
      dt.valid_jd = true;
    }
    return true;
  }
  std::string_view sv;
  if (value.type() == SqlValueType::Text) {
    sv = SqlValueAccess::Text(value).bytes();
  } else {
    const ByteView bv = SqlValueAccess::Blob(value);
    sv = std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()};
  }
  sv = TrimAscii(sv);
  if (sv.empty()) {
    return false;
  }
  if (AsciiEqualsNoCase(sv, "now")) {
    SetCurrentUtcTime(dt);
    return true;
  }
  // YYYY-MM-DD...
  if (sv.size() >= 10U && IsAsciiDigit(sv[0]) && sv[4] == '-' && sv[7] == '-') {
    std::size_t pos = 0U;
    if (ParseYyyyMmDd(sv, pos, dt)) {
      ComputeJd(dt);
      if (dt.valid_tz) {
        ClearYmdHmsTz(dt);
      }
      return IsValidJdMs(dt.jd_ms);
    }
    return false;
  }
  // HH:MM...
  if (sv.size() >= 5U && IsAsciiDigit(sv[0]) && sv[2] == ':') {
    std::size_t pos = 0U;
    if (ParseHhMmSs(sv, pos, dt)) {
      dt.year = 2000;
      dt.month = 1;
      dt.day = 1;
      dt.valid_ymd = true;
      ComputeJd(dt);
      if (dt.valid_tz) {
        ClearYmdHmsTz(dt);
      }
      return IsValidJdMs(dt.jd_ms);
    }
    return false;
  }
  // Pure numeric string -> Julian day (or Unix epoch if followed by unixepoch/auto).
  double r = 0.0;
  if (ParsePureNumber(sv, r)) {
    dt.second = r;
    dt.raw_s = true;
    if (r >= 0.0 && r < kMaxValidJdDouble) {
      dt.jd_ms = static_cast<std::int64_t>(std::llround(r * static_cast<double>(kMsPerDay)));
      dt.valid_jd = true;
    }
    return true;
  }
  return false;
}

[[nodiscard]] bool ToLocalTm(std::time_t t, std::tm& out) noexcept {
#if defined(_WIN32)
  return localtime_s(&out, &t) == 0;
#else
  return localtime_r(&t, &out) != nullptr;
#endif
}

[[nodiscard]] std::optional<std::int64_t> LocalOffsetMsAtUtcMs(std::int64_t utc_ms) noexcept {
  const std::int64_t sec = FloorDiv(utc_ms, kMsPerSecond);
  const auto t = static_cast<std::time_t>(sec);
  std::tm local_tm{};
  if (!ToLocalTm(t, local_tm)) {
    return std::nullopt;
  }
  const std::int64_t local_days = CivilDaysFromYmd(CivilYmd{
      .year = local_tm.tm_year + 1900, .month = local_tm.tm_mon + 1, .day = local_tm.tm_mday});
  const std::int64_t local_sec = local_days * 86400LL +
                                 static_cast<std::int64_t>(local_tm.tm_hour) * 3600LL +
                                 static_cast<std::int64_t>(local_tm.tm_min) * 60LL +
                                 static_cast<std::int64_t>(local_tm.tm_sec);
  return (local_sec - sec) * kMsPerSecond;
}

[[nodiscard]] bool ApplySignedShiftModifier(std::string_view mod, DateTime& dt) noexcept {
  // Handle timediff / ISO shift modifiers: ±HH:MM[:SS[.SSS]] or ±YYYY-MM-DD[ HH:MM[:SS[.SSS]]]
  if (mod.size() < 6U || (mod[0] != '+' && mod[0] != '-')) {
    return false;
  }
  const int sign = (mod[0] == '-') ? -1 : 1;
  std::string_view rest = mod;
  rest.remove_prefix(1U);

  // ±HH:MM[:SS[.SSS]]
  if (rest.size() >= 5U && IsAsciiDigit(rest[0]) && rest[2] == ':') {
    std::size_t pos = 0U;
    int hh = 0;
    int mm = 0;
    if (!ParseFixedDigits(rest, pos, 2U, hh) || pos >= rest.size() || rest[pos] != ':') {
      return false;
    }
    ++pos;
    if (!ParseFixedDigits(rest, pos, 2U, mm)) {
      return false;
    }
    double ss = 0.0;
    if (pos < rest.size() && rest[pos] == ':') {
      ++pos;
      int si = 0;
      if (!ParseFixedDigits(rest, pos, 2U, si)) {
        return false;
      }
      ss = static_cast<double>(si);
      if (pos < rest.size() && rest[pos] == '.') {
        ++pos;
        if (pos >= rest.size() || !IsAsciiDigit(rest[pos])) {
          return false;
        }
        double frac = 0.0;
        double scale = 0.1;
        while (pos < rest.size() && IsAsciiDigit(rest[pos])) {
          frac += static_cast<double>(rest[pos] - '0') * scale;
          scale *= 0.1;
          ++pos;
        }
        ss += frac;
      }
    }
    if (pos != rest.size() || mm > 59 || ss >= 60.0) {
      return false;
    }
    ComputeJd(dt);
    const std::int64_t delta_ms = static_cast<std::int64_t>(hh) * kMsPerHour +
                                  static_cast<std::int64_t>(mm) * kMsPerMinute +
                                  static_cast<std::int64_t>(std::llround(ss * 1000.0));
    dt.jd_ms += static_cast<std::int64_t>(sign) * delta_ms;
    ClearYmdHmsTz(dt);
    dt.month_overflow_days = 0;
    return true;
  }

  // ±YYYY-MM-DD[ HH:MM[:SS[.SSS]]]
  if (rest.size() >= 10U && IsAsciiDigit(rest[0]) && rest[4] == '-' && rest[7] == '-') {
    std::size_t pos = 0U;
    int dy = 0;
    int dm = 0;
    int dd = 0;
    if (!ParseFixedDigits(rest, pos, 4U, dy) || pos >= rest.size() || rest[pos] != '-') {
      return false;
    }
    ++pos;
    if (!ParseFixedDigits(rest, pos, 2U, dm) || pos >= rest.size() || rest[pos] != '-') {
      return false;
    }
    ++pos;
    if (!ParseFixedDigits(rest, pos, 2U, dd)) {
      return false;
    }
    std::int64_t hms_ms = 0;
    if (pos < rest.size()) {
      if (rest[pos] != ' ' && rest[pos] != 'T' && rest[pos] != 't') {
        return false;
      }
      ++pos;
      while (pos < rest.size() && rest[pos] == ' ') {
        ++pos;
      }
      int hh = 0;
      int mm = 0;
      if (!ParseFixedDigits(rest, pos, 2U, hh) || pos >= rest.size() || rest[pos] != ':') {
        return false;
      }
      ++pos;
      if (!ParseFixedDigits(rest, pos, 2U, mm)) {
        return false;
      }
      double ss = 0.0;
      if (pos < rest.size() && rest[pos] == ':') {
        ++pos;
        int si = 0;
        if (!ParseFixedDigits(rest, pos, 2U, si)) {
          return false;
        }
        ss = static_cast<double>(si);
        if (pos < rest.size() && rest[pos] == '.') {
          ++pos;
          if (pos >= rest.size() || !IsAsciiDigit(rest[pos])) {
            return false;
          }
          double frac = 0.0;
          double scale = 0.1;
          while (pos < rest.size() && IsAsciiDigit(rest[pos])) {
            frac += static_cast<double>(rest[pos] - '0') * scale;
            scale *= 0.1;
            ++pos;
          }
          ss += frac;
        }
      }
      if (pos != rest.size()) {
        return false;
      }
      hms_ms = static_cast<std::int64_t>(hh) * kMsPerHour +
               static_cast<std::int64_t>(mm) * kMsPerMinute +
               static_cast<std::int64_t>(std::llround(ss * 1000.0));
    }
    ComputeYmdHms(dt);
    dt.year += sign * dy;
    dt.month += sign * dm;
    if (dt.month < 1 || dt.month > 12) {
      const std::int64_t total_m = static_cast<std::int64_t>(dt.year) * 12LL + (dt.month - 1);
      dt.year = static_cast<int>(FloorDiv(total_m, 12LL));
      dt.month = static_cast<int>(total_m - static_cast<std::int64_t>(dt.year) * 12LL) + 1;
    }
    dt.valid_jd = false;
    ComputeJd(dt);
    dt.jd_ms +=
        static_cast<std::int64_t>(sign) * (static_cast<std::int64_t>(dd) * kMsPerDay + hms_ms);
    ClearYmdHmsTz(dt);
    dt.month_overflow_days = 0;
    return true;
  }
  return false;
}

[[nodiscard]] constexpr char AsciiLowerChar(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] bool ApplyModifier(const SqlValue& mod_val, bool is_first, DateTime& dt) {
  if (mod_val.type() == SqlValueType::Null) {
    return false;
  }
  std::string tmp_storage;
  std::string_view raw;
  if (mod_val.type() == SqlValueType::Text) {
    raw = SqlValueAccess::Text(mod_val).bytes();
  } else if (mod_val.type() == SqlValueType::Blob) {
    const ByteView bv = SqlValueAccess::Blob(mod_val);
    raw = std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()};
  } else if (mod_val.type() == SqlValueType::Integer) {
    tmp_storage = std::to_string(SqlValueAccess::Integer(mod_val));
    raw = tmp_storage;
  } else {
    tmp_storage = internal::FormatSqliteReal(SqlValueAccess::Real(mod_val));
    raw = tmp_storage;
  }
  const std::string_view mod = TrimAscii(raw);
  if (mod.empty()) {
    return false;
  }
  const char mod_first = AsciiLowerChar(mod[0]);

  // First-modifier-only numeric interpretation modifiers.
  switch (mod_first) {
    case 'u':
      if (AsciiEqualsNoCase(mod, "unixepoch")) {
        if (!is_first || !dt.raw_s) {
          return false;
        }
        const double ms_d = dt.second * 1000.0;
        if (std::isnan(ms_d) || std::isinf(ms_d) || ms_d < -2.2e14 || ms_d > 3.0e14) {
          return false;
        }
        dt.jd_ms = kUnixEpochJdMs + static_cast<std::int64_t>(std::llround(ms_d));
        dt.valid_jd = true;
        ClearYmdHmsTz(dt);
        dt.raw_s = false;
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    case 'j':
      if (AsciiEqualsNoCase(mod, "julianday")) {
        if (!is_first || !dt.raw_s || !dt.valid_jd) {
          return false;
        }
        dt.raw_s = false;
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    case 'a':
      if (AsciiEqualsNoCase(mod, "auto")) {
        if (!is_first || !dt.raw_s) {
          return false;
        }
        dt.raw_s = false;
        if (dt.second >= 0.0 && dt.second < kMaxValidJdDouble) {
          dt.jd_ms =
              static_cast<std::int64_t>(std::llround(dt.second * static_cast<double>(kMsPerDay)));
          dt.valid_jd = true;
          ClearYmdHmsTz(dt);
          return IsValidJdMs(dt.jd_ms);
        }
        const double ms_d = dt.second * 1000.0;
        if (std::isnan(ms_d) || std::isinf(ms_d) || ms_d < -2.2e14 || ms_d > 3.0e14) {
          return false;
        }
        dt.jd_ms = kUnixEpochJdMs + static_cast<std::int64_t>(std::llround(ms_d));
        dt.valid_jd = true;
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    default:
      break;
  }

  if (!dt.valid_jd && !dt.valid_ymd) {
    return false;
  }
  dt.raw_s = false;

  switch (mod_first) {
    case 's':
      if (AsciiEqualsNoCase(mod, "subsec") || AsciiEqualsNoCase(mod, "subsecond")) {
        dt.use_subsec = true;
        return true;
      }
      dt.month_overflow_days = 0;
      if (AsciiEqualsNoCase(mod, "start of year")) {
        ComputeYmd(dt);
        dt.month = 1;
        dt.day = 1;
        dt.hour = 0;
        dt.minute = 0;
        dt.second = 0.0;
        dt.valid_hms = true;
        dt.valid_jd = false;
        dt.valid_tz = false;
        ComputeJd(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      if (AsciiEqualsNoCase(mod, "start of month")) {
        ComputeYmd(dt);
        dt.day = 1;
        dt.hour = 0;
        dt.minute = 0;
        dt.second = 0.0;
        dt.valid_hms = true;
        dt.valid_jd = false;
        dt.valid_tz = false;
        ComputeJd(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      if (AsciiEqualsNoCase(mod, "start of day")) {
        ComputeYmd(dt);
        dt.hour = 0;
        dt.minute = 0;
        dt.second = 0.0;
        dt.valid_hms = true;
        dt.valid_jd = false;
        dt.valid_tz = false;
        ComputeJd(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    case 'c':
      if (AsciiEqualsNoCase(mod, "ceiling")) {
        dt.month_overflow_days = 0;
        return true;
      }
      dt.month_overflow_days = 0;
      break;
    case 'f':
      if (AsciiEqualsNoCase(mod, "floor")) {
        if (dt.month_overflow_days > 0) {
          ComputeJd(dt);
          dt.jd_ms -= static_cast<std::int64_t>(dt.month_overflow_days) * kMsPerDay;
          ClearYmdHmsTz(dt);
          dt.month_overflow_days = 0;
        }
        return true;
      }
      dt.month_overflow_days = 0;
      break;
    case 'l':
      dt.month_overflow_days = 0;
      if (AsciiEqualsNoCase(mod, "localtime")) {
        ComputeJd(dt);
        const auto off = LocalOffsetMsAtUtcMs(dt.jd_ms - kUnixEpochJdMs);
        if (!off.has_value()) {
          return false;
        }
        dt.jd_ms += *off;
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    case 'u':
      dt.month_overflow_days = 0;
      if (AsciiEqualsNoCase(mod, "utc")) {
        ComputeJd(dt);
        const std::int64_t local_ms = dt.jd_ms - kUnixEpochJdMs;
        const auto off1 = LocalOffsetMsAtUtcMs(local_ms);
        if (!off1.has_value()) {
          return false;
        }
        const auto off2 = LocalOffsetMsAtUtcMs(local_ms - *off1);
        dt.jd_ms -= off2.has_value() ? *off2 : *off1;
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    case 'w':
      dt.month_overflow_days = 0;
      // weekday N (0 = Sunday .. 6 = Saturday)
      if (mod.size() >= 8U && AsciiEqualsNoCase(mod.substr(0U, 7U), "weekday") &&
          IsAsciiSpace(mod[7])) {
        double wd_d = 0.0;
        if (!ParsePureNumber(mod.substr(8U), wd_d) || wd_d < 0.0 || wd_d >= 7.0 ||
            std::floor(wd_d) != wd_d) {
          return false;
        }
        const int target_wd = static_cast<int>(wd_d);
        ComputeJd(dt);
        const std::int64_t z = FloorDiv(dt.jd_ms + kHalfDayMs, kMsPerDay);
        int cur_wd = static_cast<int>((z + 1LL) % 7LL);  // JD 0 (-4713-11-24) was Monday (1)
        if (cur_wd < 0) {
          cur_wd += 7;
        }
        int diff = target_wd - cur_wd;
        if (diff < 0) {
          diff += 7;
        }
        dt.jd_ms += static_cast<std::int64_t>(diff) * kMsPerDay;
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      break;
    default:
      dt.month_overflow_days = 0;
      break;
  }

  // Signed ISO shift modifier (±HH:MM... or ±YYYY-MM-DD...)
  if (ApplySignedShiftModifier(mod, dt)) {
    return IsValidJdMs(dt.jd_ms);
  }

  // ±N unit(s): years, months, days, hours, minutes, seconds
  std::size_t pos = 0U;
  if (mod[pos] == '+' || mod[pos] == '-') {
    ++pos;
  }
  bool has_digit = false;
  while (pos < mod.size() && IsAsciiDigit(mod[pos])) {
    has_digit = true;
    ++pos;
  }
  if (pos < mod.size() && mod[pos] == '.') {
    ++pos;
    while (pos < mod.size() && IsAsciiDigit(mod[pos])) {
      has_digit = true;
      ++pos;
    }
  }
  if (!has_digit || pos >= mod.size() || !IsAsciiSpace(mod[pos])) {
    return false;
  }
  const double amount = internal::ParseSqliteReal(mod.substr(0U, pos));
  if (std::isnan(amount) || std::isinf(amount)) {
    return false;
  }
  const std::string_view unit = TrimAscii(mod.substr(pos));
  if (unit.empty()) {
    return false;
  }

  switch (AsciiLowerChar(unit[0])) {
    case 's':
      if (AsciiEqualsNoCase(unit, "second") || AsciiEqualsNoCase(unit, "seconds")) {
        ComputeJd(dt);
        dt.jd_ms +=
            static_cast<std::int64_t>(std::llround(amount * static_cast<double>(kMsPerSecond)));
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      return false;
    case 'm':
      if (AsciiEqualsNoCase(unit, "minute") || AsciiEqualsNoCase(unit, "minutes")) {
        ComputeJd(dt);
        dt.jd_ms +=
            static_cast<std::int64_t>(std::llround(amount * static_cast<double>(kMsPerMinute)));
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      if (AsciiEqualsNoCase(unit, "month") || AsciiEqualsNoCase(unit, "months")) {
        ComputeYmdHms(dt);
        const auto whole = static_cast<std::int64_t>(amount);
        const double frac = amount - static_cast<double>(whole);
        const std::int64_t total_m =
            static_cast<std::int64_t>(dt.year) * 12LL + (dt.month - 1) + whole;
        dt.year = static_cast<int>(FloorDiv(total_m, 12LL));
        dt.month = static_cast<int>(total_m - static_cast<std::int64_t>(dt.year) * 12LL) + 1;
        const int dim = DaysInMonth(dt.year, dt.month);
        const int overflow = (dt.day > dim) ? (dt.day - dim) : 0;
        dt.valid_jd = false;
        ComputeJd(dt);
        if (frac != 0.0) {
          dt.jd_ms +=
              static_cast<std::int64_t>(std::llround(frac * 30.0 * static_cast<double>(kMsPerDay)));
          dt.month_overflow_days = 0;
        } else {
          dt.month_overflow_days = overflow;
        }
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      return false;
    case 'h':
      if (AsciiEqualsNoCase(unit, "hour") || AsciiEqualsNoCase(unit, "hours")) {
        ComputeJd(dt);
        dt.jd_ms +=
            static_cast<std::int64_t>(std::llround(amount * static_cast<double>(kMsPerHour)));
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      return false;
    case 'd':
      if (AsciiEqualsNoCase(unit, "day") || AsciiEqualsNoCase(unit, "days")) {
        ComputeJd(dt);
        dt.jd_ms +=
            static_cast<std::int64_t>(std::llround(amount * static_cast<double>(kMsPerDay)));
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      return false;
    case 'y':
      if (AsciiEqualsNoCase(unit, "year") || AsciiEqualsNoCase(unit, "years")) {
        ComputeYmdHms(dt);
        const auto whole = static_cast<std::int64_t>(amount);
        const double frac = amount - static_cast<double>(whole);
        dt.year += static_cast<int>(whole);
        const int dim = DaysInMonth(dt.year, dt.month);
        const int overflow = (dt.day > dim) ? (dt.day - dim) : 0;
        dt.valid_jd = false;
        ComputeJd(dt);
        if (frac != 0.0) {
          dt.jd_ms += static_cast<std::int64_t>(
              std::llround(frac * 365.0 * static_cast<double>(kMsPerDay)));
          dt.month_overflow_days = 0;
        } else {
          dt.month_overflow_days = overflow;
        }
        ClearYmdHmsTz(dt);
        return IsValidJdMs(dt.jd_ms);
      }
      return false;
    default:
      return false;
  }
}

[[nodiscard]] bool ParseAndApplyModifiers(std::span<const SqlValue> args, DateTime& dt) {
  if (args.empty()) {
    SetCurrentUtcTime(dt);
    return true;
  }
  if (!ParseDateTimeValue(args[0], dt)) {
    return false;
  }
  for (std::size_t i = 1U; i < args.size(); ++i) {
    if (!ApplyModifier(args[i], i == 1U, dt)) {
      return false;
    }
  }
  if (!dt.valid_jd) {
    if (!dt.valid_ymd) {
      return false;
    }
    ComputeJd(dt);
  }
  return IsValidJdMs(dt.jd_ms);
}

[[nodiscard]] std::string FormatYear(int y) {
  std::array<char, 16> buf{};
  int n = 0;
  if (y < 0) {
    n = std::snprintf(buf.data(), buf.size(), "-%04d", -y);
  } else {
    n = std::snprintf(buf.data(), buf.size(), "%04d", y);
  }
  return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
}

struct IsoWeekInfo {
  int iso_year = 2000;
  int iso_week = 1;
};

[[nodiscard]] IsoWeekInfo ComputeIsoWeek(const DateTime& dt) noexcept {
  const std::int64_t civil =
      CivilDaysFromYmd(CivilYmd{.year = dt.year, .month = dt.month, .day = dt.day});
  // Day of week: Mon=0..Sun=6 (1970-01-01 was Thursday = 3).
  int mon0 = static_cast<int>((civil + 3LL) % 7LL);
  if (mon0 < 0) {
    mon0 += 7;
  }
  // ISO week belongs to the year containing the Thursday of this week.
  const std::int64_t thursday_civil = civil + (3 - mon0);
  const CivilYmd thursday_ymd = YmdFromCivilDays(thursday_civil);
  const std::int64_t jan1_civil =
      CivilDaysFromYmd(CivilYmd{.year = thursday_ymd.year, .month = 1, .day = 1});
  const int doy0 = static_cast<int>(thursday_civil - jan1_civil);
  return IsoWeekInfo{
      .iso_year = thursday_ymd.year,
      .iso_week = (doy0 / 7) + 1,
  };
}

[[nodiscard]] std::string FormatJulianDayString(std::int64_t jd_ms) {
  const double jd = static_cast<double>(jd_ms) / static_cast<double>(kMsPerDay);
  std::array<char, 48> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%.16g", jd);
  return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
}

}  // namespace

Result<SqlValue> DateFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments, dt)) {
    return SqlValue{};
  }
  ComputeYmd(dt);
  std::string out = FormatYear(dt.year);
  std::array<char, 16> tail{};
  const int n = std::snprintf(tail.data(), tail.size(), "-%02d-%02d", dt.month, dt.day);
  if (n > 0) {
    out.append(tail.data(), static_cast<std::size_t>(n));
  }
  return SqlValue::Text(std::move(out));
}

Result<SqlValue> TimeFunction(const ScalarFunctionContext&, std::span<const SqlValue> arguments) {
  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments, dt)) {
    return SqlValue{};
  }
  ComputeHms(dt);
  std::array<char, 32> buf{};
  int n = 0;
  if (dt.use_subsec) {
    n = std::snprintf(buf.data(), buf.size(), "%02d:%02d:%06.3f", dt.hour, dt.minute, dt.second);
  } else {
    n = std::snprintf(buf.data(), buf.size(), "%02d:%02d:%02d", dt.hour, dt.minute,
                      static_cast<int>(dt.second));
  }
  return SqlValue::Text(n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n))
                              : std::string{});
}

Result<SqlValue> DateTimeFunction(const ScalarFunctionContext&,
                                  std::span<const SqlValue> arguments) {
  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments, dt)) {
    return SqlValue{};
  }
  ComputeYmdHms(dt);
  std::string out = FormatYear(dt.year);
  std::array<char, 32> tail{};
  int n = 0;
  if (dt.use_subsec) {
    n = std::snprintf(tail.data(), tail.size(), "-%02d-%02d %02d:%02d:%06.3f", dt.month, dt.day,
                      dt.hour, dt.minute, dt.second);
  } else {
    n = std::snprintf(tail.data(), tail.size(), "-%02d-%02d %02d:%02d:%02d", dt.month, dt.day,
                      dt.hour, dt.minute, static_cast<int>(dt.second));
  }
  if (n > 0) {
    out.append(tail.data(), static_cast<std::size_t>(n));
  }
  return SqlValue::Text(std::move(out));
}

Result<SqlValue> JulianDayFunction(const ScalarFunctionContext&,
                                   std::span<const SqlValue> arguments) {
  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments, dt)) {
    return SqlValue{};
  }
  ComputeJd(dt);
  return SqlValue::Real(static_cast<double>(dt.jd_ms) / static_cast<double>(kMsPerDay));
}

Result<SqlValue> UnixEpochFunction(const ScalarFunctionContext&,
                                   std::span<const SqlValue> arguments) {
  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments, dt)) {
    return SqlValue{};
  }
  ComputeJd(dt);
  const std::int64_t diff_ms = dt.jd_ms - kUnixEpochJdMs;
  if (dt.use_subsec) {
    return SqlValue::Real(static_cast<double>(diff_ms) / 1000.0);
  }
  return SqlValue::Integer(FloorDiv(diff_ms, kMsPerSecond));
}

Result<SqlValue> StrftimeFunction(const ScalarFunctionContext&,
                                  std::span<const SqlValue> arguments) {
  if (arguments.empty() || arguments[0].type() == SqlValueType::Null) {
    return SqlValue{};
  }
  std::string fmt_storage;
  std::string_view fmt;
  if (arguments[0].type() == SqlValueType::Text) {
    fmt = SqlValueAccess::Text(arguments[0]).bytes();
  } else if (arguments[0].type() == SqlValueType::Blob) {
    const ByteView bv = SqlValueAccess::Blob(arguments[0]);
    fmt = std::string_view{reinterpret_cast<const char*>(bv.data()), bv.size()};
  } else if (arguments[0].type() == SqlValueType::Integer) {
    fmt_storage = std::to_string(SqlValueAccess::Integer(arguments[0]));
    fmt = fmt_storage;
  } else {
    fmt_storage = internal::FormatSqliteReal(SqlValueAccess::Real(arguments[0]));
    fmt = fmt_storage;
  }

  DateTime dt{};
  if (!ParseAndApplyModifiers(arguments.subspan(1U), dt)) {
    return SqlValue{};
  }
  ComputeYmdHms(dt);

  const std::int64_t civil =
      CivilDaysFromYmd(CivilYmd{.year = dt.year, .month = dt.month, .day = dt.day});
  const std::int64_t jan1_civil = CivilDaysFromYmd(CivilYmd{.year = dt.year, .month = 1, .day = 1});
  const int doy = static_cast<int>(civil - jan1_civil) + 1;  // 1..366
  int dow_sun = static_cast<int>((civil + 4LL) % 7LL);       // 0=Sun..6=Sat (1970-01-01 was Thu=4)
  if (dow_sun < 0) {
    dow_sun += 7;
  }
  const int dow_mon = (dow_sun == 0) ? 7 : dow_sun;  // 1=Mon..7=Sun

  std::string out;
  out.reserve(fmt.size() + 32U);
  constexpr std::size_t max_bytes = 1'000'000'000U;
  const auto append_sv = [&](std::string_view piece) -> Status {
    if (piece.size() > max_bytes || out.size() > max_bytes - piece.size()) {
      return std::unexpected(Error::Create(ErrorCode::TooLarge, "string or blob too big"));
    }
    out.append(piece.data(), piece.size());
    return {};
  };

  for (std::size_t i = 0U; i < fmt.size(); ++i) {
    if (fmt[i] != '%') {
      auto st = append_sv(fmt.substr(i, 1U));
      if (!st.has_value()) {
        return std::unexpected(std::move(st.error()));
      }
      continue;
    }
    ++i;
    if (i >= fmt.size()) {
      break;
    }
    std::array<char, 64> buf{};
    std::string piece_str;
    std::string_view piece;
    int n = 0;
    switch (fmt[i]) {
      case '%':
        piece = "%";
        break;
      case 'd':
        n = std::snprintf(buf.data(), buf.size(), "%02d", dt.day);
        break;
      case 'e':
        n = std::snprintf(buf.data(), buf.size(), "%2d", dt.day);
        break;
      case 'f':
        n = std::snprintf(buf.data(), buf.size(), "%06.3f", dt.second);
        break;
      case 'F': {
        piece_str = FormatYear(dt.year);
        n = std::snprintf(buf.data(), buf.size(), "-%02d-%02d", dt.month, dt.day);
        if (n > 0) {
          piece_str.append(buf.data(), static_cast<std::size_t>(n));
        }
        piece = piece_str;
        n = 0;
        break;
      }
      case 'G': {
        const IsoWeekInfo iso = ComputeIsoWeek(dt);
        piece_str = FormatYear(iso.iso_year);
        piece = piece_str;
        break;
      }
      case 'g': {
        const IsoWeekInfo iso = ComputeIsoWeek(dt);
        int yy = iso.iso_year % 100;
        if (yy < 0) {
          yy = -yy;
        }
        n = std::snprintf(buf.data(), buf.size(), "%02d", yy);
        break;
      }
      case 'V': {
        const IsoWeekInfo iso = ComputeIsoWeek(dt);
        n = std::snprintf(buf.data(), buf.size(), "%02d", iso.iso_week);
        break;
      }
      case 'H':
        n = std::snprintf(buf.data(), buf.size(), "%02d", dt.hour);
        break;
      case 'I': {
        const int h12 = (dt.hour % 12 == 0) ? 12 : (dt.hour % 12);
        n = std::snprintf(buf.data(), buf.size(), "%02d", h12);
        break;
      }
      case 'k':
        n = std::snprintf(buf.data(), buf.size(), "%2d", dt.hour);
        break;
      case 'l': {
        const int h12 = (dt.hour % 12 == 0) ? 12 : (dt.hour % 12);
        n = std::snprintf(buf.data(), buf.size(), "%2d", h12);
        break;
      }
      case 'j':
        n = std::snprintf(buf.data(), buf.size(), "%03d", doy);
        break;
      case 'J':
        piece_str = FormatJulianDayString(dt.jd_ms);
        piece = piece_str;
        break;
      case 'm':
        n = std::snprintf(buf.data(), buf.size(), "%02d", dt.month);
        break;
      case 'M':
        n = std::snprintf(buf.data(), buf.size(), "%02d", dt.minute);
        break;
      case 'p':
        piece = dt.hour >= 12 ? "PM" : "AM";
        break;
      case 'P':
        piece = dt.hour >= 12 ? "pm" : "am";
        break;
      case 'R':
        n = std::snprintf(buf.data(), buf.size(), "%02d:%02d", dt.hour, dt.minute);
        break;
      case 's': {
        const std::int64_t diff_ms = dt.jd_ms - kUnixEpochJdMs;
        if (dt.use_subsec) {
          n = std::snprintf(buf.data(), buf.size(), "%.3f", static_cast<double>(diff_ms) / 1000.0);
        } else {
          n = std::snprintf(buf.data(), buf.size(), "%lld",
                            static_cast<long long>(FloorDiv(diff_ms, kMsPerSecond)));
        }
        break;
      }
      case 'S':
        n = std::snprintf(buf.data(), buf.size(), "%02d", static_cast<int>(dt.second));
        break;
      case 'T':
        n = std::snprintf(buf.data(), buf.size(), "%02d:%02d:%02d", dt.hour, dt.minute,
                          static_cast<int>(dt.second));
        break;
      case 'u':
        n = std::snprintf(buf.data(), buf.size(), "%d", dow_mon);
        break;
      case 'U': {
        // Sunday-first week number 00..53
        const int week_u = (doy + 6 - dow_sun) / 7;
        n = std::snprintf(buf.data(), buf.size(), "%02d", week_u);
        break;
      }
      case 'w':
        n = std::snprintf(buf.data(), buf.size(), "%d", dow_sun);
        break;
      case 'W': {
        // Monday-first week number 00..53
        const int week_w = (doy + 7 - dow_mon) / 7;
        n = std::snprintf(buf.data(), buf.size(), "%02d", week_w);
        break;
      }
      case 'Y':
        piece_str = FormatYear(dt.year);
        piece = piece_str;
        break;
      default:
        return SqlValue{};
    }
    if (n > 0) {
      piece = std::string_view(buf.data(), static_cast<std::size_t>(n));
    }
    auto st = append_sv(piece);
    if (!st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
  }
  return SqlValue::Text(std::move(out));
}

Result<SqlValue> TimeDiffFunction(const ScalarFunctionContext&,
                                  std::span<const SqlValue> arguments) {
  if (arguments.size() != 2U) {
    return SqlValue{};
  }
  DateTime d1{};
  DateTime d2{};
  if (!ParseDateTimeValue(arguments[0], d1) || !ParseDateTimeValue(arguments[1], d2)) {
    return SqlValue{};
  }
  ComputeJd(d1);
  ComputeJd(d2);
  if (!IsValidJdMs(d1.jd_ms) || !IsValidJdMs(d2.jd_ms)) {
    return SqlValue{};
  }
  ComputeYmdHms(d1);
  ComputeYmdHms(d2);

  const int sign_i = (d1.jd_ms >= d2.jd_ms) ? 1 : -1;
  const char sign = (sign_i > 0) ? '+' : '-';

  // Find largest non-negative (dy, dm) such that shifting d2 by sign*(dy, dm) does not pass d1.
  std::int64_t total_months =
      static_cast<std::int64_t>(sign_i) *
      ((static_cast<std::int64_t>(d1.year) - d2.year) * 12LL + (d1.month - d2.month));
  if (total_months < 0) {
    total_months = 0;
  }

  const auto shifted_jd = [&](std::int64_t months) noexcept -> std::int64_t {
    DateTime probe = d2;
    const std::int64_t target_m = static_cast<std::int64_t>(probe.year) * 12LL + (probe.month - 1) +
                                  static_cast<std::int64_t>(sign_i) * months;
    probe.year = static_cast<int>(FloorDiv(target_m, 12LL));
    probe.month = static_cast<int>(target_m - static_cast<std::int64_t>(probe.year) * 12LL) + 1;
    probe.valid_jd = false;
    probe.valid_tz = false;
    ComputeJd(probe);
    return probe.jd_ms;
  };

  std::int64_t probe_jd = shifted_jd(total_months);
  while (total_months > 0 && (sign_i > 0 ? (probe_jd > d1.jd_ms) : (probe_jd < d1.jd_ms))) {
    --total_months;
    probe_jd = shifted_jd(total_months);
  }

  const int dy = static_cast<int>(total_months / 12LL);
  const int dm = static_cast<int>(total_months % 12LL);
  std::int64_t rem_ms = (sign_i > 0) ? (d1.jd_ms - probe_jd) : (probe_jd - d1.jd_ms);
  const int dd = static_cast<int>(rem_ms / kMsPerDay);
  rem_ms -= static_cast<std::int64_t>(dd) * kMsPerDay;
  const int dh = static_cast<int>(rem_ms / kMsPerHour);
  rem_ms -= static_cast<std::int64_t>(dh) * kMsPerHour;
  const int dmin = static_cast<int>(rem_ms / kMsPerMinute);
  rem_ms -= static_cast<std::int64_t>(dmin) * kMsPerMinute;
  const double dsec = static_cast<double>(rem_ms) / 1000.0;

  std::array<char, 64> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%c%04d-%02d-%02d %02d:%02d:%06.3f", sign, dy,
                              dm, dd, dh, dmin, dsec);
  return SqlValue::Text(n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n))
                              : std::string{});
}

}  // namespace modern_sqlite::datetime
