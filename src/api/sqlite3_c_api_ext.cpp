#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sqlite3_c_api_internal.hpp"

struct sqlite3_backup final {
  sqlite3* dest = nullptr;
  std::string dest_name{};
  sqlite3* source = nullptr;
  std::string source_name{};
  std::vector<modern_sqlite::ByteBuffer> staged_pages{};
  std::uint32_t page_size = 4096U;
  std::uint32_t total_pages = 0U;
  std::uint32_t copied_pages = 0U;
  modern_sqlite::WriteSession::DatabaseVersionStamp source_stamp{};
  int remaining = 0;
  int pagecount = 0;
  int last_rc = SQLITE_OK;
  std::string last_error{};
  bool started = false;
  bool finished = false;
};

struct sqlite3_blob final {
  sqlite3* db = nullptr;
  modern_sqlite::WriteSession::BlobHandleState state{};
};

namespace modern_sqlite::c_api_detail {
namespace {

[[nodiscard]] std::int64_t SteadyNowNs() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

class DualDbLockGuard final {
 public:
  DualDbLockGuard(sqlite3* first, sqlite3* second) noexcept {
    if (first == second) {
      first_ = first != nullptr ? first->mutex.get() : nullptr;
    } else if (std::less<const sqlite3*>{}(first, second)) {
      first_ = first != nullptr ? first->mutex.get() : nullptr;
      second_ = second != nullptr ? second->mutex.get() : nullptr;
    } else {
      first_ = second != nullptr ? second->mutex.get() : nullptr;
      second_ = first != nullptr ? first->mutex.get() : nullptr;
    }
    if (first_ != nullptr) {
      first_locked_ = first_->Enter();
    }
    if (second_ != nullptr) {
      second_locked_ = second_->Enter();
    }
  }

  DualDbLockGuard(const DualDbLockGuard&) = delete;
  DualDbLockGuard& operator=(const DualDbLockGuard&) = delete;
  DualDbLockGuard(DualDbLockGuard&&) = delete;
  DualDbLockGuard& operator=(DualDbLockGuard&&) = delete;

  ~DualDbLockGuard() {
    if (second_locked_ && second_ != nullptr) {
      second_->Leave();
    }
    if (first_locked_ && first_ != nullptr) {
      first_->Leave();
    }
  }

 private:
  sqlite3_mutex* first_ = nullptr;
  sqlite3_mutex* second_ = nullptr;
  bool first_locked_ = false;
  bool second_locked_ = false;
};

struct WindowCallbackOwner final {
  sqlite3* db = nullptr;
  void* app = nullptr;
  void (*x_step)(sqlite3_context*, int, sqlite3_value**) = nullptr;
  void (*x_final)(sqlite3_context*) = nullptr;
  void (*x_value)(sqlite3_context*) = nullptr;
  void (*x_inverse)(sqlite3_context*, int, sqlite3_value**) = nullptr;
  void (*x_destroy)(void*) = nullptr;

  WindowCallbackOwner() = default;
  WindowCallbackOwner(const WindowCallbackOwner&) = delete;
  WindowCallbackOwner& operator=(const WindowCallbackOwner&) = delete;
  WindowCallbackOwner(WindowCallbackOwner&&) = delete;
  WindowCallbackOwner& operator=(WindowCallbackOwner&&) = delete;

  ~WindowCallbackOwner() {
    if (x_destroy != nullptr) {
      x_destroy(app);
    }
  }
};

[[nodiscard]] Status InvokeWindowStepOrInverse(
    std::optional<ByteBuffer>& storage, std::span<const SqlValue> args,
    const WindowCallbackOwner* owner, void (*fn)(sqlite3_context*, int, sqlite3_value**)) try {
  if (owner == nullptr || fn == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "invalid window callback owner"));
  }
  sqlite3_context ctx;
  ctx.db = owner->db;
  ctx.user_data = owner->app;
  ctx.agg_storage = &storage;

  WrappedSqlValueArgs wrapped{args};
  fn(&ctx, wrapped.argc(), wrapped.argv());
  if (ctx.error_code != SQLITE_OK) {
    return std::unexpected(ContextErrorToError(ctx));
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Status InvokeWindowStep(std::optional<ByteBuffer>& storage,
                                      const AggregateFunctionContext&,
                                      std::span<const SqlValue> args,
                                      void* user_data) {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const WindowCallbackOwner*>(user_data);
  return InvokeWindowStepOrInverse(storage, args, owner,
                                   owner != nullptr ? owner->x_step : nullptr);
}

[[nodiscard]] Status InvokeWindowInverse(std::optional<ByteBuffer>& storage,
                                         const AggregateFunctionContext&,
                                         std::span<const SqlValue> args,
                                         void* user_data) {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const WindowCallbackOwner*>(user_data);
  return InvokeWindowStepOrInverse(storage, args, owner,
                                   owner != nullptr ? owner->x_inverse : nullptr);
}

[[nodiscard]] Result<SqlValue> InvokeWindowResultCallback(std::optional<ByteBuffer>& storage,
                                                          const WindowCallbackOwner* owner,
                                                          void (*fn)(sqlite3_context*)) try {
  if (owner == nullptr || fn == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "invalid window callback owner"));
  }
  sqlite3_context ctx;
  ctx.db = owner->db;
  ctx.user_data = owner->app;
  ctx.agg_storage = &storage;

  fn(&ctx);
  if (ctx.error_code != SQLITE_OK) {
    return std::unexpected(ContextErrorToError(ctx));
  }
  return std::move(ctx.result);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Result<SqlValue> InvokeWindowFinal(
    std::optional<ByteBuffer>& storage,
    void* user_data) {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const WindowCallbackOwner*>(user_data);
  return InvokeWindowResultCallback(storage, owner, owner != nullptr ? owner->x_final : nullptr);
}

[[nodiscard]] Result<SqlValue> InvokeWindowValue(
    std::optional<ByteBuffer>& storage,
    void* user_data) {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const WindowCallbackOwner*>(user_data);
  return InvokeWindowResultCallback(storage, owner, owner != nullptr ? owner->x_value : nullptr);
}

void UpdateHookTrampoline(void* user_data,  // NOLINT(misc-const-correctness)
                          int operation, const char* db_name, const char* table_name,
                          std::int64_t rowid) noexcept {
  const auto* const db = static_cast<const sqlite3*>(user_data);
  if (db == nullptr || db->update_hook_cb == nullptr) {
    return;
  }
  const auto cb = db->update_hook_cb;
  void* const arg = db->update_hook_arg;
  cb(arg, operation, db_name, table_name, static_cast<sqlite3_int64>(rowid));
}

int WalHookTrampoline(void* user_data, const char* db_name, int page_count) noexcept {
  auto* const db = static_cast<sqlite3*>(user_data);
  if (db == nullptr || db->wal_hook_cb == nullptr) {
    return SQLITE_OK;
  }
  const auto cb = db->wal_hook_cb;
  void* const arg = db->wal_hook_arg;
  return cb(arg, db, db_name, page_count);
}

void WriteEmptySqlitePageOne(unsigned char* dst, std::uint32_t page_size) noexcept {
  std::memset(dst, 0, page_size);
  static constexpr std::array<char, 16> kMagic = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
                                                  'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};
  std::memcpy(dst, kMagic.data(), kMagic.size());
  const std::uint32_t raw_ps = page_size == 65536U ? 1U : page_size;
  dst[16] = static_cast<unsigned char>((raw_ps >> 8U) & 0xFFU);
  dst[17] = static_cast<unsigned char>(raw_ps & 0xFFU);
  dst[18] = 1U;   // File format write version
  dst[19] = 1U;   // File format read version
  dst[20] = 0U;   // Reserved bytes per page
  dst[21] = 64U;  // Maximum embedded payload fraction
  dst[22] = 32U;  // Minimum embedded payload fraction
  dst[23] = 32U;  // Leaf payload fraction
  dst[31] = 1U;   // Database size in pages = 1
  dst[47] = 4U;   // Schema format = 4
  dst[59] = 1U;   // Text encoding = UTF-8
  // Page 1 B-tree leaf table header at byte offset 100.
  dst[100] = 0x0DU;  // Table B-tree leaf page
  dst[105] = static_cast<unsigned char>((page_size >> 8U) & 0xFFU);
  dst[106] = static_cast<unsigned char>(page_size & 0xFFU);
}

void ToggleBoolConfig(bool& field, int arg, int* out) noexcept {
  if (arg >= 0) {
    field = (arg != 0);
  }
  if (out != nullptr) {
    *out = field ? 1 : 0;
  }
}

void InvokeCollationNeededBridge(void* user_data, std::string_view collation_name) {
  auto* const db = static_cast<sqlite3*>(user_data);
  if (db == nullptr) {
    return;
  }
  try {
    if (db->collation_needed_utf8 != nullptr) {
      const auto cb = db->collation_needed_utf8;
      void* const arg = db->collation_needed_arg;
      const std::string name_z{collation_name};
      cb(arg, db, SQLITE_UTF8, name_z.c_str());
    } else if (db->collation_needed_utf16 != nullptr) {
      const auto cb = db->collation_needed_utf16;
      void* const arg = db->collation_needed_arg;
      const std::u16string name_u16 = Utf8ToUtf16(collation_name);
      cb(arg, db, SQLITE_UTF8, name_u16.c_str());
    }
  } catch (const std::bad_alloc&) {
    return;
  }
}

}  // namespace

void EmitTraceStmtStart(sqlite3_stmt& stmt) noexcept {
  const sqlite3* const db = stmt.db;
  if (db == nullptr) {
    return;
  }
  const bool has_v2 = db->trace_callback != nullptr && db->trace_mask != 0U;
  const bool has_legacy_trace = db->legacy_trace_cb != nullptr;
  const bool has_legacy_profile = db->legacy_profile_cb != nullptr;
  if (!has_v2 && !has_legacy_trace && !has_legacy_profile) {
    return;
  }
  stmt.trace_active = true;
  if ((has_v2 && (db->trace_mask & static_cast<unsigned>(SQLITE_TRACE_PROFILE)) != 0U) ||
      has_legacy_profile) {
    stmt.profile_active = true;
    stmt.trace_start_ns = SteadyNowNs();
  } else {
    stmt.profile_active = false;
    stmt.trace_start_ns = 0;
  }
  if (has_legacy_trace) {
    const auto cb = db->legacy_trace_cb;
    void* const arg = db->trace_ctx;
    char* const expanded = sqlite3_expanded_sql(&stmt);
    if (expanded != nullptr) {
      cb(arg, expanded);
      sqlite3_free(expanded);
    } else {
      const char* const sql = sqlite3_sql(&stmt);
      cb(arg, sql != nullptr ? sql : "");
    }
  } else if (has_v2 && (db->trace_mask & static_cast<unsigned>(SQLITE_TRACE_STMT)) != 0U) {
    const auto cb = db->trace_callback;
    void* const ctx = db->trace_ctx;
    const char* const sql = sqlite3_sql(&stmt);
    cb(static_cast<unsigned>(SQLITE_TRACE_STMT), ctx, &stmt,
       const_cast<char*>(sql != nullptr ? sql : ""));
  }
}

void EmitTraceRow(sqlite3_stmt& stmt) noexcept {
  const sqlite3* const db = stmt.db;
  if (db == nullptr || db->trace_callback == nullptr ||
      (db->trace_mask & static_cast<unsigned>(SQLITE_TRACE_ROW)) == 0U) {
    return;
  }
  const auto cb = db->trace_callback;
  void* const ctx = db->trace_ctx;
  cb(static_cast<unsigned>(SQLITE_TRACE_ROW), ctx, &stmt, nullptr);
}

void EmitTraceProfileEnd(sqlite3_stmt& stmt) noexcept {
  stmt.trace_active = false;
  const bool was_profile_active = stmt.profile_active;
  stmt.profile_active = false;
  if (!was_profile_active) {
    return;
  }
  const sqlite3* const db = stmt.db;
  if (db == nullptr) {
    return;
  }
  const bool has_v2_prof = db->trace_callback != nullptr &&
                           (db->trace_mask & static_cast<unsigned>(SQLITE_TRACE_PROFILE)) != 0U;
  const bool has_legacy_prof = db->legacy_profile_cb != nullptr;
  if (!has_v2_prof && !has_legacy_prof) {
    return;
  }
  sqlite3_int64 elapsed_ns =
      std::max<sqlite3_int64>(0, static_cast<sqlite3_int64>(SteadyNowNs() - stmt.trace_start_ns));
  if (has_legacy_prof) {
    const auto cb = db->legacy_profile_cb;
    void* const arg = db->legacy_profile_arg;
    const char* const sql = sqlite3_sql(&stmt);
    cb(arg, sql != nullptr ? sql : "", static_cast<sqlite3_uint64>(elapsed_ns));
  }
  if (has_v2_prof) {
    const auto cb = db->trace_callback;
    void* const ctx = db->trace_ctx;
    cb(static_cast<unsigned>(SQLITE_TRACE_PROFILE), ctx, &stmt, &elapsed_ns);
  }
}

int HandleDbConfigOption(sqlite3& db, WriteSession& session,
                         int op,  // NOLINT(bugprone-easily-swappable-parameters)
                         int arg, int* out) noexcept {
  switch (op) {
    case SQLITE_DBCONFIG_ENABLE_FKEY: {
      bool current = session.foreign_keys();
      if (arg >= 0) {
        current = session.SetForeignKeys(arg != 0);
      }
      if (out != nullptr) {
        *out = current ? 1 : 0;
      }
      return SQLITE_OK;
    }
    case SQLITE_DBCONFIG_ENABLE_TRIGGER:
      ToggleBoolConfig(db.cfg_enable_trigger, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_FTS3_TOKENIZER:
      ToggleBoolConfig(db.cfg_enable_fts3_tokenizer, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION:
      ToggleBoolConfig(db.cfg_enable_load_extension, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE:
      ToggleBoolConfig(db.cfg_no_ckpt_on_close, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_QPSG:
      ToggleBoolConfig(db.cfg_enable_qpsg, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_TRIGGER_EQP:
      ToggleBoolConfig(db.cfg_trigger_eqp, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_RESET_DATABASE:
      ToggleBoolConfig(db.cfg_reset_database, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_DEFENSIVE:
      ToggleBoolConfig(db.cfg_defensive, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_WRITABLE_SCHEMA:
      ToggleBoolConfig(db.cfg_writable_schema, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_LEGACY_ALTER_TABLE:
      ToggleBoolConfig(db.cfg_legacy_alter_table, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_DQS_DML:
      ToggleBoolConfig(db.cfg_dqs_dml, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_DQS_DDL:
      ToggleBoolConfig(db.cfg_dqs_ddl, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_VIEW:
      ToggleBoolConfig(db.cfg_enable_view, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_LEGACY_FILE_FORMAT:
      ToggleBoolConfig(db.cfg_legacy_file_format, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_TRUSTED_SCHEMA:
      ToggleBoolConfig(db.cfg_trusted_schema, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_STMT_SCANSTATUS:
      ToggleBoolConfig(db.cfg_stmt_scanstatus, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_REVERSE_SCANORDER:
      ToggleBoolConfig(db.cfg_reverse_scanorder, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_ATTACH_CREATE:
      ToggleBoolConfig(db.cfg_enable_attach_create, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_ATTACH_WRITE:
      ToggleBoolConfig(db.cfg_enable_attach_write, arg, out);
      return SQLITE_OK;
    case SQLITE_DBCONFIG_ENABLE_COMMENTS:
      ToggleBoolConfig(db.cfg_enable_comments, arg, out);
      return SQLITE_OK;
    default:
      return SQLITE_ERROR;
  }
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

int sqlite3_create_window_function(sqlite3* db, const char* zFunctionName,
                                   int nArg,  // NOLINT(bugprone-easily-swappable-parameters)
                                   int eTextRep, void* pApp,
                                   void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                                   // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                   void (*xFinal)(sqlite3_context*),
                                   void (*xValue)(sqlite3_context*),
                                   void (*xInverse)(sqlite3_context*, int, sqlite3_value**),
                                   void (*xDestroy)(void*)) {
  const PinnedDbLockGuard lock{db};
  bool destroy_owned = false;
  const auto fail = [&](int rc, std::string_view msg) -> int {
    if (!destroy_owned && xDestroy != nullptr) {
      xDestroy(pApp);
    }
    if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(rc, msg);
    }
    return rc;
  };

  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return fail(SQLITE_MISUSE, "invalid database handle");
  }
  const int max_fn_args = session->Limit(WriteSession::LimitId::FunctionArg, -1);
  if (zFunctionName == nullptr || zFunctionName[0] == '\0' || nArg < -1 || nArg > max_fn_args) {
    return fail(SQLITE_MISUSE, "invalid function name or argument count");
  }
  const unsigned int enc = static_cast<unsigned int>(eTextRep) & 0x0FU;
  const unsigned int base_enc = enc & ~static_cast<unsigned int>(SQLITE_UTF16_ALIGNED);
  if (base_enc > static_cast<unsigned int>(SQLITE_ANY)) {
    return fail(SQLITE_MISUSE, "unsupported window function text encoding");
  }

  const bool has_step = xStep != nullptr;
  const bool has_final = xFinal != nullptr;
  const bool has_value = xValue != nullptr;
  const bool has_inverse = xInverse != nullptr;

  const FunctionArity arity =
      nArg < 0 ? FunctionArity::AtLeast(0U) : FunctionArity::Exact(static_cast<std::size_t>(nArg));
  const FunctionDeterminism determinism =
      (static_cast<unsigned int>(eTextRep) & static_cast<unsigned int>(SQLITE_DETERMINISTIC)) != 0U
          ? FunctionDeterminism::Deterministic
          : FunctionDeterminism::NonDeterministic;

  if (!has_step && !has_final && !has_value && !has_inverse) {
    auto removed = session->RemoveFunction(zFunctionName, arity);
    if (xDestroy != nullptr) {
      xDestroy(pApp);
    }
    if (!removed.has_value()) {
      const int rc = MapErrorCode(removed.error().code());
      db->SetError(rc, removed.error().message());
      return rc;
    }
    db->SetOk();
    return SQLITE_OK;
  }

  if (has_step != has_final || has_value != has_inverse || !has_step) {
    return fail(SQLITE_MISUSE, "invalid window function callback combination");
  }

  try {
    std::string fn_name{zFunctionName};
    auto owner = std::make_shared<WindowCallbackOwner>();
    owner->db = db;
    owner->app = pApp;
    owner->x_step = xStep;
    owner->x_final = xFinal;
    owner->x_value = xValue;
    owner->x_inverse = xInverse;
    owner->x_destroy = xDestroy;
    destroy_owned = true;
    const CustomAggregateHooks hooks{
        .step = InvokeWindowStep,
        .finalize = InvokeWindowFinal,
        .value = has_value ? InvokeWindowValue : nullptr,
        .inverse = has_inverse ? InvokeWindowInverse : nullptr,
        .user_data = owner.get(),
    };
    auto st = session->RegisterAggregateFunction(std::move(fn_name), arity, determinism, hooks,
                                                 std::move(owner));
    if (!st.has_value()) {
      const int rc = MapErrorCode(st.error().code());
      db->SetError(rc, st.error().message());
      return rc;
    }
    db->SetOk();
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return fail(SQLITE_NOMEM, "out of memory");
  } catch (const std::length_error&) {
    return fail(SQLITE_NOMEM, "out of memory");
  } catch (...) {
    return fail(SQLITE_INTERNAL, "internal error");
  }
}

void* sqlite3_trace(sqlite3* db, void (*xTrace)(void*, const char*), void* pArg) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return nullptr;
  }
  void* const prev = db->trace_ctx;
  db->trace_mask = 0U;
  db->trace_callback = nullptr;
  db->trace_ctx = pArg;
  db->legacy_trace_cb = xTrace;
  db->legacy_profile_cb = nullptr;
  return prev;
}

void* sqlite3_profile(sqlite3* db, void (*xProfile)(void*, const char*, sqlite3_uint64),
                      void* pArg) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return nullptr;
  }
  void* const prev = db->legacy_profile_arg;
  db->legacy_trace_cb = nullptr;
  db->legacy_profile_cb = xProfile;
  db->legacy_profile_arg = pArg;
  return prev;
}

int sqlite3_trace_v2(sqlite3* db, unsigned uMask, int (*xCallback)(unsigned, void*, void*, void*),
                     void* pCtx) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return SQLITE_MISUSE;
  }
  db->legacy_trace_cb = nullptr;
  db->legacy_profile_cb = nullptr;
  if (uMask == 0U || xCallback == nullptr) {
    db->trace_mask = 0U;
    db->trace_callback = nullptr;
  } else {
    db->trace_mask = uMask;
    db->trace_callback = xCallback;
  }
  db->trace_ctx = pCtx;
  db->SetOk();
  return SQLITE_OK;
}

int sqlite3_collation_needed(sqlite3* db, void* pArg,
                             void (*xCallback)(void*, sqlite3*, int eTextRep, const char*)) {
  const DbLockGuard lock{db};
  WriteSession* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  db->collation_needed_utf8 = xCallback;
  db->collation_needed_utf16 = nullptr;
  db->collation_needed_arg = xCallback != nullptr ? pArg : nullptr;
  session->SetCollationNeededCallback(xCallback != nullptr ? InvokeCollationNeededBridge : nullptr,
                                      xCallback != nullptr ? db : nullptr);
  db->SetOk();
  return SQLITE_OK;
}

int sqlite3_collation_needed16(sqlite3* db, void* pArg,
                               void (*xCallback)(void*, sqlite3*, int eTextRep, const void*)) {
  const DbLockGuard lock{db};
  WriteSession* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  db->collation_needed_utf8 = nullptr;
  db->collation_needed_utf16 = xCallback;
  db->collation_needed_arg = xCallback != nullptr ? pArg : nullptr;
  session->SetCollationNeededCallback(xCallback != nullptr ? InvokeCollationNeededBridge : nullptr,
                                      xCallback != nullptr ? db : nullptr);
  db->SetOk();
  return SQLITE_OK;
}

void sqlite3_progress_handler(sqlite3* db, int nOps, int (*xProgress)(void*), void* pArg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return;
  }
  if (nOps <= 0 || xProgress == nullptr) {
    session->SetProgressHandler(0U, nullptr, nullptr);
  } else {
    session->SetProgressHandler(static_cast<std::uint32_t>(nOps), xProgress, pArg);
  }
}

int sqlite3_set_authorizer(sqlite3* db,
                           int (*xAuth)(void*, int, const char*, const char*, const char*,
                                        const char*),
                           void* pUserData) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  session->SetAuthorizer(xAuth, pUserData);
  db->SetOk();
  return SQLITE_OK;
}

void* sqlite3_commit_hook(sqlite3* db, int (*callback)(void*), void* arg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  void* const prev = db->commit_hook_arg;
  db->commit_hook_arg = callback != nullptr ? arg : nullptr;
  session->SetCommitHook(callback, arg);
  return prev;
}

void* sqlite3_rollback_hook(sqlite3* db, void (*callback)(void*), void* arg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  void* const prev = db->rollback_hook_arg;
  db->rollback_hook_arg = callback != nullptr ? arg : nullptr;
  session->SetRollbackHook(callback, arg);
  return prev;
}

void* sqlite3_update_hook(sqlite3* db,
                          void (*callback)(void*, int, const char*, const char*, sqlite3_int64),
                          void* arg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  void* const prev = db->update_hook_arg;
  db->update_hook_cb = callback;
  db->update_hook_arg = callback != nullptr ? arg : nullptr;
  if (callback != nullptr) {
    session->SetUpdateHook(UpdateHookTrampoline, db);
  } else {
    session->SetUpdateHook(nullptr, nullptr);
  }
  return prev;
}

void* sqlite3_wal_hook(sqlite3* db, int (*callback)(void*, sqlite3*, const char*, int), void* arg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  void* const prev = db->wal_hook_arg;
  db->wal_hook_cb = callback;
  db->wal_hook_arg = callback != nullptr ? arg : nullptr;
  if (callback != nullptr) {
    session->SetWalHook(WalHookTrampoline, db);
  } else {
    session->SetWalHook(nullptr, nullptr);
  }
  return prev;
}

int sqlite3_limit(sqlite3* db, int id,
                  int newVal) {  // NOLINT(bugprone-easily-swappable-parameters)
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return -1;
  }
  return session->Limit(static_cast<WriteSession::LimitId>(id), newVal);
}

sqlite3_backup* sqlite3_backup_init(sqlite3* pDest, const char* zDestName, sqlite3* pSource,
                                    const char* zSourceName) {
  const DualDbLockGuard lock{pDest, pSource};
  const auto* const dest_session = GetUsableSession(pDest);
  const auto* const src_session = GetUsableSession(pSource);
  if (dest_session == nullptr || src_session == nullptr) {
    if (pDest != nullptr && !pDest->zombie.load(std::memory_order_acquire)) {
      pDest->SetError(SQLITE_MISUSE, "invalid database handle");
    }
    return nullptr;
  }
  const std::string_view dest_schema =
      (zDestName != nullptr && zDestName[0] != '\0') ? std::string_view{zDestName} : "main";
  const std::string_view src_schema =
      (zSourceName != nullptr && zSourceName[0] != '\0') ? std::string_view{zSourceName} : "main";
  if (pDest == pSource && AsciiCaseInsensitiveEqual(dest_schema, src_schema)) {
    pDest->SetError(SQLITE_ERROR, "source and destination must be distinct");
    return nullptr;
  }
  try {
    if (!dest_session->HasSchema(dest_schema)) {
      pDest->SetError(SQLITE_ERROR, "unknown database " + std::string{dest_schema});
      return nullptr;
    }
    if (!src_session->HasSchema(src_schema)) {
      pDest->SetError(SQLITE_ERROR, "unknown database " + std::string{src_schema});
      return nullptr;
    }
    auto handle = std::make_unique<sqlite3_backup>();
    handle->dest = pDest;
    handle->dest_name = std::string{dest_schema};
    handle->source = pSource;
    handle->source_name = std::string{src_schema};
    // Reserve tracking slots on both connections before mutating either so OOM cannot leak.
    pDest->backups.reserve(pDest->backups.size() + 1U);
    if (pSource != pDest) {
      pSource->backups.reserve(pSource->backups.size() + 1U);
    }
    sqlite3_backup* const raw = handle.release();
    pDest->backups.push_back(raw);
    if (pSource != pDest) {
      pSource->backups.push_back(raw);
    }
    pDest->SetOk();
    return raw;
  } catch (const std::bad_alloc&) {
    pDest->SetError(SQLITE_NOMEM, "out of memory");
    return nullptr;
  }
}

int sqlite3_backup_step(sqlite3_backup* p, int nPage) {
  if (p == nullptr || p->dest == nullptr || p->source == nullptr) {
    return SQLITE_MISUSE;
  }
  const DualDbLockGuard lock{p->dest, p->source};
  auto* const dest_session = GetUsableSession(p->dest);
  auto* const src_session = GetUsableSession(p->source);
  try {
    if (dest_session == nullptr || src_session == nullptr) {
      p->last_rc = SQLITE_MISUSE;
      p->last_error = "database handle closed during backup";
      return SQLITE_MISUSE;
    }
    if (p->finished) {
      return SQLITE_DONE;
    }
    if (dest_session->SchemaReadOnly(p->dest_name) > 0) {
      p->last_rc = SQLITE_READONLY;
      p->last_error = "attempt to write a readonly database";
      return SQLITE_READONLY;
    }
    if (!dest_session->autocommit()) {
      p->last_rc = SQLITE_ERROR;
      p->last_error = "backup destination has an open transaction";
      return SQLITE_ERROR;
    }

    const auto reset_from_geometry = [&]() -> int {
      auto geom = src_session->DatabasePageGeometry(p->source_name);
      if (!geom.has_value()) {
        p->last_rc = MapErrorCode(geom.error().code());
        p->last_error = std::string{geom.error().message()};
        return p->last_rc;
      }
      // Capture source_stamp AFTER DatabasePageGeometry() so pager->data_version() reflects the
      // refreshed read snapshot rather than a stale pre-read value.
      const WriteSession::DatabaseVersionStamp fresh_stamp =
          src_session->DatabaseChangeStamp(p->source_name);
      p->page_size = geom->first;
      p->total_pages = geom->second;
      p->copied_pages = 0U;
      p->remaining = static_cast<int>(p->total_pages);
      p->pagecount = static_cast<int>(p->total_pages);
      p->source_stamp = fresh_stamp;
      p->staged_pages.clear();
      p->staged_pages.reserve(p->total_pages);
      p->started = true;
      return SQLITE_OK;
    };

    if (!p->started || src_session->DatabaseChangeStamp(p->source_name) != p->source_stamp) {
      if (const int rc = reset_from_geometry(); rc != SQLITE_OK) {
        return rc;
      }
    }

    if (nPage == 0) {
      p->last_rc = SQLITE_OK;
      return SQLITE_OK;
    }

    constexpr int kMaxConcurrentRestartAttempts = 8;
    for (int attempt = 0; attempt < kMaxConcurrentRestartAttempts; ++attempt) {
      if (p->total_pages == 0U) {
        auto applied = dest_session->ReplaceDatabaseFromPages(p->dest_name, {}, p->page_size);
        if (!applied.has_value()) {
          p->last_rc = MapErrorCode(applied.error().code());
          p->last_error = std::string{applied.error().message()};
          return p->last_rc;
        }
        p->remaining = 0;
        p->pagecount = 0;
        p->staged_pages.clear();
        p->staged_pages.shrink_to_fit();
        p->finished = true;
        p->last_rc = SQLITE_DONE;
        return SQLITE_DONE;
      }

      const std::uint32_t left = p->total_pages - p->copied_pages;
      const std::uint32_t batch =
          (nPage < 0) ? left : std::min<std::uint32_t>(left, static_cast<std::uint32_t>(nPage));
      bool source_changed = false;
      for (std::uint32_t i = 0U; i < batch; ++i) {
        const std::uint32_t page_no = p->copied_pages + 1U;
        auto page = src_session->ReadDatabasePage(p->source_name, page_no);
        if (!page.has_value()) {
          if (src_session->DatabaseChangeStamp(p->source_name) != p->source_stamp) {
            source_changed = true;
            break;
          }
          p->last_rc = MapErrorCode(page.error().code());
          p->last_error = std::string{page.error().message()};
          return p->last_rc;
        }
        if (src_session->DatabaseChangeStamp(p->source_name) != p->source_stamp) {
          // Source changed mid-backup (e.g. external connection committed to disk); discard
          // staged pages and restart from page 1 so we never commit mixed-version pages.
          source_changed = true;
          break;
        }
        p->staged_pages.push_back(std::move(*page));
        ++p->copied_pages;
      }
      if (source_changed) {
        if (const int rc = reset_from_geometry(); rc != SQLITE_OK) {
          return rc;
        }
        if (nPage > 0) {
          p->last_rc = SQLITE_OK;
          return SQLITE_OK;
        }
        continue;
      }

      p->remaining = static_cast<int>(p->total_pages - p->copied_pages);
      p->pagecount = static_cast<int>(p->total_pages);
      if (p->remaining > 0) {
        p->last_rc = SQLITE_OK;
        return SQLITE_OK;
      }

      std::vector<ByteView> page_views;
      page_views.reserve(p->staged_pages.size());
      for (const ByteBuffer& buf : p->staged_pages) {
        page_views.push_back(buf.view());
      }
      auto applied = dest_session->ReplaceDatabaseFromPages(p->dest_name, page_views, p->page_size);
      if (!applied.has_value()) {
        p->last_rc = MapErrorCode(applied.error().code());
        p->last_error = std::string{applied.error().message()};
        return p->last_rc;
      }
      p->staged_pages.clear();
      p->staged_pages.shrink_to_fit();
      p->finished = true;
      p->last_rc = SQLITE_DONE;
      return SQLITE_DONE;
    }
    p->last_rc = SQLITE_BUSY;
    p->last_error = "source database modified repeatedly during backup";
    return SQLITE_BUSY;
  } catch (const std::bad_alloc&) {
    p->last_rc = SQLITE_NOMEM;
    p->last_error.clear();
    return SQLITE_NOMEM;
  }
}

int sqlite3_backup_finish(sqlite3_backup* p) {  // NOLINT(misc-const-correctness)
  if (p == nullptr) {
    return SQLITE_OK;
  }
  const int rc = (p->last_rc == SQLITE_DONE) ? SQLITE_OK : p->last_rc;
  sqlite3* const dest = p->dest;
  sqlite3* const source = p->source;
  bool destroy_dest = false;
  bool destroy_source = false;
  {
    const DualDbLockGuard lock{dest, source};
    if (dest != nullptr) {
      std::erase(dest->backups, p);
      if (!dest->zombie.load(std::memory_order_acquire)) {
        if (rc == SQLITE_OK) {
          dest->SetOk();
        } else {
          dest->SetError(rc, p->last_error.empty() ? std::string_view{sqlite3_errstr(rc)}
                                                   : std::string_view{p->last_error});
        }
      }
      destroy_dest = ShouldDestroyZombieDb(dest);
      if (destroy_dest) {
        dest->destroying = true;
      }
    }
    if (source != nullptr && source != dest) {
      std::erase(source->backups, p);
      destroy_source = ShouldDestroyZombieDb(source);
      if (destroy_source) {
        source->destroying = true;
      }
    }
  }
  delete p;
  if (destroy_dest) {
    delete dest;
  }
  if (destroy_source) {
    delete source;
  }
  return rc;
}

int sqlite3_backup_remaining(sqlite3_backup* p) {  // NOLINT(misc-const-correctness)
  return p != nullptr ? p->remaining : 0;
}

int sqlite3_backup_pagecount(sqlite3_backup* p) {  // NOLINT(misc-const-correctness)
  return p != nullptr ? p->pagecount : 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_blob_open(sqlite3* db, const char* zDb, const char* zTable, const char* zColumn,
                      sqlite3_int64 iRow, int flags, sqlite3_blob** ppBlob) {
  if (ppBlob != nullptr) {
    *ppBlob = nullptr;
  }
  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    auto* const session = GetUsableSession(db);
    if (session == nullptr || zTable == nullptr || zColumn == nullptr || ppBlob == nullptr) {
      if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_MISUSE, "invalid arguments to sqlite3_blob_open");
      }
      return SQLITE_MISUSE;
    }
    const std::string_view schema =
        (zDb != nullptr && zDb[0] != '\0') ? std::string_view{zDb} : "main";
    auto opened = session->OpenBlob(schema, zTable, zColumn, iRow, flags != 0);
    if (!opened.has_value()) {
      const int rc = MapErrorCode(opened.error().code());
      db->SetError(rc, opened.error().message());
      return rc;
    }
    auto handle = std::make_unique<sqlite3_blob>();
    handle->db = db;
    handle->state = std::move(*opened);
    db->blobs.reserve(db->blobs.size() + 1U);
    sqlite3_blob* const raw = handle.release();
    db->blobs.push_back(raw);
    *ppBlob = raw;
    db->SetOk();
    return SQLITE_OK;
  });
}

int sqlite3_blob_reopen(sqlite3_blob* pBlob, sqlite3_int64 iRow) {
  if (pBlob == nullptr || pBlob->db == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pBlob->db};
  auto* const session = GetUsableSession(pBlob->db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  auto st = session->ReopenBlob(pBlob->state, iRow);
  if (!st.has_value()) {
    const int rc = MapErrorCode(st.error().code());
    pBlob->db->SetError(rc, st.error().message());
    return rc;
  }
  pBlob->db->SetOk();
  return SQLITE_OK;
}

int sqlite3_blob_close(sqlite3_blob* pBlob) {  // NOLINT(misc-const-correctness)
  if (pBlob == nullptr) {
    return SQLITE_OK;
  }
  sqlite3* const db = pBlob->db;
  bool destroy_db = false;
  if (db != nullptr) {
    const DbLockGuard lock{db};
    std::erase(db->blobs, pBlob);
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetOk();
    }
    destroy_db = ShouldDestroyZombieDb(db);
    if (destroy_db) {
      db->destroying = true;
    }
  }
  delete pBlob;
  if (destroy_db) {
    delete db;
  }
  return SQLITE_OK;
}

int sqlite3_blob_bytes(sqlite3_blob* pBlob) {  // NOLINT(misc-const-correctness)
  if (pBlob == nullptr || pBlob->db == nullptr) {
    return 0;
  }
  const DbLockGuard lock{pBlob->db};
  const auto* const session = GetUsableSession(pBlob->db);
  if (session == nullptr || !session->IsBlobValid(pBlob->state)) {
    pBlob->state.expired = true;
    return 0;
  }
  return static_cast<int>(pBlob->state.data.size().value());
}

int sqlite3_blob_read(sqlite3_blob* pBlob, void* Z,
                      int N,  // NOLINT(bugprone-easily-swappable-parameters)
                      int iOffset) {
  if (pBlob == nullptr || pBlob->db == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pBlob->db};
  auto* const session = GetUsableSession(pBlob->db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  if (N < 0 || iOffset < 0 || (N > 0 && Z == nullptr)) {
    pBlob->db->SetError(SQLITE_ERROR, "invalid offset or length");
    return SQLITE_ERROR;
  }
  auto st =
      session->ReadBlob(pBlob->state, static_cast<std::size_t>(iOffset),
                        MutableByteView{static_cast<std::byte*>(Z), static_cast<std::size_t>(N)});
  if (!st.has_value()) {
    const int rc = MapErrorCode(st.error().code());
    pBlob->db->SetError(rc, st.error().message());
    return rc;
  }
  pBlob->db->SetOk();
  return SQLITE_OK;
}

int sqlite3_blob_write(sqlite3_blob* pBlob, const void* z,
                       int n,  // NOLINT(bugprone-easily-swappable-parameters)
                       int iOffset) {
  if (pBlob == nullptr || pBlob->db == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pBlob->db};
  auto* const session = GetUsableSession(pBlob->db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  if (n < 0 || iOffset < 0 || (n > 0 && z == nullptr)) {
    pBlob->db->SetError(SQLITE_ERROR, "invalid offset or length");
    return SQLITE_ERROR;
  }
  auto st =
      session->WriteBlob(pBlob->state, static_cast<std::size_t>(iOffset),
                         ByteView{static_cast<const std::byte*>(z), static_cast<std::size_t>(n)});
  if (!st.has_value()) {
    const int rc = MapErrorCode(st.error().code());
    pBlob->db->SetError(rc, st.error().message());
    return rc;
  }
  pBlob->db->SetOk();
  return SQLITE_OK;
}

unsigned char* sqlite3_serialize(sqlite3* db, const char* zSchema, sqlite3_int64* piSize,
                                 unsigned int mFlags) {
  if (piSize != nullptr) {
    *piSize = 0;
  }
  const PinnedDbLockGuard lock{db};
  return RunCAbiValue<unsigned char*>(db, nullptr, [&]() -> unsigned char* {
    auto* const session = GetUsableSession(db);
    if (session == nullptr) {
      return nullptr;
    }
    if ((mFlags & static_cast<unsigned int>(SQLITE_SERIALIZE_NOCOPY)) != 0U) {
      // Non-contiguous backing store: SQLite returns NULL with *piSize = 0 under NOCOPY.
      return nullptr;
    }
    const std::string_view schema =
        (zSchema != nullptr && zSchema[0] != '\0') ? std::string_view{zSchema} : "main";
    auto image = session->SerializeDatabase(schema);
    if (!image.has_value()) {
      const int rc = MapErrorCode(image.error().code());
      db->SetError(rc, image.error().message());
      return nullptr;
    }
    if (image->page_count == 0U || image->bytes.empty()) {
      const std::uint32_t ps = image->page_size >= 512U ? image->page_size : 4096U;
      auto* const raw = static_cast<unsigned char*>(sqlite3_malloc64(ps));
      if (raw == nullptr) {
        db->SetError(SQLITE_NOMEM, "out of memory");
        return nullptr;
      }
      WriteEmptySqlitePageOne(raw, ps);
      if (piSize != nullptr) {
        *piSize = static_cast<sqlite3_int64>(ps);
      }
      db->SetOk();
      return raw;
    }
    const std::size_t sz = image->bytes.size().value();
    auto* const raw = static_cast<unsigned char*>(sqlite3_malloc64(sz));
    if (raw == nullptr) {
      db->SetError(SQLITE_NOMEM, "out of memory");
      return nullptr;
    }
    std::memcpy(raw, image->bytes.view().data(), sz);
    if (piSize != nullptr) {
      *piSize = static_cast<sqlite3_int64>(sz);
    }
    db->SetOk();
    return raw;
  });
}

int sqlite3_deserialize(sqlite3* db, const char* zSchema, unsigned char* pData,
                        sqlite3_int64 szDb,  // NOLINT(bugprone-easily-swappable-parameters)
                        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                        sqlite3_int64 szBuf, unsigned mFlags) {
  const bool free_on_close = (mFlags & static_cast<unsigned>(SQLITE_DESERIALIZE_FREEONCLOSE)) != 0U;
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  const PinnedDbLockGuard lock{db};
  struct OwnedInputBufGuard final {
    sqlite3* db_ptr = nullptr;
    unsigned char* buf = nullptr;
    bool armed = false;
    OwnedInputBufGuard(sqlite3* d, unsigned char* b, bool a) noexcept
        : db_ptr(d), buf(b), armed(a) {}
    ~OwnedInputBufGuard() noexcept {
      if (armed && buf != nullptr) {
        if (db_ptr != nullptr && db_ptr->deserialized_owned_buf == buf) {
          db_ptr->deserialized_owned_buf = nullptr;
        }
        sqlite3_free(buf);
      }
    }
    OwnedInputBufGuard(const OwnedInputBufGuard&) = delete;
    OwnedInputBufGuard& operator=(const OwnedInputBufGuard&) = delete;
  };
  OwnedInputBufGuard input_guard{db, pData, free_on_close && pData != nullptr};
  return RunCAbiRc(db, [&]() -> int {
    auto* const session = GetUsableSession(db);
    if (session == nullptr) {
      return SQLITE_MISUSE;
    }
    if (szDb < 0 || szBuf < 0 || szDb > szBuf || (szDb > 0 && pData == nullptr) ||
        std::cmp_greater(szDb, (std::numeric_limits<std::size_t>::max)())) {
      db->SetError(SQLITE_ERROR, "invalid deserialize buffer size");
      return SQLITE_ERROR;
    }
    const std::string_view schema =
        (zSchema != nullptr && zSchema[0] != '\0') ? std::string_view{zSchema} : "main";
    const bool read_only = (mFlags & static_cast<unsigned>(SQLITE_DESERIALIZE_READONLY)) != 0U;
    const bool resizeable = (mFlags & static_cast<unsigned>(SQLITE_DESERIALIZE_RESIZEABLE)) != 0U;
    const std::optional<std::uint64_t> max_bytes =
        (!read_only && !resizeable)
            ? std::optional<std::uint64_t>{static_cast<std::uint64_t>(szBuf)}
            : std::nullopt;
    const ByteView view = szDb > 0 ? ByteView{reinterpret_cast<const std::byte*>(pData),
                                              static_cast<std::size_t>(szDb)}
                                   : ByteView{};
    auto st = session->DeserializeDatabase(schema, view, read_only, max_bytes);
    if (!st.has_value()) {
      const int rc = MapErrorCode(st.error().code());
      db->SetError(rc, st.error().message());
      return rc;
    }
    input_guard.armed = false;
    if (db->deserialized_owned_buf != nullptr && db->deserialized_owned_buf != pData) {
      sqlite3_free(db->deserialized_owned_buf);
      db->deserialized_owned_buf = nullptr;
    }
    if (free_on_close && pData != nullptr) {
      // Retain ownership until replacement sqlite3_deserialize() or sqlite3_close() so caller
      // inspection before close and sqlite3_memory_used() tracking match SQLite's FREEONCLOSE
      // contract.
      db->deserialized_owned_buf = pData;
    }
    if (!db->uri_filename_buf.empty()) {
      UnregisterUriFilename(db->uri_filename_buf.c_str());
      db->uri_filename_buf.clear();
    }
    db->custom_main_file.reset();
    db->filename.clear();
    db->SetOk();
    return SQLITE_OK;
  });
}

int sqlite3_enable_load_extension(sqlite3* db, int onoff) {
  const DbLockGuard lock{db};
  if (!IsUsableDb(db)) {
    return SQLITE_MISUSE;
  }
  db->cfg_enable_load_extension = (onoff != 0);
  db->SetOk();
  return SQLITE_OK;
}

int sqlite3_sleep(int ms) {
  if (ms <= 0) {
    return 0;
  }
  try {
    std::this_thread::sleep_for(std::chrono::milliseconds{ms});
  } catch (...) {
    return 0;
  }
  return ms;
}

int sqlite3_open16(const void* filename, sqlite3** ppDb) {
  if (ppDb == nullptr) {
    return SQLITE_MISUSE;
  }
  const int flags = static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                     static_cast<unsigned int>(SQLITE_OPEN_CREATE));
  if (filename == nullptr) {
    return sqlite3_open_v2(nullptr, ppDb, flags, nullptr);
  }
  try {
    const std::size_t raw_len = MeasureUtf16Bytes(filename, -1);
    const std::string utf8 = Utf16ToUtf8(
        std::span<const std::byte>{reinterpret_cast<const std::byte*>(filename), raw_len},
        Utf16ByteOrder::Native);
    return sqlite3_open_v2(utf8.c_str(), ppDb, flags, nullptr);
  } catch (const std::bad_alloc&) {
    *ppDb = nullptr;
    return SQLITE_NOMEM;
  }
}

const void* sqlite3_errmsg16(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return static_cast<const void*>(u"out of memory");
  }
  const DbLockGuard lock{db};
  if (!db->last_error_message_utf16.has_value()) {
    try {
      const std::string_view utf8 = db->last_error_message.empty()
                                        ? std::string_view{sqlite3_errstr(db->last_error_code)}
                                        : std::string_view{db->last_error_message};
      db->last_error_message_utf16.emplace(Utf8ToUtf16(utf8, Utf16ByteOrder::Native));
    } catch (...) {
      return static_cast<const void*>(u"out of memory");
    }
  }
  return static_cast<const void*>(db->last_error_message_utf16->c_str());
}

int sqlite3_prepare16(sqlite3* db, const void* zSql, int nByte, sqlite3_stmt** ppStmt,
                      const void** pzTail) {
  return sqlite3_prepare16_v3(db, zSql, nByte, 0U, ppStmt, pzTail);
}

int sqlite3_prepare16_v2(sqlite3* db, const void* zSql, int nByte, sqlite3_stmt** ppStmt,
                         const void** pzTail) {
  return sqlite3_prepare16_v3(db, zSql, nByte, 0U, ppStmt, pzTail);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_prepare16_v3(sqlite3* db, const void* zSql, int nByte, unsigned int prepFlags,
                         sqlite3_stmt** ppStmt, const void** pzTail) {
  if (ppStmt != nullptr) {
    *ppStmt = nullptr;
  }
  if (pzTail != nullptr) {
    *pzTail = nullptr;
  }
  if (db == nullptr || ppStmt == nullptr) {
    return SQLITE_MISUSE;
  }
  if (zSql == nullptr) {
    return sqlite3_prepare_v3(db, nullptr, 0, prepFlags, ppStmt, nullptr);
  }
  try {
    const auto* const bytes = static_cast<const unsigned char*>(zSql);
    std::size_t sql_bytes = 0U;
    if (nByte < 0) {
      sql_bytes = MeasureUtf16Bytes(zSql, -1);
    } else {
      const std::size_t limit = static_cast<std::size_t>(nByte) & ~std::size_t{1U};
      while (sql_bytes + 2U <= limit && (bytes[sql_bytes] != 0U || bytes[sql_bytes + 1U] != 0U)) {
        sql_bytes += 2U;
      }
    }
    std::size_t bom_bytes = 0U;
    const std::string utf8 =
        Utf16ToUtf8(std::span<const std::byte>{reinterpret_cast<const std::byte*>(zSql), sql_bytes},
                    Utf16ByteOrder::Native, &bom_bytes);
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
      const DbLockGuard lock{db};
      if (!db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_TOOBIG, "statement too long");
      }
      return SQLITE_TOOBIG;
    }
    const char* utf8_tail = nullptr;
    const int rc = sqlite3_prepare_v3(db, utf8.c_str(), static_cast<int>(utf8.size()), prepFlags,
                                      ppStmt, pzTail != nullptr ? &utf8_tail : nullptr);
    if (pzTail != nullptr && utf8_tail != nullptr) {
      const auto consumed_utf8 = static_cast<std::size_t>(utf8_tail - utf8.c_str());
      const std::size_t consumed_utf16 = bom_bytes + Utf16BytesForUtf8Prefix(utf8, consumed_utf8);
      *pzTail = static_cast<const void*>(bytes + std::min(consumed_utf16, sql_bytes));
    }
    return rc;
  } catch (const std::bad_alloc&) {
    const DbLockGuard lock{db};
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return SQLITE_NOMEM;
  }
}

int sqlite3_bind_text16(sqlite3_stmt* pStmt, int idx, const void* value, int nByte,
                        sqlite3_destructor_type destructor) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  if (value == nullptr) {
    return sqlite3_bind_null(pStmt, idx);
  }
  const std::size_t len = MeasureUtf16Bytes(value, nByte);
  return sqlite3_bind_text64(pStmt, idx, static_cast<const char*>(value),
                             static_cast<sqlite3_uint64>(len), destructor, SQLITE_UTF16);
}

const void* sqlite3_column_name16(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  try {
    RefreshColumnMetadata(*pStmt);
    const auto col = static_cast<std::size_t>(iCol);
    if (col >= pStmt->column_names.size()) {
      return nullptr;
    }
    if (pStmt->column_names_utf16.size() != pStmt->column_names.size()) {
      pStmt->column_names_utf16.resize(pStmt->column_names.size());
    }
    auto& slot = pStmt->column_names_utf16[col];
    if (!slot.has_value()) {
      slot.emplace(Utf8ToUtf16(pStmt->column_names[col], Utf16ByteOrder::Native));
    }
    return static_cast<const void*>(slot->c_str());
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
}

const void* sqlite3_column_decltype16(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  try {
    RefreshColumnMetadata(*pStmt);
    const auto col = static_cast<std::size_t>(iCol);
    if (col >= pStmt->column_decltypes.size()) {
      return nullptr;
    }
    const auto& decl = pStmt->column_decltypes[col];
    if (!decl.has_value()) {
      return nullptr;
    }
    if (pStmt->column_decltypes_utf16.size() != pStmt->column_decltypes.size()) {
      pStmt->column_decltypes_utf16.resize(pStmt->column_decltypes.size());
    }
    auto& slot = pStmt->column_decltypes_utf16[col];
    if (!slot.has_value()) {
      slot.emplace(Utf8ToUtf16(*decl, Utf16ByteOrder::Native));
    }
    return static_cast<const void*>(slot->c_str());
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
}

int sqlite3_column_bytes16(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row) {
    return 0;
  }
  try {
    EnsureRowValues(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return 0;
  }
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->column_values.size()) {
    return 0;
  }
  const sqlite3_value& val = pStmt->column_values[col];
  const int bytes = ValueBytes16(val);
  if (bytes == 0 && val.value.type() != SqlValueType::Null &&
      val.value.type() != SqlValueType::Blob && !val.cached_utf16_native.has_value() &&
      !val.cached_utf16_le.has_value() && !val.cached_utf16_be.has_value() &&
      pStmt->db != nullptr) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return bytes;
}

const void* sqlite3_column_text16(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row) {
    return nullptr;
  }
  try {
    EnsureRowValues(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->column_values.size()) {
    return nullptr;
  }
  const sqlite3_value& val = pStmt->column_values[col];
  const void* const txt = ValueAsText16(val, Utf16ByteOrder::Native);
  if (txt == nullptr && val.value.type() != SqlValueType::Null && pStmt->db != nullptr) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return txt;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_create_function16(sqlite3* db, const void* zFunctionName, int nArg, int eTextRep,
                              void* pApp, void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                              void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                              void (*xFinal)(sqlite3_context*)) {
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  if (zFunctionName == nullptr) {
    return sqlite3_create_function_v2(db, nullptr, nArg, eTextRep, pApp, xFunc, xStep, xFinal,
                                      nullptr);
  }
  try {
    const std::size_t raw_len = MeasureUtf16Bytes(zFunctionName, -1);
    const std::string utf8 = Utf16ToUtf8(
        std::span<const std::byte>{reinterpret_cast<const std::byte*>(zFunctionName), raw_len},
        Utf16ByteOrder::Native);
    return sqlite3_create_function_v2(db, utf8.c_str(), nArg, eTextRep, pApp, xFunc, xStep, xFinal,
                                      nullptr);
  } catch (const std::bad_alloc&) {
    const DbLockGuard lock{db};
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return SQLITE_NOMEM;
  }
}

int sqlite3_create_collation16(sqlite3* db, const void* zName, int eTextRep, void* pArg,
                               int (*xCompare)(void*, int, const void*, int, const void*)) {
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  if (zName == nullptr) {
    return sqlite3_create_collation_v2(db, nullptr, eTextRep, pArg, xCompare, nullptr);
  }
  try {
    const std::size_t raw_len = MeasureUtf16Bytes(zName, -1);
    const std::string utf8 =
        Utf16ToUtf8(std::span<const std::byte>{reinterpret_cast<const std::byte*>(zName), raw_len},
                    Utf16ByteOrder::Native);
    return sqlite3_create_collation_v2(db, utf8.c_str(), eTextRep, pArg, xCompare, nullptr);
  } catch (const std::bad_alloc&) {
    const DbLockGuard lock{db};
    if (!db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return SQLITE_NOMEM;
  }
}

}  // extern "C"
