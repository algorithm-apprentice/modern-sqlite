#ifndef MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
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

struct sqlite3_mutex final {
  std::recursive_mutex native{};
  std::atomic<std::uint64_t> owner_tag{0U};
  std::atomic<std::uint32_t> depth{0U};
  bool recursive = true;
  bool is_static = false;

  sqlite3_mutex() = default;
  sqlite3_mutex(bool is_recursive, bool static_owned) noexcept
      : recursive(is_recursive), is_static(static_owned) {}
  sqlite3_mutex(const sqlite3_mutex&) = delete;
  sqlite3_mutex& operator=(const sqlite3_mutex&) = delete;
  sqlite3_mutex(sqlite3_mutex&&) = delete;
  sqlite3_mutex& operator=(sqlite3_mutex&&) = delete;

  [[nodiscard]] static std::uint64_t CurrentThreadTag() noexcept {
    static std::atomic<std::uint64_t> next_tag{1U};
    thread_local const std::uint64_t kTag = next_tag.fetch_add(1U, std::memory_order_relaxed);
    return kTag;
  }

  void Enter() noexcept {
    native.lock();
    if (depth.fetch_add(1U, std::memory_order_relaxed) == 0U) {
      owner_tag.store(CurrentThreadTag(), std::memory_order_release);
    }
  }

  [[nodiscard]] bool TryEnter() noexcept {
    const std::uint64_t self = CurrentThreadTag();
    if (!recursive && depth.load(std::memory_order_acquire) > 0U &&
        owner_tag.load(std::memory_order_acquire) == self) {
      return false;
    }
    if (!native.try_lock()) {
      return false;
    }
    if (depth.fetch_add(1U, std::memory_order_relaxed) == 0U) {
      owner_tag.store(self, std::memory_order_release);
    }
    return true;
  }

  void Leave() noexcept {
    if (depth.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
      owner_tag.store(0U, std::memory_order_release);
    }
    native.unlock();
  }

  [[nodiscard]] bool HeldByCurrentThread() const noexcept {
    return depth.load(std::memory_order_acquire) > 0U &&
           owner_tag.load(std::memory_order_acquire) == CurrentThreadTag();
  }
};

struct sqlite3_value final {
  modern_sqlite::SqlValue value{};
  // Lazily materialized UTF-8 text cache for stable pointer lifetime until mutation/step.
  mutable std::optional<std::string> cached_text{};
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
  std::vector<std::optional<std::string>> param_names{};
  std::vector<sqlite3_value> column_values{};
  std::uint64_t cached_metadata_version = 0U;
  int last_rc = SQLITE_OK;
  bool has_row = false;
  bool column_values_populated = false;
  bool pending_clear_bindings = false;
  bool sql_text_populated = false;
  bool column_metadata_populated = false;
  bool param_names_populated = false;
  bool trace_active = false;
  std::int64_t trace_start_ns = 0;

  void ResetForPool() noexcept {
    db = nullptr;
    statement.reset();
    sql_text.clear();
    column_names.clear();
    column_decltypes.clear();
    param_names.clear();
    column_values.clear();
    cached_metadata_version = 0U;
    last_rc = SQLITE_OK;
    has_row = false;
    column_values_populated = false;
    pending_clear_bindings = false;
    sql_text_populated = false;
    column_metadata_populated = false;
    param_names_populated = false;
    trace_active = false;
    trace_start_ns = 0;
  }
};

struct sqlite3 final {
  std::unique_ptr<sqlite3_mutex> mutex{};
  std::optional<modern_sqlite::WriteSession> session{};
  std::vector<sqlite3_stmt*> statements{};
  std::vector<std::unique_ptr<sqlite3_stmt>> stmt_pool{};
  int last_error_code = SQLITE_OK;
  std::string last_error_message{};
  bool extended_result_codes = false;
  std::atomic<bool> zombie{false};
  std::size_t active_exec_depth = 0U;
  std::string filename{};
  bool in_vtab_connect = false;
  std::optional<modern_sqlite::VirtualTableSchema> pending_vtab_schema{};
  int vtab_on_conflict = SQLITE_ABORT;

  unsigned trace_mask = 0U;
  int (*trace_callback)(unsigned, void*, void*, void*) = nullptr;
  void* trace_ctx = nullptr;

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

  std::string cached_schema_filename{};

  ~sqlite3() {
    if (trace_callback != nullptr &&
        (trace_mask & static_cast<unsigned>(SQLITE_TRACE_CLOSE)) != 0U) {
      const auto cb = trace_callback;
      void* const ctx = trace_ctx;
      cb(static_cast<unsigned>(SQLITE_TRACE_CLOSE), ctx, this, nullptr);
    }
    stmt_pool.clear();
    // Destroy session first so module xDisconnect/xDestroy callbacks see intact db members.
    session.reset();
  }

  void SetOk() noexcept {
    if (last_error_code != SQLITE_OK || !last_error_message.empty()) {
      last_error_code = SQLITE_OK;
      last_error_message.clear();
    }
  }

  void SetError(int code, std::string_view message) noexcept {
    last_error_code = code;
    try {
      if (message.empty()) {
        last_error_message.clear();
      } else {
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
      mutex_->Enter();
    }
  }
  explicit DbLockGuard(const sqlite3_stmt* stmt) noexcept
      : mutex_(stmt != nullptr && stmt->db != nullptr ? stmt->db->mutex.get() : nullptr) {
    if (mutex_ != nullptr) {
      mutex_->Enter();
    }
  }
  DbLockGuard(const DbLockGuard&) = delete;
  DbLockGuard& operator=(const DbLockGuard&) = delete;
  DbLockGuard(DbLockGuard&&) = delete;
  DbLockGuard& operator=(DbLockGuard&&) = delete;

  ~DbLockGuard() {
    if (mutex_ != nullptr) {
      mutex_->Leave();
    }
  }

 private:
  sqlite3_mutex* mutex_ = nullptr;
};

[[nodiscard]] int GlobalThreadingMode() noexcept;
void MarkLibraryInitialized() noexcept;

[[nodiscard]] int MapErrorCode(ErrorCode code) noexcept;
[[nodiscard]] ErrorCode ReverseErrorCode(int rc) noexcept;

void EmitTraceStmtStart(sqlite3_stmt& stmt) noexcept;
void EmitTraceRow(sqlite3_stmt& stmt) noexcept;
void EmitTraceProfileEnd(sqlite3_stmt& stmt) noexcept;
[[nodiscard]] int HandleDbConfigOption(sqlite3& db, modern_sqlite::WriteSession& session, int op,
                                       int arg, int* out) noexcept;

[[nodiscard]] inline unsigned char AsciiToLower(unsigned char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] inline bool IsTransientDestructor(sqlite3_destructor_type destructor) noexcept {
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

[[nodiscard]] int ValueTypeToSqlite(SqlValueType type) noexcept;
[[nodiscard]] const unsigned char* ValueAsText(const sqlite3_value& val) noexcept;
[[nodiscard]] const void* ValueAsBlob(const sqlite3_value& val) noexcept;
[[nodiscard]] int ValueBytes(const sqlite3_value& val) noexcept;
[[nodiscard]] std::int64_t ValueAsInt64(const sqlite3_value& val) noexcept;
[[nodiscard]] double ValueAsDouble(const sqlite3_value& val) noexcept;

void MaybeDestroyZombieDb(sqlite3* db) noexcept;

}  // namespace modern_sqlite::c_api_detail

#endif  // MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_
