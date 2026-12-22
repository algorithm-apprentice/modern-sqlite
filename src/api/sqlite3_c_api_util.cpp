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
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/printf_core.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {
namespace {

struct alignas(std::max_align_t) AllocHeader {
  std::uint64_t size = 0U;
  std::uint64_t magic = 0x4D53514C414C4C4FULL;
};

constexpr std::uint64_t kAllocMagic = 0x4D53514C414C4C4FULL;

std::atomic<std::int64_t> g_memory_used{0};
std::atomic<std::int64_t> g_memory_highwater{0};
std::atomic<std::int64_t> g_malloc_count{0};
std::atomic<std::int64_t> g_malloc_count_highwater{0};
std::atomic<std::int64_t> g_max_malloc_size{0};
std::mutex g_heap_limit_mutex;
std::atomic<std::int64_t> g_soft_heap_limit{0};
std::atomic<std::int64_t> g_hard_heap_limit{0};
std::atomic<int> g_threading_mode{SQLITE_CONFIG_SERIALIZED};
std::atomic<bool> g_default_uri_enabled{false};
std::atomic<bool> g_library_initialized{false};

[[nodiscard]] sqlite3_mutex* StaticMutexSlot(int id) {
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

void RecordMallocCountDelta(std::int64_t delta) noexcept {
  const std::int64_t current = g_malloc_count.fetch_add(delta, std::memory_order_acq_rel) + delta;
  std::int64_t high = g_malloc_count_highwater.load(std::memory_order_acquire);
  while (current > high && !g_malloc_count_highwater.compare_exchange_weak(
                               high, current, std::memory_order_acq_rel)) {
  }
}

void RecordMaxAllocSize(std::int64_t size) noexcept {
  std::int64_t high = g_max_malloc_size.load(std::memory_order_acquire);
  while (size > high &&
         !g_max_malloc_size.compare_exchange_weak(high, size, std::memory_order_acq_rel)) {
  }
}

[[nodiscard]] bool TryReserveMemoryDelta(std::int64_t delta) noexcept {
  if (delta <= 0) {
    RecordMemoryDelta(delta);
    return true;
  }
  const std::int64_t hard = g_hard_heap_limit.load(std::memory_order_acquire);
  if (hard <= 0) {
    RecordMemoryDelta(delta);
    return true;
  }
  std::int64_t cur = g_memory_used.load(std::memory_order_acquire);
  while (true) {
    if (delta > hard || cur > hard - delta) {
      return false;
    }
    const std::int64_t next = cur + delta;
    if (g_memory_used.compare_exchange_weak(cur, next, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
      std::int64_t high = g_memory_highwater.load(std::memory_order_acquire);
      while (next > high &&
             !g_memory_highwater.compare_exchange_weak(high, next, std::memory_order_acq_rel)) {
      }
      return true;
    }
  }
}

[[nodiscard]] bool IsAsciiSpace(unsigned char ch) noexcept {
  return modern_sqlite::IsAsciiSpace(static_cast<char>(ch));
}

[[nodiscard]] bool IsAsciiAlpha(unsigned char ch) noexcept {
  return modern_sqlite::IsAsciiAlpha(static_cast<char>(ch));
}

[[nodiscard]] bool IsAsciiAlnum(unsigned char ch) noexcept {
  return modern_sqlite::IsAsciiAlnum(static_cast<char>(ch));
}

[[nodiscard]] std::size_t BoundedStrlen(const char* str, std::size_t max_len) noexcept {
  const void* nul = std::memchr(str, '\0', max_len);
  return nul != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nul) - str) : max_len;
}

class VaListPrintfSource final : public PrintfArgSource {
 public:
  explicit VaListPrintfSource(va_list ap) noexcept { va_copy(ap_, ap); }

  ~VaListPrintfSource() override { va_end(ap_); }

  [[nodiscard]] std::int64_t NextInt64(PrintfIntLength length) noexcept override {
    // NOLINTBEGIN(bugprone-branch-clone) -- va_arg extracts distinct promoted C types per branch.
    switch (length) {
      case PrintfIntLength::IntMax:
        return static_cast<std::int64_t>(va_arg(ap_, std::intmax_t));
      case PrintfIntLength::PtrDiff:
        return static_cast<std::int64_t>(va_arg(ap_, std::ptrdiff_t));
      case PrintfIntLength::LongLong:
        return static_cast<std::int64_t>(va_arg(ap_, long long));
      case PrintfIntLength::Long:
        return static_cast<std::int64_t>(va_arg(ap_, long));
      case PrintfIntLength::Default:
        return static_cast<std::int64_t>(va_arg(ap_, int));
    }
    // NOLINTEND(bugprone-branch-clone)
    return 0;
  }

  [[nodiscard]] std::uint64_t NextUint64(PrintfIntLength length) noexcept override {
    // NOLINTBEGIN(bugprone-branch-clone) -- va_arg extracts distinct promoted C types per branch.
    switch (length) {
      case PrintfIntLength::IntMax:
        return static_cast<std::uint64_t>(va_arg(ap_, std::uintmax_t));
      case PrintfIntLength::PtrDiff:
        return static_cast<std::uint64_t>(va_arg(ap_, std::size_t));
      case PrintfIntLength::LongLong:
        return static_cast<std::uint64_t>(va_arg(ap_, unsigned long long));
      case PrintfIntLength::Long:
        return static_cast<std::uint64_t>(va_arg(ap_, unsigned long));
      case PrintfIntLength::Default:
        return static_cast<std::uint64_t>(va_arg(ap_, unsigned int));
    }
    // NOLINTEND(bugprone-branch-clone)
    return 0U;
  }

  [[nodiscard]] std::uint64_t NextPointer() noexcept override {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(va_arg(ap_, void*)));
  }

  [[nodiscard]] double NextDouble() noexcept override { return va_arg(ap_, double); }

  [[nodiscard]] std::int64_t NextDynamicInt() noexcept override {
    return static_cast<std::int64_t>(va_arg(ap_, int));
  }

  [[nodiscard]] Result<PrintfStringArg> NextString(bool free_after_use,
                                                   std::optional<std::size_t> max_scan_len,
                                                   std::string& scratch) override {
    if (free_after_use) {
      char* const owned = va_arg(ap_, char*);
      const SqliteFreeGuard z_guard{owned};
      if (owned == nullptr) {
        return PrintfStringArg{.value = {}, .is_null = true};
      }
      if (max_scan_len.has_value() && *max_scan_len == 0U) {
        scratch.clear();
        return PrintfStringArg{.value = {}, .is_null = false};
      }
      const std::size_t len =
          max_scan_len.has_value() ? BoundedStrlen(owned, *max_scan_len) : std::strlen(owned);
      scratch.assign(owned, len);
      return PrintfStringArg{.value = scratch, .is_null = false};
    }
    const char* const str = va_arg(ap_, const char*);
    if (str == nullptr) {
      return PrintfStringArg{.value = {}, .is_null = true};
    }
    if (max_scan_len.has_value() && *max_scan_len == 0U) {
      return PrintfStringArg{.value = {}, .is_null = false};
    }
    const std::size_t len =
        max_scan_len.has_value() ? BoundedStrlen(str, *max_scan_len) : std::strlen(str);
    return PrintfStringArg{.value = std::string_view{str, len}, .is_null = false};
  }

  [[nodiscard]] Result<std::string_view> NextChar(std::string& scratch) override {
    const char ch = static_cast<char>(va_arg(ap_, int));
    scratch.assign(1U, ch);
    return std::string_view{scratch};
  }

 private:
  va_list ap_{};
};

[[nodiscard]] Result<std::string> FormatSqlitePrintf(const char* fmt, va_list ap,
                                                     PrintfOptions options) {
  if (fmt == nullptr) {
    return std::string{};
  }
  VaListPrintfSource source{ap};
  return FormatSqlitePrintfCore(std::string_view{fmt}, source, options);
}

}  // namespace

int ValueTypeToSqlite(SqlValueType type) noexcept {
  switch (type) {
    case SqlValueType::Integer:
      return SQLITE_INTEGER;
    case SqlValueType::Real:
      return SQLITE_FLOAT;
    case SqlValueType::Text:
      return SQLITE_TEXT;
    case SqlValueType::Blob:
      return SQLITE_BLOB;
    case SqlValueType::Null:
      return SQLITE_NULL;
  }
  return SQLITE_NULL;
}

const unsigned char* ValueAsText(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::Null) {
    return nullptr;
  }
  if (!val.cached_text.has_value()) {
    try {
      if (const auto tv = val.value.text_value(); tv.has_value()) {
        val.cached_text.emplace(tv->bytes());
      } else if (const auto bv = val.value.blob_value(); bv.has_value()) {
        if (bv->empty()) {
          val.cached_text.emplace();
        } else {
          val.cached_text.emplace(reinterpret_cast<const char*>(bv->data()), bv->size());
        }
      } else {
        const SqlValue text_val = CastValue(val.value.Clone(), CastTarget::Text);
        const auto converted = text_val.text_value();
        val.cached_text.emplace(converted.has_value() ? converted->bytes() : std::string_view{});
      }
    } catch (...) {
      return nullptr;
    }
  }
  return reinterpret_cast<const unsigned char*>(val.cached_text->c_str());
}

const void* ValueAsText16(const sqlite3_value& val, Utf16ByteOrder order) noexcept {
  if (val.value.type() == SqlValueType::Null) {
    return nullptr;
  }
  std::optional<std::u16string>& slot =
      order == Utf16ByteOrder::LittleEndian
          ? val.cached_utf16_le
          : (order == Utf16ByteOrder::BigEndian ? val.cached_utf16_be : val.cached_utf16_native);
  if (!slot.has_value()) {
    const unsigned char* const utf8_ptr = ValueAsText(val);
    if (utf8_ptr == nullptr || !val.cached_text.has_value()) {
      return nullptr;
    }
    try {
      slot.emplace(Utf8ToUtf16(*val.cached_text, order));
    } catch (...) {
      return nullptr;
    }
  }
  return static_cast<const void*>(slot->c_str());
}

const void* ValueAsBlob(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::Null) {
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
    case SqlValueType::Null:
      return 0;
    case SqlValueType::Blob: {
      const auto bv = val.value.blob_value();
      return bv.has_value() ? static_cast<int>(bv->size()) : 0;
    }
    case SqlValueType::Text: {
      const auto tv = val.value.text_value();
      return tv.has_value() ? static_cast<int>(tv->size_bytes()) : 0;
    }
    case SqlValueType::Integer:
    case SqlValueType::Real: {
      [[maybe_unused]] const unsigned char* const txt = ValueAsText(val);
      return val.cached_text.has_value() ? static_cast<int>(val.cached_text->size()) : 0;
    }
  }
  return 0;
}

int ValueBytes16(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::Null) {
    return 0;
  }
  if (val.cached_utf16_native.has_value()) {
    return static_cast<int>(val.cached_utf16_native->size() * 2U);
  }
  if (val.cached_utf16_le.has_value()) {
    return static_cast<int>(val.cached_utf16_le->size() * 2U);
  }
  if (val.cached_utf16_be.has_value()) {
    return static_cast<int>(val.cached_utf16_be->size() * 2U);
  }
  if (val.value.type() == SqlValueType::Blob) {
    const auto bv = val.value.blob_value();
    return bv.has_value() ? static_cast<int>(bv->size()) : 0;
  }
  [[maybe_unused]] const void* const txt = ValueAsText16(val, Utf16ByteOrder::Native);
  return val.cached_utf16_native.has_value()
             ? static_cast<int>(val.cached_utf16_native->size() * 2U)
             : 0;
}

std::size_t MeasureUtf16Bytes(const void* data, int nByte) noexcept {
  if (data == nullptr) {
    return 0U;
  }
  const auto* const bytes = static_cast<const unsigned char*>(data);
  if (nByte >= 0) {
    return static_cast<std::size_t>(nByte) & ~std::size_t{1U};
  }
  std::size_t offset = 0U;
  while (bytes[offset] != 0U || bytes[offset + 1U] != 0U) {
    offset += 2U;
  }
  return offset;
}

bool DecodeTextEncodingByte(unsigned char encoding,
                            std::optional<Utf16ByteOrder>& out_utf16) noexcept {
  switch (encoding) {
    case SQLITE_UTF8:
      out_utf16 = std::nullopt;
      return true;
    case SQLITE_UTF16LE:
      out_utf16 = Utf16ByteOrder::LittleEndian;
      return true;
    case SQLITE_UTF16BE:
      out_utf16 = Utf16ByteOrder::BigEndian;
      return true;
    case SQLITE_UTF16:
      out_utf16 = Utf16ByteOrder::Native;
      return true;
    default:
      return false;
  }
}

std::int64_t ValueAsInt64(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::Null) {
    return 0;
  }
  if (const auto iv = val.value.integer_value(); iv.has_value()) {
    return *iv;
  }
  try {
    const SqlValue coerced = CastValue(val.value.Clone(), CastTarget::Integer);
    return coerced.integer_value().value_or(0);
  } catch (...) {
    return 0;
  }
}

double ValueAsDouble(const sqlite3_value& val) noexcept {
  if (val.value.type() == SqlValueType::Null) {
    return 0.0;
  }
  if (const auto rv = val.value.real_value(); rv.has_value()) {
    return *rv;
  }
  if (const auto iv = val.value.integer_value(); iv.has_value()) {
    return static_cast<double>(*iv);
  }
  try {
    const SqlValue coerced = CastValue(val.value.Clone(), CastTarget::Real);
    return coerced.real_value().value_or(0.0);
  } catch (...) {
    return 0.0;
  }
}

int GlobalThreadingMode() noexcept { return g_threading_mode.load(std::memory_order_acquire); }

bool DefaultUriEnabled() noexcept { return g_default_uri_enabled.load(std::memory_order_acquire); }

void MarkLibraryInitialized() noexcept {
  g_library_initialized.store(true, std::memory_order_release);
}

MemoryAllocationStats QueryMemoryStats(int op, bool reset_highwater) noexcept {
  MemoryAllocationStats stats;
  stats.used = g_memory_used.load(std::memory_order_acquire);
  stats.count = g_malloc_count.load(std::memory_order_acquire);
  stats.highwater = (reset_highwater && op == SQLITE_STATUS_MEMORY_USED)
                        ? g_memory_highwater.exchange(stats.used, std::memory_order_acq_rel)
                        : g_memory_highwater.load(std::memory_order_acquire);
  stats.count_highwater =
      (reset_highwater && op == SQLITE_STATUS_MALLOC_COUNT)
          ? g_malloc_count_highwater.exchange(stats.count, std::memory_order_acq_rel)
          : g_malloc_count_highwater.load(std::memory_order_acquire);
  stats.max_alloc = (reset_highwater && op == SQLITE_STATUS_MALLOC_SIZE)
                        ? g_max_malloc_size.exchange(0, std::memory_order_acq_rel)
                        : g_max_malloc_size.load(std::memory_order_acquire);
  return stats;
}

sqlite3_int64 ConfigureSoftHeapLimit64(sqlite3_int64 limit) noexcept {
  const std::scoped_lock lock{g_heap_limit_mutex};
  const std::int64_t prev = g_soft_heap_limit.load(std::memory_order_acquire);
  if (limit >= 0) {
    const std::int64_t hard = g_hard_heap_limit.load(std::memory_order_acquire);
    const std::int64_t effective = (hard > 0 && (limit == 0 || limit > hard)) ? hard : limit;
    g_soft_heap_limit.store(effective, std::memory_order_release);
  }
  return prev;
}

sqlite3_int64 ConfigureHardHeapLimit64(sqlite3_int64 limit) noexcept {
  const std::scoped_lock lock{g_heap_limit_mutex};
  const std::int64_t prev = g_hard_heap_limit.load(std::memory_order_acquire);
  if (limit >= 0) {
    g_hard_heap_limit.store(limit, std::memory_order_release);
    const std::int64_t soft = g_soft_heap_limit.load(std::memory_order_acquire);
    if (limit < soft || soft == 0) {
      g_soft_heap_limit.store(limit, std::memory_order_release);
    }
  }
  return prev;
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

std::uint64_t sqlite3_mutex::AllocThreadTag() noexcept {
  static std::atomic<std::uint64_t> next_tag{1U};
  return next_tag.fetch_add(1U, std::memory_order_relaxed);
}

bool sqlite3_mutex::EnterContended(std::uint64_t self) noexcept {
  try {
    std::unique_lock<std::mutex> guard(wait_mutex);
    ++waiters;
    struct WaiterScope final {
      std::uint32_t& count;
      explicit WaiterScope(std::uint32_t& c) noexcept : count(c) {}
      WaiterScope(const WaiterScope&) = delete;
      WaiterScope& operator=(const WaiterScope&) = delete;
      ~WaiterScope() noexcept { --count; }
    };
    const WaiterScope waiter_scope{waiters};
    while (true) {
      std::uint64_t cur = owner_tag.load(std::memory_order_relaxed);
      while ((cur & ~kWaiterBit) == 0U) {
        const std::uint64_t desired = self | (waiters > 1U ? kWaiterBit : 0U);
        if (owner_tag.compare_exchange_weak(cur, desired, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
          depth = 1U;
          return true;
        }
      }
      if ((cur & kWaiterBit) == 0U) {
        if (!owner_tag.compare_exchange_weak(cur, cur | kWaiterBit, std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
          continue;
        }
      }
      wait_cv.wait(guard);
    }
  } catch (...) {
    return false;
  }
}

void sqlite3_mutex::LeaveContended() noexcept {
  try {
    const std::scoped_lock guard(wait_mutex);
    owner_tag.store(0U, std::memory_order_release);
    wait_cv.notify_one();
  } catch (...) {
    owner_tag.store(0U, std::memory_order_release);
  }
}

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
    case SQLITE_CONFIG_URI: {
      va_list ap{};
      va_start(ap, op);
      const int enabled = va_arg(ap, int);
      va_end(ap);
      g_default_uri_enabled.store(enabled != 0, std::memory_order_release);
      return SQLITE_OK;
    }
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
  try {
    if (id == SQLITE_MUTEX_FAST) {
      return new (std::nothrow) sqlite3_mutex(false, false);
    }
    if (id == SQLITE_MUTEX_RECURSIVE) {
      return new (std::nothrow) sqlite3_mutex(true, false);
    }
    return StaticMutexSlot(id);
  } catch (...) {
    return nullptr;
  }
}

void sqlite3_mutex_free(sqlite3_mutex* mutex) {  // NOLINT(misc-const-correctness)
  if (mutex != nullptr && !mutex->is_static) {
    delete mutex;
  }
}

void sqlite3_mutex_enter(sqlite3_mutex* mutex) {
  if (mutex != nullptr) {
    [[maybe_unused]] const bool entered = mutex->Enter();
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
  const auto signed_n = static_cast<std::int64_t>(n);
  if (!TryReserveMemoryDelta(signed_n)) {
    return nullptr;
  }
  const auto total = static_cast<std::size_t>(n) + sizeof(AllocHeader);
  void* const raw = std::malloc(total);
  if (raw == nullptr) {
    RecordMemoryDelta(-signed_n);
    return nullptr;
  }
  auto* const hdr = static_cast<AllocHeader*>(raw);
  hdr->size = n;
  hdr->magic = kAllocMagic;
  RecordMallocCountDelta(1);
  RecordMaxAllocSize(signed_n);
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
  const std::int64_t delta = static_cast<std::int64_t>(n) - static_cast<std::int64_t>(old_size);
  if (delta > 0 && !TryReserveMemoryDelta(delta)) {
    return nullptr;
  }
  const auto total = static_cast<std::size_t>(n) + sizeof(AllocHeader);
  void* const raw = std::realloc(old_hdr, total);
  if (raw == nullptr) {
    if (delta > 0) {
      RecordMemoryDelta(-delta);
    }
    return nullptr;
  }
  auto* const new_hdr = static_cast<AllocHeader*>(raw);
  new_hdr->size = n;
  new_hdr->magic = kAllocMagic;
  if (delta < 0) {
    RecordMemoryDelta(delta);
  }
  RecordMaxAllocSize(static_cast<std::int64_t>(n));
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
    RecordMallocCountDelta(-1);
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
  if (value->value.type() == SqlValueType::Text) {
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

int sqlite3_value_bytes16(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueBytes16(*value) : 0;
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

const void* sqlite3_value_text16(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsText16(*value, Utf16ByteOrder::Native) : nullptr;
}

const void* sqlite3_value_text16le(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsText16(*value, Utf16ByteOrder::LittleEndian) : nullptr;
}

const void* sqlite3_value_text16be(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsText16(*value, Utf16ByteOrder::BigEndian) : nullptr;
}

const void* sqlite3_value_blob(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? ValueAsBlob(*value) : nullptr;
}

unsigned int sqlite3_value_subtype(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  return value != nullptr ? static_cast<unsigned int>(value->value.subtype()) : 0U;
}

sqlite3_value* sqlite3_value_dup(const sqlite3_value* value) {
  if (value == nullptr) {
    return nullptr;
  }
  try {
    auto dup = std::make_unique<sqlite3_value>();
    // Per SQLite 3.54.0 vdbeapi.c: sqlite3_value_dup() strips pointer payloads to prevent
    // dangling xDestroy pointers outliving sqlite3_close() / xDlClose().
    dup->value = value->value.has_pointer() ? SqlValue{} : value->value.Clone();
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
  if (len > MaxValueBytesForDb(ctx->db)) {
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

void sqlite3_result_text16(sqlite3_context* ctx, const void* value, int nByte,
                           sqlite3_destructor_type destructor) {
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  const std::size_t len = MeasureUtf16Bytes(value, nByte);
  sqlite3_result_text64(ctx, static_cast<const char*>(value), static_cast<sqlite3_uint64>(len),
                        destructor, SQLITE_UTF16);
}

void sqlite3_result_text16le(sqlite3_context* ctx, const void* value, int nByte,
                             sqlite3_destructor_type destructor) {
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  const std::size_t len = MeasureUtf16Bytes(value, nByte);
  sqlite3_result_text64(ctx, static_cast<const char*>(value), static_cast<sqlite3_uint64>(len),
                        destructor, SQLITE_UTF16LE);
}

void sqlite3_result_text16be(sqlite3_context* ctx, const void* value, int nByte,
                             sqlite3_destructor_type destructor) {
  if (ctx == nullptr) {
    InvokeCustomDestructor(destructor, value);
    return;
  }
  if (value == nullptr) {
    sqlite3_result_null(ctx);
    return;
  }
  const std::size_t len = MeasureUtf16Bytes(value, nByte);
  sqlite3_result_text64(ctx, static_cast<const char*>(value), static_cast<sqlite3_uint64>(len),
                        destructor, SQLITE_UTF16BE);
}

void sqlite3_result_text64(sqlite3_context* ctx, const char* value, sqlite3_uint64 nByte,
                           sqlite3_destructor_type destructor, unsigned char encoding) {
  std::optional<Utf16ByteOrder> utf16_order;
  if (!DecodeTextEncodingByte(encoding, utf16_order)) {
    InvokeCustomDestructor(destructor, value);
    if (ctx != nullptr) {
      sqlite3_result_error(ctx, "unsupported text encoding", -1);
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
  const sqlite3_uint64 max_bytes = MaxValueBytesForDb(ctx->db);
  if (nByte > max_bytes) {
    InvokeCustomDestructor(destructor, value);
    sqlite3_result_error_toobig(ctx);
    return;
  }
  try {
    std::string text;
    if (utf16_order.has_value()) {
      const auto raw_bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(value),
                                                        static_cast<std::size_t>(nByte)};
      text = Utf16ToUtf8(raw_bytes, *utf16_order);
      if (text.size() > max_bytes) {
        InvokeCustomDestructor(destructor, value);
        sqlite3_result_error_toobig(ctx);
        return;
      }
    } else {
      text.assign(value, static_cast<std::size_t>(nByte));
    }
    ctx->result = SqlValue::Text(std::move(text));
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
  if (nByte > MaxValueBytesForDb(ctx->db)) {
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
  if (n > MaxValueBytesForDb(ctx->db)) {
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

void sqlite3_result_subtype(sqlite3_context* ctx, unsigned int subtype) {
  if (ctx == nullptr) {
    return;
  }
  ctx->result.set_subtype(static_cast<std::uint8_t>(subtype & 0xFFU));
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

void sqlite3_result_error16(sqlite3_context* ctx, const void* msg, int nByte) {
  if (ctx == nullptr) {
    return;
  }
  ctx->error_code = SQLITE_ERROR;
  if (msg == nullptr) {
    ctx->error_message.clear();
    return;
  }
  try {
    const std::size_t raw_len = MeasureUtf16Bytes(msg, nByte);
    const auto raw_bytes =
        std::span<const std::byte>{reinterpret_cast<const std::byte*>(msg), raw_len};
    ctx->error_message = Utf16ToUtf8(raw_bytes, Utf16ByteOrder::Native);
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
    Invalid = 0,
    Start = 1,
    Normal = 2,
    Create = 3,
    Trigger1 = 4,
    Trigger2 = 5,
    TriggerSemi = 6,
    TriggerEnd = 7,
    Explain = 8,
  };
  enum class Tok : std::uint8_t {
    Semi = 0,
    Ws = 1,
    Other = 2,
    Explain = 3,
    Create = 4,
    Temp = 5,
    Trigger = 6,
    End = 7,
  };

  constexpr std::array<std::array<State, 8>, 9> kTrans = {{
      // kInvalid
      {State::Invalid, State::Invalid, State::Invalid, State::Invalid, State::Invalid,
       State::Invalid, State::Invalid, State::Invalid},
      // kStart
      {State::Start, State::Start, State::Normal, State::Explain, State::Create, State::Normal,
       State::Normal, State::Normal},
      // kNormal
      {State::Start, State::Normal, State::Normal, State::Normal, State::Normal, State::Normal,
       State::Normal, State::Normal},
      // kCreate
      {State::Start, State::Create, State::Normal, State::Normal, State::Normal, State::Create,
       State::Trigger1, State::Normal},
      // kTrigger1 (seen CREATE [TEMP] TRIGGER)
      {State::TriggerSemi, State::Trigger1, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // kTrigger2 (inside trigger body/header)
      {State::TriggerSemi, State::Trigger2, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // kTriggerSemi (immediately after `;` inside trigger)
      {State::TriggerSemi, State::TriggerSemi, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::TriggerEnd},
      // kTriggerEnd (seen `; END` inside trigger)
      {State::Start, State::TriggerEnd, State::Trigger2, State::Trigger2, State::Trigger2,
       State::Trigger2, State::Trigger2, State::Trigger2},
      // kExplain
      {State::Start, State::Explain, State::Normal, State::Explain, State::Create, State::Normal,
       State::Normal, State::Normal},
  }};

  State state = State::Invalid;
  const char* p = sql;
  while (*p != '\0') {
    const auto ch = static_cast<unsigned char>(*p);
    Tok tok = Tok::Other;
    if (IsAsciiSpace(ch)) {
      ++p;
      tok = Tok::Ws;
    } else if (*p == ';') {
      ++p;
      tok = Tok::Semi;
    } else if (*p == '-' && p[1] == '-') {
      p += 2;
      while (*p != '\0' && *p != '\n') {
        ++p;
      }
      if (*p == '\0') {
        return state == State::Start ? 1 : 0;
      }
      ++p;
      tok = Tok::Ws;
    } else if (*p == '/' && p[1] == '*') {
      p += 2;
      while (*p != '\0' && !(*p == '*' && p[1] == '/')) {
        ++p;
      }
      if (*p == '\0') {
        return 0;
      }
      p += 2;
      tok = Tok::Ws;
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
      tok = Tok::Other;
    } else if (*p == '[') {
      ++p;
      while (*p != '\0' && *p != ']') {
        ++p;
      }
      if (*p == '\0') {
        return 0;
      }
      ++p;
      tok = Tok::Other;
    } else if (IsAsciiAlpha(ch) || *p == '_') {
      const char* const start = p++;
      while (IsAsciiAlnum(static_cast<unsigned char>(*p)) || *p == '_') {
        ++p;
      }
      const std::string_view word{start, static_cast<std::size_t>(p - start)};
      if (AsciiCaseInsensitiveEqual(word, "CREATE")) {
        tok = Tok::Create;
      } else if (AsciiCaseInsensitiveEqual(word, "TEMP") ||
                 AsciiCaseInsensitiveEqual(word, "TEMPORARY")) {
        tok = Tok::Temp;
      } else if (AsciiCaseInsensitiveEqual(word, "TRIGGER")) {
        tok = Tok::Trigger;
      } else if (AsciiCaseInsensitiveEqual(word, "END")) {
        tok = Tok::End;
      } else if (AsciiCaseInsensitiveEqual(word, "EXPLAIN") ||
                 AsciiCaseInsensitiveEqual(word, "QUERY") ||
                 AsciiCaseInsensitiveEqual(word, "PLAN")) {
        tok = Tok::Explain;
      } else {
        tok = Tok::Other;
      }
    } else {
      ++p;
      tok = Tok::Other;
    }

    if (state == State::Invalid) {
      if (tok == Tok::Ws) {
        continue;
      }
      state = State::Start;
    }
    state = kTrans[static_cast<std::size_t>(state)][static_cast<std::size_t>(tok)];
  }
  return state == State::Start ? 1 : 0;
}

const char* sqlite3_compileoption_get(int n) { return modern_sqlite::CompileOptionGet(n); }

int sqlite3_compileoption_used(const char* zOptName) {
  if (zOptName == nullptr) {
    return 0;
  }
  return modern_sqlite::CompileOptionUsed(std::string_view{zOptName}) ? 1 : 0;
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
    auto formatted = FormatSqlitePrintf(fmt, ap,
                                        PrintfOptions{
                                            .max_bytes = 1'000'000'000U,
                                            .truncate_at_max = false,
                                            .nan_as_zero = false,
                                        });
    if (!formatted.has_value()) {
      return nullptr;
    }
    return DuplicateToSqliteMalloc(*formatted);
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
    const std::size_t max_chars = static_cast<std::size_t>(n) - 1U;
    auto formatted = FormatSqlitePrintf(fmt, ap,
                                        PrintfOptions{
                                            .max_bytes = max_chars,
                                            .truncate_at_max = true,
                                            .nan_as_zero = false,
                                        });
    if (!formatted.has_value()) {
      buf[0] = '\0';
      return buf;
    }
    const std::size_t copy_len = std::min<std::size_t>(formatted->size(), max_chars);
    if (copy_len > 0U) {
      std::memcpy(buf, formatted->data(), copy_len);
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
