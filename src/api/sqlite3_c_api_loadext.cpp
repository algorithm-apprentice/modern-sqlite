#define SQLITE_CORE 1

#include <algorithm>
#include <array>
#include <bit>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "modern_sqlite/api/sqlite3ext.h"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "sqlite3_c_api_internal.hpp"

struct sqlite3_str {
  std::string buffer{};
  int err_code = SQLITE_OK;
  std::size_t max_bytes = static_cast<std::size_t>(modern_sqlite::c_api_detail::kMaxValueBytes);
  bool is_oom_sentinel = false;
};

namespace modern_sqlite::c_api_detail {
namespace {

sqlite3_str g_oom_str_sentinel{
    .buffer = {},
    .err_code = SQLITE_NOMEM,
    .max_bytes = 0U,
    .is_oom_sentinel = true,
};

std::mutex g_auto_ext_mutex;
std::vector<void (*)()> g_auto_extensions;

[[nodiscard]] constexpr bool IsAsciiAlpha(unsigned char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] constexpr bool IsAsciiDigit(unsigned char ch) noexcept {
  return ch >= '0' && ch <= '9';
}

[[nodiscard]] bool EndsWithCaseInsensitive(std::string_view text,
                                           std::string_view suffix) noexcept {
  if (text.size() < suffix.size()) {
    return false;
  }
  text.remove_prefix(text.size() - suffix.size());
  return AsciiCaseInsensitiveEqual(text, suffix);
}

[[nodiscard]] std::string DeriveEntryPointName(std::string_view path, bool include_digits) {
  std::size_t base_start = 0U;
  for (std::size_t i = 0U; i < path.size(); ++i) {
    if (path[i] == '/' || path[i] == '\\') {
      base_start = i + 1U;
    }
  }
  std::string_view base = path.substr(base_start);
  if (base.size() >= 3U && AsciiCaseInsensitiveEqual(base.substr(0U, 3U), "lib")) {
    base.remove_prefix(3U);
  }
  std::string stem;
  stem.reserve(base.size());
  for (const char ch : base) {
    if (ch == '.') {
      break;
    }
    const auto uch = static_cast<unsigned char>(ch);
    if (IsAsciiAlpha(uch) || (include_digits && IsAsciiDigit(uch))) {
      stem.push_back(static_cast<char>(AsciiToLower(uch)));
    }
  }
  return "sqlite3_" + stem + "_init";
}

void OverloadPlaceholderFunc(sqlite3_context* ctx, int, sqlite3_value**) {
  sqlite3_result_error(ctx, "unable to use function in the requested context", -1);
}

void CopyCStringBounded(char* dst, int dst_bytes, std::string_view src) noexcept {
  if (dst == nullptr || dst_bytes <= 0) {
    return;
  }
  const std::size_t max_copy = static_cast<std::size_t>(dst_bytes) - 1U;
  const std::size_t n = std::min(src.size(), max_copy);
  if (n > 0U) {
    std::memcpy(dst, src.data(), n);
  }
  dst[n] = '\0';
}

// Binary-compatible SQLite 3.54.0 extension dispatch table.
const sqlite3_api_routines kSqlite3ApiRoutines = {
    .aggregate_context = sqlite3_aggregate_context,
    .aggregate_count = nullptr,
    .bind_blob = sqlite3_bind_blob,
    .bind_double = sqlite3_bind_double,
    .bind_int = sqlite3_bind_int,
    .bind_int64 = sqlite3_bind_int64,
    .bind_null = sqlite3_bind_null,
    .bind_parameter_count = sqlite3_bind_parameter_count,
    .bind_parameter_index = sqlite3_bind_parameter_index,
    .bind_parameter_name = sqlite3_bind_parameter_name,
    .bind_text = sqlite3_bind_text,
    .bind_text16 = sqlite3_bind_text16,
    .bind_value = sqlite3_bind_value,
    .busy_handler = sqlite3_busy_handler,
    .busy_timeout = sqlite3_busy_timeout,
    .changes = sqlite3_changes,
    .close = sqlite3_close,
    .collation_needed = sqlite3_collation_needed,
    .collation_needed16 = sqlite3_collation_needed16,
    .column_blob = sqlite3_column_blob,
    .column_bytes = sqlite3_column_bytes,
    .column_bytes16 = sqlite3_column_bytes16,
    .column_count = sqlite3_column_count,
    .column_database_name = sqlite3_column_database_name,
    .column_database_name16 = sqlite3_column_database_name16,
    .column_decltype = sqlite3_column_decltype,
    .column_decltype16 = sqlite3_column_decltype16,
    .column_double = sqlite3_column_double,
    .column_int = sqlite3_column_int,
    .column_int64 = sqlite3_column_int64,
    .column_name = sqlite3_column_name,
    .column_name16 = sqlite3_column_name16,
    .column_origin_name = sqlite3_column_origin_name,
    .column_origin_name16 = sqlite3_column_origin_name16,
    .column_table_name = sqlite3_column_table_name,
    .column_table_name16 = sqlite3_column_table_name16,
    .column_text = sqlite3_column_text,
    .column_text16 = sqlite3_column_text16,
    .column_type = sqlite3_column_type,
    .column_value = sqlite3_column_value,
    .commit_hook = sqlite3_commit_hook,
    .complete = sqlite3_complete,
    .complete16 = nullptr,
    .create_collation = sqlite3_create_collation,
    .create_collation16 = sqlite3_create_collation16,
    .create_function = sqlite3_create_function,
    .create_function16 = sqlite3_create_function16,
    .create_module = sqlite3_create_module,
    .data_count = sqlite3_data_count,
    .db_handle = sqlite3_db_handle,
    .declare_vtab = sqlite3_declare_vtab,
    .enable_shared_cache = nullptr,
    .errcode = sqlite3_errcode,
    .errmsg = sqlite3_errmsg,
    .errmsg16 = sqlite3_errmsg16,
    .exec = sqlite3_exec,
    .expired = nullptr,
    .finalize = sqlite3_finalize,
    .free = sqlite3_free,
    .free_table = sqlite3_free_table,
    .get_autocommit = sqlite3_get_autocommit,
    .get_auxdata = sqlite3_get_auxdata,
    .get_table = sqlite3_get_table,
    .global_recover = nullptr,
    .interruptx = sqlite3_interrupt,
    .last_insert_rowid = sqlite3_last_insert_rowid,
    .libversion = sqlite3_libversion,
    .libversion_number = sqlite3_libversion_number,
    .malloc = sqlite3_malloc,
    .mprintf = sqlite3_mprintf,
    .open = sqlite3_open,
    .open16 = sqlite3_open16,
    .prepare = sqlite3_prepare,
    .prepare16 = sqlite3_prepare16,
    .profile = sqlite3_profile,
    .progress_handler = sqlite3_progress_handler,
    .realloc = sqlite3_realloc,
    .reset = sqlite3_reset,
    .result_blob = sqlite3_result_blob,
    .result_double = sqlite3_result_double,
    .result_error = sqlite3_result_error,
    .result_error16 = sqlite3_result_error16,
    .result_int = sqlite3_result_int,
    .result_int64 = sqlite3_result_int64,
    .result_null = sqlite3_result_null,
    .result_text = sqlite3_result_text,
    .result_text16 = sqlite3_result_text16,
    .result_text16be = sqlite3_result_text16be,
    .result_text16le = sqlite3_result_text16le,
    .result_value = sqlite3_result_value,
    .rollback_hook = sqlite3_rollback_hook,
    .set_authorizer = sqlite3_set_authorizer,
    .set_auxdata = sqlite3_set_auxdata,
    .xsnprintf = sqlite3_snprintf,
    .step = sqlite3_step,
    .table_column_metadata = sqlite3_table_column_metadata,
    .thread_cleanup = nullptr,
    .total_changes = sqlite3_total_changes,
    .trace = sqlite3_trace,
    .transfer_bindings = nullptr,
    .update_hook = sqlite3_update_hook,
    .user_data = sqlite3_user_data,
    .value_blob = sqlite3_value_blob,
    .value_bytes = sqlite3_value_bytes,
    .value_bytes16 = sqlite3_value_bytes16,
    .value_double = sqlite3_value_double,
    .value_int = sqlite3_value_int,
    .value_int64 = sqlite3_value_int64,
    .value_numeric_type = sqlite3_value_numeric_type,
    .value_text = sqlite3_value_text,
    .value_text16 = sqlite3_value_text16,
    .value_text16be = sqlite3_value_text16be,
    .value_text16le = sqlite3_value_text16le,
    .value_type = sqlite3_value_type,
    .vmprintf = sqlite3_vmprintf,
    .overload_function = sqlite3_overload_function,
    .prepare_v2 = sqlite3_prepare_v2,
    .prepare16_v2 = sqlite3_prepare16_v2,
    .clear_bindings = sqlite3_clear_bindings,
    .create_module_v2 = sqlite3_create_module_v2,
    .bind_zeroblob = sqlite3_bind_zeroblob,
    .blob_bytes = sqlite3_blob_bytes,
    .blob_close = sqlite3_blob_close,
    .blob_open = sqlite3_blob_open,
    .blob_read = sqlite3_blob_read,
    .blob_write = sqlite3_blob_write,
    .create_collation_v2 = sqlite3_create_collation_v2,
    .file_control = sqlite3_file_control,
    .memory_highwater = sqlite3_memory_highwater,
    .memory_used = sqlite3_memory_used,
    .mutex_alloc = sqlite3_mutex_alloc,
    .mutex_enter = sqlite3_mutex_enter,
    .mutex_free = sqlite3_mutex_free,
    .mutex_leave = sqlite3_mutex_leave,
    .mutex_try = sqlite3_mutex_try,
    .open_v2 = sqlite3_open_v2,
    .release_memory = sqlite3_release_memory,
    .result_error_nomem = sqlite3_result_error_nomem,
    .result_error_toobig = sqlite3_result_error_toobig,
    .sleep = sqlite3_sleep,
    .soft_heap_limit = nullptr,
    .vfs_find = sqlite3_vfs_find,
    .vfs_register = sqlite3_vfs_register,
    .vfs_unregister = sqlite3_vfs_unregister,
    .xthreadsafe = sqlite3_threadsafe,
    .result_zeroblob = sqlite3_result_zeroblob,
    .result_error_code = sqlite3_result_error_code,
    .test_control = nullptr,
    .randomness = sqlite3_randomness,
    .context_db_handle = sqlite3_context_db_handle,
    .extended_result_codes = sqlite3_extended_result_codes,
    .limit = sqlite3_limit,
    .next_stmt = sqlite3_next_stmt,
    .sql = sqlite3_sql,
    .status = sqlite3_status,
    .backup_finish = sqlite3_backup_finish,
    .backup_init = sqlite3_backup_init,
    .backup_pagecount = sqlite3_backup_pagecount,
    .backup_remaining = sqlite3_backup_remaining,
    .backup_step = sqlite3_backup_step,
    .compileoption_get = sqlite3_compileoption_get,
    .compileoption_used = sqlite3_compileoption_used,
    .create_function_v2 = sqlite3_create_function_v2,
    .db_config = sqlite3_db_config,
    .db_mutex = sqlite3_db_mutex,
    .db_status = sqlite3_db_status,
    .extended_errcode = sqlite3_extended_errcode,
    .log = sqlite3_log,
    .soft_heap_limit64 = sqlite3_soft_heap_limit64,
    .sourceid = sqlite3_sourceid,
    .stmt_status = sqlite3_stmt_status,
    .strnicmp = sqlite3_strnicmp,
    .unlock_notify = nullptr,
    .wal_autocheckpoint = sqlite3_wal_autocheckpoint,
    .wal_checkpoint = sqlite3_wal_checkpoint,
    .wal_hook = sqlite3_wal_hook,
    .blob_reopen = sqlite3_blob_reopen,
    .vtab_config = sqlite3_vtab_config,
    .vtab_on_conflict = sqlite3_vtab_on_conflict,
    .close_v2 = sqlite3_close_v2,
    .db_filename = sqlite3_db_filename,
    .db_readonly = sqlite3_db_readonly,
    .db_release_memory = sqlite3_db_release_memory,
    .errstr = sqlite3_errstr,
    .stmt_busy = sqlite3_stmt_busy,
    .stmt_readonly = sqlite3_stmt_readonly,
    .stricmp = sqlite3_stricmp,
    .uri_boolean = sqlite3_uri_boolean,
    .uri_int64 = sqlite3_uri_int64,
    .uri_parameter = sqlite3_uri_parameter,
    .xvsnprintf = sqlite3_vsnprintf,
    .wal_checkpoint_v2 = sqlite3_wal_checkpoint_v2,
    .auto_extension = sqlite3_auto_extension,
    .bind_blob64 = sqlite3_bind_blob64,
    .bind_text64 = sqlite3_bind_text64,
    .cancel_auto_extension = sqlite3_cancel_auto_extension,
    .load_extension = sqlite3_load_extension,
    .malloc64 = sqlite3_malloc64,
    .msize = sqlite3_msize,
    .realloc64 = sqlite3_realloc64,
    .reset_auto_extension = sqlite3_reset_auto_extension,
    .result_blob64 = sqlite3_result_blob64,
    .result_text64 = sqlite3_result_text64,
    .strglob = sqlite3_strglob,
    .value_dup = sqlite3_value_dup,
    .value_free = sqlite3_value_free,
    .result_zeroblob64 = sqlite3_result_zeroblob64,
    .bind_zeroblob64 = sqlite3_bind_zeroblob64,
    .value_subtype = sqlite3_value_subtype,
    .result_subtype = sqlite3_result_subtype,
    .status64 = sqlite3_status64,
    .strlike = sqlite3_strlike,
    .db_cacheflush = sqlite3_db_cacheflush,
    .system_errno = sqlite3_system_errno,
    .trace_v2 = sqlite3_trace_v2,
    .expanded_sql = sqlite3_expanded_sql,
    .set_last_insert_rowid = sqlite3_set_last_insert_rowid,
    .prepare_v3 = sqlite3_prepare_v3,
    .prepare16_v3 = sqlite3_prepare16_v3,
    .bind_pointer = sqlite3_bind_pointer,
    .result_pointer = sqlite3_result_pointer,
    .value_pointer = sqlite3_value_pointer,
    .vtab_nochange = sqlite3_vtab_nochange,
    .value_nochange = sqlite3_value_nochange,
    .vtab_collation = sqlite3_vtab_collation,
    .keyword_count = sqlite3_keyword_count,
    .keyword_name = sqlite3_keyword_name,
    .keyword_check = sqlite3_keyword_check,
    .str_new = sqlite3_str_new,
    .str_finish = sqlite3_str_finish,
    .str_appendf = sqlite3_str_appendf,
    .str_vappendf = sqlite3_str_vappendf,
    .str_append = sqlite3_str_append,
    .str_appendall = sqlite3_str_appendall,
    .str_appendchar = sqlite3_str_appendchar,
    .str_reset = sqlite3_str_reset,
    .str_errcode = sqlite3_str_errcode,
    .str_length = sqlite3_str_length,
    .str_value = sqlite3_str_value,
    .create_window_function = sqlite3_create_window_function,
    .normalized_sql = sqlite3_normalized_sql,
    .stmt_isexplain = sqlite3_stmt_isexplain,
    .value_frombind = sqlite3_value_frombind,
    .drop_modules = sqlite3_drop_modules,
    .hard_heap_limit64 = sqlite3_hard_heap_limit64,
    .uri_key = sqlite3_uri_key,
    .filename_database = sqlite3_filename_database,
    .filename_journal = sqlite3_filename_journal,
    .filename_wal = sqlite3_filename_wal,
    .create_filename = nullptr,
    .free_filename = nullptr,
    .database_file_object = nullptr,
    .txn_state = sqlite3_txn_state,
    .changes64 = sqlite3_changes64,
    .total_changes64 = sqlite3_total_changes64,
    .autovacuum_pages = nullptr,
    .error_offset = sqlite3_error_offset,
    .vtab_rhs_value = sqlite3_vtab_rhs_value,
    .vtab_distinct = sqlite3_vtab_distinct,
    .vtab_in = sqlite3_vtab_in,
    .vtab_in_first = sqlite3_vtab_in_first,
    .vtab_in_next = sqlite3_vtab_in_next,
    .deserialize = sqlite3_deserialize,
    .serialize = sqlite3_serialize,
    .db_name = sqlite3_db_name,
    .value_encoding = sqlite3_value_encoding,
    .is_interrupted = sqlite3_is_interrupted,
    .stmt_explain = nullptr,
    .get_clientdata = sqlite3_get_clientdata,
    .set_clientdata = sqlite3_set_clientdata,
    .setlk_timeout = nullptr,
    .set_errmsg = sqlite3_set_errmsg,
    .db_status64 = nullptr,
    .str_truncate = sqlite3_str_truncate,
    .str_free = sqlite3_str_free,
    .carray_bind = nullptr,
    .carray_bind_v2 = nullptr,
    .incomplete = nullptr,
    .result_str = sqlite3_result_str,
};

// Compile-time ABI guardrails verifying landmark slot offsets match SQLite 3.54.0 sqlite3ext.h.
static_assert(offsetof(sqlite3_api_routines, aggregate_context) == 0U);
static_assert(offsetof(sqlite3_api_routines, prepare_v2) == 116U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, create_module_v2) == 119U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, auto_extension) == 192U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, bind_pointer) == 219U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, str_new) == 228U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, vtab_in) == 259U * sizeof(void*));
static_assert(offsetof(sqlite3_api_routines, result_str) == 278U * sizeof(void*));
static_assert(sizeof(sqlite3_api_routines) == 279U * sizeof(void*));

}  // namespace

void* BuiltinVfsDlOpen(sqlite3_vfs*, const char* path) noexcept {
  if (path == nullptr || path[0] == '\0') {
    return nullptr;
  }
#if defined(_WIN32)
  try {
    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wide_len <= 0) {
      return nullptr;
    }
    std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide.data(), wide_len) <= 0) {
      return nullptr;
    }
    return static_cast<void*>(LoadLibraryW(wide.c_str()));
  } catch (...) {
    return nullptr;
  }
#else
  return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
}

void BuiltinVfsDlError(sqlite3_vfs*, int nByte, char* zErrMsg) noexcept {
  if (zErrMsg == nullptr || nByte <= 0) {
    return;
  }
#if defined(_WIN32)
  const DWORD err = GetLastError();
  if (err == 0U) {
    zErrMsg[0] = '\0';
    return;
  }
  std::array<char, 512> msg{};
  const DWORD written =
      FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0,
                     msg.data(), static_cast<DWORD>(msg.size() - 1U), nullptr);
  auto len = static_cast<std::size_t>(written);
  while (len > 0U && (msg[len - 1U] == '\r' || msg[len - 1U] == '\n' || msg[len - 1U] == ' ')) {
    --len;
  }
  if (len == 0U) {
    CopyCStringBounded(zErrMsg, nByte, "LoadLibrary failed");
    return;
  }
  CopyCStringBounded(zErrMsg, nByte, std::string_view{msg.data(), len});
#else
  const char* const msg = dlerror();
  CopyCStringBounded(zErrMsg, nByte, msg != nullptr ? std::string_view{msg} : std::string_view{});
#endif
}

void (*BuiltinVfsDlSym(sqlite3_vfs*, void* handle, const char* symbol) noexcept)() {
  if (handle == nullptr || symbol == nullptr) {
    return nullptr;
  }
#if defined(_WIN32)
  const FARPROC proc = GetProcAddress(static_cast<HMODULE>(handle), symbol);
  // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast)
  return proc != nullptr ? std::bit_cast<void (*)()>(proc) : nullptr;
#else
  void* const sym = dlsym(handle, symbol);
  // NOLINTNEXTLINE(bugprone-bitwise-pointer-cast)
  return sym != nullptr ? std::bit_cast<void (*)()>(sym) : nullptr;
#endif
}

void BuiltinVfsDlClose(sqlite3_vfs*, void* handle) noexcept {
  if (handle == nullptr) {
    return;
  }
#if defined(_WIN32)
  static_cast<void>(FreeLibrary(static_cast<HMODULE>(handle)));
#else
  static_cast<void>(dlclose(handle));
#endif
}

int InvokeAutoExtensions(sqlite3* db) noexcept {
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{db};
  struct OpenPinGuard final {
    sqlite3* target = nullptr;
    explicit OpenPinGuard(sqlite3* d) noexcept : target(d) {
      if (target != nullptr) {
        ++target->active_exec_depth;
      }
    }
    ~OpenPinGuard() noexcept {
      if (target != nullptr && target->active_exec_depth > 0U) {
        --target->active_exec_depth;
      }
    }
    OpenPinGuard(const OpenPinGuard&) = delete;
    OpenPinGuard& operator=(const OpenPinGuard&) = delete;
  };
  const OpenPinGuard pin{db};
  std::vector<void (*)()> entries;
  try {
    const std::scoped_lock ext_lock{g_auto_ext_mutex};
    entries = g_auto_extensions;
  } catch (...) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
  try {
    for (void (*const raw_fn)() : entries) {
      if (raw_fn == nullptr) {
        continue;
      }
      const auto init_fn = reinterpret_cast<sqlite3_loadext_entry>(raw_fn);
      char* ext_err = nullptr;
      const int rc = init_fn(db, &ext_err, &kSqlite3ApiRoutines);
      if (rc != SQLITE_OK && rc != SQLITE_OK_LOAD_PERMANENTLY) {
        if (ext_err != nullptr) {
          if (!db->zombie.load(std::memory_order_acquire)) {
            db->SetError(rc, ext_err);
          }
          sqlite3_free(ext_err);
        } else if (!db->zombie.load(std::memory_order_acquire)) {
          db->SetError(rc, "automatic extension loading failed");
        }
        return rc;
      }
      if (ext_err != nullptr) {
        sqlite3_free(ext_err);
      }
    }
  } catch (const std::bad_alloc&) {
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return SQLITE_NOMEM;
  } catch (...) {
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_INTERNAL, "internal error");
    }
    return SQLITE_INTERNAL;
  }
  return SQLITE_OK;
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_load_extension(sqlite3* db, const char* zFile, const char* zProc, char** pzErrMsg) {
  if (pzErrMsg != nullptr) {
    *pzErrMsg = nullptr;
  }
  const PinnedDbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return SQLITE_MISUSE;
  }
  if (!db->cfg_enable_load_extension) {
    db->SetError(SQLITE_ERROR, "not authorized");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = sqlite3_mprintf("not authorized");
    }
    return SQLITE_ERROR;
  }
  if (zFile == nullptr || zFile[0] == '\0') {
    db->SetError(SQLITE_ERROR, "no extension filename specified");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = sqlite3_mprintf("no extension filename specified");
    }
    return SQLITE_ERROR;
  }
  sqlite3_vfs* const vfs = db->active_vfs != nullptr ? db->active_vfs : sqlite3_vfs_find(nullptr);
  if (vfs == nullptr || vfs->xDlOpen == nullptr || vfs->xDlSym == nullptr) {
    db->SetError(SQLITE_ERROR, "VFS does not support dynamic extension loading");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = sqlite3_mprintf("VFS does not support dynamic extension loading");
    }
    return SQLITE_ERROR;
  }

  try {
    std::vector<std::string> candidates;
    const std::string_view file_sv{zFile};
    candidates.emplace_back(file_sv);
#if defined(_WIN32)
    constexpr std::string_view kPlatformSuffix = ".dll";
#elif defined(__APPLE__)
    constexpr std::string_view kPlatformSuffix = ".dylib";
#else
    constexpr std::string_view kPlatformSuffix = ".so";
#endif
    if (!EndsWithCaseInsensitive(file_sv, kPlatformSuffix)) {
      std::string with_ext{file_sv};
      with_ext.append(kPlatformSuffix);
      candidates.push_back(std::move(with_ext));
    }

    void* handle = nullptr;
    std::string last_dl_error;
    for (const std::string& candidate : candidates) {
      handle = vfs->xDlOpen(vfs, candidate.c_str());
      if (handle != nullptr) {
        break;
      }
      if (vfs->xDlError != nullptr) {
        std::array<char, 512> err_buf{};
        vfs->xDlError(vfs, static_cast<int>(err_buf.size()), err_buf.data());
        err_buf.back() = '\0';
        if (err_buf[0] != '\0') {
          last_dl_error.assign(err_buf.data());
        }
      }
    }
    if (handle == nullptr) {
      const std::string msg = last_dl_error.empty()
                                  ? ("cannot open shared library: " + std::string{file_sv})
                                  : last_dl_error;
      db->SetError(SQLITE_ERROR, msg);
      if (pzErrMsg != nullptr) {
        *pzErrMsg = DuplicateToSqliteMalloc(msg);
      }
      return SQLITE_ERROR;
    }

    struct DlCloseGuard final {
      sqlite3_vfs* vfs = nullptr;
      void* handle = nullptr;
      ~DlCloseGuard() noexcept {
        if (handle != nullptr && vfs != nullptr && vfs->xDlClose != nullptr) {
          vfs->xDlClose(vfs, handle);
        }
      }
    };
    DlCloseGuard close_guard{.vfs = vfs, .handle = handle};

    // Match SQLite 3.54.0 loadext.c entry-point resolution:
    // explicit zProc, or default pass order: sqlite3_extension_init -> ASCII-alpha -> ASCII-alnum.
    std::vector<std::string> entry_candidates;
    if (zProc != nullptr && zProc[0] != '\0') {
      entry_candidates.emplace_back(zProc);
    } else {
      entry_candidates.emplace_back("sqlite3_extension_init");
      const std::string alpha_entry = DeriveEntryPointName(file_sv, false);
      std::string alnum_entry = DeriveEntryPointName(file_sv, true);
      entry_candidates.push_back(alpha_entry);
      if (alnum_entry != alpha_entry) {
        entry_candidates.push_back(std::move(alnum_entry));
      }
    }

    void (*raw_sym)() = nullptr;
    for (const std::string& proc : entry_candidates) {
      raw_sym = vfs->xDlSym(vfs, handle, proc.c_str());
      if (raw_sym != nullptr) {
        break;
      }
    }
    if (raw_sym == nullptr) {
      const std::string& reported_entry =
          entry_candidates.size() >= 2U ? entry_candidates[1U] : entry_candidates.front();
      const std::string msg = "no entry point [" + reported_entry + "] in shared library [" +
                              std::string{file_sv} + "]";
      db->SetError(SQLITE_ERROR, msg);
      if (pzErrMsg != nullptr) {
        *pzErrMsg = DuplicateToSqliteMalloc(msg);
      }
      return SQLITE_ERROR;
    }

    // Push a placeholder handle slot BEFORE invoking init_fn so recursive sqlite3_load_extension()
    // calls inside init_fn cannot cause push_back OOM after init_fn succeeds.
    const std::size_t slot_index = db->loaded_extensions.size();
    db->loaded_extensions.push_back(sqlite3::LoadedExtensionHandle{.vfs = vfs, .handle = nullptr});

    const auto init_fn = reinterpret_cast<sqlite3_loadext_entry>(raw_sym);
    char* ext_err = nullptr;
    const int rc = init_fn(db, &ext_err, &kSqlite3ApiRoutines);
    if (rc == SQLITE_OK) {
      if (ext_err != nullptr) {
        sqlite3_free(ext_err);
      }
      db->loaded_extensions[slot_index].handle = handle;
      close_guard.handle = nullptr;
      db->SetOk();
      return SQLITE_OK;
    }
    if (rc == SQLITE_OK_LOAD_PERMANENTLY) {
      if (ext_err != nullptr) {
        sqlite3_free(ext_err);
      }
      // Leave slot_index with handle == nullptr (ignored during ~sqlite3() unload).
      close_guard.handle = nullptr;
      db->SetOk();
      return SQLITE_OK;
    }

    if (ext_err != nullptr) {
      db->SetError(rc, ext_err);
      if (pzErrMsg != nullptr) {
        *pzErrMsg = ext_err;
      } else {
        sqlite3_free(ext_err);
      }
    } else {
      const std::string msg = "error during initialization: " + std::string{sqlite3_errstr(rc)};
      db->SetError(rc, msg);
      if (pzErrMsg != nullptr) {
        *pzErrMsg = DuplicateToSqliteMalloc(msg);
      }
    }
    return rc;
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = DuplicateToSqliteMalloc("out of memory");
    }
    return SQLITE_NOMEM;
  } catch (const std::length_error&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = DuplicateToSqliteMalloc("out of memory");
    }
    return SQLITE_NOMEM;
  } catch (...) {
    db->SetError(SQLITE_INTERNAL, "internal error");
    if (pzErrMsg != nullptr) {
      *pzErrMsg = DuplicateToSqliteMalloc("internal error");
    }
    return SQLITE_INTERNAL;
  }
}

int sqlite3_auto_extension(void (*xEntryPoint)()) {
  if (xEntryPoint == nullptr) {
    return SQLITE_MISUSE;
  }
  try {
    const std::scoped_lock lock{g_auto_ext_mutex};
    if (!std::ranges::contains(g_auto_extensions, xEntryPoint)) {
      g_auto_extensions.push_back(xEntryPoint);
    }
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return SQLITE_NOMEM;
  }
}

int sqlite3_cancel_auto_extension(void (*xEntryPoint)()) {
  if (xEntryPoint == nullptr) {
    return 0;
  }
  const std::scoped_lock lock{g_auto_ext_mutex};
  const std::size_t removed = std::erase(g_auto_extensions, xEntryPoint);
  return removed > 0U ? 1 : 0;
}

void sqlite3_reset_auto_extension() {
  const std::scoped_lock lock{g_auto_ext_mutex};
  g_auto_extensions.clear();
}

sqlite3_str* sqlite3_str_new(sqlite3* db) {  // NOLINT(misc-const-correctness)
  auto* const s = new (std::nothrow) sqlite3_str{};
  if (s == nullptr) {
    return &g_oom_str_sentinel;
  }
  if (db != nullptr) {
    const DbLockGuard lock{db};
    s->max_bytes = static_cast<std::size_t>(MaxValueBytesForDb(db));
  }
  return s;
}

void sqlite3_str_free(sqlite3_str* str) {  // NOLINT(misc-const-correctness)
  if (str == nullptr || str->is_oom_sentinel) {
    return;
  }
  delete str;
}

char* sqlite3_str_finish(sqlite3_str* str) {  // NOLINT(misc-const-correctness)
  if (str == nullptr) {
    return nullptr;
  }
  if (str->is_oom_sentinel) {
    return nullptr;
  }
  char* out = nullptr;
  if (str->err_code == SQLITE_OK) {
    out = DuplicateToSqliteMalloc(str->buffer);
  }
  delete str;
  return out;
}

void sqlite3_str_append(sqlite3_str* str, const char* zIn, int N) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || zIn == nullptr ||
      N <= 0) {
    return;
  }
  const auto count = static_cast<std::size_t>(N);
  if (count > str->max_bytes || str->buffer.size() > str->max_bytes - count) {
    str->buffer.clear();
    str->err_code = SQLITE_TOOBIG;
    return;
  }
  try {
    str->buffer.append(zIn, count);
  } catch (const std::bad_alloc&) {
    str->buffer.clear();
    str->err_code = SQLITE_NOMEM;
  }
}

void sqlite3_str_appendall(sqlite3_str* str, const char* zIn) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || zIn == nullptr) {
    return;
  }
  const std::size_t len = std::strlen(zIn);
  if (len > static_cast<std::size_t>((std::numeric_limits<int>::max)()) || len > str->max_bytes ||
      str->buffer.size() > str->max_bytes - len) {
    str->buffer.clear();
    str->err_code = SQLITE_TOOBIG;
    return;
  }
  try {
    str->buffer.append(zIn, len);
  } catch (const std::bad_alloc&) {
    str->buffer.clear();
    str->err_code = SQLITE_NOMEM;
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void sqlite3_str_appendchar(sqlite3_str* str, int N, char C) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || N <= 0) {
    return;
  }
  const auto count = static_cast<std::size_t>(N);
  if (count > str->max_bytes || str->buffer.size() > str->max_bytes - count) {
    str->buffer.clear();
    str->err_code = SQLITE_TOOBIG;
    return;
  }
  try {
    str->buffer.append(count, C);
  } catch (const std::bad_alloc&) {
    str->buffer.clear();
    str->err_code = SQLITE_NOMEM;
  }
}

void sqlite3_str_vappendf(sqlite3_str* str, const char* zFormat, va_list ap) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || zFormat == nullptr) {
    return;
  }
  char* const formatted = sqlite3_vmprintf(zFormat, ap);
  if (formatted == nullptr) {
    str->buffer.clear();
    str->err_code = SQLITE_NOMEM;
    return;
  }
  const SqliteFreeGuard guard{formatted};
  sqlite3_str_appendall(str, formatted);
}

void SQLITE_CDECL sqlite3_str_appendf(sqlite3_str* str, const char* zFormat, ...) {
  va_list ap{};
  va_start(ap, zFormat);
  sqlite3_str_vappendf(str, zFormat, ap);
  va_end(ap);
}

void sqlite3_str_reset(sqlite3_str* str) {
  if (str == nullptr || str->is_oom_sentinel) {
    return;
  }
  // Per SQLite 3.54.0 printf.c: sqlite3_str_reset() empties the text while preserving accError.
  str->buffer.clear();
}

int sqlite3_str_errcode(sqlite3_str* str) {  // NOLINT(misc-const-correctness)
  return str == nullptr ? SQLITE_NOMEM : str->err_code;
}

int sqlite3_str_length(sqlite3_str* str) {  // NOLINT(misc-const-correctness)
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK) {
    return 0;
  }
  return static_cast<int>(str->buffer.size());
}

char* sqlite3_str_value(sqlite3_str* str) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || str->buffer.empty()) {
    return nullptr;
  }
  return str->buffer.data();
}

void sqlite3_str_truncate(sqlite3_str* str, int N) {
  if (str == nullptr || str->is_oom_sentinel || str->err_code != SQLITE_OK || N < 0) {
    return;
  }
  if (static_cast<std::size_t>(N) < str->buffer.size()) {
    str->buffer.resize(static_cast<std::size_t>(N));
  }
}

void sqlite3_result_str(sqlite3_context* ctx, sqlite3_str* str, int eOwn) {
  const bool free_str = (eOwn == SQLITE_FINISH);
  if (str == nullptr || str->is_oom_sentinel) {
    if (ctx != nullptr) {
      sqlite3_result_error_nomem(ctx);
    }
    return;
  }
  if (eOwn != SQLITE_COPY && eOwn != SQLITE_XFER && eOwn != SQLITE_FINISH) {
    if (ctx != nullptr) {
      sqlite3_result_error_code(ctx, SQLITE_MISUSE);
    }
    return;
  }
  const int err = str->err_code;
  if (ctx == nullptr) {
    if (free_str) {
      delete str;
    } else if (eOwn == SQLITE_XFER) {
      str->buffer.clear();
    }
    return;
  }
  if (err == SQLITE_NOMEM) {
    sqlite3_result_error_nomem(ctx);
  } else if (err == SQLITE_TOOBIG) {
    sqlite3_result_error_toobig(ctx);
  } else if (err != SQLITE_OK) {
    sqlite3_result_error_code(ctx, err);
  } else {
    sqlite3_result_text(ctx, str->buffer.data(), static_cast<int>(str->buffer.size()),
                        SQLITE_TRANSIENT);  // NOLINT(performance-no-int-to-ptr)
  }
  if (free_str) {
    delete str;
  } else if (eOwn == SQLITE_XFER) {
    str->buffer.clear();
  }
}

int sqlite3_bind_pointer(sqlite3_stmt* stmt, int idx, void* ptr, const char* zPType,
                         void (*xDestroy)(void*)) {
  if (ptr == nullptr) {
    return sqlite3_bind_null(stmt, idx);
  }
  sqlite3* const db = stmt != nullptr ? stmt->db : nullptr;
  const PinnedDbLockGuard lock{db};
  bool destroy_owned = false;
  try {
    sqlite3_value tmp;
    tmp.value = SqlValue::Pointer(ptr, zPType, xDestroy);
    destroy_owned = true;
    return sqlite3_bind_value(stmt, idx, &tmp);
  } catch (const std::bad_alloc&) {
    if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    if (!destroy_owned && xDestroy != nullptr) {
      xDestroy(ptr);
    }
    return SQLITE_NOMEM;
  } catch (const std::length_error&) {
    if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    if (!destroy_owned && xDestroy != nullptr) {
      xDestroy(ptr);
    }
    return SQLITE_NOMEM;
  } catch (...) {
    if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_INTERNAL, "internal error");
    }
    if (!destroy_owned && xDestroy != nullptr) {
      xDestroy(ptr);
    }
    return SQLITE_INTERNAL;
  }
}

void sqlite3_result_pointer(sqlite3_context* ctx, void* ptr, const char* zPType,
                            void (*xDestroy)(void*)) {
  if (ctx == nullptr) {
    if (ptr != nullptr && xDestroy != nullptr) {
      xDestroy(ptr);
    }
    return;
  }
  if (ptr == nullptr) {
    ctx->result = SqlValue{};
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
    return;
  }
  try {
    ctx->result = SqlValue::Pointer(ptr, zPType, xDestroy);
    ctx->error_code = SQLITE_OK;
    ctx->error_message.clear();
  } catch (const std::bad_alloc&) {
    if (xDestroy != nullptr) {
      xDestroy(ptr);
    }
    sqlite3_result_error_nomem(ctx);
  }
}

// NOLINTNEXTLINE(misc-const-correctness)
void* sqlite3_value_pointer(sqlite3_value* val, const char* zPType) {
  if (val == nullptr || zPType == nullptr) {
    return nullptr;
  }
  return val->value.pointer_value(zPType);
}

// NOLINTNEXTLINE(misc-const-correctness)
int SQLITE_CDECL sqlite3_vtab_config(sqlite3* db, int op, ...) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db) || !db->in_vtab_connect) {
    return SQLITE_MISUSE;
  }
  switch (op) {
    case SQLITE_VTAB_CONSTRAINT_SUPPORT: {
      va_list ap{};
      va_start(ap, op);
      static_cast<void>(va_arg(ap, int));
      va_end(ap);
      return SQLITE_OK;
    }
    case SQLITE_VTAB_INNOCUOUS:
    case SQLITE_VTAB_DIRECTONLY:
    case SQLITE_VTAB_USES_ALL_SCHEMAS:
      return SQLITE_OK;
    default:
      return SQLITE_MISUSE;
  }
}

int sqlite3_vtab_nochange(sqlite3_context*) { return 0; }

// NOLINTNEXTLINE(misc-const-correctness)
const char* sqlite3_vtab_collation(sqlite3_index_info* pIdxInfo, int iCons) {
  return ActiveBestIndexConstraintCollation(pIdxInfo, iCons);
}

int sqlite3_vtab_distinct(sqlite3_index_info*) { return 0; }

// NOLINTNEXTLINE(misc-const-correctness)
int sqlite3_vtab_rhs_value(sqlite3_index_info* pIdxInfo, int iCons, sqlite3_value** ppVal) {
  if (ppVal != nullptr) {
    *ppVal = nullptr;
  }
  if (pIdxInfo == nullptr || iCons < 0 || iCons >= pIdxInfo->nConstraint) {
    return SQLITE_MISUSE;
  }
  return SQLITE_NOTFOUND;
}

int sqlite3_vtab_in(sqlite3_index_info*, int, int) { return 0; }

int sqlite3_vtab_in_first(sqlite3_value*, sqlite3_value** ppOut) {
  if (ppOut != nullptr) {
    *ppOut = nullptr;
  }
  return SQLITE_ERROR;
}

int sqlite3_vtab_in_next(sqlite3_value*, sqlite3_value** ppOut) {
  if (ppOut != nullptr) {
    *ppOut = nullptr;
  }
  return SQLITE_DONE;
}

int sqlite3_overload_function(sqlite3* db, const char* zFuncName, int nArg) {
  const DbLockGuard lock{db};
  const WriteSession* const session = GetUsableSession(db);
  if (session == nullptr || zFuncName == nullptr || zFuncName[0] == '\0' || nArg < -1) {
    return SQLITE_MISUSE;
  }
  // Per SQLite 3.54.0 main.c: do not overwrite an already-registered function of matching arity.
  if (session->HasFunction(zFuncName, nArg)) {
    db->SetOk();
    return SQLITE_OK;
  }
  return sqlite3_create_function_v2(db, zFuncName, nArg, SQLITE_UTF8, nullptr,
                                    OverloadPlaceholderFunc, nullptr, nullptr, nullptr);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_strglob(const char* zGlob, const char* zStr) {
  if (zGlob == nullptr || zStr == nullptr) {
    return 1;
  }
  return MatchGlobUtf8Pattern(zGlob, zStr) ? 0 : 1;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_strlike(const char* zGlob, const char* zStr, unsigned int cEsc) {
  if (zGlob == nullptr || zStr == nullptr) {
    return 1;
  }
  const std::optional<std::uint32_t> esc =
      cEsc != 0U ? std::optional<std::uint32_t>{static_cast<std::uint32_t>(cEsc)} : std::nullopt;
  return MatchLikeUtf8Pattern(zGlob, zStr, esc) ? 0 : 1;
}

void SQLITE_CDECL sqlite3_log(int, const char*, ...) {}

// NOLINTNEXTLINE(misc-const-correctness)
void* sqlite3_get_clientdata(sqlite3* db, const char* zName) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db) || zName == nullptr) {
    return nullptr;
  }
  const std::string_view key{zName};
  for (const sqlite3::ClientDataEntry& entry : db->client_data) {
    if (entry.name == key) {
      return entry.data;
    }
  }
  return nullptr;
}

int sqlite3_set_clientdata(sqlite3* db, const char* zName, void* pData, void (*xDestroy)(void*)) {
  const PinnedDbLockGuard lock{db};
  if (!IsUsableDb(db) || zName == nullptr) {
    if (pData != nullptr && xDestroy != nullptr) {
      xDestroy(pData);
    }
    return SQLITE_MISUSE;
  }
  const std::string_view key{zName};
  for (auto it = db->client_data.begin(); it != db->client_data.end(); ++it) {
    if (it->name == key) {
      void* const old_data = it->data;
      void (*const old_destroy)(void*) = it->destructor;
      if (pData == nullptr) {
        db->client_data.erase(it);
      } else {
        it->data = pData;
        it->destructor = xDestroy;
      }
      if (old_destroy != nullptr && old_data != nullptr) {
        old_destroy(old_data);
      }
      return SQLITE_OK;
    }
  }
  if (pData != nullptr) {
    try {
      db->client_data.push_back(sqlite3::ClientDataEntry{
          .name = std::string{key},
          .data = pData,
          .destructor = xDestroy,
      });
    } catch (const std::bad_alloc&) {
      if (xDestroy != nullptr) {
        xDestroy(pData);
      }
      db->SetError(SQLITE_NOMEM, "out of memory");
      return SQLITE_NOMEM;
    } catch (const std::length_error&) {
      if (xDestroy != nullptr) {
        xDestroy(pData);
      }
      db->SetError(SQLITE_NOMEM, "out of memory");
      return SQLITE_NOMEM;
    } catch (...) {
      if (xDestroy != nullptr) {
        xDestroy(pData);
      }
      db->SetError(SQLITE_INTERNAL, "internal error");
      return SQLITE_INTERNAL;
    }
  }
  return SQLITE_OK;
}

int sqlite3_set_errmsg(sqlite3* db, int errcode, const char* zErrMsg) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return SQLITE_MISUSE;
  }
  if (errcode == SQLITE_OK && zErrMsg == nullptr) {
    db->SetOk();
    return SQLITE_OK;
  }
  try {
    std::string msg{zErrMsg != nullptr ? std::string_view{zErrMsg}
                                       : std::string_view{sqlite3_errstr(errcode)}};
    db->last_error_code = errcode;
    db->last_error_offset = -1;
    db->last_error_message_utf16.reset();
    db->last_error_message = std::move(msg);
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
}

}  // extern "C"
