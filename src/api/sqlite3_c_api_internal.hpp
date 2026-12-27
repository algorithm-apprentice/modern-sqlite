#ifndef MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::c_api_detail {
void UnregisterUriFilename(const char* ptr) noexcept;

struct CAbiMainFileSlot {
  std::recursive_mutex mutex{};
  sqlite3_file* file = nullptr;
};
}  // namespace modern_sqlite::c_api_detail

struct sqlite3_mutex final {
  static constexpr std::uint64_t kWaiterBit = std::uint64_t{1} << 63U;

  // Lower 63 bits hold the owning thread's non-zero tag (0 when unlocked); bit 63 indicates
  // contended threads waiting on `wait_cv`.
  std::atomic<std::uint64_t> owner_tag{0U};
  std::uint32_t depth = 0U;
  bool recursive = true;
  bool is_static = false;
  std::mutex wait_mutex{};
  std::condition_variable wait_cv{};
  std::uint32_t waiters = 0U;

  sqlite3_mutex() = default;
  sqlite3_mutex(bool is_recursive, bool static_owned)
      : recursive(is_recursive), is_static(static_owned) {}
  sqlite3_mutex(const sqlite3_mutex&) = delete;
  sqlite3_mutex& operator=(const sqlite3_mutex&) = delete;
  sqlite3_mutex(sqlite3_mutex&&) = delete;
  sqlite3_mutex& operator=(sqlite3_mutex&&) = delete;

  [[nodiscard]] static std::uint64_t AllocThreadTag() noexcept;

  [[nodiscard]] static std::uint64_t CurrentThreadTag() noexcept {
    thread_local std::uint64_t tag = 0U;
    if (tag == 0U) [[unlikely]] {
      tag = AllocThreadTag();
    }
    return tag;
  }

  [[nodiscard]] bool EnterContended(std::uint64_t self) noexcept;
  void LeaveContended() noexcept;

  [[nodiscard]] bool Enter() noexcept {
    const std::uint64_t self = CurrentThreadTag();
    std::uint64_t expected = 0U;
    if (owner_tag.compare_exchange_strong(expected, self, std::memory_order_acquire,
                                          std::memory_order_relaxed)) [[likely]] {
      depth = 1U;
      return true;
    }
    if ((expected & ~kWaiterBit) == self) {
      ++depth;
      return true;
    }
    return EnterContended(self);
  }

  [[nodiscard]] bool TryEnter() noexcept {
    const std::uint64_t self = CurrentThreadTag();
    std::uint64_t expected = 0U;
    if (owner_tag.compare_exchange_strong(expected, self, std::memory_order_acquire,
                                          std::memory_order_relaxed)) [[likely]] {
      depth = 1U;
      return true;
    }
    if ((expected & ~kWaiterBit) == self) {
      if (!recursive) {
        return false;
      }
      ++depth;
      return true;
    }
    return false;
  }

  // Precondition: current thread holds the mutex (`depth >= 1U`) and no user callback could have
  // performed an unbalanced `sqlite3_mutex_leave()` on this mutex.
  void LeaveHeld() noexcept { LeaveHeldWithTag(CurrentThreadTag()); }

  void Leave() noexcept {
    const std::uint64_t self = CurrentThreadTag();
    if ((owner_tag.load(std::memory_order_acquire) & ~kWaiterBit) != self) {
      return;
    }
    LeaveHeldWithTag(self);
  }

  [[nodiscard]] bool HeldByCurrentThread() const noexcept {
    return (owner_tag.load(std::memory_order_acquire) & ~kWaiterBit) == CurrentThreadTag();
  }

 private:
  void LeaveHeldWithTag(std::uint64_t self) noexcept {
    assert(depth > 0U);
    if (--depth != 0U) [[unlikely]] {
      return;
    }
    std::uint64_t expected = self;
    if (owner_tag.compare_exchange_strong(expected, 0U, std::memory_order_release,
                                          std::memory_order_relaxed)) [[likely]] {
      return;
    }
    LeaveContended();
  }
};

struct sqlite3_value final {
  modern_sqlite::SqlValue value{};
  // Lazily materialized text caches for stable pointer lifetime until mutation/step.
  mutable std::optional<std::string> cached_text{};
  mutable std::optional<std::u16string> cached_utf16_native{};
  mutable std::optional<std::u16string> cached_utf16_le{};
  mutable std::optional<std::u16string> cached_utf16_be{};
  bool protected_value = false;
};

struct sqlite3_context final {
  struct AuxDataEntry {
    int arg_index = 0;
    void* ptr = nullptr;
    void (*destroy)(void*) = nullptr;

    ~AuxDataEntry() {
      if (destroy != nullptr && ptr != nullptr) {
        destroy(ptr);
      }
    }

    AuxDataEntry(int idx, void* p, void (*d)(void*)) noexcept
        : arg_index(idx), ptr(p), destroy(d) {}
    AuxDataEntry(const AuxDataEntry&) = delete;
    AuxDataEntry& operator=(const AuxDataEntry&) = delete;
    AuxDataEntry(AuxDataEntry&& other) noexcept
        : arg_index(other.arg_index),
          ptr(std::exchange(other.ptr, nullptr)),
          destroy(std::exchange(other.destroy, nullptr)) {}
    AuxDataEntry& operator=(AuxDataEntry&& other) noexcept {
      if (this != &other) {
        void* const old_ptr = std::exchange(ptr, std::exchange(other.ptr, nullptr));
        void (*const old_destroy)(void*) =
            std::exchange(destroy, std::exchange(other.destroy, nullptr));
        arg_index = other.arg_index;
        if (old_destroy != nullptr && old_ptr != nullptr) {
          old_destroy(old_ptr);
        }
      }
      return *this;
    }
  };

  sqlite3* db = nullptr;
  void* user_data = nullptr;
  std::optional<modern_sqlite::ByteBuffer>* agg_storage = nullptr;
  modern_sqlite::SqlValue result{};
  int error_code = SQLITE_OK;
  std::string error_message{};
  std::vector<AuxDataEntry> auxdata{};
};

struct sqlite3_stmt final {
  sqlite3* db = nullptr;
  std::optional<modern_sqlite::WriteStatement> statement{};
  std::string sql_text{};
  std::vector<std::string> column_names{};
  std::vector<std::optional<std::string>> column_decltypes{};
  std::vector<std::optional<std::string>> column_databases{};
  std::vector<std::optional<std::string>> column_tables{};
  std::vector<std::optional<std::string>> column_origins{};
  std::vector<std::optional<std::u16string>> column_names_utf16{};
  std::vector<std::optional<std::u16string>> column_decltypes_utf16{};
  std::vector<std::optional<std::u16string>> column_databases_utf16{};
  std::vector<std::optional<std::u16string>> column_tables_utf16{};
  std::vector<std::optional<std::u16string>> column_origins_utf16{};
  std::string normalized_sql_cache{};
  std::vector<std::optional<std::string>> param_names{};
  std::vector<sqlite3_value> column_values{};
  const modern_sqlite::SqlValue* cached_row_data = nullptr;
  std::size_t cached_row_size = 0U;
  std::uint64_t cached_metadata_version = 0U;
  std::uint64_t stat_run_count = 0U;
  std::uint64_t stat_vm_steps = 0U;
  std::uint64_t stat_reprepare_baseline = 0U;
  int last_rc = SQLITE_OK;
  bool has_row = false;
  bool stepped_since_reset = false;
  bool column_values_populated = false;
  bool pending_clear_bindings = false;
  bool sql_text_populated = false;
  bool column_metadata_populated = false;
  bool param_names_populated = false;
  bool trace_active = false;
  bool profile_active = false;
  bool created_by_vtab = false;
  bool stepping = false;
  bool finalized_during_step = false;
  bool finalizing = false;
  std::int64_t trace_start_ns = 0;

  void SetCachedRow(std::span<const modern_sqlite::SqlValue> row) noexcept {
    has_row = true;
    cached_row_data = row.data();
    cached_row_size = row.size();
  }

  void ClearCachedRow() noexcept {
    has_row = false;
    cached_row_data = nullptr;
    cached_row_size = 0U;
  }

  void ResetForPool() noexcept {
    db = nullptr;
    statement.reset();
    sql_text.clear();
    if (sql_text.capacity() > 4096U) {
      std::string{}.swap(sql_text);
    }
    normalized_sql_cache.clear();
    if (normalized_sql_cache.capacity() > 4096U) {
      std::string{}.swap(normalized_sql_cache);
    }
    column_names.clear();
    if (column_names.capacity() > 64U) {
      std::vector<std::string>{}.swap(column_names);
    }
    column_decltypes.clear();
    if (column_decltypes.capacity() > 64U) {
      std::vector<std::optional<std::string>>{}.swap(column_decltypes);
    }
    column_databases.clear();
    if (column_databases.capacity() > 64U) {
      std::vector<std::optional<std::string>>{}.swap(column_databases);
    }
    column_tables.clear();
    if (column_tables.capacity() > 64U) {
      std::vector<std::optional<std::string>>{}.swap(column_tables);
    }
    column_origins.clear();
    if (column_origins.capacity() > 64U) {
      std::vector<std::optional<std::string>>{}.swap(column_origins);
    }
    column_names_utf16.clear();
    if (column_names_utf16.capacity() > 64U) {
      std::vector<std::optional<std::u16string>>{}.swap(column_names_utf16);
    }
    column_decltypes_utf16.clear();
    if (column_decltypes_utf16.capacity() > 64U) {
      std::vector<std::optional<std::u16string>>{}.swap(column_decltypes_utf16);
    }
    column_databases_utf16.clear();
    if (column_databases_utf16.capacity() > 64U) {
      std::vector<std::optional<std::u16string>>{}.swap(column_databases_utf16);
    }
    column_tables_utf16.clear();
    if (column_tables_utf16.capacity() > 64U) {
      std::vector<std::optional<std::u16string>>{}.swap(column_tables_utf16);
    }
    column_origins_utf16.clear();
    if (column_origins_utf16.capacity() > 64U) {
      std::vector<std::optional<std::u16string>>{}.swap(column_origins_utf16);
    }
    param_names.clear();
    if (param_names.capacity() > 64U) {
      std::vector<std::optional<std::string>>{}.swap(param_names);
    }
    column_values.clear();
    if (column_values.capacity() > 64U) {
      std::vector<sqlite3_value>{}.swap(column_values);
    }
    cached_metadata_version = 0U;
    stat_run_count = 0U;
    stat_vm_steps = 0U;
    stat_reprepare_baseline = 0U;
    last_rc = SQLITE_OK;
    ClearCachedRow();
    stepped_since_reset = false;
    column_values_populated = false;
    pending_clear_bindings = false;
    sql_text_populated = false;
    column_metadata_populated = false;
    param_names_populated = false;
    trace_active = false;
    profile_active = false;
    created_by_vtab = false;
    stepping = false;
    finalized_during_step = false;
    finalizing = false;
    trace_start_ns = 0;
  }
};

struct sqlite3 final {
  std::unique_ptr<sqlite3_mutex> mutex{};
  std::optional<modern_sqlite::WriteSession> session{};
  std::vector<sqlite3_stmt*> statements{};
  std::vector<sqlite3_blob*> blobs{};
  std::vector<sqlite3_backup*> backups{};
  std::vector<std::unique_ptr<sqlite3_stmt>> stmt_pool{};
  void* deserialized_owned_buf = nullptr;
  int last_error_code = SQLITE_OK;
  int last_error_offset = -1;
  int last_system_errno = 0;
  std::string last_error_message{};
  mutable std::optional<std::u16string> last_error_message_utf16{};
  bool extended_result_codes = false;
  std::atomic<bool> zombie{false};
  std::size_t active_exec_depth = 0U;
  std::string filename{};
  std::string uri_filename_buf{};
  std::vector<std::unique_ptr<std::string>> attached_uri_buffers{};
  std::string vfs_name{};
  sqlite3_vfs* active_vfs = nullptr;
  std::shared_ptr<modern_sqlite::c_api_detail::CAbiMainFileSlot> custom_main_file{};
  std::vector<std::unique_ptr<std::string>> table_meta_strings{};
  bool in_vtab_connect = false;
  std::size_t vtab_callback_depth = 0U;
  bool destroying = false;
  std::optional<modern_sqlite::VirtualTableSchema> pending_vtab_schema{};
  int vtab_on_conflict = SQLITE_ABORT;

  struct LoadedExtensionHandle {
    sqlite3_vfs* vfs = nullptr;
    void* handle = nullptr;
  };
  std::vector<LoadedExtensionHandle> loaded_extensions{};

  struct ClientDataEntry {
    std::string name{};
    void* data = nullptr;
    void (*destructor)(void*) = nullptr;
  };
  std::vector<ClientDataEntry> client_data{};

  unsigned trace_mask = 0U;
  int (*trace_callback)(unsigned, void*, void*, void*) = nullptr;
  void* trace_ctx = nullptr;
  void (*legacy_trace_cb)(void*, const char*) = nullptr;
  void (*legacy_profile_cb)(void*, const char*, sqlite3_uint64) = nullptr;
  void* legacy_profile_arg = nullptr;

  [[nodiscard]] bool HasAnyTraceHook() const noexcept {
    return (trace_callback != nullptr && trace_mask != 0U) || legacy_trace_cb != nullptr ||
           legacy_profile_cb != nullptr;
  }

  void (*collation_needed_utf8)(void*, sqlite3*, int, const char*) = nullptr;
  void (*collation_needed_utf16)(void*, sqlite3*, int, const void*) = nullptr;
  void* collation_needed_arg = nullptr;
  std::vector<std::string> custom_collations{};

  void* commit_hook_arg = nullptr;
  void* rollback_hook_arg = nullptr;
  void* update_hook_arg = nullptr;
  void (*update_hook_cb)(void*, int, const char*, const char*, sqlite3_int64) = nullptr;
  void* wal_hook_arg = nullptr;
  int (*wal_hook_cb)(void*, sqlite3*, const char*, int) = nullptr;

  bool cfg_enable_trigger = true;
  bool cfg_enable_fts3_tokenizer = false;
  bool cfg_enable_load_extension = false;
  bool cfg_no_ckpt_on_close = false;
  bool cfg_enable_qpsg = false;
  bool cfg_trigger_eqp = false;
  bool cfg_reset_database = false;
  bool cfg_defensive = false;
  bool cfg_writable_schema = false;
  bool cfg_legacy_alter_table = false;
  bool cfg_dqs_dml = true;
  bool cfg_dqs_ddl = true;
  bool cfg_enable_view = true;
  bool cfg_legacy_file_format = false;
  bool cfg_trusted_schema = true;
  bool cfg_stmt_scanstatus = false;
  bool cfg_reverse_scanorder = false;
  bool cfg_enable_attach_create = true;
  bool cfg_enable_attach_write = true;
  bool cfg_enable_comments = true;

  ~sqlite3() {
    destroying = true;
    if (trace_callback != nullptr &&
        (trace_mask & static_cast<unsigned>(SQLITE_TRACE_CLOSE)) != 0U) {
      const auto cb = trace_callback;
      void* const ctx = trace_ctx;
      cb(static_cast<unsigned>(SQLITE_TRACE_CLOSE), ctx, this, nullptr);
    }
    stmt_pool.clear();
    // Disconnect virtual tables while session is still live so module xDisconnect callbacks
    // (e.g. sqlite-vec's vec0Disconnect) can finalize cached sqlite3_stmt handles cleanly
    // without forming a shared_ptr cycle with WriteSession::State.
    if (session.has_value()) {
      session->DisconnectAllVirtualTables();
    }
    while (!statements.empty()) {
      const std::unique_ptr<sqlite3_stmt> lingering{statements.back()};
      statements.pop_back();
    }
    session.reset();
    for (ClientDataEntry& entry : client_data) {
      if (entry.destructor != nullptr && entry.data != nullptr) {
        entry.destructor(entry.data);
      }
    }
    client_data.clear();
    if (!uri_filename_buf.empty()) {
      modern_sqlite::c_api_detail::UnregisterUriFilename(uri_filename_buf.c_str());
    }
    for (const auto& buf : attached_uri_buffers) {
      if (buf != nullptr && !buf->empty()) {
        modern_sqlite::c_api_detail::UnregisterUriFilename(buf->c_str());
      }
    }
    if (deserialized_owned_buf != nullptr) {
      sqlite3_free(deserialized_owned_buf);
      deserialized_owned_buf = nullptr;
    }
    for (std::size_t i = loaded_extensions.size(); i > 0U; --i) {
      const LoadedExtensionHandle& ext = loaded_extensions[i - 1U];
      if (ext.handle != nullptr && ext.vfs != nullptr && ext.vfs->xDlClose != nullptr) {
        ext.vfs->xDlClose(ext.vfs, ext.handle);
      }
    }
    loaded_extensions.clear();
  }

  void SetOk() noexcept {
    last_error_offset = -1;
    if (last_error_code != SQLITE_OK || !last_error_message.empty() ||
        last_error_message_utf16.has_value()) {
      last_error_code = SQLITE_OK;
      last_error_message.clear();
      last_error_message_utf16.reset();
    }
  }

  void SetError(int code, std::string_view message, int offset = -1) noexcept {
    last_error_code = code;
    last_error_offset = offset;
    last_error_message_utf16.reset();
    if ((code & 0xFF) == SQLITE_BUSY) {
      if (code == SQLITE_BUSY &&
          (message.find("concurrent transaction conflict") != std::string_view::npos ||
           message.find("WAL snapshot is out of date") != std::string_view::npos)) {
        last_error_code = SQLITE_BUSY_SNAPSHOT;
      }
      const bool preserve = message.starts_with("database is locked") ||
                            message.starts_with("database is busy") ||
                            message.starts_with("unable to close due to unfinalized") ||
                            message.starts_with("unable to delete/modify collation") ||
                            message.starts_with("cannot deserialize") ||
                            message.starts_with("source database modified") ||
                            message.find("SQL statements in progress") != std::string_view::npos;
      if (!preserve) {
        message = "database is locked";
      }
    }
    try {
      if (message.empty()) {
        last_error_message.clear();
      } else if (last_error_message != message) {
        last_error_message.assign(message);
      }
    } catch (...) {
      last_error_message.clear();
    }
  }
};

namespace modern_sqlite::c_api_detail {

class DbLockGuard final {
 public:
  explicit DbLockGuard(const sqlite3* db) noexcept
      : mutex_(db != nullptr ? db->mutex.get() : nullptr) {
    if (mutex_ != nullptr) {
      locked_ = mutex_->Enter();
    }
  }
  explicit DbLockGuard(const sqlite3_stmt* stmt) noexcept
      : mutex_(stmt != nullptr && stmt->db != nullptr ? stmt->db->mutex.get() : nullptr) {
    if (mutex_ != nullptr) {
      locked_ = mutex_->Enter();
    }
  }
  DbLockGuard(const DbLockGuard&) = delete;
  DbLockGuard& operator=(const DbLockGuard&) = delete;
  DbLockGuard(DbLockGuard&&) = delete;
  DbLockGuard& operator=(DbLockGuard&&) = delete;

  ~DbLockGuard() {
    if (locked_ && mutex_ != nullptr) {
      mutex_->Leave();
    }
  }

 private:
  sqlite3_mutex* mutex_ = nullptr;
  bool locked_ = false;
};

// Fast lock guard strictly for read-only, guaranteed callback-free C API getters (e.g.
// sqlite3_column_* / sqlite3_data_count) where no user callback can unlock `db->mutex`.
class CallbackFreeDbLockGuard final {
 public:
  explicit CallbackFreeDbLockGuard(const sqlite3_stmt* stmt) noexcept
      : mutex_(stmt != nullptr && stmt->db != nullptr ? stmt->db->mutex.get() : nullptr) {
    if (mutex_ != nullptr) {
      locked_ = mutex_->Enter();
    }
  }
  CallbackFreeDbLockGuard(const CallbackFreeDbLockGuard&) = delete;
  CallbackFreeDbLockGuard& operator=(const CallbackFreeDbLockGuard&) = delete;
  CallbackFreeDbLockGuard(CallbackFreeDbLockGuard&&) = delete;
  CallbackFreeDbLockGuard& operator=(CallbackFreeDbLockGuard&&) = delete;

  ~CallbackFreeDbLockGuard() noexcept {
    if (locked_ && mutex_ != nullptr) {
      mutex_->LeaveHeld();
    }
  }

 private:
  sqlite3_mutex* mutex_ = nullptr;
  bool locked_ = false;
};

[[nodiscard]] int GlobalThreadingMode() noexcept;
[[nodiscard]] bool DefaultUriEnabled() noexcept;
void MarkLibraryInitialized() noexcept;

[[nodiscard]] int MapErrorCode(ErrorCode code) noexcept;
[[nodiscard]] ErrorCode ReverseErrorCode(int rc) noexcept;

void EmitTraceStmtStart(sqlite3_stmt& stmt) noexcept;
void EmitTraceRow(sqlite3_stmt& stmt) noexcept;
void EmitTraceProfileEnd(sqlite3_stmt& stmt) noexcept;
[[nodiscard]] int HandleDbConfigOption(sqlite3& db, modern_sqlite::WriteSession& session, int op,
                                       int arg, int* out) noexcept;

struct MemoryAllocationStats {
  sqlite3_int64 used = 0;
  sqlite3_int64 highwater = 0;
  sqlite3_int64 count = 0;
  sqlite3_int64 count_highwater = 0;
  sqlite3_int64 max_alloc = 0;
};

[[nodiscard]] MemoryAllocationStats QueryMemoryStats(int op, bool reset_highwater) noexcept;
[[nodiscard]] sqlite3_int64 ConfigureSoftHeapLimit64(sqlite3_int64 limit) noexcept;
[[nodiscard]] sqlite3_int64 ConfigureHardHeapLimit64(sqlite3_int64 limit) noexcept;

[[nodiscard]] sqlite3_vfs* BuiltinDefaultVfs();
[[nodiscard]] bool IsBuiltinDefaultVfs(const sqlite3_vfs* vfs) noexcept;
[[nodiscard]] std::unique_ptr<modern_sqlite::Vfs> CreateCAbiVfsAdapter(
    sqlite3_vfs* vfs, std::string main_uri_filename_encoded, int main_open_flags,
    std::shared_ptr<CAbiMainFileSlot> main_file_slot);
[[nodiscard]] std::string EncodeSqliteUriFilename(
    std::string_view path, std::span<const std::pair<std::string, std::string>> params);
void RegisterUriFilename(const char* ptr, std::size_t encoded_size,
                         std::string_view database_path = {});
void UnregisterUriFilename(const char* ptr) noexcept;
void FillRandomBytes(int n, void* out) noexcept;

void* BuiltinVfsDlOpen(sqlite3_vfs* vfs, const char* path) noexcept;
void BuiltinVfsDlError(sqlite3_vfs* vfs, int nByte, char* zErrMsg) noexcept;
void (*BuiltinVfsDlSym(sqlite3_vfs* vfs, void* handle, const char* symbol) noexcept)();
void BuiltinVfsDlClose(sqlite3_vfs* vfs, void* handle) noexcept;
[[nodiscard]] int InvokeAutoExtensions(sqlite3* db) noexcept;
[[nodiscard]] const char* ActiveBestIndexConstraintCollation(const sqlite3_index_info* info,
                                                             int constraint_index) noexcept;

[[nodiscard]] inline unsigned char AsciiToLower(unsigned char ch) noexcept {
  return SqliteToLower(ch);
}

[[nodiscard]] inline bool AsciiCaseInsensitiveEqual(std::string_view left,
                                                    std::string_view right) noexcept {
  return EqualAsciiCaseInsensitive(left, right);
}

inline constexpr sqlite3_uint64 kMaxValueBytes = 1'000'000'000ULL;

[[nodiscard]] inline bool IsUsableDb(const sqlite3* db) noexcept {
  return db != nullptr && !db->zombie.load(std::memory_order_acquire) && db->session.has_value() &&
         db->session->valid();
}

[[nodiscard]] inline WriteSession* GetUsableSession(sqlite3* db) noexcept {
  if (db == nullptr || db->zombie.load(std::memory_order_acquire) || !db->session.has_value() ||
      !db->session->valid()) {
    return nullptr;
  }
  return &*db->session;
}

[[nodiscard]] inline bool HasOpenUserStatements(const sqlite3* db) noexcept {
  if (db == nullptr) {
    return false;
  }
  for (const sqlite3_stmt* stmt : db->statements) {
    if (stmt != nullptr && !stmt->created_by_vtab) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline bool ShouldDestroyZombieDb(const sqlite3* db) noexcept {
  return db != nullptr && !db->destroying && db->zombie.load(std::memory_order_acquire) &&
         !HasOpenUserStatements(db) && db->blobs.empty() && db->backups.empty() &&
         db->active_exec_depth == 0U;
}

// Acquires db->mutex and pins db->active_exec_depth so re-entrant user callbacks (xAuth,
// xCollationNeeded, xConnect/xDestroy, xFileControl, extension init, etc.) cannot free `db`
// while an outer C API frame is still active; if a callback called sqlite3_close_v2(), the
// deferred delete executes cleanly after the mutex is released.
class PinnedDbLockGuard final {
 public:
  explicit PinnedDbLockGuard(sqlite3* db) noexcept
      : db_(db), mutex_(db != nullptr ? db->mutex.get() : nullptr) {
    if (mutex_ != nullptr) {
      locked_ = mutex_->Enter();
    }
    if (db_ != nullptr && !db_->destroying) {
      ++db_->active_exec_depth;
      pinned_ = true;
    }
  }
  PinnedDbLockGuard(const PinnedDbLockGuard&) = delete;
  PinnedDbLockGuard& operator=(const PinnedDbLockGuard&) = delete;
  PinnedDbLockGuard(PinnedDbLockGuard&&) = delete;
  PinnedDbLockGuard& operator=(PinnedDbLockGuard&&) = delete;

  ~PinnedDbLockGuard() noexcept {
    bool should_delete = false;
    if (pinned_ && db_ != nullptr) {
      if (db_->active_exec_depth > 0U) {
        --db_->active_exec_depth;
      }
      if (db_->zombie.load(std::memory_order_acquire)) [[unlikely]] {
        should_delete = ShouldDestroyZombieDb(db_);
        if (should_delete) {
          db_->destroying = true;
        }
      }
    }
    if (locked_ && mutex_ != nullptr) {
      mutex_->Leave();
    }
    if (should_delete) {
      delete db_;
    }
  }

 private:
  sqlite3* db_ = nullptr;
  sqlite3_mutex* mutex_ = nullptr;
  bool locked_ = false;
  bool pinned_ = false;
};

inline void SetDbCAbiError(sqlite3* db, int rc, std::string_view message) noexcept {
  if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
    db->SetError(rc, message);
  }
}

template <typename Fn>
[[nodiscard]] inline int RunCAbiRc(sqlite3* db, Fn&& fn) noexcept {
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    SetDbCAbiError(db, SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  } catch (const std::length_error&) {
    SetDbCAbiError(db, SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  } catch (...) {
    SetDbCAbiError(db, SQLITE_INTERNAL, "internal error");
    return SQLITE_INTERNAL;
  }
}

// Variant for outer C ABI wrappers (e.g., UTF-16 shims) that delegate into a locked UTF-8 C API
// entry point and only acquire `DbLockGuard{db}` if an exception occurs before delegation.
template <typename Fn>
[[nodiscard]] inline int RunCAbiRcDeferredLock(sqlite3* db, Fn&& fn) noexcept {
  const auto record_error = [db](int rc, std::string_view message) noexcept -> int {
    if (db != nullptr) {
      const DbLockGuard lock{db};
      SetDbCAbiError(db, rc, message);
    }
    return rc;
  };
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    return record_error(SQLITE_NOMEM, "out of memory");
  } catch (const std::length_error&) {
    return record_error(SQLITE_NOMEM, "out of memory");
  } catch (...) {
    return record_error(SQLITE_INTERNAL, "internal error");
  }
}

template <typename T, typename Fn>
[[nodiscard]] inline T RunCAbiValue(sqlite3* db, T fallback, Fn&& fn) noexcept {
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    SetDbCAbiError(db, SQLITE_NOMEM, "out of memory");
    return fallback;
  } catch (const std::length_error&) {
    SetDbCAbiError(db, SQLITE_NOMEM, "out of memory");
    return fallback;
  } catch (...) {
    SetDbCAbiError(db, SQLITE_INTERNAL, "internal error");
    return fallback;
  }
}

inline void SetContextCAbiError(sqlite3_context* ctx, int rc) noexcept {
  if (ctx != nullptr) {
    ctx->error_code = rc;
    ctx->error_message.clear();
  }
}

template <typename Fn>
inline void RunCAbiContextVoid(sqlite3_context* ctx, Fn&& fn) noexcept {
  try {
    std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
  } catch (const std::length_error&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
  } catch (...) {
    SetContextCAbiError(ctx, SQLITE_INTERNAL);
  }
}

template <typename Fn>
[[nodiscard]] inline int RunCAbiContextRc(sqlite3_context* ctx, Fn&& fn) noexcept {
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
    return SQLITE_NOMEM;
  } catch (const std::length_error&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
    return SQLITE_NOMEM;
  } catch (...) {
    SetContextCAbiError(ctx, SQLITE_INTERNAL);
    return SQLITE_INTERNAL;
  }
}

template <typename T, typename Fn>
[[nodiscard]] inline T RunCAbiContextValue(sqlite3_context* ctx, T fallback, Fn&& fn) noexcept {
  try {
    return std::forward<Fn>(fn)();
  } catch (const std::bad_alloc&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
    return fallback;
  } catch (const std::length_error&) {
    SetContextCAbiError(ctx, SQLITE_NOMEM);
    return fallback;
  } catch (...) {
    SetContextCAbiError(ctx, SQLITE_INTERNAL);
    return fallback;
  }
}

class ScopedCAbiDestroy final {
 public:
  ScopedCAbiDestroy(void (*destroy)(void*), void* ptr) noexcept : destroy_(destroy), ptr_(ptr) {}
  ~ScopedCAbiDestroy() noexcept {
    if (destroy_ != nullptr) {
      destroy_(ptr_);
    }
  }
  void Disarm() noexcept { destroy_ = nullptr; }

  ScopedCAbiDestroy(const ScopedCAbiDestroy&) = delete;
  ScopedCAbiDestroy& operator=(const ScopedCAbiDestroy&) = delete;
  ScopedCAbiDestroy(ScopedCAbiDestroy&&) = delete;
  ScopedCAbiDestroy& operator=(ScopedCAbiDestroy&&) = delete;

 private:
  void (*destroy_)(void*) = nullptr;
  void* ptr_ = nullptr;
};

class ScopedVtabCallbackDepth final {
 public:
  explicit ScopedVtabCallbackDepth(sqlite3* db) noexcept : db_(db) {
    if (db_ != nullptr) {
      ++db_->vtab_callback_depth;
    }
  }
  ~ScopedVtabCallbackDepth() noexcept {
    if (db_ != nullptr && db_->vtab_callback_depth > 0U) {
      --db_->vtab_callback_depth;
    }
  }
  ScopedVtabCallbackDepth(const ScopedVtabCallbackDepth&) = delete;
  ScopedVtabCallbackDepth& operator=(const ScopedVtabCallbackDepth&) = delete;

 private:
  sqlite3* db_ = nullptr;
};

[[nodiscard]] inline sqlite3_uint64 MaxValueBytesForDb(const sqlite3* db) noexcept {
  if (db != nullptr && db->session.has_value() && db->session->valid()) {
    // Limit(..., -1) is read-only query; WriteSession::Limit is non-const only by signature.
    const int lim =
        const_cast<WriteSession&>(*db->session).Limit(WriteSession::LimitId::Length, -1);
    if (lim >= 0) {
      return static_cast<sqlite3_uint64>(lim);
    }
  }
  return kMaxValueBytes;
}

[[nodiscard]] inline char* DuplicateToSqliteMalloc(std::string_view text) noexcept {
  auto* const out =
      static_cast<char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(text.size()) + 1U));
  if (out == nullptr) {
    return nullptr;
  }
  if (!text.empty()) {
    std::memcpy(out, text.data(), text.size());
  }
  out[text.size()] = '\0';
  return out;
}

struct SqliteFreeGuard final {
  void* ptr = nullptr;
  SqliteFreeGuard() = default;
  explicit SqliteFreeGuard(void* p) noexcept : ptr(p) {}
  SqliteFreeGuard(const SqliteFreeGuard&) = delete;
  SqliteFreeGuard& operator=(const SqliteFreeGuard&) = delete;
  SqliteFreeGuard(SqliteFreeGuard&&) = delete;
  SqliteFreeGuard& operator=(SqliteFreeGuard&&) = delete;
  ~SqliteFreeGuard() {
    if (ptr != nullptr) {
      sqlite3_free(ptr);
    }
  }
};

struct WrappedSqlValueArgs final {
  std::vector<sqlite3_value> values{};
  std::vector<sqlite3_value*> ptrs{};

  explicit WrappedSqlValueArgs(std::span<const SqlValue> args) {
    values.reserve(args.size());
    for (const SqlValue& arg : args) {
      sqlite3_value v;
      v.value = arg.Clone();
      values.push_back(std::move(v));
    }
    ptrs.reserve(values.size());
    for (sqlite3_value& v : values) {
      ptrs.push_back(&v);
    }
  }

  WrappedSqlValueArgs(const WrappedSqlValueArgs&) = delete;
  WrappedSqlValueArgs& operator=(const WrappedSqlValueArgs&) = delete;
  WrappedSqlValueArgs(WrappedSqlValueArgs&&) = delete;
  WrappedSqlValueArgs& operator=(WrappedSqlValueArgs&&) = delete;

  [[nodiscard]] int argc() const noexcept { return static_cast<int>(ptrs.size()); }
  [[nodiscard]] sqlite3_value** argv() noexcept { return ptrs.empty() ? nullptr : ptrs.data(); }
};

[[nodiscard]] inline Error ContextErrorToError(sqlite3_context& ctx) {
  return Error::Create(ReverseErrorCode(ctx.error_code),
                       ctx.error_message.empty() ? std::string{sqlite3_errstr(ctx.error_code)}
                                                 : std::move(ctx.error_message));
}

[[nodiscard]] inline bool IsTransientDestructor(sqlite3_destructor_type destructor) noexcept {
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  return destructor == SQLITE_TRANSIENT;
}

[[nodiscard]] inline bool IsStaticDestructor(sqlite3_destructor_type destructor) noexcept {
  return destructor == SQLITE_STATIC;
}

inline void InvokeCustomDestructor(sqlite3_destructor_type destructor, const void* ptr) noexcept {
  if (ptr != nullptr && !IsStaticDestructor(destructor) && !IsTransientDestructor(destructor)) {
    destructor(const_cast<void*>(ptr));
  }
}

class ScopedCustomDestructor final {
 public:
  ScopedCustomDestructor(sqlite3_destructor_type destructor, const void* ptr) noexcept
      : destructor_(destructor), ptr_(ptr) {}
  ~ScopedCustomDestructor() noexcept { InvokeCustomDestructor(destructor_, ptr_); }

  ScopedCustomDestructor(const ScopedCustomDestructor&) = delete;
  ScopedCustomDestructor& operator=(const ScopedCustomDestructor&) = delete;
  ScopedCustomDestructor(ScopedCustomDestructor&&) = delete;
  ScopedCustomDestructor& operator=(ScopedCustomDestructor&&) = delete;

 private:
  sqlite3_destructor_type destructor_;
  const void* ptr_;
};

[[nodiscard]] int ValueTypeToSqlite(SqlValueType type) noexcept;
[[nodiscard]] const unsigned char* ValueAsText(const sqlite3_value& val) noexcept;
[[nodiscard]] const void* ValueAsText16(const sqlite3_value& val, Utf16ByteOrder order) noexcept;
[[nodiscard]] const void* ValueAsBlob(const sqlite3_value& val) noexcept;
[[nodiscard]] int ValueBytes(const sqlite3_value& val) noexcept;
[[nodiscard]] int ValueBytes16(const sqlite3_value& val) noexcept;
[[nodiscard]] std::int64_t ValueAsInt64(const sqlite3_value& val) noexcept;
[[nodiscard]] double ValueAsDouble(const sqlite3_value& val) noexcept;

void RefreshColumnMetadata(sqlite3_stmt& stmt);
void EnsureRowValues(sqlite3_stmt& stmt);

// Returns raw UTF-16 byte length: for `nByte >= 0`, rounds down to an even byte count
// (`nByte & ~1U`, preserving embedded NULs); for `nByte < 0`, scans to the first 2-byte NUL.
// Safe for arbitrary alignment.
[[nodiscard]] std::size_t MeasureUtf16Bytes(const void* data, int nByte) noexcept;

// Maps SQLite encoding byte (`SQLITE_UTF8`, `SQLITE_UTF16LE`, `SQLITE_UTF16BE`, `SQLITE_UTF16`) to
// `std::optional<Utf16ByteOrder>` (`std::nullopt` for UTF-8). Returns `false` if invalid.
[[nodiscard]] bool DecodeTextEncodingByte(unsigned char encoding,
                                          std::optional<Utf16ByteOrder>& out_utf16) noexcept;

}  // namespace modern_sqlite::c_api_detail

#endif  // MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_
