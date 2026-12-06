#ifndef MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_API_SQLITE3_C_API_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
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
  }
};

struct sqlite3 final {
  std::optional<modern_sqlite::WriteSession> session{};
  std::vector<sqlite3_stmt*> statements{};
  std::vector<std::unique_ptr<sqlite3_stmt>> stmt_pool{};
  int last_error_code = SQLITE_OK;
  std::string last_error_message{};
  bool extended_result_codes = false;
  bool zombie = false;
  std::size_t active_exec_depth = 0U;
  std::string filename{};
  bool in_vtab_connect = false;
  std::optional<modern_sqlite::VirtualTableSchema> pending_vtab_schema{};
  int vtab_on_conflict = SQLITE_ABORT;

  ~sqlite3() {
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

[[nodiscard]] int MapErrorCode(ErrorCode code) noexcept;
[[nodiscard]] ErrorCode ReverseErrorCode(int rc) noexcept;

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
