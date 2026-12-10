#include "write_session_attached.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"

namespace modern_sqlite::session_detail {
namespace {

inline constexpr std::size_t kMaximumAttachedDatabases = 62U;

[[nodiscard]] Error AttachedError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Result<std::unique_ptr<AttachedDatabaseSlot>> OpenDatabaseSlot(
    std::uint16_t database_index, std::string schema_name, std::string file_path,
    const std::atomic<bool>* interrupt_flag) {
  const bool is_memory = file_path.empty() || file_path == ":memory:";
  std::unique_ptr<Vfs> vfs;
  if (is_memory) {
    vfs = std::make_unique<MemoryVfs>();
  } else {
    vfs = std::make_unique<NativeVfs>();
  }
  const std::string effective_path = is_memory ? std::string{":memory:"} : file_path;
  bool is_read_only = false;
  RollbackJournalOptions journal_options;
  if (is_memory) {
    journal_options.statement_journal_spill_threshold = std::nullopt;
  }
  Result<std::unique_ptr<BtreeDatabase>> opened =
      BtreeDatabase::OpenWritable(*vfs, effective_path,
                                  WritablePagerOptions{
                                      .pager = {.exclusive_in_memory = is_memory},
                                      .journal = journal_options,
                                      .create_if_missing = true,
                                  });
  if (!opened.has_value() && !is_memory && opened.error().code() == ErrorCode::ReadOnly) {
    is_read_only = true;
    opened = BtreeDatabase::Open(*vfs, effective_path, PagerOptions{});
  }
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  BtreeDatabase& db_ref = **opened;
  auto coord = is_read_only ? TransactionCoordinator::OpenReadOnly(std::move(*opened))
                            : TransactionCoordinator::Open(std::move(*opened));
  if (!coord.has_value()) {
    return std::unexpected(std::move(coord.error()));
  }
  coord->SetInterruptFlag(interrupt_flag);
  return std::make_unique<AttachedDatabaseSlot>(
      database_index, std::move(schema_name), is_memory ? std::string{} : std::move(file_path),
      std::move(vfs), db_ref, std::move(*coord), is_read_only, is_memory);
}

}  // namespace

AttachedDatabaseSlot::~AttachedDatabaseSlot() {
  if (coordinator.valid()) {
    coordinator.SetInterruptFlag(nullptr);
    if (!coordinator.autocommit() || coordinator.active_write_statement_count() > 0U) {
      try {
        [[maybe_unused]] const Status rb = coordinator.Rollback();
      } catch (const std::bad_alloc&) {
        return;
      } catch (const std::length_error&) {
        return;
      }
    }
  }
}

bool ExtraStatementGroup::AllValid() const noexcept {
  for (const auto& [idx, stmt] : statements) {
    (void)idx;
    if (!stmt.valid()) {
      return false;
    }
  }
  return true;
}

TransactionWriter* ExtraStatementGroup::WriterFor(std::uint16_t database_index) noexcept {
  for (auto& [idx, stmt] : statements) {
    if (idx == database_index) {
      return stmt.writer();
    }
  }
  return nullptr;
}

Status ExtraStatementGroup::ReleaseStatementSavepoints() {
  Status first_error{};
  for (auto& [idx, stmt] : statements) {
    (void)idx;
    if (!stmt.valid() || !stmt.has_statement_savepoint()) {
      continue;
    }
    auto st = stmt.ReleaseStatementSavepoint();
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  return first_error;
}

Status ExtraStatementGroup::Succeed() {
  Status first_error{};
  for (auto& [idx, stmt] : statements) {
    (void)idx;
    if (!stmt.valid()) {
      continue;
    }
    auto st = stmt.Succeed();
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  statements.clear();
  vm_views.clear();
  return first_error;
}

Status ExtraStatementGroup::Rollback(ErrorCode reason,
                                     std::optional<StatementRollbackMode> mode_override) {
  Status first_error{};
  for (auto& [idx, stmt] : statements) {
    (void)idx;
    if (!stmt.valid()) {
      continue;
    }
    auto st = stmt.Rollback(reason, mode_override);
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  statements.clear();
  vm_views.clear();
  return first_error;
}

void ExtraStatementGroup::Discard() noexcept {
  statements.clear();
  vm_views.clear();
}

AttachedDatabaseSlot* AttachedDatabaseManager::FindSlot(std::uint16_t database_index) noexcept {
  if (database_index == kTempDatabaseIndex) {
    return temp_db_.get();
  }
  for (auto& slot : attached_) {
    if (slot->database_index == database_index) {
      return slot.get();
    }
  }
  return nullptr;
}

const AttachedDatabaseSlot* AttachedDatabaseManager::FindSlot(
    std::uint16_t database_index) const noexcept {
  if (database_index == kTempDatabaseIndex) {
    return temp_db_.get();
  }
  for (const auto& slot : attached_) {
    if (slot->database_index == database_index) {
      return slot.get();
    }
  }
  return nullptr;
}

AttachedDatabaseSlot* AttachedDatabaseManager::FindBySchemaName(
    std::string_view schema_name) noexcept {
  if (CatalogNamesEqual(schema_name, "temp")) {
    return temp_db_.get();
  }
  for (auto& slot : attached_) {
    if (CatalogNamesEqual(slot->schema_name, schema_name)) {
      return slot.get();
    }
  }
  return nullptr;
}

const AttachedDatabaseSlot* AttachedDatabaseManager::FindBySchemaName(
    std::string_view schema_name) const noexcept {
  if (CatalogNamesEqual(schema_name, "temp")) {
    return temp_db_.get();
  }
  for (const auto& slot : attached_) {
    if (CatalogNamesEqual(slot->schema_name, schema_name)) {
      return slot.get();
    }
  }
  return nullptr;
}

Status AttachedDatabaseManager::EnsureTempDatabase(bool in_explicit_tx,
                                                   std::span<const std::string> active_savepoints,
                                                   const std::atomic<bool>* interrupt_flag) {
  if (temp_db_ != nullptr) {
    return {};
  }
  auto opened = OpenDatabaseSlot(kTempDatabaseIndex, "temp", "", interrupt_flag);
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  (*opened)->coordinator.SetSynchronousLevel(0U);
  (*opened)->configured_cache_size = 0;
  if (in_explicit_tx) {
    if (auto bg = (*opened)->coordinator.Begin(TransactionMode::Deferred); !bg.has_value()) {
      return bg;
    }
  }
  for (const std::string& sp : active_savepoints) {
    if (auto sv = (*opened)->coordinator.Savepoint(Utf8View{sp}); !sv.has_value()) {
      return sv;
    }
  }
  temp_db_ = std::move(*opened);
  return {};
}

Status AttachedDatabaseManager::Attach(std::string_view file_path, std::string_view schema_name,
                                       const std::atomic<bool>* interrupt_flag) {
  if (schema_name.empty()) {
    return std::unexpected(AttachedError(ErrorCode::Generic, "invalid ATTACH schema name"));
  }
  if (CatalogNamesEqual(schema_name, "main") || CatalogNamesEqual(schema_name, "temp") ||
      FindBySchemaName(schema_name) != nullptr) {
    return std::unexpected(AttachedError(
        ErrorCode::Generic, "database " + std::string{schema_name} + " is already in use"));
  }
  if (attached_.size() >= kMaximumAttachedDatabases) {
    return std::unexpected(
        AttachedError(ErrorCode::Generic, "too many attached databases - max 62"));
  }
  const std::uint16_t db_index = next_attached_index_++;
  auto opened =
      OpenDatabaseSlot(db_index, std::string{schema_name}, std::string{file_path}, interrupt_flag);
  if (!opened.has_value()) {
    return std::unexpected(std::move(opened.error()));
  }
  attached_.push_back(std::move(*opened));
  return {};
}

Status AttachedDatabaseManager::Detach(std::string_view schema_name) {
  if (CatalogNamesEqual(schema_name, "main") || CatalogNamesEqual(schema_name, "temp")) {
    return std::unexpected(
        AttachedError(ErrorCode::Generic, "cannot detach database " + std::string{schema_name}));
  }
  for (auto it = attached_.begin(); it != attached_.end(); ++it) {
    if (CatalogNamesEqual((*it)->schema_name, schema_name)) {
      attached_.erase(it);
      return {};
    }
  }
  return std::unexpected(
      AttachedError(ErrorCode::Generic, "no such database: " + std::string{schema_name}));
}

void AttachedDatabaseManager::FillCatalogSources(std::vector<AttachedCatalogDatabase>& out) const {
  out.clear();
  out.reserve(attached_.size());
  for (const auto& slot : attached_) {
    out.push_back(AttachedCatalogDatabase{
        .database_index = slot->database_index,
        .schema_name = slot->schema_name,
        .file_path = slot->file_path,
        .database = slot->database,
    });
  }
}

void AttachedDatabaseManager::FillDatabaseListRows(std::vector<std::vector<SqlValue>>& rows,
                                                   bool temp_schema_active) const {
  if ((temp_db_ != nullptr || temp_schema_active) && rows.size() == 1U) {
    std::vector<SqlValue> temp_row;
    temp_row.reserve(3U);
    temp_row.push_back(SqlValue::Integer(1));
    temp_row.push_back(SqlValue::Text("temp"));
    temp_row.push_back(SqlValue::Text(""));
    rows.push_back(std::move(temp_row));
  }
  std::int64_t seq = 2;
  for (const auto& slot : attached_) {
    std::vector<SqlValue> row;
    row.reserve(3U);
    row.push_back(SqlValue::Integer(seq++));
    row.push_back(SqlValue::Text(slot->schema_name));
    row.push_back(SqlValue::Text(slot->file_path));
    rows.push_back(std::move(row));
  }
}

Status AttachedDatabaseManager::BeginTransaction(TransactionMode mode) {
  if (empty()) {
    return {};
  }
  const auto begin_one = [&](AttachedDatabaseSlot& slot) -> Status {
    // Keep attached secondary databases serialized via Deferred locking so a main
    // BEGIN CONCURRENT snapshot conflict never causes a partial multi-DB commit.
    const TransactionMode effective =
        (slot.read_only || mode == TransactionMode::Concurrent) ? TransactionMode::Deferred : mode;
    return slot.coordinator.Begin(effective);
  };
  if (temp_db_ != nullptr) {
    if (auto st = begin_one(*temp_db_); !st.has_value()) {
      return st;
    }
  }
  for (auto& slot : attached_) {
    if (auto st = begin_one(*slot); !st.has_value()) {
      [[maybe_unused]] const Status rb = RollbackTransaction();
      return st;
    }
  }
  return {};
}

Status AttachedDatabaseManager::CommitTransaction() {
  if (empty()) {
    return {};
  }
  Status first_error{};
  if (temp_db_ != nullptr && !temp_db_->coordinator.autocommit()) {
    auto st = temp_db_->coordinator.Commit();
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  for (auto& slot : attached_) {
    if (!slot->coordinator.autocommit()) {
      auto st = slot->coordinator.Commit();
      if (!st.has_value() && first_error.has_value()) {
        first_error = std::move(st);
      }
    }
  }
  return first_error;
}

bool AttachedDatabaseManager::HasAnyActiveStatement() const noexcept {
  if (temp_db_ != nullptr && temp_db_->coordinator.statement_active()) {
    return true;
  }
  for (const auto& slot : attached_) {
    if (slot->coordinator.statement_active()) {
      return true;
    }
  }
  return false;
}

bool AttachedDatabaseManager::HasAnyActiveWriteStatement() const noexcept {
  if (temp_db_ != nullptr && temp_db_->coordinator.active_write_statement_count() > 0U) {
    return true;
  }
  for (const auto& slot : attached_) {
    if (slot->coordinator.active_write_statement_count() > 0U) {
      return true;
    }
  }
  return false;
}

bool AttachedDatabaseManager::HasAnyTransactionOrActiveWrite() const noexcept {
  if (temp_db_ != nullptr && (!temp_db_->coordinator.autocommit() ||
                              temp_db_->coordinator.active_write_statement_count() > 0U)) {
    return true;
  }
  for (const auto& slot : attached_) {
    if (!slot->coordinator.autocommit() || slot->coordinator.active_write_statement_count() > 0U) {
      return true;
    }
  }
  return false;
}

std::size_t AttachedDatabaseManager::TotalActiveStatementCount() const noexcept {
  std::size_t total = temp_db_ != nullptr ? temp_db_->coordinator.active_statement_count() : 0U;
  for (const auto& slot : attached_) {
    total += slot->coordinator.active_statement_count();
  }
  return total;
}

std::size_t AttachedDatabaseManager::TotalActiveWriteStatementCount() const noexcept {
  std::size_t total =
      temp_db_ != nullptr ? temp_db_->coordinator.active_write_statement_count() : 0U;
  for (const auto& slot : attached_) {
    total += slot->coordinator.active_write_statement_count();
  }
  return total;
}

Status AttachedDatabaseManager::RollbackTransaction() {
  if (empty()) {
    return {};
  }
  Status first_error{};
  if (temp_db_ != nullptr && (!temp_db_->coordinator.autocommit() ||
                              temp_db_->coordinator.active_write_statement_count() > 0U)) {
    auto st = temp_db_->coordinator.Rollback();
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  for (auto& slot : attached_) {
    if (!slot->coordinator.autocommit() || slot->coordinator.active_write_statement_count() > 0U) {
      auto st = slot->coordinator.Rollback();
      if (!st.has_value() && first_error.has_value()) {
        first_error = std::move(st);
      }
    }
  }
  return first_error;
}

Status AttachedDatabaseManager::Savepoint(Utf8View name) {
  if (empty()) {
    return {};
  }
  if (temp_db_ != nullptr) {
    if (auto st = temp_db_->coordinator.Savepoint(name); !st.has_value()) {
      return st;
    }
  }
  for (auto& slot : attached_) {
    if (auto st = slot->coordinator.Savepoint(name); !st.has_value()) {
      return st;
    }
  }
  return {};
}

Status AttachedDatabaseManager::Release(Utf8View name) {
  if (empty()) {
    return {};
  }
  Status first_error{};
  if (temp_db_ != nullptr && !temp_db_->coordinator.autocommit()) {
    auto st = temp_db_->coordinator.Release(name);
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  for (auto& slot : attached_) {
    if (!slot->coordinator.autocommit()) {
      auto st = slot->coordinator.Release(name);
      if (!st.has_value() && first_error.has_value()) {
        first_error = std::move(st);
      }
    }
  }
  return first_error;
}

Status AttachedDatabaseManager::RollbackTo(Utf8View name) {
  if (empty()) {
    return {};
  }
  Status first_error{};
  if (temp_db_ != nullptr && !temp_db_->coordinator.autocommit()) {
    auto st = temp_db_->coordinator.RollbackTo(name);
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  for (auto& slot : attached_) {
    if (!slot->coordinator.autocommit()) {
      auto st = slot->coordinator.RollbackTo(name);
      if (!st.has_value() && first_error.has_value()) {
        first_error = std::move(st);
      }
    }
  }
  return first_error;
}

Status AttachedDatabaseManager::BeginExtraStatements(std::optional<std::uint16_t> write_db_index,
                                                     bool uses_statement_journal,
                                                     StatementRollbackMode rollback_mode,
                                                     ExtraStatementGroup& out,
                                                     bool write_all_writable) {
  out.Discard();
  if (empty()) {
    return {};
  }
  const auto begin_slot = [&](AttachedDatabaseSlot& slot) -> Status {
    const bool is_write = (write_db_index.has_value() && *write_db_index == slot.database_index) ||
                          (write_all_writable && !slot.read_only);
    const TransactionStatementOptions opts{
        .access = is_write ? StatementAccess::Write : StatementAccess::Read,
        .rollback = is_write ? rollback_mode : StatementRollbackMode::StatementScope,
        .uses_statement_journal = is_write && uses_statement_journal,
        .read_only = !is_write,
    };
    auto tx = slot.coordinator.BeginStatement(opts);
    if (!tx.has_value()) {
      return std::unexpected(std::move(tx.error()));
    }
    TransactionWriter* const w = tx->writer();
    out.statements.emplace_back(slot.database_index, std::move(*tx));
    out.vm_views.push_back(VmAttachedDatabase{
        .database_index = slot.database_index,
        .database = slot.database,
        .pager = slot.pager,
        .writer = w,
    });
    return {};
  };
  if (temp_db_ != nullptr) {
    if (auto st = begin_slot(*temp_db_); !st.has_value()) {
      [[maybe_unused]] const Status rb = out.Rollback(st.error().code());
      return st;
    }
  }
  for (auto& slot : attached_) {
    if (auto st = begin_slot(*slot); !st.has_value()) {
      [[maybe_unused]] const Status rb = out.Rollback(st.error().code());
      return st;
    }
  }
  return {};
}

Status AttachedDatabaseManager::BeginMissingReadStatements(ExtraStatementGroup& out) {
  out.Discard();
  if (empty()) {
    return {};
  }
  try {
    const std::size_t max_slots = (temp_db_ != nullptr ? 1U : 0U) + attached_.size();
    out.statements.reserve(max_slots);
    out.vm_views.reserve(max_slots);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
  const auto handle_slot = [&](AttachedDatabaseSlot& slot) -> Status {
    if (slot.coordinator.statement_active()) {
      out.vm_views.push_back(VmAttachedDatabase{
          .database_index = slot.database_index,
          .database = slot.database,
          .pager = slot.pager,
          .writer = nullptr,
      });
      return {};
    }
    auto tx = slot.coordinator.BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Read,
        .rollback = StatementRollbackMode::StatementScope,
        .uses_statement_journal = false,
        .read_only = true,
    });
    if (!tx.has_value()) {
      return std::unexpected(std::move(tx.error()));
    }
    out.statements.emplace_back(slot.database_index, std::move(*tx));
    out.vm_views.push_back(VmAttachedDatabase{
        .database_index = slot.database_index,
        .database = slot.database,
        .pager = slot.pager,
        .writer = nullptr,
    });
    return {};
  };
  if (temp_db_ != nullptr) {
    if (auto st = handle_slot(*temp_db_); !st.has_value()) {
      [[maybe_unused]] const Status rb = out.Rollback(st.error().code());
      return st;
    }
  }
  for (auto& slot : attached_) {
    if (auto st = handle_slot(*slot); !st.has_value()) {
      [[maybe_unused]] const Status rb = out.Rollback(st.error().code());
      return st;
    }
  }
  return {};
}

Status AttachedDatabaseManager::BeginPrepareReads() {
  if (empty()) {
    return {};
  }
  const auto begin_one = [&](Pager* pager) -> Status {
    if (pager == nullptr || pager->in_read_transaction()) {
      return {};
    }
    if (auto st = pager->BeginRead(); !st.has_value()) {
      return st;
    }
    owned_prepare_reads_.push_back(pager);
    return {};
  };
  if (temp_db_ != nullptr) {
    if (auto st = begin_one(temp_db_->pager); !st.has_value()) {
      [[maybe_unused]] const Status cleaned = FinishPrepareReads();
      return st;
    }
  }
  for (auto& slot : attached_) {
    if (auto st = begin_one(slot->pager); !st.has_value()) {
      [[maybe_unused]] const Status cleaned = FinishPrepareReads();
      return st;
    }
  }
  return {};
}

Status AttachedDatabaseManager::FinishPrepareReads() {
  Status first_error{};
  while (!owned_prepare_reads_.empty()) {
    Pager* const pager = owned_prepare_reads_.back();
    owned_prepare_reads_.pop_back();
    auto st = pager->CleanupReadState();
    if (!st.has_value() && first_error.has_value()) {
      first_error = std::move(st);
    }
  }
  return first_error;
}

bool AttachedDatabaseManager::NeedsCatalogReload() const noexcept {
  const bool has_temp = temp_db_ != nullptr;
  if (has_temp != loaded_has_temp_) {
    return true;
  }
  if (has_temp && temp_db_->pager->in_read_transaction()) {
    const std::uint32_t cookie =
        temp_db_->pager->header() != nullptr ? temp_db_->pager->header()->schema_cookie() : 0U;
    if (cookie != loaded_temp_cookie_) {
      return true;
    }
  }
  if (attached_.size() != loaded_attached_cookies_.size()) {
    return true;
  }
  for (std::size_t i = 0; i < attached_.size(); ++i) {
    const AttachedDatabaseSlot& slot = *attached_[i];
    if (loaded_attached_cookies_[i].first != slot.database_index) {
      return true;
    }
    if (slot.pager->in_read_transaction()) {
      const std::uint32_t cookie =
          slot.pager->header() != nullptr ? slot.pager->header()->schema_cookie() : 0U;
      if (loaded_attached_cookies_[i].second != cookie) {
        return true;
      }
    }
  }
  return false;
}

void AttachedDatabaseManager::RecordLoadedCatalogCookies() {
  loaded_has_temp_ = temp_db_ != nullptr;
  loaded_temp_cookie_ = (temp_db_ != nullptr && temp_db_->pager->header() != nullptr)
                            ? temp_db_->pager->header()->schema_cookie()
                            : 0U;
  loaded_attached_cookies_.clear();
  loaded_attached_cookies_.reserve(attached_.size());
  for (const auto& slot : attached_) {
    const std::uint32_t cookie =
        slot->pager->header() != nullptr ? slot->pager->header()->schema_cookie() : 0U;
    loaded_attached_cookies_.emplace_back(slot->database_index, cookie);
  }
}

void AttachedDatabaseManager::SetInterruptFlag(const std::atomic<bool>* interrupt_flag) noexcept {
  if (temp_db_ != nullptr && temp_db_->coordinator.valid()) {
    temp_db_->coordinator.SetInterruptFlag(interrupt_flag);
  }
  for (auto& slot : attached_) {
    if (slot->coordinator.valid()) {
      slot->coordinator.SetInterruptFlag(interrupt_flag);
    }
  }
}

void AttachedDatabaseManager::RollbackAllOnClose() noexcept {
  if (temp_db_ != nullptr && temp_db_->coordinator.valid() &&
      (!temp_db_->coordinator.autocommit() ||
       temp_db_->coordinator.active_write_statement_count() > 0U)) {
    try {
      [[maybe_unused]] const Status rb = temp_db_->coordinator.Rollback();
    } catch (const std::bad_alloc&) {
      return;
    } catch (const std::length_error&) {
      return;
    }
  }
  for (auto& slot : attached_) {
    if (slot->coordinator.valid() && (!slot->coordinator.autocommit() ||
                                      slot->coordinator.active_write_statement_count() > 0U)) {
      try {
        [[maybe_unused]] const Status rb = slot->coordinator.Rollback();
      } catch (const std::bad_alloc&) {
        return;
      } catch (const std::length_error&) {
        return;
      }
    }
  }
}

}  // namespace modern_sqlite::session_detail
