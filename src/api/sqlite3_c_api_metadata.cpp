#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {
namespace {

struct RegisteredUriEntry {
  std::size_t encoded_size = 0U;
  std::string database_path{};
  std::string journal_path{};
  std::string wal_path{};
};

struct UriRegistry {
  std::mutex mutex{};
  std::unordered_map<const char*, RegisteredUriEntry> entries{};
};

[[nodiscard]] UriRegistry& GlobalUriRegistry() {
  static UriRegistry reg;
  return reg;
}

[[nodiscard]] int ClampToInt(sqlite3_int64 value) noexcept {
  if (value > static_cast<sqlite3_int64>((std::numeric_limits<int>::max)())) {
    return (std::numeric_limits<int>::max)();
  }
  if (value < static_cast<sqlite3_int64>((std::numeric_limits<int>::min)())) {
    return (std::numeric_limits<int>::min)();
  }
  return static_cast<int>(value);
}

[[nodiscard]] const char* ColumnOptionalMetaUtf8(
    sqlite3_stmt* pStmt, int iCol,
    std::vector<std::optional<std::string>> sqlite3_stmt::* member) noexcept {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value() || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt->db};
  try {
    RefreshColumnMetadata(*pStmt);
    const auto& vec = pStmt->*member;
    const auto idx = static_cast<std::size_t>(iCol);
    if (idx >= vec.size()) {
      return nullptr;
    }
    const auto& entry = vec[idx];
    if (!entry.has_value()) {
      return nullptr;
    }
    return entry->c_str();
  } catch (const std::bad_alloc&) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    return nullptr;
  } catch (...) {
    return nullptr;
  }
}

[[nodiscard]] const void* ColumnOptionalMetaUtf16(
    sqlite3_stmt* pStmt, int iCol,
    std::vector<std::optional<std::string>> sqlite3_stmt::* utf8_member,
    std::vector<std::optional<std::u16string>> sqlite3_stmt::* utf16_member) noexcept {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value() || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt->db};
  try {
    RefreshColumnMetadata(*pStmt);
    const auto& utf8_vec = pStmt->*utf8_member;
    const auto idx = static_cast<std::size_t>(iCol);
    if (idx >= utf8_vec.size()) {
      return nullptr;
    }
    const auto& utf8_entry = utf8_vec[idx];
    if (!utf8_entry.has_value()) {
      return nullptr;
    }
    auto& utf16_vec = pStmt->*utf16_member;
    if (utf16_vec.size() < utf8_vec.size()) {
      utf16_vec.resize(utf8_vec.size());
    }
    auto& utf16_entry = utf16_vec[idx];
    if (!utf16_entry.has_value()) {
      utf16_entry = Utf8ToUtf16(*utf8_entry, Utf16ByteOrder::Native);
    }
    return static_cast<const void*>(utf16_entry->c_str());
  } catch (const std::bad_alloc&) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    return nullptr;
  } catch (...) {
    return nullptr;
  }
}

[[nodiscard]] const char* InternTableMetaString(sqlite3& db, std::string value) {
  for (const auto& existing : db.table_meta_strings) {
    if (*existing == value) {
      return existing->c_str();
    }
  }
  auto owned = std::make_unique<std::string>(std::move(value));
  const char* const ptr = owned->c_str();
  db.table_meta_strings.push_back(std::move(owned));
  return ptr;
}

[[nodiscard]] int MapLockStateToSqlite(DatabaseLock lock) noexcept {
  switch (lock) {
    case DatabaseLock::None:
      return SQLITE_LOCK_NONE;
    case DatabaseLock::Shared:
      return SQLITE_LOCK_SHARED;
    case DatabaseLock::Reserved:
      return SQLITE_LOCK_RESERVED;
    case DatabaseLock::Pending:
      return SQLITE_LOCK_PENDING;
    case DatabaseLock::Exclusive:
      return SQLITE_LOCK_EXCLUSIVE;
  }
  return SQLITE_LOCK_NONE;
}

[[nodiscard]] std::string NormalizeSqlText(std::string_view sql) {
  std::string out;
  out.reserve(sql.size());
  bool in_space = true;
  const auto emit_space = [&]() {
    if (!in_space && !out.empty()) {
      out.push_back(' ');
      in_space = true;
    }
  };
  std::size_t i = 0U;
  while (i < sql.size()) {
    const char ch = sql[i];
    // Skip line comments (-- ...\n) and block comments (/* ... */), separating adjacent tokens.
    if (ch == '-' && i + 1U < sql.size() && sql[i + 1U] == '-') {
      i += 2U;
      while (i < sql.size() && sql[i] != '\n') {
        ++i;
      }
      emit_space();
      continue;
    }
    if (ch == '/' && i + 1U < sql.size() && sql[i + 1U] == '*') {
      i += 2U;
      while (i + 1U < sql.size() && !(sql[i] == '*' && sql[i + 1U] == '/')) {
        ++i;
      }
      if (i + 1U < sql.size()) {
        i += 2U;
      } else {
        i = sql.size();
      }
      emit_space();
      continue;
    }
    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f') {
      emit_space();
      ++i;
      continue;
    }
    // Replace string literals with '?' (normalized SQL convention).
    if (ch == '\'') {
      ++i;
      while (i < sql.size()) {
        if (sql[i] == '\'') {
          if (i + 1U < sql.size() && sql[i + 1U] == '\'') {
            i += 2U;
            continue;
          }
          ++i;
          break;
        }
        ++i;
      }
      out.push_back('?');
      in_space = false;
      continue;
    }
    // Preserve double-quoted and backtick-quoted identifiers verbatim.
    if (ch == '"' || ch == '`') {
      const char quote = ch;
      out.push_back(quote);
      ++i;
      while (i < sql.size()) {
        out.push_back(sql[i]);
        if (sql[i] == quote) {
          if (i + 1U < sql.size() && sql[i + 1U] == quote) {
            out.push_back(sql[i + 1U]);
            i += 2U;
            continue;
          }
          ++i;
          break;
        }
        ++i;
      }
      in_space = false;
      continue;
    }
    // Preserve bracket-quoted identifiers ([...]) verbatim.
    if (ch == '[') {
      out.push_back(ch);
      ++i;
      while (i < sql.size()) {
        out.push_back(sql[i]);
        if (sql[i] == ']') {
          ++i;
          break;
        }
        ++i;
      }
      in_space = false;
      continue;
    }
    out.push_back(ch);
    in_space = false;
    ++i;
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

}  // namespace

void RegisterUriFilename(const char* ptr, std::size_t encoded_size,
                         std::string_view database_path) {
  if (ptr == nullptr || encoded_size == 0U) {
    return;
  }
  const std::string_view base = database_path.empty() ? std::string_view{ptr} : database_path;
  RegisteredUriEntry entry{
      .encoded_size = encoded_size,
      .database_path = std::string{base},
      .journal_path = base.empty() ? std::string{} : (std::string{base} + "-journal"),
      .wal_path = base.empty() ? std::string{} : (std::string{base} + "-wal"),
  };
  auto& reg = GlobalUriRegistry();
  const std::scoped_lock lock{reg.mutex};
  reg.entries[ptr] = std::move(entry);
}

void UnregisterUriFilename(const char* ptr) noexcept {
  if (ptr == nullptr) {
    return;
  }
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    reg.entries.erase(ptr);
  } catch (...) {
    return;
  }
}

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

// ============================================================================
// Column origin metadata (SQLITE_ENABLE_COLUMN_METADATA)
// ============================================================================

const char* sqlite3_column_database_name(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf8(pStmt, iCol, &sqlite3_stmt::column_databases);
}

const void* sqlite3_column_database_name16(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf16(pStmt, iCol, &sqlite3_stmt::column_databases,
                                 &sqlite3_stmt::column_databases_utf16);
}

const char* sqlite3_column_table_name(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf8(pStmt, iCol, &sqlite3_stmt::column_tables);
}

const void* sqlite3_column_table_name16(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf16(pStmt, iCol, &sqlite3_stmt::column_tables,
                                 &sqlite3_stmt::column_tables_utf16);
}

const char* sqlite3_column_origin_name(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf8(pStmt, iCol, &sqlite3_stmt::column_origins);
}

const void* sqlite3_column_origin_name16(sqlite3_stmt* pStmt, int iCol) {
  return ColumnOptionalMetaUtf16(pStmt, iCol, &sqlite3_stmt::column_origins,
                                 &sqlite3_stmt::column_origins_utf16);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
int sqlite3_table_column_metadata(sqlite3* db, const char* zDbName, const char* zTableName,
                                  const char* zColumnName, const char** pzDataType,
                                  const char** pzCollSeq, int* pNotNull, int* pPrimaryKey,
                                  int* pAutoinc) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  if (pzDataType != nullptr) *pzDataType = nullptr;
  if (pzCollSeq != nullptr) *pzCollSeq = nullptr;
  if (pNotNull != nullptr) *pNotNull = 0;
  if (pPrimaryKey != nullptr) *pPrimaryKey = 0;
  if (pAutoinc != nullptr) *pAutoinc = 0;

  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    auto* const session = GetUsableSession(db);
    if (session == nullptr || zTableName == nullptr) {
      if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_MISUSE, "invalid arguments to sqlite3_table_column_metadata");
      }
      return SQLITE_MISUSE;
    }

    const std::optional<std::string_view> schema =
        zDbName != nullptr ? std::optional<std::string_view>{zDbName} : std::nullopt;
    const std::optional<std::string_view> col =
        zColumnName != nullptr ? std::optional<std::string_view>{zColumnName} : std::nullopt;
    auto meta = session->TableColumnMetadata(schema, zTableName, col);
    if (!meta.has_value()) {
      const int rc = MapErrorCode(meta.error().code());
      db->SetError(rc, meta.error().message());
      return rc;
    }

    try {
      if (pzDataType != nullptr) {
        *pzDataType = meta->declared_type.has_value()
                          ? InternTableMetaString(*db, *meta->declared_type)
                          : nullptr;
      }
      if (pzCollSeq != nullptr) {
        *pzCollSeq = InternTableMetaString(*db, meta->collation);
      }
    } catch (const std::bad_alloc&) {
      if (pzDataType != nullptr) *pzDataType = nullptr;
      if (pzCollSeq != nullptr) *pzCollSeq = nullptr;
      db->SetError(SQLITE_NOMEM, "out of memory");
      return SQLITE_NOMEM;
    } catch (const std::length_error&) {
      if (pzDataType != nullptr) *pzDataType = nullptr;
      if (pzCollSeq != nullptr) *pzCollSeq = nullptr;
      db->SetError(SQLITE_NOMEM, "out of memory");
      return SQLITE_NOMEM;
    }
    if (pNotNull != nullptr) *pNotNull = meta->not_null ? 1 : 0;
    if (pPrimaryKey != nullptr) *pPrimaryKey = meta->primary_key ? 1 : 0;
    if (pAutoinc != nullptr) *pAutoinc = meta->autoincrement ? 1 : 0;
    db->SetOk();
    return SQLITE_OK;
  });
}

// ============================================================================
// Status, Memory Limits, Diagnostics, File Control, and Value Introspection
// ============================================================================

int sqlite3_status64(int op, sqlite3_int64* pCurrent, sqlite3_int64* pHighwater, int resetFlag) {
  if (pCurrent == nullptr || pHighwater == nullptr) {
    return SQLITE_MISUSE;
  }
  const MemoryAllocationStats mem = QueryMemoryStats(op, resetFlag != 0);
  switch (op) {
    case SQLITE_STATUS_MEMORY_USED:
      *pCurrent = mem.used;
      *pHighwater = mem.highwater;
      return SQLITE_OK;
    case SQLITE_STATUS_MALLOC_COUNT:
      *pCurrent = mem.count;
      *pHighwater = mem.count_highwater;
      return SQLITE_OK;
    case SQLITE_STATUS_MALLOC_SIZE:
      *pCurrent = 0;
      *pHighwater = mem.max_alloc;
      return SQLITE_OK;
    case SQLITE_STATUS_PAGECACHE_USED:
    case SQLITE_STATUS_PAGECACHE_OVERFLOW:
    case SQLITE_STATUS_SCRATCH_USED:
    case SQLITE_STATUS_SCRATCH_OVERFLOW:
    case SQLITE_STATUS_PARSER_STACK:
    case SQLITE_STATUS_PAGECACHE_SIZE:
    case SQLITE_STATUS_SCRATCH_SIZE:
      *pCurrent = 0;
      *pHighwater = 0;
      return SQLITE_OK;
    default:
      return SQLITE_MISUSE;
  }
}

int sqlite3_status(int op, int* pCurrent, int* pHighwater, int resetFlag) {
  if (pCurrent == nullptr || pHighwater == nullptr) {
    return SQLITE_MISUSE;
  }
  sqlite3_int64 cur64 = 0;
  sqlite3_int64 hi64 = 0;
  const int rc = sqlite3_status64(op, &cur64, &hi64, resetFlag);
  if (rc == SQLITE_OK) {
    *pCurrent = ClampToInt(cur64);
    *pHighwater = ClampToInt(hi64);
  }
  return rc;
}

int sqlite3_db_status(sqlite3* db, int op, int* pCur, int* pHiwtr, int resetFlg) {
  if (pCur == nullptr || pHiwtr == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  static_cast<void>(resetFlg);
  const auto snap = session->DatabaseStatus("main");
  switch (op) {
    case SQLITE_DBSTATUS_CACHE_USED:
    case SQLITE_DBSTATUS_CACHE_USED_SHARED:
      *pCur = ClampToInt(static_cast<sqlite3_int64>(snap.cache_used_bytes));
      *pHiwtr = 0;
      return SQLITE_OK;
    case SQLITE_DBSTATUS_SCHEMA_USED:
      *pCur = ClampToInt(static_cast<sqlite3_int64>(snap.schema_used_bytes));
      *pHiwtr = 0;
      return SQLITE_OK;
    case SQLITE_DBSTATUS_STMT_USED: {
      std::size_t stmt_bytes = 0U;
      for (const sqlite3_stmt* s : db->statements) {
        if (s != nullptr && s->statement.has_value()) {
          stmt_bytes += s->statement->memory_used_bytes();
        }
      }
      *pCur = ClampToInt(static_cast<sqlite3_int64>(stmt_bytes));
      *pHiwtr = 0;
      return SQLITE_OK;
    }
    case SQLITE_DBSTATUS_DEFERRED_FKS:
      *pCur = ClampToInt(snap.deferred_fks);
      *pHiwtr = 0;
      return SQLITE_OK;
    case SQLITE_DBSTATUS_LOOKASIDE_USED:
    case SQLITE_DBSTATUS_LOOKASIDE_HIT:
    case SQLITE_DBSTATUS_LOOKASIDE_MISS_SIZE:
    case SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL:
    case SQLITE_DBSTATUS_CACHE_HIT:
    case SQLITE_DBSTATUS_CACHE_MISS:
    case SQLITE_DBSTATUS_CACHE_WRITE:
    case SQLITE_DBSTATUS_CACHE_SPILL:
    case SQLITE_DBSTATUS_TEMPBUF_SPILL:
      *pCur = 0;
      *pHiwtr = 0;
      return SQLITE_OK;
    default:
      return SQLITE_ERROR;
  }
}

int sqlite3_stmt_status(sqlite3_stmt* pStmt,
                        int op,  // NOLINT(bugprone-easily-swappable-parameters)
                        int resetFlg) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return 0;
  }
  const DbLockGuard lock{pStmt->db};
  switch (op) {
    case SQLITE_STMTSTATUS_VM_STEP: {
      const int v = ClampToInt(static_cast<sqlite3_int64>(pStmt->stat_vm_steps));
      if (resetFlg != 0) {
        pStmt->stat_vm_steps = 0U;
      }
      return v;
    }
    case SQLITE_STMTSTATUS_RUN: {
      const int v = ClampToInt(static_cast<sqlite3_int64>(pStmt->stat_run_count));
      if (resetFlg != 0) {
        pStmt->stat_run_count = 0U;
      }
      return v;
    }
    case SQLITE_STMTSTATUS_REPREPARE: {
      const std::uint64_t total = pStmt->statement->reprepare_count();
      const std::uint64_t delta =
          total >= pStmt->stat_reprepare_baseline ? (total - pStmt->stat_reprepare_baseline) : 0U;
      if (resetFlg != 0) {
        pStmt->stat_reprepare_baseline = total;
      }
      return ClampToInt(static_cast<sqlite3_int64>(delta));
    }
    case SQLITE_STMTSTATUS_MEMUSED:
      return ClampToInt(static_cast<sqlite3_int64>(pStmt->statement->memory_used_bytes()));
    case SQLITE_STMTSTATUS_FULLSCAN_STEP:
    case SQLITE_STMTSTATUS_SORT:
    case SQLITE_STMTSTATUS_AUTOINDEX:
    case SQLITE_STMTSTATUS_FILTER_MISS:
    case SQLITE_STMTSTATUS_FILTER_HIT:
    default:
      return 0;
  }
}

const char* sqlite3_db_name(sqlite3* db, int N) {
  if (N < 0) {
    return nullptr;
  }
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  const auto name = session->SchemaNameAt(static_cast<std::size_t>(N));
  return name.has_value() ? name->data() : nullptr;
}

int sqlite3_db_cacheflush(sqlite3* db) {
  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    auto* const session = GetUsableSession(db);
    if (session == nullptr) {
      return SQLITE_MISUSE;
    }
    const auto st = session->FlushCache("main");
    if (!st.has_value()) {
      const int rc = MapErrorCode(st.error().code());
      db->SetError(rc, st.error().message());
      return rc;
    }
    return SQLITE_OK;
  });
}

int sqlite3_db_release_memory(sqlite3* db) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  db->stmt_pool.clear();
  session->ReleaseMemory();
  return SQLITE_OK;
}

int sqlite3_release_memory(int N) {
  static_cast<void>(N);
  return 0;
}

sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64 N) { return ConfigureSoftHeapLimit64(N); }

sqlite3_int64 sqlite3_hard_heap_limit64(sqlite3_int64 N) { return ConfigureHardHeapLimit64(N); }

int sqlite3_error_offset(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return -1;
  }
  const DbLockGuard lock{db};
  return db->last_error_offset;
}

int sqlite3_system_errno(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return 0;
  }
  const DbLockGuard lock{db};
  return db->last_system_errno;
}

void sqlite3_randomness(int N, void* P) { FillRandomBytes(N, P); }

int sqlite3_file_control(sqlite3* db, const char* zDbName, int op, void* pArg) {
  const PinnedDbLockGuard lock{db};
  return RunCAbiRc(db, [&]() -> int {
    const auto* const session = GetUsableSession(db);
    if (session == nullptr) {
      return SQLITE_MISUSE;
    }
    const std::string_view schema =
        zDbName != nullptr ? std::string_view{zDbName} : std::string_view{"main"};
    if (schema.empty() || !session->HasSchema(schema)) {
      return SQLITE_ERROR;
    }
    const bool is_main = AsciiCaseInsensitiveEqual(schema, "main");
    if (op == SQLITE_FCNTL_FILE_POINTER) {
      if (pArg == nullptr) {
        return SQLITE_MISUSE;
      }
      if (is_main && db->custom_main_file != nullptr) {
        const std::scoped_lock f_lock{db->custom_main_file->mutex};
        *static_cast<sqlite3_file**>(pArg) = db->custom_main_file->file;
        return db->custom_main_file->file != nullptr ? SQLITE_OK : SQLITE_ERROR;
      }
      *static_cast<sqlite3_file**>(pArg) = nullptr;
      return SQLITE_OK;
    }
    if (op == SQLITE_FCNTL_VFS_POINTER) {
      if (pArg == nullptr) {
        return SQLITE_MISUSE;
      }
      *static_cast<sqlite3_vfs**>(pArg) =
          db->active_vfs != nullptr ? db->active_vfs : BuiltinDefaultVfs();
      return SQLITE_OK;
    }
    if (op == SQLITE_FCNTL_DATA_VERSION) {
      if (pArg == nullptr) {
        return SQLITE_MISUSE;
      }
      const auto snap = session->DatabaseStatus(schema);
      *static_cast<std::uint32_t*>(pArg) = static_cast<std::uint32_t>(snap.data_version);
      return SQLITE_OK;
    }

    // Forward all remaining opcodes (including VFSNAME, LOCKSTATE, HAS_MOVED, and custom opcodes)
    // to the active custom VFS's xFileControl first, matching SQLite 3.54.0 dispatch semantics.
    // Snapshot file pointer and callback before releasing custom_main_file->mutex so re-entrant
    // sqlite3_file_control calls from inside xFileControl cannot self-deadlock.
    if (is_main && db->custom_main_file != nullptr) {
      sqlite3_file* f = nullptr;
      int (*x_file_control)(sqlite3_file*, int, void*) = nullptr;
      {
        const std::scoped_lock f_lock{db->custom_main_file->mutex};
        f = db->custom_main_file->file;
        if (f != nullptr && f->pMethods != nullptr) {
          x_file_control = f->pMethods->xFileControl;
        }
      }
      if (f != nullptr && x_file_control != nullptr) {
        if (op == SQLITE_FCNTL_VFSNAME && pArg != nullptr) {
          *static_cast<char**>(pArg) = nullptr;
        }
        const int vfs_rc = x_file_control(f, op, pArg);
        if (vfs_rc != SQLITE_NOTFOUND) {
          return vfs_rc;
        }
      }
    }

    switch (op) {
      case SQLITE_FCNTL_VFSNAME: {
        if (pArg == nullptr) {
          return SQLITE_MISUSE;
        }
        const char* const name = !db->vfs_name.empty() ? db->vfs_name.c_str() : "default";
        *static_cast<char**>(pArg) = sqlite3_mprintf("%s", name);
        return *static_cast<char**>(pArg) != nullptr ? SQLITE_OK : SQLITE_NOMEM;
      }
      case SQLITE_FCNTL_LOCKSTATE: {
        if (pArg == nullptr) {
          return SQLITE_MISUSE;
        }
        const auto snap = session->DatabaseStatus(schema);
        *static_cast<int*>(pArg) = MapLockStateToSqlite(snap.lock_state);
        return SQLITE_OK;
      }
      case SQLITE_FCNTL_HAS_MOVED: {
        if (pArg == nullptr) {
          return SQLITE_MISUSE;
        }
        *static_cast<int*>(pArg) = 0;
        return SQLITE_OK;
      }
      case SQLITE_FCNTL_SIZE_HINT:
      case SQLITE_FCNTL_CHUNK_SIZE:
      case SQLITE_FCNTL_PERSIST_WAL:
      case SQLITE_FCNTL_POWERSAFE_OVERWRITE:
      case SQLITE_FCNTL_SYNC:
      case SQLITE_FCNTL_COMMIT_PHASETWO:
        return SQLITE_OK;
      default:
        return SQLITE_NOTFOUND;
    }
  });
}

const char* sqlite3_normalized_sql(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt->db};
  try {
    if (pStmt->normalized_sql_cache.empty()) {
      const char* const raw = sqlite3_sql(pStmt);
      if (raw == nullptr) {
        return nullptr;
      }
      pStmt->normalized_sql_cache = NormalizeSqlText(raw);
    }
    return pStmt->normalized_sql_cache.c_str();
  } catch (...) {
    return nullptr;
  }
}

int sqlite3_value_frombind(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  static_cast<void>(value);
  return 0;
}

int sqlite3_value_nochange(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  static_cast<void>(value);
  return 0;
}

int sqlite3_value_encoding(sqlite3_value* value) {  // NOLINT(misc-const-correctness)
  static_cast<void>(value);
  return SQLITE_UTF8;
}

// ============================================================================
// URI Filename Parameter Helpers
// ============================================================================

const char* sqlite3_uri_parameter(sqlite3_filename zFilename, const char* zParam) {
  if (zFilename == nullptr || zParam == nullptr || zParam[0] == '\0') {
    return nullptr;
  }
  std::size_t total_len = 0U;
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    const auto it = reg.entries.find(zFilename);
    if (it == reg.entries.end()) {
      return nullptr;
    }
    total_len = it->second.encoded_size;
  } catch (...) {
    return nullptr;
  }
  const std::size_t base_len = std::strlen(zFilename);
  std::size_t pos = base_len + 1U;
  while (pos < total_len && zFilename[pos] != '\0') {
    const char* const key = zFilename + pos;
    const std::size_t klen = std::strlen(key);
    pos += klen + 1U;
    if (pos >= total_len) {
      break;
    }
    const char* const val = zFilename + pos;
    const std::size_t vlen = std::strlen(val);
    pos += vlen + 1U;
    if (std::strcmp(key, zParam) == 0) {
      return val;
    }
  }
  return nullptr;
}

int sqlite3_uri_boolean(sqlite3_filename zFilename, const char* zParam, int bDefault) {
  const char* const z = sqlite3_uri_parameter(zFilename, zParam);
  if (z == nullptr || z[0] == '\0') {
    return bDefault != 0 ? 1 : 0;
  }
  if (AsciiCaseInsensitiveEqual(z, "yes") || AsciiCaseInsensitiveEqual(z, "true") ||
      AsciiCaseInsensitiveEqual(z, "on")) {
    return 1;
  }
  if (AsciiCaseInsensitiveEqual(z, "no") || AsciiCaseInsensitiveEqual(z, "false") ||
      AsciiCaseInsensitiveEqual(z, "off")) {
    return 0;
  }
  if (z[0] >= '0' && z[0] <= '9') {
    sqlite3_int64 v = 0;
    const auto [ptr, ec] = std::from_chars(z, z + std::strlen(z), v);
    if (ec == std::errc{}) {
      return v != 0 ? 1 : 0;
    }
  }
  return bDefault != 0 ? 1 : 0;
}

sqlite3_int64 sqlite3_uri_int64(sqlite3_filename zFilename, const char* zParam,
                                sqlite3_int64 bDefault) {
  const char* const z = sqlite3_uri_parameter(zFilename, zParam);
  if (z == nullptr || z[0] == '\0') {
    return bDefault;
  }
  const std::string_view sv{z};
  std::size_t pos = 0U;
  bool negative = false;
  if (sv[pos] == '-' || sv[pos] == '+') {
    negative = sv[pos] == '-';
    ++pos;
  }
  if (pos < sv.size() && sv[pos] == '0' && pos + 1U < sv.size() &&
      (sv[pos + 1U] == 'x' || sv[pos + 1U] == 'X')) {
    pos += 2U;
    if (pos >= sv.size()) {
      return bDefault;
    }
    std::uint64_t mag = 0U;
    const auto [ptr, ec] = std::from_chars(sv.data() + pos, sv.data() + sv.size(), mag, 16);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
      return bDefault;
    }
    constexpr auto kMaxPos =
        static_cast<std::uint64_t>((std::numeric_limits<sqlite3_int64>::max)());
    if (!negative) {
      return mag <= kMaxPos ? static_cast<sqlite3_int64>(mag) : bDefault;
    }
    if (mag == kMaxPos + 1U) {
      return (std::numeric_limits<sqlite3_int64>::min)();
    }
    return mag <= kMaxPos ? -static_cast<sqlite3_int64>(mag) : bDefault;
  }
  const std::string_view dec_sv =
      (sv.starts_with('+') && sv.size() > 1U && sv[1] != '-' && sv[1] != '+') ? sv.substr(1U) : sv;
  sqlite3_int64 parsed = 0;
  const auto [ptr, ec] = std::from_chars(dec_sv.data(), dec_sv.data() + dec_sv.size(), parsed);
  if (ec == std::errc{} && ptr == dec_sv.data() + dec_sv.size()) {
    return parsed;
  }
  return bDefault;
}

const char* sqlite3_uri_key(sqlite3_filename zFilename, int N) {
  if (zFilename == nullptr || N < 0) {
    return nullptr;
  }
  std::size_t total_len = 0U;
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    const auto it = reg.entries.find(zFilename);
    if (it == reg.entries.end()) {
      return nullptr;
    }
    total_len = it->second.encoded_size;
  } catch (...) {
    return nullptr;
  }
  const std::size_t base_len = std::strlen(zFilename);
  std::size_t pos = base_len + 1U;
  int idx = 0;
  while (pos < total_len && zFilename[pos] != '\0') {
    const char* const key = zFilename + pos;
    const std::size_t klen = std::strlen(key);
    pos += klen + 1U;
    if (idx == N) {
      return key;
    }
    if (pos >= total_len) {
      break;
    }
    pos += std::strlen(zFilename + pos) + 1U;
    ++idx;
  }
  return nullptr;
}

const char* sqlite3_filename_database(sqlite3_filename zFilename) {
  if (zFilename == nullptr) {
    return nullptr;
  }
  if (zFilename[0] == '\0') {
    return "";
  }
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    const auto it = reg.entries.find(zFilename);
    if (it != reg.entries.end() && !it->second.database_path.empty()) {
      return it->second.database_path.c_str();
    }
  } catch (...) {
    return zFilename;
  }
  return zFilename;
}

const char* sqlite3_filename_journal(sqlite3_filename zFilename) {
  if (zFilename == nullptr) {
    return nullptr;
  }
  if (zFilename[0] == '\0') {
    return "";
  }
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    const auto it = reg.entries.find(zFilename);
    if (it == reg.entries.end() || it->second.journal_path.empty()) {
      return nullptr;
    }
    return it->second.journal_path.c_str();
  } catch (...) {
    return nullptr;
  }
}

const char* sqlite3_filename_wal(sqlite3_filename zFilename) {
  if (zFilename == nullptr) {
    return nullptr;
  }
  if (zFilename[0] == '\0') {
    return "";
  }
  try {
    auto& reg = GlobalUriRegistry();
    const std::scoped_lock lock{reg.mutex};
    const auto it = reg.entries.find(zFilename);
    if (it == reg.entries.end() || it->second.wal_path.empty()) {
      return nullptr;
    }
    return it->second.wal_path.c_str();
  } catch (...) {
    return nullptr;
  }
}

}  // extern "C"
