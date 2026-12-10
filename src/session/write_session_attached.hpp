#ifndef MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ATTACHED_HPP_
#define MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ATTACHED_HPP_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/text/text.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"

namespace modern_sqlite::session_detail {

struct AttachDetachCommand {
  bool is_attach = true;
  std::optional<std::string> literal_path{};
  std::string schema_name{};
};

struct AttachedDatabaseSlot {
  std::uint16_t database_index = kMainDatabaseIndex;
  std::string schema_name{};
  std::string file_path{};
  std::unique_ptr<Vfs> vfs;
  BtreeDatabase* database = nullptr;
  Pager* pager = nullptr;
  TransactionCoordinator coordinator;
  std::int64_t configured_cache_size = -2000;
  bool read_only = false;
  bool in_memory = false;

  AttachedDatabaseSlot(std::uint16_t idx, std::string sname, std::string path,
                       std::unique_ptr<Vfs> owned_vfs, BtreeDatabase& db,
                       TransactionCoordinator coord, bool is_read_only, bool is_in_memory) noexcept
      : database_index(idx),
        schema_name(std::move(sname)),
        file_path(std::move(path)),
        vfs(std::move(owned_vfs)),
        database(&db),
        pager(&db.pager()),
        coordinator(std::move(coord)),
        read_only(is_read_only),
        in_memory(is_in_memory) {}

  ~AttachedDatabaseSlot();
  AttachedDatabaseSlot(const AttachedDatabaseSlot&) = delete;
  AttachedDatabaseSlot& operator=(const AttachedDatabaseSlot&) = delete;
  AttachedDatabaseSlot(AttachedDatabaseSlot&&) = delete;
  AttachedDatabaseSlot& operator=(AttachedDatabaseSlot&&) = delete;
};

struct ExtraStatementGroup {
  std::vector<std::pair<std::uint16_t, TransactionStatement>> statements{};
  std::vector<VmAttachedDatabase> vm_views{};

  [[nodiscard]] bool empty() const noexcept { return statements.empty(); }
  [[nodiscard]] std::size_t ActiveWriteStatementCount() const noexcept {
    std::size_t count = 0U;
    for (const auto& [db_idx, stmt] : statements) {
      if (stmt.valid() && stmt.access() == StatementAccess::Write) {
        ++count;
      }
    }
    return count;
  }
  [[nodiscard]] bool AllValid() const noexcept;
  [[nodiscard]] TransactionWriter* WriterFor(std::uint16_t database_index) noexcept;
  [[nodiscard]] Status ReleaseStatementSavepoints();
  [[nodiscard]] Status Succeed();
  [[nodiscard]] Status Rollback(ErrorCode reason,
                                std::optional<StatementRollbackMode> mode_override = std::nullopt);
  void Discard() noexcept;
};

class AttachedDatabaseManager final {
 public:
  AttachedDatabaseManager() = default;
  ~AttachedDatabaseManager() = default;
  AttachedDatabaseManager(const AttachedDatabaseManager&) = delete;
  AttachedDatabaseManager& operator=(const AttachedDatabaseManager&) = delete;

  [[nodiscard]] bool empty() const noexcept { return temp_db_ == nullptr && attached_.empty(); }
  [[nodiscard]] std::size_t attached_count() const noexcept { return attached_.size(); }
  [[nodiscard]] std::optional<std::string_view> AttachedSchemaNameAt(
      std::size_t index) const noexcept {
    return index < attached_.size() ? std::optional<std::string_view>{attached_[index]->schema_name}
                                    : std::nullopt;
  }
  [[nodiscard]] bool has_temp_database() const noexcept { return temp_db_ != nullptr; }
  [[nodiscard]] BtreeDatabase* temp_database() const noexcept {
    return temp_db_ != nullptr ? temp_db_->database : nullptr;
  }
  [[nodiscard]] AttachedDatabaseSlot* FindSlot(std::uint16_t database_index) noexcept;
  [[nodiscard]] const AttachedDatabaseSlot* FindSlot(std::uint16_t database_index) const noexcept;
  [[nodiscard]] AttachedDatabaseSlot* FindBySchemaName(std::string_view schema_name) noexcept;
  [[nodiscard]] const AttachedDatabaseSlot* FindBySchemaName(
      std::string_view schema_name) const noexcept;

  [[nodiscard]] Status EnsureTempDatabase(bool in_explicit_tx,
                                          std::span<const std::string> active_savepoints,
                                          const std::atomic<bool>* interrupt_flag);

  [[nodiscard]] Status Attach(std::string_view file_path, std::string_view schema_name,
                              const std::atomic<bool>* interrupt_flag);
  [[nodiscard]] Status Detach(std::string_view schema_name);

  void FillCatalogSources(std::vector<AttachedCatalogDatabase>& out) const;
  void FillDatabaseListRows(std::vector<std::vector<SqlValue>>& rows,
                            bool temp_schema_active) const;

  [[nodiscard]] Status BeginTransaction(TransactionMode mode);
  [[nodiscard]] Status CommitTransaction();
  [[nodiscard]] Status RollbackTransaction();
  [[nodiscard]] Status Savepoint(Utf8View name);
  [[nodiscard]] Status Release(Utf8View name);
  [[nodiscard]] Status RollbackTo(Utf8View name);

  [[nodiscard]] Status BeginExtraStatements(std::optional<std::uint16_t> write_db_index,
                                            bool uses_statement_journal,
                                            StatementRollbackMode rollback_mode,
                                            ExtraStatementGroup& out,
                                            bool write_all_writable = false);

  [[nodiscard]] Status BeginMissingReadStatements(ExtraStatementGroup& out);

  void FillActiveVmViews(std::vector<VmAttachedDatabase>& out) const {
    if (temp_db_ != nullptr && temp_db_->database != nullptr) {
      out.push_back(VmAttachedDatabase{
          .database_index = temp_db_->database_index,
          .database = temp_db_->database,
          .pager = temp_db_->pager,
          .writer = nullptr,
      });
    }
    for (const auto& slot : attached_) {
      if (slot != nullptr && slot->database != nullptr) {
        out.push_back(VmAttachedDatabase{
            .database_index = slot->database_index,
            .database = slot->database,
            .pager = slot->pager,
            .writer = nullptr,
        });
      }
    }
  }

  [[nodiscard]] bool HasAnyActiveStatement() const noexcept;
  [[nodiscard]] bool HasAnyActiveWriteStatement() const noexcept;
  [[nodiscard]] bool HasAnyTransactionOrActiveWrite() const noexcept;
  [[nodiscard]] std::size_t TotalActiveStatementCount() const noexcept;
  [[nodiscard]] std::size_t TotalActiveWriteStatementCount() const noexcept;

  [[nodiscard]] Status BeginPrepareReads();
  [[nodiscard]] Status FinishPrepareReads();
  [[nodiscard]] bool NeedsCatalogReload() const noexcept;
  void RecordLoadedCatalogCookies();

  void SetInterruptFlag(const std::atomic<bool>* interrupt_flag) noexcept;
  void RollbackAllOnClose() noexcept;

 private:
  std::unique_ptr<AttachedDatabaseSlot> temp_db_;
  std::vector<std::unique_ptr<AttachedDatabaseSlot>> attached_;
  std::vector<Pager*> owned_prepare_reads_;
  bool loaded_has_temp_ = false;
  std::uint32_t loaded_temp_cookie_ = 0U;
  std::vector<std::pair<std::uint16_t, std::uint32_t>> loaded_attached_cookies_;
  std::uint16_t next_attached_index_ = 2U;
};

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_WRITE_SESSION_ATTACHED_HPP_
