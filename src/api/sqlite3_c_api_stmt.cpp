#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {

namespace {

void RefreshColumnMetadataImpl(sqlite3_stmt& stmt) {
  if (!stmt.statement.has_value()) {
    return;
  }
  const std::uint64_t version = stmt.statement->metadata_version();
  if (stmt.column_metadata_populated && stmt.cached_metadata_version == version) {
    return;
  }
  const auto cols = stmt.statement->result_columns();
  bool identical = stmt.column_metadata_populated && cols.size() == stmt.column_names.size();
  if (identical) {
    for (std::size_t i = 0U; i < cols.size(); ++i) {
      if (cols[i].name != stmt.column_names[i] ||
          cols[i].declared_type != stmt.column_decltypes[i] ||
          cols[i].database_name != stmt.column_databases[i] ||
          cols[i].table_name != stmt.column_tables[i] ||
          cols[i].origin_name != stmt.column_origins[i]) {
        identical = false;
        break;
      }
    }
  }
  if (identical) {
    stmt.cached_metadata_version = version;
    return;
  }
  // Build replacement vectors before mutating stmt for strong OOM exception safety.
  std::vector<std::string> new_names;
  std::vector<std::optional<std::string>> new_decltypes;
  std::vector<std::optional<std::string>> new_databases;
  std::vector<std::optional<std::string>> new_tables;
  std::vector<std::optional<std::string>> new_origins;
  new_names.reserve(cols.size());
  new_decltypes.reserve(cols.size());
  new_databases.reserve(cols.size());
  new_tables.reserve(cols.size());
  new_origins.reserve(cols.size());
  for (const ResultColumnMetadata& col : cols) {
    new_names.push_back(col.name);
    new_decltypes.push_back(col.declared_type);
    new_databases.push_back(col.database_name);
    new_tables.push_back(col.table_name);
    new_origins.push_back(col.origin_name);
  }
  stmt.column_names = std::move(new_names);
  stmt.column_decltypes = std::move(new_decltypes);
  stmt.column_databases = std::move(new_databases);
  stmt.column_tables = std::move(new_tables);
  stmt.column_origins = std::move(new_origins);
  stmt.column_names_utf16.clear();
  stmt.column_decltypes_utf16.clear();
  stmt.column_databases_utf16.clear();
  stmt.column_tables_utf16.clear();
  stmt.column_origins_utf16.clear();
  stmt.cached_metadata_version = version;
  stmt.column_metadata_populated = true;
}

void EnsureParamMetadata(sqlite3_stmt& stmt) {
  if (stmt.param_names_populated || !stmt.statement.has_value()) {
    return;
  }
  const std::size_t pcount = stmt.statement->parameter_count();
  stmt.param_names.clear();
  stmt.param_names.reserve(pcount);
  for (std::size_t idx = 1U; idx <= pcount; ++idx) {
    const auto pname = stmt.statement->parameter_name(idx);
    if (pname.has_value()) {
      stmt.param_names.emplace_back(std::string{*pname});
    } else {
      stmt.param_names.emplace_back(std::nullopt);
    }
  }
  stmt.param_names_populated = true;
}

void EnsureRowValuesImpl(sqlite3_stmt& stmt) {
  if (stmt.column_values_populated) {
    return;
  }
  stmt.column_values.clear();
  if (!stmt.has_row || !stmt.statement.has_value()) {
    stmt.column_values_populated = true;
    return;
  }
  const auto row = stmt.statement->row();
  stmt.column_values.reserve(row.size());
  for (const SqlValue& val : row) {
    sqlite3_value wrapped;
    wrapped.value = val.Clone();
    stmt.column_values.push_back(std::move(wrapped));
  }
  stmt.column_values_populated = true;
}

[[nodiscard]] int BindSqlValue(sqlite3_stmt* pStmt, int idx, const SqlValue& value) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt->db};
  if (pStmt->pending_clear_bindings && !pStmt->statement->busy()) {
    if (pStmt->statement->ClearBindings().has_value()) {
      pStmt->pending_clear_bindings = false;
    }
  }
  if (idx < 1) {
    pStmt->db->SetError(SQLITE_RANGE, "column index out of range");
    return SQLITE_RANGE;
  }
  const SqlValue* bind_target = &value;
  SqlValue stripped;
  if (value.subtype() != 0U) {
    try {
      stripped = value.Clone();
      stripped.set_subtype(0U);
      bind_target = &stripped;
    } catch (const std::bad_alloc&) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
      return SQLITE_NOMEM;
    }
  }
  auto st = pStmt->statement->Bind(static_cast<std::size_t>(idx), *bind_target);
  if (!st.has_value()) {
    const int rc = MapErrorCode(st.error().code());
    pStmt->db->SetError(rc, st.error().message());
    return rc;
  }
  pStmt->db->SetOk();
  return SQLITE_OK;
}

[[nodiscard]] std::size_t ComputeSqlLength(const char* zSql, int nByte) noexcept {
  if (zSql == nullptr) {
    return 0U;
  }
  if (nByte < 0) {
    return std::strlen(zSql);
  }
  const auto limit = static_cast<std::size_t>(nByte);
  const void* nul = std::memchr(zSql, '\0', limit);
  if (nul != nullptr) {
    return static_cast<std::size_t>(static_cast<const char*>(nul) - zSql);
  }
  return limit;
}

[[nodiscard]] int ResetSlowLocked(sqlite3_stmt* pStmt, sqlite3* db) noexcept {
  struct StmtResetPinGuard final {
    sqlite3_stmt* s = nullptr;
    explicit StmtResetPinGuard(sqlite3_stmt* stmt) noexcept : s(stmt) {
      if (s != nullptr) {
        s->stepping = true;
      }
    }
    ~StmtResetPinGuard() noexcept {
      if (s != nullptr) {
        s->stepping = false;
        if (s->finalized_during_step) {
          s->finalized_during_step = false;
          [[maybe_unused]] const int fin_rc = sqlite3_finalize(s);
        }
      }
    }
    StmtResetPinGuard(const StmtResetPinGuard&) = delete;
    StmtResetPinGuard& operator=(const StmtResetPinGuard&) = delete;
  };
  const StmtResetPinGuard reset_pin{pStmt};
  return RunCAbiRc(db, [&]() -> int {
    const int prior_rc = pStmt->last_rc;
    if (pStmt->trace_active) {
      EmitTraceProfileEnd(*pStmt);
      if (pStmt->finalized_during_step) {
        return prior_rc;
      }
    }
    pStmt->ClearCachedRow();
    pStmt->stepped_since_reset = false;
    pStmt->column_values_populated = false;
    if (!pStmt->column_values.empty()) {
      pStmt->column_values.clear();
    }
    pStmt->last_rc = SQLITE_OK;
    if (!pStmt->statement.has_value()) {
      return prior_rc;
    }
    if (!pStmt->pending_clear_bindings && pStmt->statement->TryResetFast()) {
      if (prior_rc == SQLITE_OK && db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
        db->SetOk();
      }
      return prior_rc;
    }
    auto reset_st = pStmt->statement->Reset();
    if (pStmt->finalized_during_step) {
      return reset_st.has_value() ? prior_rc : MapErrorCode(reset_st.error().code());
    }
    // Reset() transitions WriteStatement back to kReady even when returning a prior step error.
    if (pStmt->pending_clear_bindings) {
      if (pStmt->statement->ClearBindings().has_value()) {
        pStmt->pending_clear_bindings = false;
      }
    }
    if (!reset_st.has_value()) {
      const int rc = MapErrorCode(reset_st.error().code());
      if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
        db->SetError(rc, reset_st.error().message());
      }
      return rc;
    }
    if (prior_rc == SQLITE_OK && db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
      db->SetOk();
    }
    return prior_rc;
  });
}

[[nodiscard]] int BindInt64Slow(sqlite3_stmt* pStmt, int idx, sqlite3_int64 value) {
  if (!pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt->db};
  if (pStmt->pending_clear_bindings && !pStmt->has_row) {
    if (pStmt->statement->ClearBindings().has_value()) {
      pStmt->pending_clear_bindings = false;
    }
  }
  if (idx < 1) {
    pStmt->db->SetError(SQLITE_RANGE, "column index out of range");
    return SQLITE_RANGE;
  }
  auto st = pStmt->statement->BindInt64(static_cast<std::size_t>(idx), value);
  if (!st.has_value()) {
    const int rc = MapErrorCode(st.error().code());
    pStmt->db->SetError(rc, st.error().message());
    return rc;
  }
  pStmt->db->SetOk();
  return SQLITE_OK;
}

[[nodiscard]] int BindTextSlow(sqlite3_stmt* pStmt, int idx, const char* value, int nByte,
                               sqlite3_destructor_type destructor) {
  if (!pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  if (value == nullptr) {
    return BindSqlValue(pStmt, idx, SqlValue{});
  }
  const std::size_t len = nByte < 0 ? std::strlen(value) : static_cast<std::size_t>(nByte);
  if (len > MaxValueBytesForDb(pStmt->db)) {
    InvokeCustomDestructor(destructor, value);
    pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
    return SQLITE_TOOBIG;
  }
  if (idx >= 1) {
    if (pStmt->pending_clear_bindings && !pStmt->has_row) {
      if (pStmt->statement->ClearBindings().has_value()) {
        pStmt->pending_clear_bindings = false;
      }
    }
    if (!pStmt->pending_clear_bindings &&
        pStmt->statement->TryBindTextFast(static_cast<std::size_t>(idx),
                                          std::string_view{value, len})) {
      pStmt->db->SetOk();
      InvokeCustomDestructor(destructor, value);
      return SQLITE_OK;
    }
  }
  int rc = SQLITE_OK;
  try {
    const SqlValue val = SqlValue::Text(std::string{value, len});
    rc = BindSqlValue(pStmt, idx, val);
  } catch (const std::bad_alloc&) {
    rc = SQLITE_NOMEM;
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  InvokeCustomDestructor(destructor, value);
  return rc;
}

[[nodiscard]] int StepSlow(sqlite3_stmt* pStmt, sqlite3* db, bool was_busy,
                           bool trace_enabled) noexcept {
  // Pin `pStmt` while callbacks (trace, UDF, vtab, hooks, busy handler) may run so a re-entrant
  // sqlite3_finalize(pStmt) defers destruction until sqlite3_step exits cleanly.
  struct StmtStepPinGuard final {
    sqlite3_stmt* s = nullptr;
    explicit StmtStepPinGuard(sqlite3_stmt* stmt) noexcept : s(stmt) {
      if (s != nullptr) {
        s->stepping = true;
      }
    }
    ~StmtStepPinGuard() noexcept {
      if (s != nullptr) {
        s->stepping = false;
        if (s->finalized_during_step) {
          s->finalized_during_step = false;
          [[maybe_unused]] const int fin_rc = sqlite3_finalize(s);
        }
      }
    }
    StmtStepPinGuard(const StmtStepPinGuard&) = delete;
    StmtStepPinGuard& operator=(const StmtStepPinGuard&) = delete;
  };
  const StmtStepPinGuard step_pin{pStmt};

  return RunCAbiRc(db, [&]() -> int {
    if (!was_busy && !pStmt->trace_active && trace_enabled) {
      EmitTraceStmtStart(*pStmt);
      if (pStmt->finalized_during_step) {
        return SQLITE_MISUSE;
      }
    }
    if (pStmt->pending_clear_bindings && !was_busy) {
      if (pStmt->statement->ClearBindings().has_value()) {
        pStmt->pending_clear_bindings = false;
      } else {
        [[maybe_unused]] const auto reset_res = pStmt->statement->Reset();
        [[maybe_unused]] const auto clear_res = pStmt->statement->ClearBindings();
        pStmt->pending_clear_bindings = false;
      }
    }
    auto stepped = pStmt->statement->Step();
    if (pStmt->finalized_during_step) {
      return stepped.has_value() ? SQLITE_MISUSE : MapErrorCode(stepped.error().code());
    }
    if (!stepped.has_value()) {
      const int rc = MapErrorCode(stepped.error().code());
      db->SetError(rc, stepped.error().message());
      const int reported_rc = db->extended_result_codes ? db->last_error_code : rc;
      pStmt->last_rc = reported_rc;
      if (pStmt->trace_active) {
        EmitTraceProfileEnd(*pStmt);
      }
      return reported_rc;
    }
    pStmt->last_rc = SQLITE_OK;
    db->SetOk();
    if (!was_busy && pStmt->column_metadata_populated) {
      try {
        // Transparent recompilation may change result column count/names (e.g., ALTER TABLE).
        RefreshColumnMetadata(*pStmt);
      } catch (const std::bad_alloc&) {
        [[maybe_unused]] const auto reset_res = pStmt->statement->Reset();
        pStmt->ClearCachedRow();
        pStmt->stepped_since_reset = false;
        pStmt->last_rc = SQLITE_NOMEM;
        db->SetError(SQLITE_NOMEM, "out of memory");
        if (pStmt->trace_active) {
          EmitTraceProfileEnd(*pStmt);
        }
        return SQLITE_NOMEM;
      } catch (const std::length_error&) {
        [[maybe_unused]] const auto reset_res = pStmt->statement->Reset();
        pStmt->ClearCachedRow();
        pStmt->stepped_since_reset = false;
        pStmt->last_rc = SQLITE_NOMEM;
        db->SetError(SQLITE_NOMEM, "out of memory");
        if (pStmt->trace_active) {
          EmitTraceProfileEnd(*pStmt);
        }
        return SQLITE_NOMEM;
      }
    }
    if (*stepped == WriteStep::Row) {
      pStmt->SetCachedRow(pStmt->statement->row());
      if (db->trace_mask != 0U) {
        EmitTraceRow(*pStmt);
        if (pStmt->finalized_during_step) {
          pStmt->ClearCachedRow();
          return SQLITE_MISUSE;
        }
      }
      return SQLITE_ROW;
    }
    if (pStmt->trace_active) {
      EmitTraceProfileEnd(*pStmt);
    }
    pStmt->stepped_since_reset = false;
    return SQLITE_DONE;
  });
}

[[nodiscard]] bool TryEnsureRowValuesNoexcept(sqlite3_stmt& stmt) noexcept {
  try {
    EnsureRowValuesImpl(stmt);
    return true;
  } catch (const std::bad_alloc&) {
    if (stmt.db != nullptr) {
      stmt.db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return false;
  } catch (const std::length_error&) {
    if (stmt.db != nullptr) {
      stmt.db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return false;
  } catch (...) {
    if (stmt.db != nullptr) {
      stmt.db->SetError(SQLITE_ERROR, "unexpected error materializing column value");
    }
    return false;
  }
}

[[nodiscard]] int ColumnBytesSlow(sqlite3_stmt& stmt, std::size_t col) noexcept {
  if (!TryEnsureRowValuesNoexcept(stmt) || col >= stmt.column_values.size()) {
    return 0;
  }
  const sqlite3_value& val = stmt.column_values[col];
  const int bytes = ValueBytes(val);
  if (bytes == 0 &&
      (val.value.type() == SqlValueType::Integer || val.value.type() == SqlValueType::Real) &&
      !val.cached_text.has_value() && stmt.db != nullptr) {
    stmt.db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return bytes;
}

[[nodiscard]] sqlite3_int64 ColumnInt64Slow(sqlite3_stmt& stmt, std::size_t col) noexcept {
  if (!TryEnsureRowValuesNoexcept(stmt) || col >= stmt.column_values.size()) {
    return 0;
  }
  return ValueAsInt64(stmt.column_values[col]);
}

[[nodiscard]] double ColumnDoubleSlow(sqlite3_stmt& stmt, std::size_t col) noexcept {
  if (!TryEnsureRowValuesNoexcept(stmt) || col >= stmt.column_values.size()) {
    return 0.0;
  }
  return ValueAsDouble(stmt.column_values[col]);
}

[[nodiscard]] const unsigned char* ColumnTextSlow(sqlite3_stmt& stmt, std::size_t col) noexcept {
  if (!TryEnsureRowValuesNoexcept(stmt) || col >= stmt.column_values.size()) {
    return nullptr;
  }
  const sqlite3_value& val = stmt.column_values[col];
  const unsigned char* const txt = ValueAsText(val);
  if (txt == nullptr && val.value.type() != SqlValueType::Null && stmt.db != nullptr) {
    stmt.db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return txt;
}

}  // namespace

void RefreshColumnMetadata(sqlite3_stmt& stmt) { RefreshColumnMetadataImpl(stmt); }

void EnsureRowValues(sqlite3_stmt& stmt) { EnsureRowValuesImpl(stmt); }

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

int sqlite3_prepare(sqlite3* db, const char* zSql, int nByte, sqlite3_stmt** ppStmt,
                    const char** pzTail) {
  return sqlite3_prepare_v3(db, zSql, nByte, 0U, ppStmt, pzTail);
}

int sqlite3_prepare_v2(sqlite3* db, const char* zSql, int nByte, sqlite3_stmt** ppStmt,
                       const char** pzTail) {
  return sqlite3_prepare_v3(db, zSql, nByte, 0U, ppStmt, pzTail);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int sqlite3_prepare_v3(sqlite3* db, const char* zSql, int nByte, unsigned int prepFlags,
                       sqlite3_stmt** ppStmt, const char** pzTail) {
  if (ppStmt != nullptr) {
    *ppStmt = nullptr;
  }
  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    auto* const session = GetUsableSession(db);
    if (session == nullptr || ppStmt == nullptr) {
      if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_MISUSE, "invalid arguments to prepare");
      }
      return SQLITE_MISUSE;
    }
    if (zSql == nullptr) {
      if (pzTail != nullptr) {
        *pzTail = nullptr;
      }
      db->SetOk();
      return SQLITE_OK;
    }

    const std::size_t sql_len = ComputeSqlLength(zSql, nByte);
    const std::string_view sql_slice{zSql, sql_len};
    const WritePrepareOptions prep_options{
        .allow_virtual_tables =
            (prepFlags & static_cast<unsigned int>(SQLITE_PREPARE_NO_VTAB)) == 0U,
    };
    auto prepared = session->Prepare(Utf8View{sql_slice}, prep_options);
    if (!prepared.has_value()) {
      const int mapped = MapErrorCode(prepared.error().code());
      const int rc = mapped == SQLITE_MISUSE ? SQLITE_ERROR : mapped;
      db->SetError(rc, prepared.error().message(), prepared.error().error_offset());
      return rc;
    }
    const std::size_t tail_offset = std::min(prepared->next_offset.value(), sql_len);
    if (!prepared->statement.has_value()) {
      if (pzTail != nullptr) {
        *pzTail = zSql + tail_offset;
      }
      db->SetOk();
      return SQLITE_OK;
    }

    std::unique_ptr<sqlite3_stmt> stmt;
    if (!db->stmt_pool.empty()) {
      stmt = std::move(db->stmt_pool.back());
      db->stmt_pool.pop_back();
    } else {
      stmt = std::make_unique<sqlite3_stmt>();
    }
    stmt->db = db;
    stmt->created_by_vtab = (db->vtab_callback_depth > 0U);
    stmt->statement.emplace(std::move(*prepared->statement));
    db->statements.push_back(stmt.get());
    *ppStmt = stmt.release();
    if (pzTail != nullptr) {
      *pzTail = zSql + tail_offset;
    }
    db->SetOk();
    return SQLITE_OK;
  });
}

int sqlite3_step(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  WriteStatement& stmt = *pStmt->statement;
  sqlite3* const db = pStmt->db;
  const PinnedDbLockGuard lock{db};
  if (pStmt->stepping || pStmt->finalizing) {
    return SQLITE_MISUSE;
  }
  const bool was_busy = pStmt->has_row;
  ++pStmt->stat_vm_steps;
  if (!pStmt->stepped_since_reset) {
    pStmt->stepped_since_reset = true;
    ++pStmt->stat_run_count;
  }
  pStmt->ClearCachedRow();
  pStmt->column_values_populated = false;
  if (!pStmt->column_values.empty()) {
    pStmt->column_values.clear();
  }
  const bool trace_enabled = db->HasAnyTraceHook();
  if (!pStmt->pending_clear_bindings && !trace_enabled && !pStmt->trace_active) {
    WriteStep fast_step = WriteStep::Done;
    std::span<const SqlValue> fast_row{};
    if (stmt.TryStepFast(fast_step, &fast_row)) {
      pStmt->last_rc = SQLITE_OK;
      db->SetOk();
      if (fast_step == WriteStep::Row) {
        pStmt->SetCachedRow(fast_row);
        return SQLITE_ROW;
      }
      pStmt->stepped_since_reset = false;
      return SQLITE_DONE;
    }
  }
  return StepSlow(pStmt, db, was_busy, trace_enabled);
}

int sqlite3_reset(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr) {
    return SQLITE_OK;
  }
  sqlite3* const db = pStmt->db;
  const PinnedDbLockGuard lock{db};
  if (pStmt->stepping || pStmt->finalizing) [[unlikely]] {
    return SQLITE_MISUSE;
  }
  if (!pStmt->trace_active && !pStmt->pending_clear_bindings && pStmt->column_values.empty() &&
      (!pStmt->has_row || (db != nullptr && db->custom_main_file == nullptr)) &&
      pStmt->statement.has_value() && pStmt->statement->TryResetFast()) [[likely]] {
    const int prior_rc = pStmt->last_rc;
    pStmt->ClearCachedRow();
    pStmt->stepped_since_reset = false;
    pStmt->column_values_populated = false;
    pStmt->last_rc = SQLITE_OK;
    if (prior_rc == SQLITE_OK && db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
      db->SetOk();
    }
    return prior_rc;
  }
  return ResetSlowLocked(pStmt, db);
}

int sqlite3_finalize(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr) {
    return SQLITE_OK;
  }
  sqlite3* const db = pStmt->db;
  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    if (pStmt->finalizing) {
      return SQLITE_OK;
    }
    if (pStmt->stepping) {
      pStmt->finalized_during_step = true;
      return SQLITE_OK;
    }
    pStmt->finalizing = true;
    if (pStmt->trace_active) {
      EmitTraceProfileEnd(*pStmt);
    }
    int rc = pStmt->last_rc;
    if (pStmt->statement.has_value()) {
      auto fin = pStmt->statement->Finalize();
      if (!fin.has_value() && rc == SQLITE_OK) {
        rc = MapErrorCode(fin.error().code());
        if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
          db->SetError(rc, fin.error().message());
        }
      }
    }
    std::unique_ptr<sqlite3_stmt> owned_stmt{pStmt};
    if (db != nullptr) {
      std::erase(db->statements, pStmt);
      const bool is_zombie = db->zombie.load(std::memory_order_acquire);
      if (rc == SQLITE_OK && !is_zombie) {
        db->SetOk();
      }
      if (!is_zombie && !db->destroying && db->stmt_pool.size() < 4U) {
        owned_stmt->ResetForPool();
        try {
          db->stmt_pool.push_back(std::move(owned_stmt));
        } catch (const std::bad_alloc&) {
          owned_stmt.reset();
        }
      }
    }
    owned_stmt.reset();
    return rc;
  });
}

int sqlite3_clear_bindings(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  auto cleared = pStmt->statement->ClearBindings();
  if (!cleared.has_value()) {
    if (cleared.error().code() == ErrorCode::Misuse) {
      pStmt->pending_clear_bindings = true;
      return SQLITE_OK;
    }
    const int rc = MapErrorCode(cleared.error().code());
    if (pStmt->db != nullptr && !pStmt->db->zombie.load(std::memory_order_acquire)) {
      pStmt->db->SetError(rc, cleared.error().message());
    }
    return rc;
  }
  pStmt->pending_clear_bindings = false;
  return SQLITE_OK;
}

const char* sqlite3_sql(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->sql_text_populated && pStmt->statement.has_value()) {
    try {
      pStmt->sql_text.assign(pStmt->statement->sql().bytes());
      pStmt->sql_text_populated = true;
    } catch (const std::bad_alloc&) {
      if (pStmt->db != nullptr) {
        pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
      }
      return nullptr;
    }
  }
  return pStmt->sql_text.c_str();
}

char* sqlite3_expanded_sql(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  auto expanded = pStmt->statement->ExpandedSql(pStmt->pending_clear_bindings);
  if (!expanded.has_value()) {
    return nullptr;
  }
  if (pStmt->db != nullptr && pStmt->db->session.has_value()) {
    const int len_limit = pStmt->db->session->Limit(WriteSession::LimitId::Length, -1);
    const int sql_limit = pStmt->db->session->Limit(WriteSession::LimitId::SqlLength, -1);
    if ((len_limit >= 0 && expanded->size() > static_cast<std::size_t>(len_limit)) ||
        (sql_limit >= 0 && expanded->size() > static_cast<std::size_t>(sql_limit))) {
      return nullptr;
    }
  }
  return DuplicateToSqliteMalloc(*expanded);
}

int sqlite3_stmt_readonly(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return 1;
  }
  const DbLockGuard lock{pStmt};
  return pStmt->statement->read_only() ? 1 : 0;
}

int sqlite3_stmt_isexplain(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  return pStmt->statement->explain_mode();
}

int sqlite3_stmt_busy(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  return pStmt->statement->busy() ? 1 : 0;
}

sqlite3* sqlite3_db_handle(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  return pStmt != nullptr ? pStmt->db : nullptr;
}

sqlite3_stmt* sqlite3_next_stmt(sqlite3* pDb, sqlite3_stmt* pStmt) {
  if (pDb == nullptr) {
    return nullptr;
  }
  const DbLockGuard lock{pDb};
  if (pDb->statements.empty()) {
    return nullptr;
  }
  if (pStmt == nullptr) {
    return pDb->statements.front();
  }
  const auto it = std::ranges::find(pDb->statements, pStmt);
  if (it == pDb->statements.end() || std::next(it) == pDb->statements.end()) {
    return nullptr;
  }
  return *std::next(it);
}

int sqlite3_bind_parameter_count(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || !pStmt->statement.has_value()) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  return static_cast<int>(pStmt->statement->parameter_count());
}

const char* sqlite3_bind_parameter_name(sqlite3_stmt* pStmt, int idx) {
  if (pStmt == nullptr || idx < 1) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  try {
    EnsureParamMetadata(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
  if (static_cast<std::size_t>(idx) > pStmt->param_names.size()) {
    return nullptr;
  }
  const auto& name = pStmt->param_names[static_cast<std::size_t>(idx - 1)];
  return name.has_value() ? name->c_str() : nullptr;
}

int sqlite3_bind_parameter_index(sqlite3_stmt* pStmt, const char* zName) {
  if (pStmt == nullptr || zName == nullptr || !pStmt->statement.has_value()) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  return static_cast<int>(pStmt->statement->parameter_index(zName));
}

int sqlite3_bind_null(sqlite3_stmt* pStmt, int idx) { return BindSqlValue(pStmt, idx, SqlValue{}); }

int sqlite3_bind_int(sqlite3_stmt* pStmt, int idx, int value) {
  return sqlite3_bind_int64(pStmt, idx, static_cast<sqlite3_int64>(value));
}

int sqlite3_bind_int64(sqlite3_stmt* pStmt, int idx, sqlite3_int64 value) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  if (idx >= 1) [[likely]] {
    const CallbackFreeDbLockGuard lock{pStmt};
    if (!pStmt->pending_clear_bindings &&
        pStmt->statement->TryBindInt64Fast(static_cast<std::size_t>(idx), value)) [[likely]] {
      pStmt->db->SetOk();
      return SQLITE_OK;
    }
  }
  return BindInt64Slow(pStmt, idx, value);
}

int sqlite3_bind_double(sqlite3_stmt* pStmt, int idx, double value) {
  return BindSqlValue(pStmt, idx, SqlValue::Real(value));
}

int sqlite3_bind_text(sqlite3_stmt* pStmt, int idx, const char* value, int nByte,
                      sqlite3_destructor_type destructor) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  if ((IsStaticDestructor(destructor) || IsTransientDestructor(destructor)) && idx >= 1 &&
      value != nullptr) [[likely]] {
    const std::size_t len = nByte < 0 ? std::strlen(value) : static_cast<std::size_t>(nByte);
    const CallbackFreeDbLockGuard lock{pStmt};
    if (!pStmt->pending_clear_bindings &&
        pStmt->statement->TryBindTextFast(static_cast<std::size_t>(idx),
                                          std::string_view{value, len})) [[likely]] {
      pStmt->db->SetOk();
      return SQLITE_OK;
    }
  }
  return BindTextSlow(pStmt, idx, value, nByte, destructor);
}

int sqlite3_bind_text64(sqlite3_stmt* pStmt, int idx, const char* value, sqlite3_uint64 nByte,
                        sqlite3_destructor_type destructor, unsigned char encoding) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  std::optional<Utf16ByteOrder> utf16_order;
  if (!DecodeTextEncodingByte(encoding, utf16_order)) {
    InvokeCustomDestructor(destructor, value);
    pStmt->db->SetError(SQLITE_MISUSE, "unsupported text encoding");
    return SQLITE_MISUSE;
  }
  if (value == nullptr) {
    return BindSqlValue(pStmt, idx, SqlValue{});
  }
  const sqlite3_uint64 max_bytes = MaxValueBytesForDb(pStmt->db);
  if (nByte > max_bytes) {
    InvokeCustomDestructor(destructor, value);
    pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
    return SQLITE_TOOBIG;
  }
  int rc = SQLITE_OK;
  try {
    std::string text;
    if (utf16_order.has_value()) {
      const auto raw_bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(value),
                                                        static_cast<std::size_t>(nByte)};
      text = Utf16ToUtf8(raw_bytes, *utf16_order);
      if (text.size() > max_bytes) {
        InvokeCustomDestructor(destructor, value);
        pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
        return SQLITE_TOOBIG;
      }
    } else {
      text.assign(value, static_cast<std::size_t>(nByte));
    }
    const SqlValue val = SqlValue::Text(std::move(text));
    rc = BindSqlValue(pStmt, idx, val);
  } catch (const std::bad_alloc&) {
    rc = SQLITE_NOMEM;
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  InvokeCustomDestructor(destructor, value);
  return rc;
}

int sqlite3_bind_blob(sqlite3_stmt* pStmt, int idx, const void* value, int nByte,
                      sqlite3_destructor_type destructor) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  if (value == nullptr) {
    return BindSqlValue(pStmt, idx, SqlValue{});
  }
  if (nByte < 0) {
    InvokeCustomDestructor(destructor, value);
    pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
    return SQLITE_TOOBIG;
  }
  return sqlite3_bind_blob64(pStmt, idx, value, static_cast<sqlite3_uint64>(nByte), destructor);
}

int sqlite3_bind_blob64(sqlite3_stmt* pStmt, int idx, const void* value, sqlite3_uint64 nByte,
                        sqlite3_destructor_type destructor) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    InvokeCustomDestructor(destructor, value);
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  if (value == nullptr) {
    return BindSqlValue(pStmt, idx, SqlValue{});
  }
  if (nByte > MaxValueBytesForDb(pStmt->db)) {
    InvokeCustomDestructor(destructor, value);
    pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
    return SQLITE_TOOBIG;
  }
  int rc = SQLITE_OK;
  try {
    const auto len = static_cast<std::size_t>(nByte);
    ByteBuffer buf{ByteCount{len}};
    if (len > 0U) {
      std::memcpy(buf.mutable_view().data(), value, len);
    }
    const SqlValue val = SqlValue::Blob(std::move(buf));
    rc = BindSqlValue(pStmt, idx, val);
  } catch (const std::bad_alloc&) {
    rc = SQLITE_NOMEM;
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  InvokeCustomDestructor(destructor, value);
  return rc;
}

int sqlite3_bind_zeroblob(sqlite3_stmt* pStmt,
                          int idx,  // NOLINT(bugprone-easily-swappable-parameters)
                          int n) {
  const sqlite3_uint64 len = n > 0 ? static_cast<sqlite3_uint64>(n) : 0U;
  return sqlite3_bind_zeroblob64(pStmt, idx, len);
}

int sqlite3_bind_zeroblob64(sqlite3_stmt* pStmt,
                            int idx,  // NOLINT(bugprone-easily-swappable-parameters)
                            sqlite3_uint64 n) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt};
  if (n > MaxValueBytesForDb(pStmt->db)) {
    pStmt->db->SetError(SQLITE_TOOBIG, "string or blob too big");
    return SQLITE_TOOBIG;
  }
  try {
    ByteBuffer buf{ByteCount{static_cast<std::size_t>(n)}};
    std::ranges::fill(buf.mutable_view(), std::byte{0});
    return BindSqlValue(pStmt, idx, SqlValue::Blob(std::move(buf)));
  } catch (const std::bad_alloc&) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
}

int sqlite3_bind_value(sqlite3_stmt* pStmt, int idx, const sqlite3_value* value) {
  if (value == nullptr) {
    return BindSqlValue(pStmt, idx, SqlValue{});
  }
  return BindSqlValue(pStmt, idx, value->value);
}

int sqlite3_column_count(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  if (pStmt->statement.has_value()) {
    return static_cast<int>(pStmt->statement->result_columns().size());
  }
  return static_cast<int>(pStmt->column_names.size());
}

int sqlite3_data_count(sqlite3_stmt* pStmt) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr) {
    return 0;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  return static_cast<int>(pStmt->cached_row_size);
}

const char* sqlite3_column_name(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  try {
    RefreshColumnMetadata(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
  if (static_cast<std::size_t>(iCol) >= pStmt->column_names.size()) {
    return nullptr;
  }
  return pStmt->column_names[static_cast<std::size_t>(iCol)].c_str();
}

const char* sqlite3_column_decltype(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  try {
    RefreshColumnMetadata(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return nullptr;
  }
  if (static_cast<std::size_t>(iCol) >= pStmt->column_decltypes.size()) {
    return nullptr;
  }
  const auto& decl = pStmt->column_decltypes[static_cast<std::size_t>(iCol)];
  return decl.has_value() ? decl->c_str() : nullptr;
}

int sqlite3_column_type(sqlite3_stmt* pStmt, int iCol) {  // NOLINT(misc-const-correctness)
  if (pStmt == nullptr || iCol < 0) {
    return SQLITE_NULL;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->cached_row_size) {
    return SQLITE_NULL;
  }
  return ValueTypeToSqlite(pStmt->cached_row_data[col].type());
}

int sqlite3_column_bytes(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->cached_row_size) {
    return 0;
  }
  const SqlValue& val = pStmt->cached_row_data[col];
  if (val.type() == SqlValueType::Null) {
    return 0;
  }
  if (const auto tv = val.text_value(); tv.has_value()) {
    return static_cast<int>(tv->size_bytes());
  }
  if (const auto bv = val.blob_value(); bv.has_value()) {
    return static_cast<int>(bv->size());
  }
  return ColumnBytesSlow(*pStmt, col);
}

int sqlite3_column_int(sqlite3_stmt* pStmt, int iCol) {
  return static_cast<int>(sqlite3_column_int64(pStmt, iCol));
}

sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->cached_row_size) {
    return 0;
  }
  const SqlValue& val = pStmt->cached_row_data[col];
  if (const auto iv = val.integer_value(); iv.has_value()) {
    return static_cast<sqlite3_int64>(*iv);
  }
  if (val.type() == SqlValueType::Null) {
    return 0;
  }
  return ColumnInt64Slow(*pStmt, col);
}

double sqlite3_column_double(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0.0;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->cached_row_size) {
    return 0.0;
  }
  const SqlValue& val = pStmt->cached_row_data[col];
  if (const auto rv = val.real_value(); rv.has_value()) {
    return *rv;
  }
  if (const auto iv = val.integer_value(); iv.has_value()) {
    return static_cast<double>(*iv);
  }
  if (val.type() == SqlValueType::Null) {
    return 0.0;
  }
  return ColumnDoubleSlow(*pStmt, col);
}

const unsigned char* sqlite3_column_text(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const CallbackFreeDbLockGuard lock{pStmt};
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= pStmt->cached_row_size) {
    return nullptr;
  }
  const SqlValue& val = pStmt->cached_row_data[col];
  if (val.type() == SqlValueType::Null) {
    return nullptr;
  }
  if (const char* const fast = val.nul_terminated_text_c_str(); fast != nullptr) {
    return reinterpret_cast<const unsigned char*>(fast);
  }
  return ColumnTextSlow(*pStmt, col);
}

const void* sqlite3_column_blob(sqlite3_stmt* pStmt, int iCol) {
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
  if (static_cast<std::size_t>(iCol) >= pStmt->column_values.size()) {
    return nullptr;
  }
  const sqlite3_value& val = pStmt->column_values[static_cast<std::size_t>(iCol)];
  const void* const blob = ValueAsBlob(val);
  if (blob == nullptr &&
      (val.value.type() == SqlValueType::Integer || val.value.type() == SqlValueType::Real) &&
      !val.cached_text.has_value() && pStmt->db != nullptr) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return blob;
}

sqlite3_value* sqlite3_column_value(sqlite3_stmt* pStmt, int iCol) {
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
  if (static_cast<std::size_t>(iCol) >= pStmt->column_values.size()) {
    return nullptr;
  }
  return &pStmt->column_values[static_cast<std::size_t>(iCol)];
}

}  // extern "C"
