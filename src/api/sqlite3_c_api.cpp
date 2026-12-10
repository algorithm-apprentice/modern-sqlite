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

int MapErrorCode(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Generic:
      return SQLITE_ERROR;
    case ErrorCode::Internal:
      return SQLITE_INTERNAL;
    case ErrorCode::PermissionDenied:
      return SQLITE_PERM;
    case ErrorCode::Aborted:
      return SQLITE_ABORT;
    case ErrorCode::Busy:
      return SQLITE_BUSY;
    case ErrorCode::Locked:
      return SQLITE_LOCKED;
    case ErrorCode::OutOfMemory:
      return SQLITE_NOMEM;
    case ErrorCode::ReadOnly:
      return SQLITE_READONLY;
    case ErrorCode::Interrupted:
      return SQLITE_INTERRUPT;
    case ErrorCode::Io:
      return SQLITE_IOERR;
    case ErrorCode::Corruption:
      return SQLITE_CORRUPT;
    case ErrorCode::NotFound:
      return SQLITE_NOTFOUND;
    case ErrorCode::Full:
      return SQLITE_FULL;
    case ErrorCode::CannotOpen:
      return SQLITE_CANTOPEN;
    case ErrorCode::Protocol:
      return SQLITE_PROTOCOL;
    case ErrorCode::Empty:
      return SQLITE_EMPTY;
    case ErrorCode::SchemaChanged:
      return SQLITE_SCHEMA;
    case ErrorCode::TooLarge:
      return SQLITE_TOOBIG;
    case ErrorCode::Constraint:
      return SQLITE_CONSTRAINT;
    case ErrorCode::TypeMismatch:
      return SQLITE_MISMATCH;
    case ErrorCode::Misuse:
      return SQLITE_MISUSE;
    case ErrorCode::NoLargeFileSupport:
      return SQLITE_NOLFS;
    case ErrorCode::Authorization:
      return SQLITE_AUTH;
    case ErrorCode::Format:
      return SQLITE_FORMAT;
    case ErrorCode::OutOfRange:
      return SQLITE_RANGE;
    case ErrorCode::NotDatabase:
      return SQLITE_NOTADB;
  }
  return SQLITE_ERROR;
}

ErrorCode ReverseErrorCode(int rc) noexcept {
  const unsigned int primary = static_cast<unsigned int>(rc) & 0xFFU;
  if (primary >= 1U && primary <= 26U) {
    return static_cast<ErrorCode>(primary);
  }
  return ErrorCode::Generic;
}

namespace {

struct ScalarCallbackOwner final {
  sqlite3* db = nullptr;
  void* app = nullptr;
  void (*x_func)(sqlite3_context*, int, sqlite3_value**) = nullptr;
  void (*x_destroy)(void*) = nullptr;

  ScalarCallbackOwner() = default;
  ScalarCallbackOwner(const ScalarCallbackOwner&) = delete;
  ScalarCallbackOwner& operator=(const ScalarCallbackOwner&) = delete;
  ScalarCallbackOwner(ScalarCallbackOwner&&) = delete;
  ScalarCallbackOwner& operator=(ScalarCallbackOwner&&) = delete;

  ~ScalarCallbackOwner() {
    if (x_destroy != nullptr) {
      x_destroy(app);
    }
  }
};

struct AggregateCallbackOwner final {
  sqlite3* db = nullptr;
  void* app = nullptr;
  void (*x_step)(sqlite3_context*, int, sqlite3_value**) = nullptr;
  void (*x_final)(sqlite3_context*) = nullptr;
  void (*x_destroy)(void*) = nullptr;

  AggregateCallbackOwner() = default;
  AggregateCallbackOwner(const AggregateCallbackOwner&) = delete;
  AggregateCallbackOwner& operator=(const AggregateCallbackOwner&) = delete;
  AggregateCallbackOwner(AggregateCallbackOwner&&) = delete;
  AggregateCallbackOwner& operator=(AggregateCallbackOwner&&) = delete;

  ~AggregateCallbackOwner() {
    if (x_destroy != nullptr) {
      x_destroy(app);
    }
  }
};

class CCollationAdapter final : public Collation {
 public:
  CCollationAdapter(std::string name, void* arg,
                    int (*compare)(void*, int, const void*, int, const void*),
                    void (*destroy)(void*),
                    std::optional<Utf16ByteOrder> utf16_order = std::nullopt) noexcept
      : name_(std::move(name)),
        arg_(arg),
        compare_(compare),
        destroy_(destroy),
        utf16_order_(utf16_order) {}

  CCollationAdapter(const CCollationAdapter&) = delete;
  CCollationAdapter& operator=(const CCollationAdapter&) = delete;
  CCollationAdapter(CCollationAdapter&&) = delete;
  CCollationAdapter& operator=(CCollationAdapter&&) = delete;

  ~CCollationAdapter() override {
    if (destroy_ != nullptr) {
      destroy_(arg_);
    }
  }

  [[nodiscard]] std::string_view name() const noexcept override { return name_; }

  [[nodiscard]] std::weak_ordering Compare(Utf8View left, Utf8View right) const noexcept override {
    constexpr auto kMaxInt = static_cast<std::size_t>((std::numeric_limits<int>::max)());
    if (utf16_order_.has_value()) {
      try {
        const std::u16string lhs16 = Utf8ToUtf16(left.bytes(), *utf16_order_);
        const std::u16string rhs16 = Utf8ToUtf16(right.bytes(), *utf16_order_);
        const auto lhs_len = static_cast<int>(std::min<std::size_t>(lhs16.size() * 2U, kMaxInt));
        const auto rhs_len = static_cast<int>(std::min<std::size_t>(rhs16.size() * 2U, kMaxInt));
        const void* const lhs_ptr = lhs16.empty() ? static_cast<const void*>(u"") : lhs16.data();
        const void* const rhs_ptr = rhs16.empty() ? static_cast<const void*>(u"") : rhs16.data();
        const int cmp = compare_(arg_, lhs_len, lhs_ptr, rhs_len, rhs_ptr);
        if (cmp < 0) {
          return std::weak_ordering::less;
        }
        if (cmp > 0) {
          return std::weak_ordering::greater;
        }
        return std::weak_ordering::equivalent;
      } catch (...) {
        return left.bytes() <=> right.bytes();
      }
    }
    const auto lhs_len = static_cast<int>(std::min<std::size_t>(left.size_bytes(), kMaxInt));
    const auto rhs_len = static_cast<int>(std::min<std::size_t>(right.size_bytes(), kMaxInt));
    const void* const lhs_ptr = left.bytes().data() != nullptr ? left.bytes().data() : "";
    const void* const rhs_ptr = right.bytes().data() != nullptr ? right.bytes().data() : "";
    const int cmp = compare_(arg_, lhs_len, lhs_ptr, rhs_len, rhs_ptr);
    if (cmp < 0) {
      return std::weak_ordering::less;
    }
    if (cmp > 0) {
      return std::weak_ordering::greater;
    }
    return std::weak_ordering::equivalent;
  }

 private:
  std::string name_;
  void* arg_ = nullptr;
  int (*compare_)(void*, int, const void*, int, const void*) = nullptr;
  void (*destroy_)(void*) = nullptr;
  std::optional<Utf16ByteOrder> utf16_order_{};
};

struct ExecDepthGuard final {
  sqlite3* db = nullptr;
  bool* should_delete = nullptr;
  ExecDepthGuard(sqlite3* target, bool* delete_flag) noexcept
      : db(target), should_delete(delete_flag) {
    if (db != nullptr) {
      ++db->active_exec_depth;
    }
  }
  ExecDepthGuard(const ExecDepthGuard&) = delete;
  ExecDepthGuard& operator=(const ExecDepthGuard&) = delete;
  ~ExecDepthGuard() {
    if (db != nullptr) {
      --db->active_exec_depth;
      if (should_delete != nullptr && ShouldDestroyZombieDb(db)) {
        *should_delete = true;
      }
    }
  }
};

[[nodiscard]] Result<SqlValue> InvokeCustomScalar(
    const ScalarFunctionContext&, std::span<const SqlValue> args,
    void* user_data) try {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const ScalarCallbackOwner*>(user_data);
  if (owner == nullptr || owner->x_func == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "invalid scalar callback owner"));
  }
  sqlite3_context ctx;
  ctx.db = owner->db;
  ctx.user_data = owner->app;

  WrappedSqlValueArgs wrapped{args};
  owner->x_func(&ctx, wrapped.argc(), wrapped.argv());
  if (ctx.error_code != SQLITE_OK) {
    return std::unexpected(ContextErrorToError(ctx));
  }
  return std::move(ctx.result);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Status InvokeCustomAggregateStep(
    std::optional<ByteBuffer>& storage, const AggregateFunctionContext&,
    std::span<const SqlValue> args, void* user_data) try {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const AggregateCallbackOwner*>(user_data);
  if (owner == nullptr || owner->x_step == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "invalid aggregate step owner"));
  }
  sqlite3_context ctx;
  ctx.db = owner->db;
  ctx.user_data = owner->app;
  ctx.agg_storage = &storage;

  WrappedSqlValueArgs wrapped{args};
  owner->x_step(&ctx, wrapped.argc(), wrapped.argv());
  if (ctx.error_code != SQLITE_OK) {
    return std::unexpected(ContextErrorToError(ctx));
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

[[nodiscard]] Result<SqlValue> InvokeCustomAggregateFinal(
    std::optional<ByteBuffer>& storage, void* user_data) try {  // NOLINT(misc-const-correctness)
  const auto* const owner = static_cast<const AggregateCallbackOwner*>(user_data);
  if (owner == nullptr || owner->x_final == nullptr) {
    return std::unexpected(Error::Create(ErrorCode::Internal, "invalid aggregate final owner"));
  }
  sqlite3_context ctx;
  ctx.db = owner->db;
  ctx.user_data = owner->app;
  ctx.agg_storage = &storage;

  owner->x_final(&ctx);
  if (ctx.error_code != SQLITE_OK) {
    return std::unexpected(ContextErrorToError(ctx));
  }
  return std::move(ctx.result);
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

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

struct ParsedOpenTarget {
  std::string path{};
  std::string uri_vfs{};
  std::vector<std::pair<std::string, std::string>> uri_params{};
  bool read_only = false;
  bool create_if_missing = false;
  bool in_memory = false;
};

[[nodiscard]] int ParseUriFilename(std::string_view uri, ParsedOpenTarget& out) try {
  // Expects prefix "file:" (already checked). Supports file:path?mode=...&vfs=...&custom=val.
  std::string_view body = uri.substr(5U);
  if (const std::size_t hpos = body.find('#'); hpos != std::string_view::npos) {
    body = body.substr(0U, hpos);
  }
  std::string_view query;
  if (const std::size_t qpos = body.find('?'); qpos != std::string_view::npos) {
    query = body.substr(qpos + 1U);
    body = body.substr(0U, qpos);
  }
  if (body.starts_with("//localhost/")) {
    body.remove_prefix(11U);
  } else if (body.starts_with("///")) {
    body.remove_prefix(2U);
  }
  const auto hex_digit = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
      return 10 + (c - 'A');
    }
    return -1;
  };
  const auto percent_decode = [&](std::string_view in) -> std::string {
    std::string decoded;
    decoded.reserve(in.size());
    for (std::size_t i = 0U; i < in.size(); ++i) {
      if (in[i] == '%' && i + 2U < in.size()) {
        const int hi = hex_digit(in[i + 1U]);
        const int lo = hex_digit(in[i + 2U]);
        if (hi >= 0 && lo >= 0) {
          const unsigned int byte_val =
              (static_cast<unsigned int>(hi) << 4U) | static_cast<unsigned int>(lo);
          if (byte_val == 0U) {
            break;
          }
          decoded.push_back(static_cast<char>(byte_val));
          i += 2U;
          continue;
        }
      }
      decoded.push_back(in[i]);
    }
    return decoded;
  };
  out.path = percent_decode(body);
  if (out.path == ":memory:" || out.path.empty()) {
    out.in_memory = true;
  }

  std::size_t pos = 0U;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair =
        amp == std::string_view::npos ? query.substr(pos) : query.substr(pos, amp - pos);
    pos = amp == std::string_view::npos ? query.size() : amp + 1U;
    if (pair.empty()) {
      continue;
    }
    const std::size_t eq = pair.find('=');
    if (eq == 0U) {
      continue;
    }
    std::string key = percent_decode(eq == std::string_view::npos ? pair : pair.substr(0U, eq));
    std::string val =
        eq == std::string_view::npos ? std::string{} : percent_decode(pair.substr(eq + 1U));
    if (key.empty()) {
      continue;
    }
    if (key == "mode") {
      if (val == "ro") {
        out.read_only = true;
        out.create_if_missing = false;
      } else if (val == "rw") {
        if (out.read_only) {
          return SQLITE_MISUSE;
        }
        out.create_if_missing = false;
      } else if (val == "rwc") {
        if (out.read_only) {
          return SQLITE_MISUSE;
        }
        out.create_if_missing = true;
      } else if (val == "memory") {
        out.in_memory = true;
      } else {
        return SQLITE_ERROR;
      }
    } else if (key == "vfs") {
      out.uri_vfs = val;
    }
    out.uri_params.emplace_back(std::move(key), std::move(val));
  }
  return SQLITE_OK;
} catch (const std::bad_alloc&) {
  return SQLITE_NOMEM;
}

// Executes SQL statements without managing ExecDepthGuard; caller must hold ExecDepthGuard{db}.
[[nodiscard]] int ExecSqlCore(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg,
                              char** errmsg) {
  if (sql == nullptr) {
    db->SetOk();
    return SQLITE_OK;
  }

  const char* cursor = sql;
  while (*cursor != '\0') {
    if (db->zombie.load(std::memory_order_acquire)) {
      return SQLITE_OK;
    }
    sqlite3_stmt* stmt = nullptr;
    const char* tail = nullptr;
    int rc = sqlite3_prepare_v2(db, cursor, -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
      if (errmsg != nullptr) {
        *errmsg = DuplicateToSqliteMalloc(sqlite3_errmsg(db));
      }
      return rc;
    }
    if (stmt == nullptr) {
      if (tail == nullptr || tail == cursor) {
        break;
      }
      cursor = tail;
      continue;
    }

    std::vector<char*> col_names;
    std::vector<char*> col_vals;

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      if (callback != nullptr) {
        const int ncols = sqlite3_column_count(stmt);
        try {
          col_names.resize(static_cast<std::size_t>(ncols));
          col_vals.resize(static_cast<std::size_t>(ncols));
        } catch (const std::bad_alloc&) {
          sqlite3_finalize(stmt);
          if (!db->zombie.load(std::memory_order_acquire)) {
            db->SetError(SQLITE_NOMEM, "out of memory");
          }
          if (errmsg != nullptr) {
            *errmsg = DuplicateToSqliteMalloc("out of memory");
          }
          return SQLITE_NOMEM;
        }
        for (int i = 0; i < ncols; ++i) {
          const char* cname = sqlite3_column_name(stmt, i);
          col_names[static_cast<std::size_t>(i)] = const_cast<char*>(cname != nullptr ? cname : "");
          const int col_type = sqlite3_column_type(stmt, i);
          const unsigned char* text = sqlite3_column_text(stmt, i);
          if (col_type != SQLITE_NULL && text == nullptr) {
            sqlite3_finalize(stmt);
            if (!db->zombie.load(std::memory_order_acquire)) {
              db->SetError(SQLITE_NOMEM, "out of memory");
            }
            if (errmsg != nullptr) {
              *errmsg = DuplicateToSqliteMalloc("out of memory");
            }
            return SQLITE_NOMEM;
          }
          col_vals[static_cast<std::size_t>(i)] =
              text != nullptr ? reinterpret_cast<char*>(const_cast<unsigned char*>(text)) : nullptr;
        }
        if (callback(arg, ncols, col_vals.empty() ? nullptr : col_vals.data(),
                     col_names.empty() ? nullptr : col_names.data()) != 0) {
          sqlite3_finalize(stmt);
          if (!db->zombie.load(std::memory_order_acquire)) {
            db->SetError(SQLITE_ABORT, "query aborted");
          }
          if (errmsg != nullptr) {
            *errmsg = DuplicateToSqliteMalloc("query aborted");
          }
          return SQLITE_ABORT;
        }
      }
    }

    const int fin_rc = sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
      if (errmsg != nullptr) {
        *errmsg = DuplicateToSqliteMalloc(sqlite3_errmsg(db));
      }
      return rc;
    }
    if (fin_rc != SQLITE_OK) {
      if (errmsg != nullptr) {
        *errmsg = DuplicateToSqliteMalloc(sqlite3_errmsg(db));
      }
      return fin_rc;
    }
    if (db->zombie.load(std::memory_order_acquire) || tail == nullptr || tail == cursor) {
      break;
    }
    cursor = tail;
  }

  if (!db->zombie.load(std::memory_order_acquire)) {
    db->SetOk();
  }
  return SQLITE_OK;
}

}  // namespace

void RefreshColumnMetadata(sqlite3_stmt& stmt) { RefreshColumnMetadataImpl(stmt); }

void EnsureRowValues(sqlite3_stmt& stmt) { EnsureRowValuesImpl(stmt); }

}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

int sqlite3_open(const char* filename, sqlite3** ppDb) {
  return sqlite3_open_v2(filename, ppDb,
                         static_cast<int>(static_cast<unsigned int>(SQLITE_OPEN_READWRITE) |
                                          static_cast<unsigned int>(SQLITE_OPEN_CREATE)),
                         nullptr);
}

int sqlite3_open_v2(const char* filename, sqlite3** ppDb, int flags, const char* zVfs) {
  if (ppDb == nullptr) {
    return SQLITE_MISUSE;
  }
  *ppDb = nullptr;
  MarkLibraryInitialized();

  std::unique_ptr<sqlite3> db;
  try {
    db = std::make_unique<sqlite3>();
    const auto uflags_mutex = static_cast<unsigned int>(flags);
    const int mode = GlobalThreadingMode();
    const bool req_nomutex = (uflags_mutex & static_cast<unsigned int>(SQLITE_OPEN_NOMUTEX)) != 0U;
    const bool req_fullmutex =
        (uflags_mutex & static_cast<unsigned int>(SQLITE_OPEN_FULLMUTEX)) != 0U;
    if (mode != SQLITE_CONFIG_SINGLETHREAD && !req_nomutex &&
        (req_fullmutex || mode == SQLITE_CONFIG_SERIALIZED)) {
      db->mutex = std::make_unique<sqlite3_mutex>(true, false);
    }
  } catch (const std::bad_alloc&) {
    return SQLITE_NOMEM;
  }

  const auto uflags = static_cast<unsigned int>(flags);
  const bool req_readonly = (uflags & static_cast<unsigned int>(SQLITE_OPEN_READONLY)) != 0U;
  const bool req_readwrite = (uflags & static_cast<unsigned int>(SQLITE_OPEN_READWRITE)) != 0U;
  const bool req_create = (uflags & static_cast<unsigned int>(SQLITE_OPEN_CREATE)) != 0U;
  const bool req_memory = (uflags & static_cast<unsigned int>(SQLITE_OPEN_MEMORY)) != 0U;
  const bool req_uri =
      (uflags & static_cast<unsigned int>(SQLITE_OPEN_URI)) != 0U || DefaultUriEnabled();

  if ((req_readonly && req_readwrite) || (!req_readonly && !req_readwrite) ||
      (req_readonly && req_create)) {
    db->SetError(SQLITE_MISUSE, "invalid flags passed to open_v2");
    *ppDb = db.release();
    return SQLITE_MISUSE;
  }

  ParsedOpenTarget target{
      .path = {},
      .read_only = req_readonly,
      .create_if_missing = req_create,
      .in_memory = req_memory,
  };
  const std::string_view raw_name =
      filename != nullptr ? std::string_view{filename} : std::string_view{};
  if (req_uri && raw_name.starts_with("file:")) {
    const int uri_rc = ParseUriFilename(raw_name, target);
    if (uri_rc != SQLITE_OK) {
      db->SetError(uri_rc, "invalid database URI");
      *ppDb = db.release();
      return uri_rc;
    }
  } else {
    try {
      target.path.assign(raw_name);
    } catch (const std::bad_alloc&) {
      return SQLITE_NOMEM;
    }
    if (target.path.empty() || target.path == ":memory:") {
      target.in_memory = true;
    }
  }

  const char* requested_vfs_name = !target.uri_vfs.empty()
                                       ? target.uri_vfs.c_str()
                                       : ((zVfs != nullptr && zVfs[0] != '\0') ? zVfs : nullptr);
  sqlite3_vfs* selected_vfs = sqlite3_vfs_find(requested_vfs_name);
  if (selected_vfs == nullptr && requested_vfs_name != nullptr &&
      AsciiCaseInsensitiveEqual(requested_vfs_name, "default")) {
    selected_vfs = sqlite3_vfs_find(nullptr);
  }
  if (selected_vfs == nullptr) {
    db->SetError(SQLITE_ERROR, "no such vfs");
    *ppDb = db.release();
    return SQLITE_ERROR;
  }

  const std::string_view effective_path =
      target.in_memory ? std::string_view{":memory:"} : std::string_view{target.path};

  WriteSessionOptions options;
  options.read_only = target.read_only;
  options.create_if_missing = target.create_if_missing;

  Result<WriteSession> opened = std::unexpected(Error::Internal("uninitialized"));
  std::shared_ptr<CAbiMainFileSlot> main_file_slot;
  if (!target.in_memory && !IsBuiltinDefaultVfs(selected_vfs)) {
    std::string uri_for_vfs;
    try {
      uri_for_vfs = EncodeSqliteUriFilename(effective_path, target.uri_params);
      main_file_slot = std::make_shared<CAbiMainFileSlot>();
    } catch (const std::bad_alloc&) {
      db->SetError(SQLITE_NOMEM, "out of memory");
      *ppDb = db.release();
      return SQLITE_NOMEM;
    }
    const int vfs_open_flags =
        (req_uri && raw_name.starts_with("file:"))
            ? static_cast<int>(uflags | static_cast<unsigned int>(SQLITE_OPEN_URI))
            : flags;
    opened = WriteSession::Open(
        CreateCAbiVfsAdapter(selected_vfs, std::move(uri_for_vfs), vfs_open_flags, main_file_slot),
        effective_path, options);
  } else {
    opened = WriteSession::Open(effective_path, options);
  }
  const bool ext_res = (uflags & static_cast<unsigned int>(SQLITE_OPEN_EXRESCODE)) != 0U;
  db->extended_result_codes = ext_res;
  if (!opened.has_value()) {
    int rc = MapErrorCode(opened.error().code());
    const bool is_dir =
        opened.error().message().find("directories cannot be opened") != std::string_view::npos;
    if (rc != SQLITE_NOMEM && rc != SQLITE_MISUSE) {
      rc = is_dir ? SQLITE_CANTOPEN_ISDIR : SQLITE_CANTOPEN;
    }
    const int primary_rc = static_cast<int>(static_cast<unsigned int>(rc) & 0xFFU);
    db->SetError(rc, primary_rc == SQLITE_CANTOPEN
                         ? std::string_view{"unable to open database file"}
                         : opened.error().message());
    *ppDb = db.release();
    return ext_res ? rc : primary_rc;
  }

  try {
    db->filename.assign(opened->path());
    db->active_vfs = selected_vfs;
    db->custom_main_file = std::move(main_file_slot);
    if (selected_vfs->zName != nullptr) {
      db->vfs_name.assign(selected_vfs->zName);
    }
    if (!target.in_memory && !db->filename.empty()) {
      db->uri_filename_buf = EncodeSqliteUriFilename(db->filename, target.uri_params);
      RegisterUriFilename(db->uri_filename_buf.c_str(), db->uri_filename_buf.size());
    }
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    *ppDb = db.release();
    return SQLITE_NOMEM;
  }
  db->session.emplace(std::move(*opened));
  db->SetOk();
  const int auto_rc = InvokeAutoExtensions(db.get());
  *ppDb = db.release();
  if (auto_rc != SQLITE_OK) {
    return ext_res ? auto_rc : static_cast<int>(static_cast<unsigned int>(auto_rc) & 0xFFU);
  }
  return SQLITE_OK;
}

int sqlite3_close(sqlite3* db) {
  if (db == nullptr) {
    return SQLITE_OK;
  }
  {
    const DbLockGuard lock{db};
    if (HasOpenUserStatements(db) || !db->blobs.empty() || !db->backups.empty() ||
        db->active_exec_depth > 0U) {
      db->SetError(SQLITE_BUSY,
                   "unable to close due to unfinalized statements or unfinished backups");
      return SQLITE_BUSY;
    }
  }
  delete db;
  return SQLITE_OK;
}

int sqlite3_close_v2(sqlite3* db) {
  if (db == nullptr) {
    return SQLITE_OK;
  }
  bool should_delete = false;
  {
    const DbLockGuard lock{db};
    if (!HasOpenUserStatements(db) && db->blobs.empty() && db->backups.empty() &&
        db->active_exec_depth == 0U) {
      should_delete = true;
    } else {
      db->zombie.store(true, std::memory_order_release);
    }
  }
  if (should_delete) {
    delete db;
  }
  return SQLITE_OK;
}

int sqlite3_errcode(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return SQLITE_NOMEM;
  }
  const DbLockGuard lock{db};
  if (db->extended_result_codes) {
    return sqlite3_extended_errcode(db);
  }
  return static_cast<int>(static_cast<unsigned int>(db->last_error_code) & 0xFFU);
}

int sqlite3_extended_errcode(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return SQLITE_NOMEM;
  }
  const DbLockGuard lock{db};
  const int code = db->last_error_code;
  if (code == SQLITE_CONSTRAINT) {
    const std::string_view msg = db->last_error_message;
    if (msg.find("CHECK constraint failed") != std::string_view::npos) {
      return SQLITE_CONSTRAINT_CHECK;
    }
    if (msg.find("FOREIGN KEY constraint failed") != std::string_view::npos) {
      return SQLITE_CONSTRAINT_FOREIGNKEY;
    }
    if (msg.find("NOT NULL constraint failed") != std::string_view::npos) {
      return SQLITE_CONSTRAINT_NOTNULL;
    }
    if (msg.find("PRIMARY KEY") != std::string_view::npos) {
      return SQLITE_CONSTRAINT_PRIMARYKEY;
    }
    if (msg.find("UNIQUE constraint failed") != std::string_view::npos) {
      return SQLITE_CONSTRAINT_UNIQUE;
    }
  }
  if (code == SQLITE_CANTOPEN &&
      db->last_error_message.find("directories cannot be opened") != std::string_view::npos) {
    return SQLITE_CANTOPEN_ISDIR;
  }
  return code;
}

const char* sqlite3_errmsg(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return sqlite3_errstr(SQLITE_NOMEM);
  }
  const DbLockGuard lock{db};
  return db->last_error_message.empty() ? sqlite3_errstr(db->last_error_code)
                                        : db->last_error_message.c_str();
}

int sqlite3_extended_result_codes(sqlite3* db, int onoff) {
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{db};
  if (db->zombie.load(std::memory_order_acquire)) {
    return SQLITE_MISUSE;
  }
  db->extended_result_codes = (onoff != 0);
  return SQLITE_OK;
}

int sqlite3_changes(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return session != nullptr ? static_cast<int>(session->changes()) : 0;
}

sqlite3_int64 sqlite3_changes64(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return session != nullptr ? static_cast<sqlite3_int64>(session->changes()) : 0;
}

int sqlite3_total_changes(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return session != nullptr ? static_cast<int>(session->total_changes()) : 0;
}

sqlite3_int64 sqlite3_total_changes64(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return session != nullptr ? static_cast<sqlite3_int64>(session->total_changes()) : 0;
}

sqlite3_int64 sqlite3_last_insert_rowid(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return session != nullptr ? session->last_insert_rowid() : 0;
}

void sqlite3_set_last_insert_rowid(sqlite3* db, sqlite3_int64 rowid) {
  const DbLockGuard lock{db};
  if (auto* const session = GetUsableSession(db); session != nullptr) {
    session->SetLastInsertRowId(rowid);
  }
}

int sqlite3_get_autocommit(sqlite3* db) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  return (session == nullptr || session->autocommit()) ? 1 : 0;
}

int sqlite3_txn_state(sqlite3* db, const char* zSchema) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return -1;
  }
  if (zSchema != nullptr && !AsciiCaseInsensitiveEqual(zSchema, "main") &&
      !AsciiCaseInsensitiveEqual(zSchema, "temp")) {
    return -1;
  }
  switch (session->transaction_state()) {
    case WriteSession::TransactionState::None:
      return SQLITE_TXN_NONE;
    case WriteSession::TransactionState::Read:
      return SQLITE_TXN_READ;
    case WriteSession::TransactionState::Write:
      return SQLITE_TXN_WRITE;
  }
  return SQLITE_TXN_NONE;
}

int sqlite3_db_readonly(sqlite3* db, const char* zDbName) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return -1;
  }
  return session->SchemaReadOnly(zDbName != nullptr ? std::string_view{zDbName}
                                                    : std::string_view{"main"});
}

const char* sqlite3_db_filename(sqlite3* db,  // NOLINT(misc-const-correctness)
                                const char* zDbName) {
  const DbLockGuard lock{db};
  const auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return nullptr;
  }
  if (zDbName == nullptr || AsciiCaseInsensitiveEqual(zDbName, "main")) {
    return !db->uri_filename_buf.empty() ? db->uri_filename_buf.c_str() : db->filename.c_str();
  }
  if (zDbName[0] == '\0') {
    return nullptr;
  }
  const auto path = session->SchemaFilePath(zDbName);
  if (!path.has_value()) {
    return nullptr;
  }
  if ((*path)[0] == '\0') {
    return *path;
  }
  try {
    const std::string_view sv{*path};
    for (const auto& existing : db->attached_uri_buffers) {
      if (existing != nullptr && std::string_view{existing->c_str()} == sv) {
        return existing->c_str();
      }
    }
    auto encoded = std::make_unique<std::string>(EncodeSqliteUriFilename(sv, {}));
    db->attached_uri_buffers.reserve(db->attached_uri_buffers.size() + 1U);
    const char* const ptr = encoded->c_str();
    RegisterUriFilename(ptr, encoded->size());
    db->attached_uri_buffers.push_back(std::move(encoded));
    return ptr;
  } catch (...) {
    return *path;
  }
}

int sqlite3_db_config(sqlite3* db, int op, ...) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  va_list ap{};
  va_start(ap, op);
  int rc = SQLITE_ERROR;
  if (op == SQLITE_DBCONFIG_MAINDBNAME) {
    [[maybe_unused]] const char* const name = va_arg(ap, const char*);
    rc = SQLITE_OK;
  } else if (op == SQLITE_DBCONFIG_LOOKASIDE) {
    [[maybe_unused]] const void* const buf = va_arg(ap, void*);
    [[maybe_unused]] const int sz = va_arg(ap, int);
    [[maybe_unused]] const int cnt = va_arg(ap, int);
    rc = SQLITE_OK;
  } else if (op >= SQLITE_DBCONFIG_ENABLE_FKEY && op <= SQLITE_DBCONFIG_MAX) {
    const int arg = va_arg(ap, int);
    int* const out = va_arg(ap, int*);
    rc = HandleDbConfigOption(*db, *session, op, arg, out);
  }
  va_end(ap);
  if (rc == SQLITE_OK) {
    db->SetOk();
  } else {
    db->SetError(rc, "unsupported db_config operation");
  }
  return rc;
}

void sqlite3_interrupt(sqlite3* db) {
  if (auto* const session = GetUsableSession(db); session != nullptr) {
    session->Interrupt();
  }
}

int sqlite3_is_interrupted(sqlite3* db) {
  const auto* const session = GetUsableSession(db);
  return (session != nullptr && session->is_interrupted()) ? 1 : 0;
}

int sqlite3_busy_timeout(sqlite3* db, int ms) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  try {
    session->SetBusyTimeout(std::chrono::milliseconds{ms > 0 ? ms : 0});
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
  db->SetOk();
  return SQLITE_OK;
}

int sqlite3_busy_handler(sqlite3* db, int (*callback)(void*, int), void* arg) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  try {
    if (callback == nullptr) {
      session->SetBusyHandler(nullptr);
    } else {
      session->SetBusyHandler([callback, arg](std::uint32_t prior_invocations) -> bool {
        return callback(arg, static_cast<int>(prior_invocations)) != 0;
      });
    }
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
  db->SetOk();
  return SQLITE_OK;
}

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
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr || ppStmt == nullptr) {
    if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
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
      .allow_virtual_tables = (prepFlags & static_cast<unsigned int>(SQLITE_PREPARE_NO_VTAB)) == 0U,
  };
  auto prepared = session->Prepare(Utf8View{sql_slice}, prep_options);
  if (!prepared.has_value()) {
    const int mapped = MapErrorCode(prepared.error().code());
    const int rc = mapped == SQLITE_MISUSE ? SQLITE_ERROR : mapped;
    db->SetError(rc, prepared.error().message(), prepared.error().error_offset());
    return rc;
  }
  if (pzTail != nullptr) {
    const std::size_t tail_offset = std::min(prepared->next_offset.value(), sql_len);
    *pzTail = zSql + tail_offset;
  }
  if (!prepared->statement.has_value()) {
    db->SetOk();
    return SQLITE_OK;
  }

  try {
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
    db->SetOk();
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  }
}

int sqlite3_step(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
    return SQLITE_MISUSE;
  }
  const DbLockGuard lock{pStmt->db};
  const bool was_busy = pStmt->has_row;
  ++pStmt->stat_vm_steps;
  if (!pStmt->stepped_since_reset) {
    pStmt->stepped_since_reset = true;
    ++pStmt->stat_run_count;
  }
  pStmt->has_row = false;
  pStmt->column_values_populated = false;
  if (!pStmt->column_values.empty()) {
    pStmt->column_values.clear();
  }
  const bool trace_enabled = pStmt->db->HasAnyTraceHook();
  if (!pStmt->pending_clear_bindings && !trace_enabled && !pStmt->trace_active) {
    WriteStep fast_step = WriteStep::Done;
    if (pStmt->statement->TryStepFast(fast_step)) {
      pStmt->last_rc = SQLITE_OK;
      pStmt->db->SetOk();
      if (fast_step == WriteStep::Row) {
        pStmt->has_row = true;
        return SQLITE_ROW;
      }
      pStmt->stepped_since_reset = false;
      return SQLITE_DONE;
    }
  }
  if (!was_busy && !pStmt->trace_active && trace_enabled) {
    EmitTraceStmtStart(*pStmt);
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
  if (!stepped.has_value()) {
    const int rc = MapErrorCode(stepped.error().code());
    pStmt->last_rc = rc;
    pStmt->db->SetError(rc, stepped.error().message());
    if (pStmt->trace_active) {
      EmitTraceProfileEnd(*pStmt);
    }
    return rc;
  }
  pStmt->last_rc = SQLITE_OK;
  pStmt->db->SetOk();
  if (!was_busy && pStmt->column_metadata_populated) {
    try {
      // Transparent recompilation may change result column count/names (e.g., ALTER TABLE).
      RefreshColumnMetadata(*pStmt);
    } catch (const std::bad_alloc&) {
      pStmt->last_rc = SQLITE_NOMEM;
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
      if (pStmt->trace_active) {
        EmitTraceProfileEnd(*pStmt);
      }
      return SQLITE_NOMEM;
    }
  }
  if (*stepped == WriteStep::Row) {
    pStmt->has_row = true;
    if (pStmt->db->trace_mask != 0U) {
      EmitTraceRow(*pStmt);
    }
    return SQLITE_ROW;
  }
  if (pStmt->trace_active) {
    EmitTraceProfileEnd(*pStmt);
  }
  pStmt->stepped_since_reset = false;
  return SQLITE_DONE;
}

int sqlite3_reset(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr) {
    return SQLITE_OK;
  }
  const DbLockGuard lock{pStmt};
  if (pStmt->trace_active) {
    EmitTraceProfileEnd(*pStmt);
  }
  pStmt->has_row = false;
  pStmt->stepped_since_reset = false;
  pStmt->column_values_populated = false;
  if (!pStmt->column_values.empty()) {
    pStmt->column_values.clear();
  }
  const int prior_rc = pStmt->last_rc;
  pStmt->last_rc = SQLITE_OK;
  if (!pStmt->statement.has_value()) {
    return prior_rc;
  }
  if (!pStmt->pending_clear_bindings && pStmt->statement->TryResetFast()) {
    if (prior_rc == SQLITE_OK && pStmt->db != nullptr &&
        !pStmt->db->zombie.load(std::memory_order_acquire)) {
      pStmt->db->SetOk();
    }
    return prior_rc;
  }
  auto reset_st = pStmt->statement->Reset();
  // Reset() transitions WriteStatement back to kReady even when returning a prior step error.
  if (pStmt->pending_clear_bindings) {
    if (pStmt->statement->ClearBindings().has_value()) {
      pStmt->pending_clear_bindings = false;
    }
  }
  if (!reset_st.has_value()) {
    const int rc = MapErrorCode(reset_st.error().code());
    if (pStmt->db != nullptr && !pStmt->db->zombie.load(std::memory_order_acquire)) {
      pStmt->db->SetError(rc, reset_st.error().message());
    }
    return rc;
  }
  if (prior_rc == SQLITE_OK && pStmt->db != nullptr &&
      !pStmt->db->zombie.load(std::memory_order_acquire)) {
    pStmt->db->SetOk();
  }
  return prior_rc;
}

int sqlite3_finalize(sqlite3_stmt* pStmt) {
  if (pStmt == nullptr) {
    return SQLITE_OK;
  }
  sqlite3* const db = pStmt->db;
  bool delete_db = false;
  int rc = SQLITE_OK;
  {
    const DbLockGuard lock{db};
    if (pStmt->trace_active) {
      EmitTraceProfileEnd(*pStmt);
    }
    rc = pStmt->last_rc;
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
    delete_db = ShouldDestroyZombieDb(db);
  }
  if (delete_db) {
    delete db;
  }
  return rc;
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
  if (pStmt->statement->TryBindInt64Fast(static_cast<std::size_t>(idx), value)) {
    pStmt->db->SetOk();
    return SQLITE_OK;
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

int sqlite3_bind_double(sqlite3_stmt* pStmt, int idx, double value) {
  return BindSqlValue(pStmt, idx, SqlValue::Real(value));
}

int sqlite3_bind_text(sqlite3_stmt* pStmt, int idx, const char* value, int nByte,
                      sqlite3_destructor_type destructor) {
  if (pStmt == nullptr || pStmt->db == nullptr || !pStmt->statement.has_value()) {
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
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row || !pStmt->statement.has_value()) {
    return 0;
  }
  return static_cast<int>(pStmt->statement->row().size());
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

int sqlite3_column_type(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return SQLITE_NULL;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row || !pStmt->statement.has_value()) {
    return SQLITE_NULL;
  }
  const auto row = pStmt->statement->row();
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= row.size()) {
    return SQLITE_NULL;
  }
  return ValueTypeToSqlite(row[col].type());
}

int sqlite3_column_bytes(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row) {
    return 0;
  }
  if (pStmt->statement.has_value()) {
    const auto row = pStmt->statement->row();
    const auto col = static_cast<std::size_t>(iCol);
    if (col >= row.size()) {
      return 0;
    }
    if (row[col].type() == SqlValueType::Null) {
      return 0;
    }
    if (const auto tv = row[col].text_value(); tv.has_value()) {
      return static_cast<int>(tv->size_bytes());
    }
    if (const auto bv = row[col].blob_value(); bv.has_value()) {
      return static_cast<int>(bv->size());
    }
  }
  try {
    EnsureRowValues(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return 0;
  }
  if (static_cast<std::size_t>(iCol) >= pStmt->column_values.size()) {
    return 0;
  }
  return ValueBytes(pStmt->column_values[static_cast<std::size_t>(iCol)]);
}

int sqlite3_column_int(sqlite3_stmt* pStmt, int iCol) {
  return static_cast<int>(sqlite3_column_int64(pStmt, iCol));
}

sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row || !pStmt->statement.has_value()) {
    return 0;
  }
  const auto row = pStmt->statement->row();
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= row.size()) {
    return 0;
  }
  if (const auto iv = row[col].integer_value(); iv.has_value()) {
    return static_cast<sqlite3_int64>(*iv);
  }
  if (row[col].type() == SqlValueType::Null) {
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
  if (col >= pStmt->column_values.size()) {
    return 0;
  }
  return ValueAsInt64(pStmt->column_values[col]);
}

double sqlite3_column_double(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return 0.0;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row || !pStmt->statement.has_value()) {
    return 0.0;
  }
  const auto row = pStmt->statement->row();
  const auto col = static_cast<std::size_t>(iCol);
  if (col >= row.size()) {
    return 0.0;
  }
  if (const auto rv = row[col].real_value(); rv.has_value()) {
    return *rv;
  }
  if (const auto iv = row[col].integer_value(); iv.has_value()) {
    return static_cast<double>(*iv);
  }
  if (row[col].type() == SqlValueType::Null) {
    return 0.0;
  }
  try {
    EnsureRowValues(*pStmt);
  } catch (const std::bad_alloc&) {
    if (pStmt->db != nullptr) {
      pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
    }
    return 0.0;
  }
  if (col >= pStmt->column_values.size()) {
    return 0.0;
  }
  return ValueAsDouble(pStmt->column_values[col]);
}

const unsigned char* sqlite3_column_text(sqlite3_stmt* pStmt, int iCol) {
  if (pStmt == nullptr || iCol < 0) {
    return nullptr;
  }
  const DbLockGuard lock{pStmt};
  if (!pStmt->has_row) {
    return nullptr;
  }
  if (pStmt->statement.has_value()) {
    const auto row = pStmt->statement->row();
    const auto col = static_cast<std::size_t>(iCol);
    if (col >= row.size()) {
      return nullptr;
    }
    if (row[col].type() == SqlValueType::Null) {
      return nullptr;
    }
    if (const char* const fast = row[col].nul_terminated_text_c_str(); fast != nullptr) {
      return reinterpret_cast<const unsigned char*>(fast);
    }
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
  const unsigned char* const txt = ValueAsText(val);
  if (txt == nullptr && val.value.type() != SqlValueType::Null && pStmt->db != nullptr) {
    pStmt->db->SetError(SQLITE_NOMEM, "out of memory");
  }
  return txt;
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
  return ValueAsBlob(pStmt->column_values[static_cast<std::size_t>(iCol)]);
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

int sqlite3_exec(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg,
                 char** errmsg) {
  if (errmsg != nullptr) {
    *errmsg = nullptr;
  }
  if (db == nullptr) {
    return SQLITE_MISUSE;
  }
  bool should_delete = false;
  int rc = SQLITE_MISUSE;
  {
    const DbLockGuard lock{db};
    if (!IsUsableDb(db)) {
      return SQLITE_MISUSE;
    }
    // Pin db lifetime across callbacks in case a callback invokes sqlite3_close_v2(db).
    const ExecDepthGuard exec_guard{db, &should_delete};
    rc = ExecSqlCore(db, sql, callback, arg, errmsg);
  }
  if (should_delete) {
    delete db;
  }
  return rc;
}

int sqlite3_get_table(sqlite3* db, const char* zSql, char*** pazResult,
                      int* pnRow,  // NOLINT(bugprone-easily-swappable-parameters)
                      int* pnColumn, char** pzErrmsg) {
  if (pazResult != nullptr) {
    *pazResult = nullptr;
  }
  if (pnRow != nullptr) {
    *pnRow = 0;
  }
  if (pnColumn != nullptr) {
    *pnColumn = 0;
  }
  if (pzErrmsg != nullptr) {
    *pzErrmsg = nullptr;
  }
  if (db == nullptr || pazResult == nullptr) {
    return SQLITE_MISUSE;
  }
  bool should_delete = false;
  int result_rc = SQLITE_OK;
  {
    const DbLockGuard lock{db};
    if (!IsUsableDb(db)) {
      return SQLITE_MISUSE;
    }
    // Pin db lifetime across sqlite3_exec in case a SQL function invokes sqlite3_close_v2(db).
    const ExecDepthGuard exec_guard{db, &should_delete};

    struct TableAccum {
      std::vector<std::optional<std::string>> cells;
      int nrows = 0;
      int ncols = 0;
      bool oom = false;
      bool col_mismatch = false;
    } accum;

    const auto cb = [](void* data, int ncols,
                       char** vals,  // NOLINT(bugprone-easily-swappable-parameters)
                       char** cols) -> int {
      auto* const acc = static_cast<TableAccum*>(data);
      try {
        if (acc->nrows == 0) {
          acc->ncols = ncols;
          acc->cells.reserve(static_cast<std::size_t>(ncols) * 2U);
          for (int i = 0; i < ncols; ++i) {
            acc->cells.emplace_back(cols[i] != nullptr ? std::string{cols[i]} : std::string{});
          }
        } else if (ncols != acc->ncols) {
          acc->col_mismatch = true;
          return 1;
        }
        for (int i = 0; i < ncols; ++i) {
          if (vals[i] != nullptr) {
            acc->cells.emplace_back(std::string{vals[i]});
          } else {
            acc->cells.emplace_back(std::nullopt);
          }
        }
        ++acc->nrows;
        return 0;
      } catch (const std::bad_alloc&) {
        acc->oom = true;
        return 1;
      }
    };

    const auto fail_nomem = [&]() -> int {
      if (!db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_NOMEM, "out of memory");
      }
      if (pzErrmsg != nullptr) {
        sqlite3_free(*pzErrmsg);
        *pzErrmsg = DuplicateToSqliteMalloc("out of memory");
      }
      return SQLITE_NOMEM;
    };

    const int rc = ExecSqlCore(db, zSql, cb, &accum, pzErrmsg);
    if (accum.oom) {
      result_rc = fail_nomem();
    } else if (accum.col_mismatch) {
      if (!db->zombie.load(std::memory_order_acquire)) {
        db->SetError(SQLITE_ERROR, "sqlite3_get_table() called with mismatched column counts");
      }
      if (pzErrmsg != nullptr) {
        sqlite3_free(*pzErrmsg);
        *pzErrmsg = DuplicateToSqliteMalloc("mismatched column counts in get_table");
      }
      result_rc = SQLITE_ERROR;
    } else if (rc != SQLITE_OK) {
      result_rc = rc;
    } else if (!accum.cells.empty()) {
      struct alignas(alignof(char*)) TableBlockHeader {
        std::size_t count = 0U;
      };
      const std::size_t count = accum.cells.size();
      const std::size_t max_count =
          ((std::numeric_limits<std::size_t>::max)() - sizeof(TableBlockHeader)) / sizeof(char*);
      if (count > max_count) {
        result_rc = fail_nomem();
      } else {
        const auto alloc_bytes =
            static_cast<sqlite3_uint64>(sizeof(TableBlockHeader)) +
            (static_cast<sqlite3_uint64>(count) * static_cast<sqlite3_uint64>(sizeof(char*)));
        void* const raw_block = sqlite3_malloc64(alloc_bytes);
        if (raw_block == nullptr) {
          result_rc = fail_nomem();
        } else {
          auto* const header = static_cast<TableBlockHeader*>(raw_block);
          header->count = count;
          auto* const cells = reinterpret_cast<char**>(header + 1);
          std::memset(static_cast<void*>(cells), 0, count * sizeof(char*));
          bool alloc_ok = true;
          for (std::size_t i = 0U; i < count; ++i) {
            if (const auto& cell = accum.cells[i]; cell.has_value()) {
              cells[i] = DuplicateToSqliteMalloc(*cell);
              if (cells[i] == nullptr) {
                sqlite3_free_table(cells);
                result_rc = fail_nomem();
                alloc_ok = false;
                break;
              }
            }
          }
          if (alloc_ok) {
            *pazResult = cells;
            if (pnRow != nullptr) {
              *pnRow = accum.nrows;
            }
            if (pnColumn != nullptr) {
              *pnColumn = accum.ncols;
            }
          }
        }
      }
    }
  }
  if (should_delete) {
    delete db;
  }
  return result_rc;
}

void sqlite3_free_table(char** result) {
  if (result == nullptr) {
    return;
  }
  struct alignas(alignof(char*)) TableBlockHeader {
    std::size_t count = 0U;
  };
  auto* const header = reinterpret_cast<TableBlockHeader*>(result) - 1;
  const std::size_t count = header->count;
  for (std::size_t i = 0U; i < count; ++i) {
    sqlite3_free(result[i]);
  }
  sqlite3_free(static_cast<void*>(header));
}

int sqlite3_create_function(sqlite3* db, const char* zFunctionName, int nArg, int eTextRep,
                            void* pApp, void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                            void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                            void (*xFinal)(sqlite3_context*)) {
  return sqlite3_create_function_v2(db, zFunctionName, nArg, eTextRep, pApp, xFunc, xStep, xFinal,
                                    nullptr);
}

int sqlite3_create_function_v2(sqlite3* db, const char* zFunctionName,
                               int nArg,  // NOLINT(bugprone-easily-swappable-parameters)
                               int eTextRep, void* pApp,
                               // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                               void (*xFunc)(sqlite3_context*, int, sqlite3_value**),
                               void (*xStep)(sqlite3_context*, int, sqlite3_value**),
                               void (*xFinal)(sqlite3_context*), void (*xDestroy)(void*)) {
  const DbLockGuard lock{db};
  bool destroy_owned_by_holder = false;
  const auto fail = [&](int rc, std::string_view msg) -> int {
    if (!destroy_owned_by_holder && xDestroy != nullptr) {
      xDestroy(pApp);
    }
    if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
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
    return fail(SQLITE_MISUSE, "unsupported function text encoding");
  }
  const bool has_scalar = xFunc != nullptr;
  const bool has_step = xStep != nullptr;
  const bool has_final = xFinal != nullptr;
  if ((has_scalar && (has_step || has_final)) || (has_step != has_final)) {
    return fail(SQLITE_MISUSE, "invalid function callback combination");
  }

  const FunctionArity arity =
      nArg < 0 ? FunctionArity::AtLeast(0U) : FunctionArity::Exact(static_cast<std::size_t>(nArg));
  const FunctionDeterminism determinism =
      (static_cast<unsigned int>(eTextRep) & static_cast<unsigned int>(SQLITE_DETERMINISTIC)) != 0U
          ? FunctionDeterminism::Deterministic
          : FunctionDeterminism::NonDeterministic;

  if (!has_scalar && !has_step) {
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

  try {
    // Allocate function name before transferring xDestroy ownership to avoid double-xDestroy on
    // OOM.
    std::string fn_name{zFunctionName};
    if (has_scalar) {
      auto owner = std::make_shared<ScalarCallbackOwner>();
      owner->db = db;
      owner->app = pApp;
      owner->x_func = xFunc;
      owner->x_destroy = xDestroy;
      destroy_owned_by_holder = true;
      auto st = session->RegisterScalarFunction(std::move(fn_name), arity, determinism,
                                                InvokeCustomScalar, std::move(owner));
      if (!st.has_value()) {
        const int rc = MapErrorCode(st.error().code());
        db->SetError(rc, st.error().message());
        return rc;
      }
      db->SetOk();
      return SQLITE_OK;
    }

    auto owner = std::make_shared<AggregateCallbackOwner>();
    owner->db = db;
    owner->app = pApp;
    owner->x_step = xStep;
    owner->x_final = xFinal;
    owner->x_destroy = xDestroy;
    destroy_owned_by_holder = true;
    const CustomAggregateHooks hooks{
        .step = InvokeCustomAggregateStep,
        .finalize = InvokeCustomAggregateFinal,
        .value = nullptr,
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
  }
}

int sqlite3_create_collation(sqlite3* db, const char* zName, int eTextRep, void* pArg,
                             int (*xCompare)(void*, int, const void*, int, const void*)) {
  return sqlite3_create_collation_v2(db, zName, eTextRep, pArg, xCompare, nullptr);
}

int sqlite3_create_collation_v2(sqlite3* db, const char* zName, int eTextRep, void* pArg,
                                int (*xCompare)(void*, int, const void*, int, const void*),
                                void (*xDestroy)(void*)) {
  const DbLockGuard lock{db};
  bool destroy_owned_by_holder = false;
  const auto fail = [&](int rc, std::string_view msg) -> int {
    if (!destroy_owned_by_holder && xDestroy != nullptr) {
      xDestroy(pArg);
    }
    if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(rc, msg);
    }
    return rc;
  };

  auto* const session = GetUsableSession(db);
  if (session == nullptr || zName == nullptr || zName[0] == '\0') {
    return fail(SQLITE_MISUSE, "invalid arguments to create_collation");
  }
  const unsigned int enc = static_cast<unsigned int>(eTextRep) & 0xFFU;
  std::optional<Utf16ByteOrder> coll_utf16_order;
  switch (enc) {
    case SQLITE_UTF8:
      coll_utf16_order = std::nullopt;
      break;
    case SQLITE_UTF16LE:
      coll_utf16_order = Utf16ByteOrder::LittleEndian;
      break;
    case SQLITE_UTF16BE:
      coll_utf16_order = Utf16ByteOrder::BigEndian;
      break;
    case SQLITE_UTF16:
    case SQLITE_UTF16_ALIGNED:
      coll_utf16_order = Utf16ByteOrder::Native;
      break;
    default:
      return fail(SQLITE_MISUSE, "unsupported collation text encoding");
  }
  const std::string_view coll_name_sv{zName};
  const bool is_existing_custom = std::ranges::any_of(
      db->custom_collations,
      [&](const std::string& prev) { return AsciiCaseInsensitiveEqual(prev, coll_name_sv); });
  const bool collation_already_exists = is_existing_custom ||
                                        AsciiCaseInsensitiveEqual(coll_name_sv, "BINARY") ||
                                        AsciiCaseInsensitiveEqual(coll_name_sv, "NOCASE") ||
                                        AsciiCaseInsensitiveEqual(coll_name_sv, "RTRIM");
  if (collation_already_exists) {
    for (const sqlite3_stmt* active_stmt : db->statements) {
      if (active_stmt != nullptr && active_stmt->has_row) {
        return fail(SQLITE_BUSY,
                    "unable to delete/modify collation sequence due to active statements");
      }
    }
  }
  if (xCompare == nullptr) {
    auto removed = session->RemoveCollation(zName);
    if (xDestroy != nullptr) {
      xDestroy(pArg);
    }
    if (!removed.has_value()) {
      const int rc = MapErrorCode(removed.error().code());
      db->SetError(rc, removed.error().message());
      return rc;
    }
    std::erase_if(db->custom_collations, [&](const std::string& prev) {
      return AsciiCaseInsensitiveEqual(prev, coll_name_sv);
    });
    db->SetOk();
    return SQLITE_OK;
  }

  try {
    std::string coll_name{zName};
    std::string tracked_name;
    if (!is_existing_custom) {
      tracked_name.assign(coll_name_sv);
      db->custom_collations.reserve(db->custom_collations.size() + 1U);
    }
    auto coll = std::make_shared<CCollationAdapter>(std::move(coll_name), pArg, xCompare, xDestroy,
                                                    coll_utf16_order);
    destroy_owned_by_holder = true;
    auto st = session->RegisterCollation(std::move(coll));
    if (!st.has_value()) {
      const int rc = MapErrorCode(st.error().code());
      db->SetError(rc, st.error().message());
      return rc;
    }
    if (!is_existing_custom) {
      db->custom_collations.push_back(std::move(tracked_name));
    }
    db->SetOk();
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    return fail(SQLITE_NOMEM, "out of memory");
  }
}

int sqlite3_wal_checkpoint(sqlite3* db, const char* zDb) {
  return sqlite3_wal_checkpoint_v2(db, zDb, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
}

int sqlite3_wal_checkpoint_v2(sqlite3* db, const char* zDb, int eMode,
                              int* pnLog,  // NOLINT(bugprone-easily-swappable-parameters)
                              int* pnCkpt) {
  if (pnLog != nullptr) {
    *pnLog = -1;
  }
  if (pnCkpt != nullptr) {
    *pnCkpt = -1;
  }
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  if (zDb != nullptr && zDb[0] != '\0' && !AsciiCaseInsensitiveEqual(zDb, "main")) {
    db->SetError(SQLITE_ERROR, "unknown database");
    return SQLITE_ERROR;
  }

  WriteSession::CheckpointMode mode = WriteSession::CheckpointMode::Passive;
  switch (eMode) {
    case SQLITE_CHECKPOINT_PASSIVE:
      mode = WriteSession::CheckpointMode::Passive;
      break;
    case SQLITE_CHECKPOINT_FULL:
      mode = WriteSession::CheckpointMode::Full;
      break;
    case SQLITE_CHECKPOINT_RESTART:
      mode = WriteSession::CheckpointMode::Restart;
      break;
    case SQLITE_CHECKPOINT_TRUNCATE:
      mode = WriteSession::CheckpointMode::Truncate;
      break;
    case SQLITE_CHECKPOINT_NOOP:
      mode = WriteSession::CheckpointMode::NoOp;
      break;
    default:
      db->SetError(SQLITE_MISUSE, "invalid checkpoint mode");
      return SQLITE_MISUSE;
  }

  auto res = session->CheckpointWal(mode);
  if (!res.has_value()) {
    const int rc = MapErrorCode(res.error().code());
    db->SetError(rc, res.error().message());
    return rc;
  }
  if (session->wal_mode()) {
    if (pnLog != nullptr) {
      *pnLog = static_cast<int>(res->log_frames);
    }
    if (pnCkpt != nullptr) {
      *pnCkpt = static_cast<int>(res->checkpointed_frames);
    }
  }
  if (res->busy) {
    db->SetError(SQLITE_BUSY, "database is locked");
    return SQLITE_BUSY;
  }
  db->SetOk();
  return SQLITE_OK;
}

int sqlite3_wal_autocheckpoint(sqlite3* db, int n) {
  const DbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  session->SetWalAutoCheckpoint(n > 0 ? static_cast<std::uint32_t>(n) : 0U);
  db->SetOk();
  return SQLITE_OK;
}

}  // extern "C"
