#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {
namespace {

[[nodiscard]] bool AsciiCaseInsensitiveEqual(std::string_view left,
                                             std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < left.size(); ++i) {
    if (AsciiToLower(static_cast<unsigned char>(left[i])) !=
        AsciiToLower(static_cast<unsigned char>(right[i]))) {
      return false;
    }
  }
  return true;
}

constexpr std::array<const char*, 4U> kCompileOptions = {
    "ENABLE_FTS5",
    "ENABLE_JSON1",
    "ENABLE_RTREE",
    "THREADSAFE=1",
};

constexpr sqlite3_uint64 kMaxResultBytes = 1'000'000'000ULL;

struct alignas(std::max_align_t) AllocHeader {
  std::uint64_t size = 0U;
  std::uint64_t magic = 0x4D53514C414C4C4FULL;
};

constexpr std::uint64_t kAllocMagic = 0x4D53514C414C4C4FULL;

std::atomic<std::int64_t> g_memory_used{0};
std::atomic<std::int64_t> g_memory_highwater{0};
std::atomic<int> g_threading_mode{SQLITE_CONFIG_SERIALIZED};
std::atomic<bool> g_library_initialized{false};

[[nodiscard]] sqlite3_mutex* StaticMutexSlot(int id) noexcept {
  constexpr int kFirstStatic = SQLITE_MUTEX_STATIC_MAIN;
  constexpr int kLastStatic = SQLITE_MUTEX_STATIC_VFS3;
  if (id < kFirstStatic || id > kLastStatic) {
    return nullptr;
  }
  struct StaticMutexSlotHolder {
    sqlite3_mutex mutex{true, true};
  };
  static std::array<StaticMutexSlotHolder, static_cast<std::size_t>(kLastStatic - kFirstStatic + 1)>
      kSlots;
  return &kSlots[static_cast<std::size_t>(id - kFirstStatic)].mutex;
}

void RecordMemoryDelta(std::int64_t delta) noexcept {
  const std::int64_t current = g_memory_used.fetch_add(delta, std::memory_order_acq_rel) + delta;
  std::int64_t high = g_memory_highwater.load(std::memory_order_acquire);
  while (current > high &&
         !g_memory_highwater.compare_exchange_weak(high, current, std::memory_order_acq_rel)) {
  }
}

[[nodiscard]] bool IsAsciiSpace(unsigned char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

[[nodiscard]] bool IsAsciiAlpha(unsigned char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] bool IsAsciiAlnum(unsigned char ch) noexcept {
  return IsAsciiAlpha(ch) || (ch >= '0' && ch <= '9');
}

[[nodiscard]] std::size_t BoundedStrlen(const char* str, std::size_t max_len) noexcept {
  const void* nul = std::memchr(str, '\0', max_len);
  return nul != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nul) - str) : max_len;
}

[[nodiscard]] bool WordEqualsNoCase(std::string_view word, std::string_view target) noexcept {
  if (word.size() != target.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < word.size(); ++i) {
    if (AsciiToLower(static_cast<unsigned char>(word[i])) !=
        AsciiToLower(static_cast<unsigned char>(target[i]))) {
      return false;
    }
  }
  return true;
}

void AppendPadded(std::string& out, std::string_view text, int width, bool left_align,
                  char pad_char) {
  const auto target = width > 0 ? static_cast<std::size_t>(width) : 0U;
  if (text.size() >= target) {
    out.append(text);
    return;
  }
  const std::size_t pad = target - text.size();
  if (left_align) {
    out.append(text);
    out.append(pad, ' ');
  } else {
    out.append(pad, pad_char);
    out.append(text);
  }
}

[[nodiscard]] std::string FormatUnsignedBase(std::uint64_t value, int base, bool uppercase) {
  std::array<char, 64> buf{};
  const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value, base);
  if (ec != std::errc{}) {
    return "0";
  }
  std::string result{buf.data(), static_cast<std::size_t>(ptr - buf.data())};
  if (uppercase) {
    for (char& c : result) {
      if (c >= 'a' && c <= 'f') {
        c = static_cast<char>(c - 'a' + 'A');
      }
    }
  }
  return result;
}

struct DoubleFormatSpec {
  char conv = 'g';
  int precision = -1;
};

// Formats floating point values using compile-time literal format strings (zero
// -Wformat-nonliteral) and dynamically grows the buffer so arbitrarily large numbers (e.g., 1e300)
// never truncate.
[[nodiscard]] std::string FormatDoubleLiteral(double value, DoubleFormatSpec spec) {
  const auto run_fmt = [&](char* dst, std::size_t cap) -> int {
    switch (spec.conv) {
      case 'f':
      case 'F':
        return spec.precision >= 0 ? std::snprintf(dst, cap, "%.*f", spec.precision, value)
                                   : std::snprintf(dst, cap, "%f", value);
      case 'e':
        return spec.precision >= 0 ? std::snprintf(dst, cap, "%.*e", spec.precision, value)
                                   : std::snprintf(dst, cap, "%e", value);
      case 'E':
        return spec.precision >= 0 ? std::snprintf(dst, cap, "%.*E", spec.precision, value)
                                   : std::snprintf(dst, cap, "%E", value);
      case 'G':
        return spec.precision >= 0 ? std::snprintf(dst, cap, "%.*G", spec.precision, value)
                                   : std::snprintf(dst, cap, "%G", value);
      default:
        return spec.precision >= 0 ? std::snprintf(dst, cap, "%.*g", spec.precision, value)
                                   : std::snprintf(dst, cap, "%g", value);
    }
  };
  std::array<char, 128> small{};
  const int needed = run_fmt(small.data(), small.size());
  if (needed < 0) {
    return {};
  }
  if (static_cast<std::size_t>(needed) < small.size()) {
    return std::string{small.data(), static_cast<std::size_t>(needed)};
  }
  std::string large(static_cast<std::size_t>(needed) + 1U, '\0');
  const int written = run_fmt(large.data(), large.size());
  if (written < 0) {
    return {};
  }
  large.resize(static_cast<std::size_t>(written));
  return large;
}

// Self-contained SQLite printf formatter:
// - Uses only compile-time literal format strings (passes -Wformat=2 -Werror on GCC & Clang)
// - Supports dynamic `*` width/precision, length modifiers h/hh/l/ll/z/j/t
// - Handles arbitrary output sizes without truncation
// - Matches SQLite's `%s` NULL -> "" and `%q`/`%Q`/`%w`/`%z` conventions.
[[nodiscard]] std::string FormatSqlitePrintf(const char* fmt, va_list ap) {
  std::string out;
  if (fmt == nullptr) {
    return out;
  }
  const char* p = fmt;
  while (*p != '\0') {
    if (*p != '%') {
      out.push_back(*p++);
      continue;
    }
    ++p;
    if (*p == '%') {
      out.push_back('%');
      ++p;
      continue;
    }

    bool left_align = false;
    bool plus_sign = false;
    bool space_sign = false;
    bool alt_form = false;
    bool zero_pad = false;
    while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
      if (*p == '-') {
        left_align = true;
      } else if (*p == '+') {
        plus_sign = true;
      } else if (*p == ' ') {
        space_sign = true;
      } else if (*p == '#') {
        alt_form = true;
      } else if (*p == '0') {
        zero_pad = true;
      }
      ++p;
    }

    int width = 0;
    if (*p == '*') {
      width = va_arg(ap, int);
      if (width < 0) {
        left_align = true;
        width = width == (std::numeric_limits<int>::min)() ? 0 : -width;
      }
      ++p;
    } else {
      while (*p >= '0' && *p <= '9') {
        if (width < 100'000'000) {
          width = width * 10 + (*p - '0');
        }
        ++p;
      }
    }

    int precision = -1;
    if (*p == '.') {
      ++p;
      precision = 0;
      if (*p == '*') {
        precision = va_arg(ap, int);
        if (precision < 0) {
          precision = -1;
        }
        ++p;
      } else {
        while (*p >= '0' && *p <= '9') {
          if (precision < 100'000'000) {
            precision = precision * 10 + (*p - '0');
          }
          ++p;
        }
      }
    }

    int long_count = 0;
    bool is_size_t = false;
    while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') {
      if (*p == 'l') {
        if (long_count < 2) {
          ++long_count;
        }
      } else if (*p == 'z' || *p == 'j' || *p == 't') {
        is_size_t = true;
      }
      ++p;
    }
    if (*p == '\0') {
      break;
    }
    const char conv = *p++;

    if (conv == 'q' || conv == 'Q' || conv == 'w') {
      const char* const str = va_arg(ap, const char*);
      if (str == nullptr) {
        const std::string_view null_txt = (conv == 'Q') ? "NULL" : "(NULL)";
        AppendPadded(out, null_txt, width, left_align, ' ');
        continue;
      }
      const std::size_t raw_len = precision >= 0
                                      ? BoundedStrlen(str, static_cast<std::size_t>(precision))
                                      : std::strlen(str);
      const char quote = (conv == 'w') ? '"' : '\'';
      std::string quoted;
      quoted.reserve(raw_len + 4U);
      if (conv == 'Q') {
        quoted.push_back('\'');
      }
      for (std::size_t i = 0U; i < raw_len; ++i) {
        quoted.push_back(str[i]);
        if (str[i] == quote) {
          quoted.push_back(quote);
        }
      }
      if (conv == 'Q') {
        quoted.push_back('\'');
      }
      AppendPadded(out, quoted, width, left_align, ' ');
      continue;
    }
    if (conv == 'z' || conv == 's') {
      char* const mutable_str = (conv == 'z') ? va_arg(ap, char*) : nullptr;
      const char* const str = (conv == 'z') ? mutable_str : va_arg(ap, const char*);
      std::string_view sv;
      if (str != nullptr) {
        const std::size_t len = precision >= 0
                                    ? BoundedStrlen(str, static_cast<std::size_t>(precision))
                                    : std::strlen(str);
        sv = std::string_view{str, len};
      }
      AppendPadded(out, sv, width, left_align, ' ');
      if (mutable_str != nullptr) {
        sqlite3_free(mutable_str);
      }
      continue;
    }
    if (conv == 'c') {
      const char ch = static_cast<char>(va_arg(ap, int));
      const std::size_t repeat = precision > 0 ? static_cast<std::size_t>(precision) : 1U;
      const std::string piece(repeat, ch);
      AppendPadded(out, piece, width, left_align, ' ');
      continue;
    }
    if (conv == 'd' || conv == 'i') {
      // NOLINTBEGIN(bugprone-branch-clone) -- va_arg extracts distinct promoted C types per branch.
      std::int64_t sval = 0;
      if (is_size_t) {
        sval = static_cast<std::int64_t>(va_arg(ap, std::ptrdiff_t));
      } else if (long_count >= 2) {
        sval = static_cast<std::int64_t>(va_arg(ap, long long));
      } else if (long_count == 1) {
        sval = static_cast<std::int64_t>(va_arg(ap, long));
      } else {
        sval = static_cast<std::int64_t>(va_arg(ap, int));
      }
      // NOLINTEND(bugprone-branch-clone)
      const bool neg = sval < 0;
      const std::uint64_t mag =
          neg ? (static_cast<std::uint64_t>(-(sval + 1)) + 1U) : static_cast<std::uint64_t>(sval);
      std::string digits =
          (precision == 0 && mag == 0U) ? std::string{} : FormatUnsignedBase(mag, 10, false);
      if (precision > 0 && digits.size() < static_cast<std::size_t>(precision)) {
        digits.insert(0U, static_cast<std::size_t>(precision) - digits.size(), '0');
      }
      std::string prefix;
      if (neg) {
        prefix = "-";
      } else if (plus_sign) {
        prefix = "+";
      } else if (space_sign) {
        prefix = " ";
      }
      if (zero_pad && !left_align && precision < 0 && width > 0 &&
          prefix.size() + digits.size() < static_cast<std::size_t>(width)) {
        digits.insert(0U, static_cast<std::size_t>(width) - prefix.size() - digits.size(), '0');
      }
      AppendPadded(out, prefix + digits, width, left_align, ' ');
      continue;
    }
    if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o' || conv == 'p') {
      std::uint64_t uval = 0U;
      int base = 10;
      bool upper = false;
      if (conv == 'p') {
        uval = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(va_arg(ap, void*)));
        base = 16;
        alt_form = true;
      } else {
        // NOLINTBEGIN(bugprone-branch-clone) -- va_arg extracts distinct promoted C types.
        if (is_size_t) {
          uval = static_cast<std::uint64_t>(va_arg(ap, std::size_t));
        } else if (long_count >= 2) {
          uval = static_cast<std::uint64_t>(va_arg(ap, unsigned long long));
        } else if (long_count == 1) {
          uval = static_cast<std::uint64_t>(va_arg(ap, unsigned long));
        } else {
          uval = static_cast<std::uint64_t>(va_arg(ap, unsigned int));
        }
        // NOLINTEND(bugprone-branch-clone)
        if (conv == 'x') {
          base = 16;
        } else if (conv == 'X') {
          base = 16;
          upper = true;
        } else if (conv == 'o') {
          base = 8;
        }
      }
      std::string digits = (precision == 0 && uval == 0U && conv != 'p')
                               ? std::string{}
                               : FormatUnsignedBase(uval, base, upper);
      if (precision > 0 && digits.size() < static_cast<std::size_t>(precision)) {
        digits.insert(0U, static_cast<std::size_t>(precision) - digits.size(), '0');
      }
      std::string prefix;
      if (alt_form && (uval != 0U || conv == 'p')) {
        if (base == 16) {
          prefix = upper ? "0X" : "0x";
        } else if (base == 8 && (digits.empty() || digits[0] != '0')) {
          prefix = "0";
        }
      }
      if (zero_pad && !left_align && precision < 0 && width > 0 &&
          prefix.size() + digits.size() < static_cast<std::size_t>(width)) {
        digits.insert(0U, static_cast<std::size_t>(width) - prefix.size() - digits.size(), '0');
      }
      AppendPadded(out, prefix + digits, width, left_align, ' ');
      continue;
    }
    if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
      const double dval = va_arg(ap, double);
      std::string formatted =
          FormatDoubleLiteral(dval, DoubleFormatSpec{.conv = conv, .precision = precision});
      if (!formatted.empty() && formatted[0] != '-') {
        if (plus_sign) {
          formatted.insert(0U, 1U, '+');
        } else if (space_sign) {
          formatted.insert(0U, 1U, ' ');
        }
      }
      AppendPadded(out, formatted, width, left_align,
                   (zero_pad && !left_align && std::isfinite(dval)) ? '0' : ' ');
      continue;
    }
  }
  return out;
}

}  // namespace

int ValueTypeToSqlite(SqlValueType type) noexcept {
  switch (type) {
    case SqlValueType::kInteger:
      return SQLITE_INTEGER;
    case SqlValueType::kReal:
      return SQLITE_FLOAT;
    case SqlValueType::kText:
      return SQLITE_TEXT;
    case SqlValueType::kBlob:
      return SQLITE_BLOB;
    case SqlValueType::kNull:
      return SQLITE_NULL;
  }
  return SQLITE_NULL;
}

const unsigned char* ValueAsText(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::kNull) {
    return nullptr;
  }
  if (!val.cached_text.has_value()) {
    try {
      if (const auto tv = val.value.text_value(); tv.has_value()) {
        val.cached_text.emplace(tv->bytes());
      } else if (const auto bv = val.value.blob_value(); bv.has_value()) {
        val.cached_text.emplace(reinterpret_cast<const char*>(bv->data()), bv->size());
      } else {
        const SqlValue text_val = CastValue(val.value.Clone(), CastTarget::kText);
        const auto converted = text_val.text_value();
        val.cached_text.emplace(converted.has_value() ? converted->bytes() : std::string_view{});
      }
    } catch (...) {
      return nullptr;
    }
  }
  return reinterpret_cast<const unsigned char*>(val.cached_text->c_str());
}

const void* ValueAsBlob(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::kNull) {
    return nullptr;
  }
  if (const auto bv = val.value.blob_value(); bv.has_value()) {
    return bv->empty() ? nullptr : static_cast<const void*>(bv->data());
  }
  if (const auto tv = val.value.text_value(); tv.has_value()) {
    return tv->empty() ? nullptr : static_cast<const void*>(tv->bytes().data());
  }
  const unsigned char* const txt = ValueAsText(val);
  if (txt == nullptr || !val.cached_text.has_value() || val.cached_text->empty()) {
    return nullptr;
  }
  return static_cast<const void*>(txt);
}

int ValueBytes(const sqlite3_value& val) noexcept {
  switch (val.value.type()) {
    case SqlValueType::kNull:
      return 0;
    case SqlValueType::kBlob: {
      const auto bv = val.value.blob_value();
      return bv.has_value() ? static_cast<int>(bv->size()) : 0;
    }
    case SqlValueType::kText: {
      const auto tv = val.value.text_value();
      return tv.has_value() ? static_cast<int>(tv->size_bytes()) : 0;
    }
    case SqlValueType::kInteger:
    case SqlValueType::kReal: {
      [[maybe_unused]] const unsigned char* const txt = ValueAsText(val);
      return val.cached_text.has_value() ? static_cast<int>(val.cached_text->size()) : 0;
    }
  }
  return 0;
}

std::int64_t ValueAsInt64(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::kNull) {
    return 0;
  }
  if (const auto iv = val.value.integer_value(); iv.has_value()) {
    return *iv;
  }
  try {
    const SqlValue coerced = CastValue(val.value.Clone(), CastTarget::kInteger);
    return coerced.integer_value().value_or(0);
  } catch (...) {
    return 0;
  }
}

double ValueAsDouble(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::kNull) {
    return 0.0;
  }
  if (const auto rv = val.value.real_value(); rv.has_value()) {
    return *rv;
  }
  if (const auto iv = val.value.integer_value(); iv.has_value()) {
    return static_cast<double>(*iv);
  }
  try {
    const SqlValue coerced = CastValue(val.value.Clone(), CastTarget::kReal);
    return coerced.real_value().value_or(0.0);
  } catch (...) {
    return 0.0;
  }
}

int GlobalThreadingMode() noexcept { return g_threading_mode.load(std::memory_order_acquire); }

void MarkLibraryInitialized() noexcept {
  g_library_initialized.store(true, std::memory_order_release);
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

const char* sqlite3_libversion(void) { return SQLITE_VERSION; }
const char* sqlite3_sourceid(void) { return SQLITE_SOURCE_ID; }
int sqlite3_libversion_number(void) { return SQLITE_VERSION_NUMBER; }
int sqlite3_threadsafe(void) { return 1; }

int sqlite3_config(int op, ...) {
  if (g_library_initialized.load(std::memory_order_acquire)) {
    return SQLITE_MISUSE;
  }
  switch (op) {
    case SQLITE_CONFIG_SINGLETHREAD:
    case SQLITE_CONFIG_MULTITHREAD:
    case SQLITE_CONFIG_SERIALIZED:
      g_threading_mode.store(op, std::memory_order_release);
      return SQLITE_OK;
    default:
      return SQLITE_ERROR;
  }
}

int sqlite3_initialize(void) {
  g_library_initialized.store(true, std::memory_order_release);
  return SQLITE_OK;
}

int sqlite3_shutdown(void) {
  g_library_initialized.store(false, std::memory_order_release);
  return SQLITE_OK;
}

sqlite3_mutex* sqlite3_mutex_alloc(int id) {
  if (g_threading_mode.load(std::memory_order_acquire) == SQLITE_CONFIG_SINGLETHREAD) {
    return nullptr;
  }
  if (id == SQLITE_MUTEX_FAST) {
    return new (std::nothrow) sqlite3_mutex(false, false);
  }
  if (id == SQLITE_MUTEX_RECURSIVE) {
    return new (std::nothrow) sqlite3_mutex(true, false);
  }
  return StaticMutexSlot(id);
}

void sqlite3_mutex_free(sqlite3_mutex* mutex) {  // NOLINT(misc-const-correctness)
  if (mutex != nullptr && !mutex->is_static) {
    delete mutex;
  }
}

void sqlite3_mutex_enter(sqlite3_mutex* mutex) {
  if (mutex != nullptr) {
    mutex->Enter();
  }
}

int sqlite3_mutex_try(sqlite3_mutex* mutex) {
  if (mutex == nullptr) {
    return SQLITE_OK;
  }
  return mutex->TryEnter() ? SQLITE_OK : SQLITE_BUSY;
}

void sqlite3_mutex_leave(sqlite3_mutex* mutex) {
  if (mutex != nullptr) {
    mutex->Leave();
  }
}

int sqlite3_mutex_held(sqlite3_mutex* mutex) {  // NOLINT(misc-const-correctness)
  return (mutex == nullptr || mutex->HeldByCurrentThread()) ? 1 : 0;
}

int sqlite3_mutex_notheld(sqlite3_mutex* mutex) {  // NOLINT(misc-const-correctness)
  return (mutex == nullptr || !mutex->HeldByCurrentThread()) ? 1 : 0;
}

sqlite3_mutex* sqlite3_db_mutex(sqlite3* db) {  // NOLINT(misc-const-correctness)
  return db != nullptr ? db->mutex.get() : nullptr;
}

const char* sqlite3_errstr(int rc) {
  switch (static_cast<unsigned int>(rc) & 0xFFU) {
    case SQLITE_OK:
      return "not an error";
    case SQLITE_ERROR:
      return "SQL logic error";
    case SQLITE_INTERNAL:
      return "internal logic error";
    case SQLITE_PERM:
      return "access permission denied";
    case SQLITE_ABORT:
      return "query aborted";
    case SQLITE_BUSY:
      return "database is locked";
    case SQLITE_LOCKED:
      return "database table is locked";
    case SQLITE_NOMEM:
      return "out of memory";
    case SQLITE_READONLY:
      return "attempt to write a readonly database";
    case SQLITE_INTERRUPT:
      return "interrupted";
    case SQLITE_IOERR:
      return "disk I/O error";
    case SQLITE_CORRUPT:
      return "database disk image is malformed";
    case SQLITE_NOTFOUND:
      return "unknown operation";
    case SQLITE_FULL:
      return "database or disk is full";
    case SQLITE_CANTOPEN:
      return "unable to open database file";
    case SQLITE_PROTOCOL:
      return "locking protocol";
    case SQLITE_EMPTY:
      return "empty database";
    case SQLITE_SCHEMA:
      return "database schema has changed";
    case SQLITE_TOOBIG:
      return "string or blob too big";
    case SQLITE_CONSTRAINT:
      return "constraint failed";
    case SQLITE_MISMATCH:
      return "datatype mismatch";
    case SQLITE_MISUSE:
      return "bad parameter or other API misuse";
    case SQLITE_NOLFS:
      return "large file support is disabled";
    case SQLITE_AUTH:
      return "authorization denied";
    case SQLITE_FORMAT:
      return "auxiliary database format error";
    case SQLITE_RANGE:
      return "column index out of range";
    case SQLITE_NOTADB:
      return "file is not a database";
    case SQLITE_ROW:
      return "another row available";
    case SQLITE_DONE:
      return "no more rows available";
    default:
      return "unknown error";
  }
}

void* sqlite3_malloc(int n) {
  return n <= 0 ? nullptr : sqlite3_malloc64(static_cast<sqlite3_uint64>(n));
}

void* sqlite3_malloc64(sqlite3_uint64 n) {
  constexpr auto kMaxAlloc = std::min<sqlite3_uint64>(
      static_cast<sqlite3_uint64>((std::numeric_limits<std::int64_t>::max)()),
      static_cast<sqlite3_uint64>((std::numeric_limits<std::size_t>::max)()) - sizeof(AllocHeader));
  if (n == 0U || n > kMaxAlloc) {
    return nullptr;
  }
  const auto total = static_cast<std::size_t>(n) + sizeof(AllocHeader);
  void* const raw = std::malloc(total);
  if (raw == nullptr) {
    return nullptr;
  }
  auto* const hdr = static_cast<AllocHeader*>(raw);
  hdr->size = n;
  hdr->magic = kAllocMagic;
  RecordMemoryDelta(static_cast<std::int64_t>(n));
  return static_cast<void*>(hdr + 1);
}

void* sqlite3_realloc(void* ptr, int n) {
  if (n <= 0) {
    sqlite3_free(ptr);
    return nullptr;
  }
  return sqlite3_realloc64(ptr, static_cast<sqlite3_uint64>(n));
}

void* sqlite3_realloc64(void* ptr, sqlite3_uint64 n) {
  if (ptr == nullptr) {
    return sqlite3_malloc64(n);
  }
  if (n == 0U) {
    sqlite3_free(ptr);
    return nullptr;
  }
  constexpr auto kMaxAlloc = std::min<sqlite3_uint64>(
      static_cast<sqlite3_uint64>((std::numeric_limits<std::int64_t>::max)()),
      static_cast<sqlite3_uint64>((std::numeric_limits<std::size_t>::max)()) - sizeof(AllocHeader));
  if (n > kMaxAlloc) {
    return nullptr;
  }
  auto* const old_hdr = static_cast<AllocHeader*>(ptr) - 1;
  if (old_hdr->magic != kAllocMagic) {
    return nullptr;
  }
  const std::uint64_t old_size = old_hdr->size;
  const auto total = static_cast<std::size_t>(n) + sizeof(AllocHeader);
  void* const raw = std::realloc(old_hdr, total);
  if (raw == nullptr) {
    return nullptr;
  }
  auto* const new_hdr = static_cast<AllocHeader*>(raw);
  new_hdr->size = n;
  new_hdr->magic = kAllocMagic;
  RecordMemoryDelta(static_cast<std::int64_t>(n) - static_cast<std::int64_t>(old_size));
  return static_cast<void*>(new_hdr + 1);
}

void sqlite3_free(void* ptr) {
  if (ptr == nullptr) {
    return;
  }
  auto* const hdr = static_cast<AllocHeader*>(ptr) - 1;
  if (hdr->magic == kAllocMagic) {
    const std::uint64_t old_size = hdr->size;
    hdr->magic = 0U;
    RecordMemoryDelta(-static_cast<std::int64_t>(old_size));
    std::free(hdr);
  }
}

sqlite3_uint64 sqlite3_msize(void* ptr) {  // NOLINT(misc-const-correctness)
  if (ptr == nullptr) {
    return 0U;
  }
  const auto* const hdr = static_cast<const AllocHeader*>(ptr) - 1;
  return hdr->magic == kAllocMagic ? hdr->size : 0U;
}

sqlite3_int64 sqlite3_memory_used(void) { return g_memory_used.load(std::memory_order_acquire); }

sqlite3_int64 sqlite3_memory_highwater(int reset_flag) {
  if (reset_flag == 0) {
    return g_memory_highwater.load(std::memory_order_acquire);
  }
  const std::int64_t current = g_memory_used.load(std::memory_order_acquire);
  return g_memory_highwater.exchange(current, std::memory_order_acq_rel);
}

int sqlite3_value_type(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueTypeToSqlite(value->value.type()) : SQLITE_NULL;
}

int sqlite3_value_numeric_type(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  if (value == nullptr) {
    return SQLITE_NULL;
  }
  if (value->value.type() == SqlValueType::kText) {
    try {
      const SqlValue num = ApplyNumericType(value->value.Clone());
      return ValueTypeToSqlite(num.type());
    } catch (...) {
      return SQLITE_TEXT;
    }
  }
  return ValueTypeToSqlite(value->value.type());
}

int sqlite3_value_bytes(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueBytes(*value) : 0;
}

int sqlite3_value_int(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? static_cast<int>(ValueAsInt64(*value)) : 0;
}

sqlite3_int64 sqlite3_value_int64(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsInt64(*value) : 0;
}

double sqlite3_value_double(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsDouble(*value) : 0.0;
}

const unsigned char* sqlite3_value_text(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsText(*value) : nullptr;
}

const void* sqlite3_value_blob(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsBlob(*value) : nullptr;
}

sqlite3_value* sqlite3_value_dup(const sqlite3_value* value) {
  if (value == nullptr) {
    return nullptr;
  }
  try {
    auto dup = std::make_unique<sqlite3_value>();
    dup->value = value->value.Clone();
    dup->protected_value = true;
    return dup.release();
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

void sqlite3_value_free(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  if (value != nullptr && value->protected_value) {
    delete value;
  }
}

void sqlite3_result_null(sqlite3_context* ctx) {
  if (ctx != nullptr) {
    ctx->result = SqlValue{};
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  }
}

void sqlite3_result_int(sqlite3_context* ctx, int value) {
  if (ctx != nullptr) {
    ctx->result = SqlValue::Integer(value);
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  }
}

void sqlite3_result_int64(sqlite3_context* ctx, sqlite3_int64 value) {
  if (ctx != nullptr) {
    ctx->result = SqlValue::Integer(value);
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  }
}

void sqlite3_result_double(sqlite3_context* ctx, double value) {
  if (ctx != nullptr) {
    ctx->result = SqlValue::Real(value);
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  }
}

void sqlite3_result_text(sqlite3_context* ctx, const char* value, int nByte,
                         sqlite3_destructor_type destructor) {
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  const std::size_t len = nByte < 0 ? std::strlen(value) : static_cast<std::size_t>(nByte);
  if (len > kMaxResultBytes) {
    InvokeCustomDestructor(destructor, value);
    sqlite3_result_error_toobig(ctx);
    return;
  }
  try {
    ctx->result = SqlValue::Text(std::string{value, len});
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  } catch (const std::bad_alloc&) {
    sqlite3_result_error_nomem(ctx);
  }
  InvokeCustomDestructor(destructor, value);
}

void sqlite3_result_text64(sqlite3_context* ctx, const char* value, sqlite3_uint64 nByte,
                           sqlite3_destructor_type destructor, unsigned char encoding) {
  if (encoding != SQLITE_UTF8) {
    InvokeCustomDestructor(destructor, value);
    if (ctx != nullptr) {
      sqlite3_result_error(ctx, "only UTF-8 text results are supported", -1);
    }
    return;
  }
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  if (nByte > kMaxResultBytes) {
    InvokeCustomDestructor(destructor, value);
    sqlite3_result_error_toobig(ctx);
    return;
  }
  try {
    ctx->result = SqlValue::Text(std::string{value, static_cast<std::size_t>(nByte)});
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  } catch (const std::bad_alloc&) {
    sqlite3_result_error_nomem(ctx);
  }
  InvokeCustomDestructor(destructor, value);
}

void sqlite3_result_blob(sqlite3_context* ctx, const void* value, int nByte,
                         sqlite3_destructor_type destructor) {
  if (value == nullptr) {
    if (ctx != nullptr) {
      sqlite3_result_null(ctx);
    }
    return;
  }
  if (nByte < 0) {
    InvokeCustomDestructor(destructor, value);
    if (ctx != nullptr) {
      sqlite3_result_error_toobig(ctx);
    }
    return;
  }
  sqlite3_result_blob64(ctx, value, static_cast<sqlite3_uint64>(nByte), destructor);
}

void sqlite3_result_blob64(sqlite3_context* ctx, const void* value, sqlite3_uint64 nByte,
                           sqlite3_destructor_type destructor) {
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  if (nByte > kMaxResultBytes) {
    InvokeCustomDestructor(destructor, value);
    sqlite3_result_error_toobig(ctx);
    return;
  }
  try {
    const auto len = static_cast<std::size_t>(nByte);
    ByteBuffer buf{ByteCount{len}};
    if (len > 0U) {
      std::memcpy(buf.mutable_view().data(), value, len);
    }
    ctx->result = SqlValue::Blob(std::move(buf));
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  } catch (const std::bad_alloc&) {
    sqlite3_result_error_nomem(ctx);
  }
  InvokeCustomDestructor(destructor, value);
}

void sqlite3_result_zeroblob(sqlite3_context* ctx, int n) {
  [[maybe_unused]] const int rc =
      sqlite3_result_zeroblob64(ctx, n > 0 ? static_cast<sqlite3_uint64>(n) : 0U);
}

int sqlite3_result_zeroblob64(sqlite3_context* ctx, sqlite3_uint64 n) {
  if (ctx == nullptr) {
    return SQLITE_MISUSE;
  }
  if (n > kMaxResultBytes) {
    sqlite3_result_error_toobig(ctx);
    return SQLITE_TOOBIG;
  }
  try {
    ByteBuffer buf{ByteCount{static_cast<std::size_t>(n)}};
    std::ranges::fill(buf.mutable_view(), std::byte{0});
    ctx->result = SqlValue::Blob(std::move(buf));
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    sqlite3_result_error_nomem(ctx);
    return SQLITE_NOMEM;
  }
}

void sqlite3_result_value(sqlite3_context* ctx,
                          sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  if (ctx == nullptr) {
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  try {
    ctx->result = value->value.Clone();
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  } catch (const std::bad_alloc&) {
    sqlite3_result_error_nomem(ctx);
  }
}

void sqlite3_result_error(sqlite3_context* ctx, const char* msg, int nByte) {
  if (ctx == nullptr) {
    return;
  }
  ctx->error_code = SQLITE_ERROR;
  if (msg == nullptr) {
    ctx->error_message.clear();
    return;
  }
  try {
    const std::size_t len = nByte < 0 ? std::strlen(msg) : static_cast<std::size_t>(nByte);
    ctx->error_message.assign(msg, len);
  } catch (const std::bad_alloc&) {
    ctx->error_code = SQLITE_NOMEM;
    ctx->error_message.clear();
  }
}

void sqlite3_result_error_code(sqlite3_context* ctx, int code) {
  if (ctx != nullptr) {
    ctx->error_code = code == SQLITE_OK ? SQLITE_ERROR : code;
  }
}

void sqlite3_result_error_nomem(sqlite3_context* ctx) {
  if (ctx != nullptr) {
    ctx->error_code = SQLITE_NOMEM;
    ctx->error_message.clear();
  }
}

void sqlite3_result_error_toobig(sqlite3_context* ctx) {
  if (ctx != nullptr) {
    ctx->error_code = SQLITE_TOOBIG;
    try {
      ctx->error_message = "string or blob too big";
    } catch (...) {
      ctx->error_message.clear();
    }
  }
}

void* sqlite3_user_data(sqlite3_context* ctx) {  // NOLINT(misc-const-correctness)
  return ctx != nullptr ? ctx->user_data : nullptr;
}

sqlite3* sqlite3_context_db_handle(sqlite3_context* ctx) {  // NOLINT(misc-const-correctness)
  return ctx != nullptr ? ctx->db : nullptr;
}

void* sqlite3_aggregate_context(sqlite3_context* ctx, int nBytes) {
  if (ctx == nullptr || ctx->agg_storage == nullptr) {
    return nullptr;
  }
  auto& storage = *ctx->agg_storage;
  if (!storage.has_value()) {
    if (nBytes <= 0) {
      return nullptr;
    }
    try {
      ByteBuffer buf{ByteCount{static_cast<std::size_t>(nBytes)}};
      std::ranges::fill(buf.mutable_view(), std::byte{0});
      storage.emplace(std::move(buf));
    } catch (const std::bad_alloc&) {
      sqlite3_result_error_nomem(ctx);
      return nullptr;
    }
  }
  return storage->empty() ? nullptr : static_cast<void*>(storage->mutable_view().data());
}

void* sqlite3_get_auxdata(sqlite3_context* ctx, int iArg) {  // NOLINT(misc-const-correctness)
  if (ctx == nullptr || iArg < 0) {
    return nullptr;
  }
  for (const auto& entry : ctx->auxdata) {
    if (entry.arg_index == iArg) {
      return entry.ptr;
    }
  }
  return nullptr;
}

void sqlite3_set_auxdata(sqlite3_context* ctx, int iArg, void* pAux, void (*xDelete)(void*)) {
  if (ctx == nullptr || iArg < 0) {
    if (xDelete != nullptr && pAux != nullptr) {
      xDelete(pAux);
    }
    return;
  }
  for (auto& entry : ctx->auxdata) {
    if (entry.arg_index == iArg) {
      void* const old_ptr = std::exchange(entry.ptr, pAux);
      void (*const old_destroy)(void*) = std::exchange(entry.destroy, xDelete);
      if (old_destroy != nullptr && old_ptr != nullptr) {
        old_destroy(old_ptr);
      }
      return;
    }
  }
  try {
    ctx->auxdata.emplace_back(iArg, pAux, xDelete);
  } catch (const std::bad_alloc&) {
    if (xDelete != nullptr && pAux != nullptr) {
      xDelete(pAux);
    }
    sqlite3_result_error_nomem(ctx);
  }
}

int sqlite3_complete(const char* sql) {
  if (sql == nullptr) {
    return 0;
  }
  // Canonical SQLite 8-state DFA for SQL statement completeness (including CREATE [TEMP] TRIGGER
  // ... BEGIN ...; END; while ignoring CASE ... END inside trigger statements and CREATE TABLE
  // trigger(...)).
  enum class State : std::uint8_t {
    kInvalid = 0,
    kStart = 1,
    kNormal = 2,
    kCreate = 3,
    kTrigger1 = 4,
    kTrigger2 = 5,
    kTriggerSemi = 6,
    kTriggerEnd = 7,
    kExplain = 8,
  };
  enum class Tok : std::uint8_t {
    kSemi = 0,
    kWs = 1,
    kOther = 2,
    kExplain = 3,
    kCreate = 4,
    kTemp = 5,
    kTrigger = 6,
    kEnd = 7,
  };

  constexpr std::array<std::array<State, 8>, 9> kTrans = {{
      // kInvalid
      {State::kInvalid, State::kInvalid, State::kInvalid, State::kInvalid, State::kInvalid,
       State::kInvalid, State::kInvalid, State::kInvalid},
      // kStart
      {State::kStart, State::kStart, State::kNormal, State::kExplain, State::kCreate,
       State::kNormal, State::kNormal, State::kNormal},
      // kNormal
      {State::kStart, State::kNormal, State::kNormal, State::kNormal, State::kNormal,
       State::kNormal, State::kNormal, State::kNormal},
      // kCreate
      {State::kStart, State::kCreate, State::kNormal, State::kNormal, State::kNormal,
       State::kCreate, State::kTrigger1, State::kNormal},
      // kTrigger1 (seen CREATE [TEMP] TRIGGER)
      {State::kTriggerSemi, State::kTrigger1, State::kTrigger2, State::kTrigger2, State::kTrigger2,
       State::kTrigger2, State::kTrigger2, State::kTrigger2},
      // kTrigger2 (inside trigger body/header)
      {State::kTriggerSemi, State::kTrigger2, State::kTrigger2, State::kTrigger2, State::kTrigger2,
       State::kTrigger2, State::kTrigger2, State::kTrigger2},
      // kTriggerSemi (immediately after `;` inside trigger)
      {State::kTriggerSemi, State::kTriggerSemi, State::kTrigger2, State::kTrigger2,
       State::kTrigger2, State::kTrigger2, State::kTrigger2, State::kTriggerEnd},
      // kTriggerEnd (seen `; END` inside trigger)
      {State::kStart, State::kTriggerEnd, State::kTrigger2, State::kTrigger2, State::kTrigger2,
       State::kTrigger2, State::kTrigger2, State::kTrigger2},
      // kExplain
      {State::kStart, State::kExplain, State::kNormal, State::kExplain, State::kCreate,
       State::kNormal, State::kNormal, State::kNormal},
  }};

  State state = State::kInvalid;
  const char* p = sql;
  while (*p != '\0') {
    const auto ch = static_cast<unsigned char>(*p);
    Tok tok = Tok::kOther;
    if (IsAsciiSpace(ch)) {
      ++p;
      tok = Tok::kWs;
    } else if (*p == ';') {
      ++p;
      tok = Tok::kSemi;
    } else if (*p == '-' && p[1] == '-') {
      p += 2;
      while (*p != '\0' && *p != '\n') {
        ++p;
      }
      if (*p == '\0') {
        return state == State::kStart ? 1 : 0;
      }
      ++p;
      tok = Tok::kWs;
    } else if (*p == '/' && p[1] == '*') {
      p += 2;
      while (*p != '\0' && !(*p == '*' && p[1] == '/')) {
        ++p;
      }
      if (*p == '\0') {
        return 0;
      }
      p += 2;
      tok = Tok::kWs;
    } else if (*p == '\'' || *p == '"' || *p == '`') {
      const char quote = *p++;
      bool closed = false;
      while (*p != '\0') {
        if (*p == quote) {
          ++p;
          if (*p == quote) {
            ++p;
            continue;
          }
          closed = true;
          break;
        }
        ++p;
      }
      if (!closed) {
        return 0;
      }
      tok = Tok::kOther;
    } else if (*p == '[') {
      ++p;
      while (*p != '\0' && *p != ']') {
        ++p;
      }
      if (*p == '\0') {
        return 0;
      }
      ++p;
      tok = Tok::kOther;
    } else if (IsAsciiAlpha(ch) || *p == '_') {
      const char* const start = p++;
      while (IsAsciiAlnum(static_cast<unsigned char>(*p)) || *p == '_') {
        ++p;
      }
      const std::string_view word{start, static_cast<std::size_t>(p - start)};
      if (WordEqualsNoCase(word, "CREATE")) {
        tok = Tok::kCreate;
      } else if (WordEqualsNoCase(word, "TEMP") || WordEqualsNoCase(word, "TEMPORARY")) {
        tok = Tok::kTemp;
      } else if (WordEqualsNoCase(word, "TRIGGER")) {
        tok = Tok::kTrigger;
      } else if (WordEqualsNoCase(word, "END")) {
        tok = Tok::kEnd;
      } else if (WordEqualsNoCase(word, "EXPLAIN") || WordEqualsNoCase(word, "QUERY") ||
                 WordEqualsNoCase(word, "PLAN")) {
        tok = Tok::kExplain;
      } else {
        tok = Tok::kOther;
      }
    } else {
      ++p;
      tok = Tok::kOther;
    }

    if (state == State::kInvalid) {
      if (tok == Tok::kWs) {
        continue;
      }
      state = State::kStart;
    }
    state = kTrans[static_cast<std::size_t>(state)][static_cast<std::size_t>(tok)];
  }
  return state == State::kStart ? 1 : 0;
}

const char* sqlite3_compileoption_get(int n) {
  if (n < 0 || static_cast<std::size_t>(n) >= kCompileOptions.size()) {
    return nullptr;
  }
  return kCompileOptions[static_cast<std::size_t>(n)];
}

int sqlite3_compileoption_used(const char* zOptName) {
  if (zOptName == nullptr) {
    return 0;
  }
  std::string_view opt{zOptName};
  if (opt.size() >= 7U && AsciiCaseInsensitiveEqual(opt.substr(0U, 7U), "SQLITE_")) {
    opt.remove_prefix(7U);
  }
  if (opt.empty()) {
    return 0;
  }
  for (const char* const entry_cstr : kCompileOptions) {
    const std::string_view entry{entry_cstr};
    if (AsciiCaseInsensitiveEqual(entry, opt)) {
      return 1;
    }
    const std::size_t eq = entry.find('=');
    if (eq != std::string_view::npos && AsciiCaseInsensitiveEqual(entry.substr(0U, eq), opt)) {
      return 1;
    }
  }
  return 0;
}

int sqlite3_keyword_count(void) { return static_cast<int>(WriteSession::SqlKeywordCount()); }

int sqlite3_keyword_name(int index, const char** pzName, int* pnName) {
  if (index < 0) {
    return SQLITE_ERROR;
  }
  const auto kw = WriteSession::SqlKeywordName(static_cast<std::size_t>(index));
  if (!kw.has_value()) {
    return SQLITE_ERROR;
  }
  if (pzName != nullptr) {
    *pzName = kw->data();
  }
  if (pnName != nullptr) {
    *pnName = static_cast<int>(kw->size());
  }
  return SQLITE_OK;
}

int sqlite3_keyword_check(const char* zName, int nName) {
  if (zName == nullptr || nName <= 0) {
    return 0;
  }
  return WriteSession::IsSqlKeyword(std::string_view{zName, static_cast<std::size_t>(nName)}) ? 1
                                                                                              : 0;
}

int sqlite3_stricmp(const char* left, const char* right) {
  if (left == nullptr) {
    return right == nullptr ? 0 : -1;
  }
  if (right == nullptr) {
    return 1;
  }
  while (*left != '\0' && *right != '\0') {
    const int a = AsciiToLower(static_cast<unsigned char>(*left));
    const int b = AsciiToLower(static_cast<unsigned char>(*right));
    if (a != b) {
      return a - b;
    }
    ++left;
    ++right;
  }
  return static_cast<int>(AsciiToLower(static_cast<unsigned char>(*left))) -
         static_cast<int>(AsciiToLower(static_cast<unsigned char>(*right)));
}

int sqlite3_strnicmp(const char* left,  // NOLINT(bugprone-easily-swappable-parameters)
                     const char* right, int n) {
  if (n <= 0) {
    return 0;
  }
  if (left == nullptr) {
    return right == nullptr ? 0 : -1;
  }
  if (right == nullptr) {
    return 1;
  }
  for (int i = 0; i < n; ++i) {
    const int a = AsciiToLower(static_cast<unsigned char>(left[i]));
    const int b = AsciiToLower(static_cast<unsigned char>(right[i]));
    if (a != b || a == 0) {
      return a - b;
    }
  }
  return 0;
}

char* sqlite3_vmprintf(const char* fmt, va_list ap) {
  try {
    const std::string formatted = FormatSqlitePrintf(fmt, ap);
    auto* const out =
        static_cast<char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(formatted.size()) + 1U));
    if (out == nullptr) {
      return nullptr;
    }
    if (!formatted.empty()) {
      std::memcpy(out, formatted.data(), formatted.size());
    }
    out[formatted.size()] = '\0';
    return out;
  } catch (...) {
    return nullptr;
  }
}

char* sqlite3_mprintf(const char* fmt, ...) {
  va_list ap{};
  va_start(ap, fmt);
  char* const result = sqlite3_vmprintf(fmt, ap);
  va_end(ap);
  return result;
}

char* sqlite3_vsnprintf(int n, char* buf, const char* fmt, va_list ap) {
  if (buf == nullptr || n <= 0) {
    return buf;
  }
  try {
    const std::string formatted = FormatSqlitePrintf(fmt, ap);
    const std::size_t copy_len =
        std::min<std::size_t>(formatted.size(), static_cast<std::size_t>(n) - 1U);
    if (copy_len > 0U) {
      std::memcpy(buf, formatted.data(), copy_len);
    }
    buf[copy_len] = '\0';
  } catch (...) {
    buf[0] = '\0';
  }
  return buf;
}

char* sqlite3_snprintf(int n, char* buf, const char* fmt, ...) {
  va_list ap{};
  va_start(ap, fmt);
  char* const result = sqlite3_vsnprintf(n, buf, fmt, ap);
  va_end(ap);
  return result;
}

}  // extern "C"
