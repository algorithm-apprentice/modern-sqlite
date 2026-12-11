#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/api/sqlite3.h"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "sqlite3_c_api_internal.hpp"

namespace modern_sqlite::c_api_detail {
namespace {

struct CVtabModuleOwner final {
  sqlite3* db = nullptr;
  std::string name{};
  sqlite3_module callbacks{};
  void* client_data = nullptr;
  void (*x_destroy)(void*) = nullptr;

  CVtabModuleOwner() = default;
  CVtabModuleOwner(const CVtabModuleOwner&) = delete;
  CVtabModuleOwner& operator=(const CVtabModuleOwner&) = delete;
  CVtabModuleOwner(CVtabModuleOwner&&) = delete;
  CVtabModuleOwner& operator=(CVtabModuleOwner&&) = delete;

  ~CVtabModuleOwner() {
    if (x_destroy != nullptr) {
      x_destroy(client_data);
    }
  }
};

[[nodiscard]] std::string ConsumeVtabErrMsg(sqlite3_vtab* vtab, int rc) {
  if (vtab != nullptr && vtab->zErrMsg != nullptr) {
    char* const raw = std::exchange(vtab->zErrMsg, nullptr);
    const SqliteFreeGuard free_guard{raw};
    return std::string{raw};
  }
  return std::string{sqlite3_errstr(rc)};
}

struct ActiveBestIndexFrame final {
  const sqlite3_index_info* c_info = nullptr;
  const std::vector<VirtualTableConstraint>* constraints = nullptr;
  const ActiveBestIndexFrame* prev = nullptr;
};

thread_local const ActiveBestIndexFrame* g_active_best_index_frame = nullptr;

class ScopedBestIndexFrame final {
 public:
  ScopedBestIndexFrame(const sqlite3_index_info* c_info,
                       const std::vector<VirtualTableConstraint>* constraints) noexcept
      : frame_{.c_info = c_info, .constraints = constraints, .prev = g_active_best_index_frame} {
    g_active_best_index_frame = &frame_;
  }
  ~ScopedBestIndexFrame() noexcept { g_active_best_index_frame = frame_.prev; }
  ScopedBestIndexFrame(const ScopedBestIndexFrame&) = delete;
  ScopedBestIndexFrame& operator=(const ScopedBestIndexFrame&) = delete;

 private:
  ActiveBestIndexFrame frame_;
};

}  // namespace

const char* ActiveBestIndexConstraintCollation(const sqlite3_index_info* info,
                                               int constraint_index) noexcept {
  for (const ActiveBestIndexFrame* cur = g_active_best_index_frame; cur != nullptr;
       cur = cur->prev) {
    if (cur->c_info == info && cur->constraints != nullptr) {
      if (constraint_index < 0 ||
          static_cast<std::size_t>(constraint_index) >= cur->constraints->size()) {
        return nullptr;
      }
      const std::string& coll =
          (*cur->constraints)[static_cast<std::size_t>(constraint_index)].collation_name;
      return coll.empty() ? "BINARY" : coll.c_str();
    }
  }
  return nullptr;
}

namespace {

class CVtabInstance;

class CVtabCursor final : public VirtualTableCursor {
 public:
  CVtabCursor(std::shared_ptr<CVtabModuleOwner> owner, std::shared_ptr<CVtabInstance> parent,
              sqlite3_vtab_cursor* cursor) noexcept;

  CVtabCursor(const CVtabCursor&) = delete;
  CVtabCursor& operator=(const CVtabCursor&) = delete;
  CVtabCursor(CVtabCursor&&) = delete;
  CVtabCursor& operator=(CVtabCursor&&) = delete;

  ~CVtabCursor() override;

  [[nodiscard]] Status Filter(int idx_num, std::string_view idx_str,
                              std::span<const SqlValue> args) override try {
    if (cursor_ == nullptr || owner_->callbacks.xFilter == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "virtual table cursor missing xFilter"));
    }
    const std::string idx_cstr{idx_str};
    WrappedSqlValueArgs wrapped{args};
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc =
        owner_->callbacks.xFilter(cursor_, idx_num, idx_cstr.empty() ? nullptr : idx_cstr.c_str(),
                                  wrapped.argc(), wrapped.argv());
    if (rc != SQLITE_OK) {
      return std::unexpected(
          Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(cursor_->pVtab, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Next() override try {
    if (cursor_ == nullptr || owner_->callbacks.xNext == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "virtual table cursor missing xNext"));
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xNext(cursor_);
    if (rc != SQLITE_OK) {
      return std::unexpected(
          Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(cursor_->pVtab, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] bool Eof() const noexcept override {
    if (cursor_ == nullptr || owner_->callbacks.xEof == nullptr) {
      return true;
    }
    return owner_->callbacks.xEof(cursor_) != 0;
  }

  [[nodiscard]] Result<SqlValue> Column(std::size_t column_index) override try {
    if (cursor_ == nullptr || owner_->callbacks.xColumn == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "virtual table cursor missing xColumn"));
    }
    sqlite3_context ctx;
    ctx.db = owner_->db;
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xColumn(cursor_, &ctx, static_cast<int>(column_index));
    if (rc != SQLITE_OK) {
      return std::unexpected(
          Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(cursor_->pVtab, rc)));
    }
    if (ctx.error_code != SQLITE_OK) {
      return std::unexpected(ContextErrorToError(ctx));
    }
    return std::move(ctx.result);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::int64_t> Rowid() override try {
    if (cursor_ == nullptr || owner_->callbacks.xRowid == nullptr) {
      return std::int64_t{0};
    }
    sqlite3_int64 rid = 0;
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xRowid(cursor_, &rid);
    if (rc != SQLITE_OK) {
      return std::unexpected(
          Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(cursor_->pVtab, rc)));
    }
    return static_cast<std::int64_t>(rid);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

 private:
  std::shared_ptr<CVtabModuleOwner> owner_;
  std::shared_ptr<CVtabInstance> parent_;
  sqlite3_vtab_cursor* cursor_ = nullptr;
};

class CVtabInstance final : public VirtualTable,
                            public std::enable_shared_from_this<CVtabInstance> {
 public:
  CVtabInstance(std::shared_ptr<CVtabModuleOwner> owner, sqlite3_vtab* vtab,
                VirtualTableSchema schema) noexcept
      : owner_(std::move(owner)), vtab_(vtab), schema_(std::move(schema)) {}

  CVtabInstance(const CVtabInstance&) = delete;
  CVtabInstance& operator=(const CVtabInstance&) = delete;
  CVtabInstance(CVtabInstance&&) = delete;
  CVtabInstance& operator=(CVtabInstance&&) = delete;

  ~CVtabInstance() override { Disconnect(); }

  void Disconnect() noexcept override {
    if (vtab_ != nullptr && owner_ != nullptr) {
      sqlite3_vtab* const raw = std::exchange(vtab_, nullptr);
      if (owner_->callbacks.xDisconnect != nullptr) {
        const ScopedVtabCallbackDepth cb_guard{owner_->db};
        [[maybe_unused]] const int rc = owner_->callbacks.xDisconnect(raw);
      }
    }
  }

  void IncrementCursorCount() noexcept {
    const int refs = active_cursors_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (vtab_ != nullptr) {
      vtab_->nRef = refs;
    }
  }

  void DecrementCursorCount() noexcept {
    const int refs = active_cursors_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (vtab_ != nullptr) {
      vtab_->nRef = refs;
    }
  }

  [[nodiscard]] bool has_open_cursors() const noexcept override {
    return active_cursors_.load(std::memory_order_acquire) > 0;
  }

  [[nodiscard]] const VirtualTableSchema& schema() const noexcept override { return schema_; }

  [[nodiscard]] Status BestIndex(VirtualTableIndexInfo& info) override try {
    if (vtab_ == nullptr || owner_->callbacks.xBestIndex == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "virtual table missing xBestIndex"));
    }
    std::vector<sqlite3_index_constraint> constraints;
    constraints.reserve(info.constraints.size());
    for (std::size_t i = 0U; i < info.constraints.size(); ++i) {
      constraints.push_back(sqlite3_index_constraint{
          .iColumn = info.constraints[i].column,
          .op = static_cast<unsigned char>(info.constraints[i].op),
          .usable = static_cast<unsigned char>(info.constraints[i].usable ? 1U : 0U),
          .iTermOffset = static_cast<int>(i),
      });
    }
    std::vector<sqlite3_index_orderby> order_by;
    order_by.reserve(info.order_by.size());
    for (const VirtualTableOrderBy& ob : info.order_by) {
      order_by.push_back(sqlite3_index_orderby{
          .iColumn = ob.column,
          .desc = static_cast<unsigned char>(ob.desc ? 1U : 0U),
      });
    }
    std::vector<sqlite3_index_constraint_usage> usage(
        constraints.size(), sqlite3_index_constraint_usage{.argvIndex = 0, .omit = 0});

    sqlite3_index_info c_info{};
    c_info.nConstraint = static_cast<int>(constraints.size());
    c_info.aConstraint = constraints.empty() ? nullptr : constraints.data();
    c_info.nOrderBy = static_cast<int>(order_by.size());
    c_info.aOrderBy = order_by.empty() ? nullptr : order_by.data();
    c_info.aConstraintUsage = usage.empty() ? nullptr : usage.data();
    c_info.estimatedCost = info.estimated_cost;
    c_info.estimatedRows = static_cast<sqlite3_int64>(info.estimated_rows);
    c_info.colUsed = static_cast<sqlite3_uint64>(info.col_used);

    int rc = SQLITE_OK;
    {
      const ScopedVtabCallbackDepth cb_guard{owner_->db};
      const ScopedBestIndexFrame bi_frame{&c_info, &info.constraints};
      rc = owner_->callbacks.xBestIndex(vtab_, &c_info);
    }
    // Guard idxStr before any C++ allocation so OOM never leaks c_info.idxStr.
    const SqliteFreeGuard idx_str_guard{c_info.needToFreeIdxStr != 0 ? c_info.idxStr : nullptr};
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    std::string idx_str_copy;
    if (c_info.idxStr != nullptr) {
      idx_str_copy.assign(c_info.idxStr);
    }
    info.idx_num = c_info.idxNum;
    info.idx_str = std::move(idx_str_copy);
    info.order_by_consumed = (c_info.orderByConsumed != 0);
    info.estimated_cost = c_info.estimatedCost;
    info.estimated_rows = static_cast<std::int64_t>(c_info.estimatedRows);
    info.idx_flags = static_cast<std::uint32_t>(c_info.idxFlags);
    info.constraint_usage.resize(usage.size());
    for (std::size_t i = 0U; i < usage.size(); ++i) {
      info.constraint_usage[i] = VirtualTableConstraintUsage{
          .argv_index = usage[i].argvIndex,
          .omit = (usage[i].omit != 0U),
      };
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Result<std::unique_ptr<VirtualTableCursor>> OpenCursor() override try {
    if (vtab_ == nullptr || owner_->callbacks.xOpen == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "virtual table missing xOpen"));
    }
    sqlite3_vtab_cursor* raw_cursor = nullptr;
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xOpen(vtab_, &raw_cursor);
    if (rc != SQLITE_OK || raw_cursor == nullptr) {
      const int err_rc = (rc == SQLITE_OK) ? SQLITE_ERROR : rc;
      return std::unexpected(
          Error::Create(ReverseErrorCode(err_rc), ConsumeVtabErrMsg(vtab_, err_rc)));
    }
    raw_cursor->pVtab = vtab_;
    struct CursorCloseGuard final {
      const sqlite3_module* mod = nullptr;
      sqlite3_vtab_cursor* cursor = nullptr;
      ~CursorCloseGuard() {
        if (cursor != nullptr && mod != nullptr && mod->xClose != nullptr) {
          [[maybe_unused]] const int close_rc = mod->xClose(cursor);
        }
      }
    };
    CursorCloseGuard close_guard{.mod = &owner_->callbacks, .cursor = raw_cursor};
    auto wrapped = std::make_unique<CVtabCursor>(owner_, shared_from_this(), raw_cursor);
    close_guard.cursor = nullptr;
    return wrapped;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] bool supports_update() const noexcept override {
    return owner_ != nullptr && owner_->callbacks.xUpdate != nullptr;
  }

  [[nodiscard]] Result<std::int64_t> Update(const VirtualTableUpdateRequest& req) override try {
    if (vtab_ == nullptr || owner_->callbacks.xUpdate == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "virtual table is read-only"));
    }
    std::vector<sqlite3_value> vals;
    if (req.kind == VirtualTableUpdateRequest::Kind::Delete) {
      vals.resize(1U);
      vals[0].value = SqlValue::Integer(req.old_rowid.value_or(0));
    } else {
      vals.resize(2U + req.column_values.size());
      if (req.kind == VirtualTableUpdateRequest::Kind::Update && req.old_rowid.has_value()) {
        vals[0].value = SqlValue::Integer(*req.old_rowid);
      }
      if (req.new_rowid.has_value()) {
        vals[1].value = SqlValue::Integer(*req.new_rowid);
      }
      for (std::size_t i = 0U; i < req.column_values.size(); ++i) {
        vals[2U + i].value = req.column_values[i].Clone();
      }
    }
    std::vector<sqlite3_value*> ptrs;
    ptrs.reserve(vals.size());
    for (sqlite3_value& v : vals) {
      ptrs.push_back(&v);
    }

    const int prev_conflict = owner_->db != nullptr ? owner_->db->vtab_on_conflict : SQLITE_ABORT;
    if (owner_->db != nullptr) {
      owner_->db->vtab_on_conflict = static_cast<int>(req.on_conflict);
    }
    auto out_rowid = static_cast<sqlite3_int64>(req.new_rowid.value_or(0));
    int rc = SQLITE_OK;
    {
      const ScopedVtabCallbackDepth cb_guard{owner_->db};
      rc = owner_->callbacks.xUpdate(vtab_, static_cast<int>(ptrs.size()), ptrs.data(), &out_rowid);
    }
    if (owner_->db != nullptr) {
      owner_->db->vtab_on_conflict = prev_conflict;
    }
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return static_cast<std::int64_t>(out_rowid);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Begin() override try {
    if (vtab_ == nullptr || owner_->callbacks.xBegin == nullptr) {
      return {};
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xBegin(vtab_);
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Sync() override try {
    if (vtab_ == nullptr || owner_->callbacks.xSync == nullptr) {
      return {};
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xSync(vtab_);
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Commit() override try {
    if (vtab_ == nullptr || owner_->callbacks.xCommit == nullptr) {
      return {};
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xCommit(vtab_);
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Rollback() override try {
    if (vtab_ == nullptr || owner_->callbacks.xRollback == nullptr) {
      return {};
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xRollback(vtab_);
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Rename(std::string_view new_name) override try {
    if (vtab_ == nullptr || owner_->callbacks.xRename == nullptr) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "virtual table does not support RENAME"));
    }
    const std::string name_cstr{new_name};
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = owner_->callbacks.xRename(vtab_, name_cstr.c_str());
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  [[nodiscard]] Status Destroy() override try {
    if (vtab_ == nullptr || owner_ == nullptr) {
      return {};
    }
    if (has_open_cursors()) {
      return std::unexpected(
          Error::Create(ErrorCode::Locked, "database table is locked by active cursor"));
    }
    const auto fn = owner_->callbacks.xDestroy != nullptr ? owner_->callbacks.xDestroy
                                                          : owner_->callbacks.xDisconnect;
    if (fn == nullptr) {
      vtab_ = nullptr;
      return {};
    }
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    const int rc = fn(vtab_);
    if (rc != SQLITE_OK) {
      return std::unexpected(Error::Create(ReverseErrorCode(rc), ConsumeVtabErrMsg(vtab_, rc)));
    }
    vtab_ = nullptr;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

 private:
  std::shared_ptr<CVtabModuleOwner> owner_;
  sqlite3_vtab* vtab_ = nullptr;
  VirtualTableSchema schema_{};
  std::atomic<int> active_cursors_{0};
};

CVtabCursor::CVtabCursor(std::shared_ptr<CVtabModuleOwner> owner,
                         std::shared_ptr<CVtabInstance> parent,
                         sqlite3_vtab_cursor* cursor) noexcept
    : owner_(std::move(owner)), parent_(std::move(parent)), cursor_(cursor) {
  if (parent_ != nullptr) {
    parent_->IncrementCursorCount();
  }
}

CVtabCursor::~CVtabCursor() {
  if (cursor_ != nullptr && owner_ != nullptr && owner_->callbacks.xClose != nullptr) {
    const ScopedVtabCallbackDepth cb_guard{owner_->db};
    [[maybe_unused]] const int rc = owner_->callbacks.xClose(cursor_);
    cursor_ = nullptr;
  }
  if (parent_ != nullptr) {
    parent_->DecrementCursorCount();
  }
}

class CVtabModuleAdapter final : public VirtualTableModule {
 public:
  explicit CVtabModuleAdapter(std::shared_ptr<CVtabModuleOwner> owner) noexcept
      : owner_(std::move(owner)) {}

  [[nodiscard]] std::string_view name() const noexcept override { return owner_->name; }
  [[nodiscard]] bool supports_create() const noexcept override {
    return owner_->callbacks.xCreate != nullptr;
  }
  [[nodiscard]] bool is_eponymous() const noexcept override {
    return owner_->callbacks.xConnect != nullptr &&
           (owner_->callbacks.xCreate == nullptr ||
            owner_->callbacks.xCreate == owner_->callbacks.xConnect);
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Create(
      std::string_view db_name, std::string_view table_name,
      std::span<const std::string_view> args) override {
    return InvokeCreateOrConnect(true, db_name, table_name, args);
  }

  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> Connect(
      std::string_view db_name, std::string_view table_name,
      std::span<const std::string_view> args) override {
    return InvokeCreateOrConnect(false, db_name, table_name, args);
  }

 private:
  [[nodiscard]] Result<std::shared_ptr<VirtualTable>> InvokeCreateOrConnect(
      bool is_create, std::string_view db_name, std::string_view table_name,
      std::span<const std::string_view> args) try {
    const auto fn = is_create ? owner_->callbacks.xCreate : owner_->callbacks.xConnect;
    if (fn == nullptr || owner_->db == nullptr) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic,
          is_create ? "module does not support CREATE VIRTUAL TABLE" : "module missing xConnect"));
    }
    std::vector<std::string> owned_argv;
    owned_argv.reserve(3U + args.size());
    owned_argv.push_back(owner_->name);
    owned_argv.emplace_back(db_name);
    owned_argv.emplace_back(table_name);
    for (const std::string_view a : args) {
      owned_argv.emplace_back(a);
    }
    std::vector<const char*> c_argv;
    c_argv.reserve(owned_argv.size());
    for (const std::string& s : owned_argv) {
      c_argv.push_back(s.c_str());
    }

    struct ConnectScope final {
      sqlite3* db = nullptr;
      bool prev_flag = false;
      std::optional<VirtualTableSchema> prev_schema{};
      explicit ConnectScope(sqlite3* target) noexcept
          : db(target),
            prev_flag(target->in_vtab_connect),
            prev_schema(std::move(target->pending_vtab_schema)) {
        db->in_vtab_connect = true;
        ++db->vtab_callback_depth;
        db->pending_vtab_schema.reset();
      }
      ConnectScope(const ConnectScope&) = delete;
      ConnectScope& operator=(const ConnectScope&) = delete;
      ~ConnectScope() {
        db->in_vtab_connect = prev_flag;
        if (db->vtab_callback_depth > 0U) {
          --db->vtab_callback_depth;
        }
        db->pending_vtab_schema = std::move(prev_schema);
      }
    };
    const ConnectScope scope{owner_->db};

    sqlite3_vtab* raw_vtab = nullptr;
    char* z_err = nullptr;
    const int rc = fn(owner_->db, owner_->client_data, static_cast<int>(c_argv.size()),
                      c_argv.data(), &raw_vtab, &z_err);
    const SqliteFreeGuard err_guard{z_err};
    // Per SQLite's virtual-table contract, a failing xCreate/xConnect owns and frees any
    // sqlite3_vtab it allocated; only arm VtabReleaseGuard AFTER SQLITE_OK + non-null vtab.
    if (rc != SQLITE_OK || raw_vtab == nullptr) {
      const int err_rc = (rc == SQLITE_OK) ? SQLITE_ERROR : rc;
      return std::unexpected(Error::Create(
          ReverseErrorCode(err_rc),
          z_err != nullptr ? std::string{z_err} : std::string{sqlite3_errstr(err_rc)}));
    }
    struct VtabReleaseGuard final {
      const sqlite3_module* mod = nullptr;
      sqlite3_vtab* vtab = nullptr;
      bool is_create_call = false;
      ~VtabReleaseGuard() {
        if (vtab != nullptr && mod != nullptr) {
          const auto rel =
              (is_create_call && mod->xDestroy != nullptr) ? mod->xDestroy : mod->xDisconnect;
          if (rel != nullptr) {
            [[maybe_unused]] const int drc = rel(vtab);
          }
        }
      }
    };
    VtabReleaseGuard vtab_guard{
        .mod = &owner_->callbacks, .vtab = raw_vtab, .is_create_call = is_create};
    // Zero base fields just as SQLite does so modules using uninitialized sqlite3_malloc are safe.
    raw_vtab->pModule = &owner_->callbacks;
    raw_vtab->nRef = 0;
    raw_vtab->zErrMsg = nullptr;

    std::optional<VirtualTableSchema> pending = std::move(owner_->db->pending_vtab_schema);
    if (!pending.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "virtual table constructor did not declare schema"));
    }
    VirtualTableSchema declared = std::move(*pending);
    auto instance = std::make_shared<CVtabInstance>(owner_, raw_vtab, std::move(declared));
    vtab_guard.vtab = nullptr;
    return instance;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }

  std::shared_ptr<CVtabModuleOwner> owner_;
};

}  // namespace
}  // namespace modern_sqlite::c_api_detail

using namespace modern_sqlite;
using namespace modern_sqlite::c_api_detail;

extern "C" {

int sqlite3_create_module(sqlite3* db, const char* zName, const sqlite3_module* p,
                          void* pClientData) {
  return sqlite3_create_module_v2(db, zName, p, pClientData, nullptr);
}

int sqlite3_create_module_v2(sqlite3* db, const char* zName, const sqlite3_module* p,
                             void* pClientData, void (*xDestroy)(void*)) {
  const PinnedDbLockGuard lock{db};
  bool destroy_owned = false;
  const auto fail = [&](int rc, std::string_view msg) -> int {
    if (!destroy_owned && xDestroy != nullptr) {
      xDestroy(pClientData);
    }
    if (db != nullptr && !db->destroying && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(rc, msg);
    }
    return rc;
  };

  auto* const session = GetUsableSession(db);
  if (session == nullptr || zName == nullptr || zName[0] == '\0') {
    return fail(SQLITE_MISUSE, "invalid arguments to create_module");
  }
  if (p == nullptr) {
    auto removed = session->RemoveVirtualTableModule(zName);
    if (xDestroy != nullptr) {
      xDestroy(pClientData);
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
    // Allocate name before arming xDestroy on owner to prevent double-xDestroy on OOM.
    std::string mod_name{zName};
    auto owner = std::make_shared<CVtabModuleOwner>();
    owner->db = db;
    owner->name = std::move(mod_name);
    owner->callbacks = *p;
    owner->client_data = pClientData;
    owner->x_destroy = xDestroy;
    destroy_owned = true;

    auto adapter = std::make_shared<CVtabModuleAdapter>(std::move(owner));
    auto st = session->RegisterVirtualTableModule(std::move(adapter));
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

int sqlite3_drop_modules(sqlite3* db, const char** azKeep) {  // NOLINT(misc-const-correctness)
  const PinnedDbLockGuard lock{db};
  auto* const session = GetUsableSession(db);
  if (session == nullptr) {
    return SQLITE_MISUSE;
  }
  try {
    std::vector<std::string_view> keep;
    if (azKeep != nullptr) {
      for (std::size_t i = 0U; azKeep[i] != nullptr; ++i) {
        keep.emplace_back(azKeep[i]);
      }
    }
    auto st = session->DropVirtualTableModules(keep);
    if (!st.has_value()) {
      const int rc = MapErrorCode(st.error().code());
      db->SetError(rc, st.error().message());
      return rc;
    }
    db->SetOk();
    return SQLITE_OK;
  } catch (const std::bad_alloc&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  } catch (const std::length_error&) {
    db->SetError(SQLITE_NOMEM, "out of memory");
    return SQLITE_NOMEM;
  } catch (...) {
    db->SetError(SQLITE_INTERNAL, "internal error");
    return SQLITE_INTERNAL;
  }
}

int sqlite3_declare_vtab(sqlite3* db, const char* zSQL) {
  const DbLockGuard lock{db};
  if (db == nullptr || db->zombie.load(std::memory_order_acquire) || !db->in_vtab_connect ||
      zSQL == nullptr) {
    if (db != nullptr && !db->zombie.load(std::memory_order_acquire)) {
      db->SetError(SQLITE_MISUSE, "sqlite3_declare_vtab called outside xCreate/xConnect");
    }
    return SQLITE_MISUSE;
  }
  auto parsed = ParseVirtualTableSchemaSql(zSQL);
  if (!parsed.has_value()) {
    const int rc = MapErrorCode(parsed.error().code());
    db->SetError(rc, parsed.error().message());
    return rc;
  }
  db->pending_vtab_schema.emplace(std::move(*parsed));
  return SQLITE_OK;
}

int sqlite3_vtab_on_conflict(sqlite3* db) {  // NOLINT(misc-const-correctness)
  if (db == nullptr) {
    return SQLITE_ABORT;
  }
  const DbLockGuard lock{db};
  return db->vtab_on_conflict;
}

}  // extern "C"
