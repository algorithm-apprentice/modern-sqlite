#include "write_session_vacuum.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/catalog/catalog_loader.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail {
namespace {

constexpr std::string_view kStagingFilename = "vacuum_stage.db";

[[nodiscard]] Error VacuumError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

[[nodiscard]] Status CheckInterrupted(const std::atomic<bool>* interrupted) {
  if (interrupted != nullptr && interrupted->load(std::memory_order_acquire)) {
    return std::unexpected(VacuumError(ErrorCode::Interrupted, "VACUUM was interrupted"));
  }
  return {};
}

[[nodiscard]] std::string QuoteSqlIdent(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 2U);
  out.push_back('"');
  for (const char ch : name) {
    if (ch == '"') {
      out.push_back('"');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

[[nodiscard]] bool IsSqliteStatTableName(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "sqlite_stat1") || CatalogNamesEqual(name, "sqlite_stat2") ||
         CatalogNamesEqual(name, "sqlite_stat3") || CatalogNamesEqual(name, "sqlite_stat4");
}

// Forwarding VFS wrapper that keeps the underlying MemoryVfs alive after the staging WriteSession
// closes, allowing in-place VACUUM to read back the committed compacted image strictly in RAM.
class RetainedMemoryVfs final : public Vfs {
 public:
  explicit RetainedMemoryVfs(std::shared_ptr<MemoryVfs> inner) noexcept
      : inner_(std::move(inner)) {}

 protected:
  [[nodiscard]] Result<OpenedFile> DoOpen(std::optional<std::string_view> path,
                                          FileOpenOptions options) override {
    return inner_->Open(path, options);
  }
  [[nodiscard]] Status DoDelete(std::string_view path, DirectorySync directory_sync) override {
    return inner_->Delete(path, directory_sync);
  }
  [[nodiscard]] Result<bool> DoAccess(std::string_view path, FileAccessQuery query) override {
    return inner_->Access(path, query);
  }
  [[nodiscard]] Result<std::string> DoFullPath(std::string_view path) override {
    return inner_->FullPath(path);
  }
  [[nodiscard]] Result<ByteCount> DoRandomBytes(MutableByteView output) override {
    if (auto st = inner_->RandomBytes(output); !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    return ByteCount{output.size()};
  }
  [[nodiscard]] Result<std::chrono::microseconds> DoSleepFor(
      std::chrono::microseconds duration) override {
    return inner_->SleepFor(duration);
  }
  [[nodiscard]] Result<WallClockTime> DoCurrentTime() override { return inner_->CurrentTime(); }
  [[nodiscard]] ByteCount DoMaximumPathLength() const noexcept override {
    return inner_->MaximumPathLength();
  }

 private:
  std::shared_ptr<MemoryVfs> inner_;
};

[[nodiscard]] Status ExecTargetSql(WriteSession& target, std::string_view sql) {
  auto prepared = target.Prepare(Utf8View{sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return {};
  }
  while (true) {
    auto step = prepared->statement->Step();
    if (!step.has_value()) {
      [[maybe_unused]] const Status fin = prepared->statement->Finalize();
      return std::unexpected(std::move(step.error()));
    }
    if (*step == WriteStep::Done) {
      break;
    }
  }
  return prepared->statement->Finalize();
}

[[nodiscard]] std::filesystem::path Utf8ToFsPath(std::string_view utf8) {
  std::u8string u8;
  u8.reserve(utf8.size());
  for (const char ch : utf8) {
    u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  return std::filesystem::path{u8};
}

[[nodiscard]] Result<bool> TargetTableExists(WriteSession& target, std::string_view table_name) {
  auto prepared = target.Prepare(
      Utf8View{"SELECT 1 FROM sqlite_schema WHERE type = 'table' AND lower(name) = lower(?1);"});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return false;
  }
  WriteStatement stmt = std::move(*prepared->statement);
  const SqlValue val = SqlValue::Text(std::string{table_name});
  if (auto bound = stmt.Bind(1U, val); !bound.has_value()) {
    [[maybe_unused]] const Status fin = stmt.Finalize();
    return std::unexpected(std::move(bound.error()));
  }
  auto step = stmt.Step();
  const bool found = step.has_value() && *step == WriteStep::Row;
  [[maybe_unused]] const Status fin = stmt.Finalize();
  if (!step.has_value()) {
    return std::unexpected(std::move(step.error()));
  }
  return found;
}

struct CapturedSchemaEntry {
  std::string type{};
  std::string name{};
  std::string sql{};
};

struct CapturedSourceSnapshot {
  std::uint32_t page_size = 4096U;
  std::uint32_t user_version = 0U;
  std::uint32_t application_id = 0U;
  std::uint32_t schema_format = 4U;
  std::vector<CapturedSchemaEntry> vtab_ddls{};
  std::vector<CapturedSchemaEntry> table_ddls{};
  std::vector<CapturedSchemaEntry> stat_ddls{};
  std::vector<CapturedSchemaEntry> index_ddls{};
  std::vector<CapturedSchemaEntry> view_ddls{};
  std::vector<CapturedSchemaEntry> trigger_ddls{};
  bool has_sqlite_sequence = false;
  CatalogSnapshotPtr catalog{};
};

[[nodiscard]] Result<RecordCodecOptions> RecordOptionsForFormat(std::uint32_t schema_format) {
  auto normalized = NormalizeSchemaFormat(schema_format);
  if (!normalized.has_value()) {
    return std::unexpected(std::move(normalized.error()));
  }
  RecordCodecOptions opts;
  opts.schema_format = static_cast<RecordSchemaFormat>(*normalized);
  return opts;
}

[[nodiscard]] Status CopyTableRows(BtreeDatabase& source_db, const CatalogSnapshot& catalog,
                                   TableId table_id, const RecordCodecOptions& record_options,
                                   WriteSession& target_session,
                                   const std::atomic<bool>* interrupted) {
  const CatalogTable& table = catalog.table(table_id);
  if (table.root_page.value < 2U) {
    return {};
  }

  std::vector<std::size_t> copy_col_indices;
  std::vector<std::size_t> stored_slot_for_col(table.columns.size(), 0U);
  std::size_t stored_cursor = 0U;
  for (std::size_t i = 0U; i < table.columns.size(); ++i) {
    const CatalogColumn& col = table.columns[i];
    if (!col.is_virtual()) {
      stored_slot_for_col[i] = stored_cursor++;
    }
    if (!col.is_generated()) {
      copy_col_indices.push_back(i);
    }
  }
  if (copy_col_indices.empty()) {
    return {};
  }

  std::string insert_sql = "INSERT INTO " + QuoteSqlIdent(table.name) + "(";
  for (std::size_t i = 0U; i < copy_col_indices.size(); ++i) {
    if (i > 0U) {
      insert_sql.append(", ");
    }
    insert_sql.append(QuoteSqlIdent(table.columns[copy_col_indices[i]].name));
  }
  insert_sql.append(") VALUES (");
  for (std::size_t i = 0U; i < copy_col_indices.size(); ++i) {
    if (i > 0U) {
      insert_sql.append(", ");
    }
    insert_sql.push_back('?');
  }
  insert_sql.push_back(')');

  auto prepared = target_session.Prepare(Utf8View{insert_sql});
  if (!prepared.has_value()) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (!prepared->statement.has_value()) {
    return std::unexpected(VacuumError(ErrorCode::Internal, "VACUUM INSERT preparation failed"));
  }
  WriteStatement insert_stmt = std::move(*prepared->statement);

  if (table.without_rowid) {
    const auto pk_id = catalog.primary_key_index(table_id);
    if (!pk_id.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(
          VacuumError(ErrorCode::Corruption, "WITHOUT ROWID table missing primary key index"));
    }
    const CatalogIndex& pk_idx = catalog.index(*pk_id);
    auto cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, nullptr);
    if (!cmp.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(cmp.error()));
    }
    auto cursor =
        IndexBtreeCursor::Open(source_db, PageNumber{pk_idx.root_page.value}, std::move(*cmp));
    if (!cursor.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(cursor.error()));
    }
    auto positioned = cursor->First();
    if (!positioned.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(positioned.error()));
    }
    while (*positioned) {
      if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return ok;
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return std::unexpected(std::move(payload.error()));
      }
      auto vals = DecodeWithoutRowIdPkRecord(table, pk_idx, payload->view(), record_options);
      if (!vals.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return std::unexpected(std::move(vals.error()));
      }
      for (std::size_t p = 0U; p < copy_col_indices.size(); ++p) {
        const std::size_t col_idx = copy_col_indices[p];
        if (auto bound = insert_stmt.Bind(p + 1U, (*vals)[col_idx]); !bound.has_value()) {
          [[maybe_unused]] const Status fin = insert_stmt.Finalize();
          return bound;
        }
      }
      auto stepped = insert_stmt.Step();
      if (!stepped.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return std::unexpected(std::move(stepped.error()));
      }
      if (auto rst = insert_stmt.Reset(); !rst.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return rst;
      }
      positioned = cursor->Next();
      if (!positioned.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return std::unexpected(std::move(positioned.error()));
      }
    }
    return insert_stmt.Finalize();
  }

  auto cursor = TableBtreeCursor::Open(source_db, PageNumber{table.root_page.value});
  if (!cursor.has_value()) {
    [[maybe_unused]] const Status fin = insert_stmt.Finalize();
    return std::unexpected(std::move(cursor.error()));
  }
  auto positioned = cursor->First();
  if (!positioned.has_value()) {
    [[maybe_unused]] const Status fin = insert_stmt.Finalize();
    return std::unexpected(std::move(positioned.error()));
  }
  const SqlValue null_value{};
  while (*positioned) {
    if (auto ok = CheckInterrupted(interrupted); !ok.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return ok;
    }
    auto rid = cursor->rowid();
    if (!rid.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(rid.error()));
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(payload.error()));
    }
    auto decoded = DecodeRecord(payload->view(), record_options);
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(decoded.error()));
    }

    for (std::size_t p = 0U; p < copy_col_indices.size(); ++p) {
      const std::size_t col_idx = copy_col_indices[p];
      const CatalogColumn& col = table.columns[col_idx];
      Status bound{};
      if (table.rowid_alias.has_value() && table.rowid_alias->value == col_idx) {
        bound = insert_stmt.BindInt64(p + 1U, *rid);
      } else {
        const std::size_t slot = stored_slot_for_col[col_idx];
        if (slot < decoded->size()) {
          bound = insert_stmt.Bind(p + 1U, (*decoded)[slot]);
        } else if (col.missing_record_value != nullptr) {
          bound = insert_stmt.Bind(p + 1U, *col.missing_record_value);
        } else {
          bound = insert_stmt.Bind(p + 1U, null_value);
        }
      }
      if (!bound.has_value()) {
        [[maybe_unused]] const Status fin = insert_stmt.Finalize();
        return bound;
      }
    }
    auto stepped = insert_stmt.Step();
    if (!stepped.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(stepped.error()));
    }
    if (auto rst = insert_stmt.Reset(); !rst.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return rst;
    }
    positioned = cursor->Next();
    if (!positioned.has_value()) {
      [[maybe_unused]] const Status fin = insert_stmt.Finalize();
      return std::unexpected(std::move(positioned.error()));
    }
  }
  return insert_stmt.Finalize();
}

// RAII guard ensuring an active TransactionStatement is always rolled back if an exception
// (such as std::bad_alloc or std::length_error) unwinds out of VACUUM before explicit completion.
class StatementRollbackGuard final {
 public:
  explicit StatementRollbackGuard(std::optional<TransactionStatement>& stmt) noexcept
      : stmt_(&stmt) {}
  StatementRollbackGuard(const StatementRollbackGuard&) = delete;
  StatementRollbackGuard& operator=(const StatementRollbackGuard&) = delete;
  ~StatementRollbackGuard() noexcept {
    if (stmt_ != nullptr && stmt_->has_value() && (*stmt_)->valid()) {
      try {
        [[maybe_unused]] const Status rb = (*stmt_)->Rollback(ErrorCode::OutOfMemory);
      } catch (...) {
        // Best-effort rollback during exception unwinding; disarm guard so destruction is noexcept.
        Disarm();
      }
    }
  }
  void Disarm() noexcept { stmt_ = nullptr; }

 private:
  std::optional<TransactionStatement>* stmt_ = nullptr;
};

[[nodiscard]] Status PopulateVacuumTarget(const VacuumExecutionContext& ctx,
                                          WriteSession& target_session, bool source_already_locked,
                                          std::size_t* out_page_size = nullptr) try {
  CapturedSourceSnapshot snap{};
  if (ctx.source_pager != nullptr) {
    snap.page_size = static_cast<std::uint32_t>(ctx.source_pager->page_size().value());
  }

  // Open a consistent read snapshot on the source database if the caller has not already acquired
  // an exclusive write transaction (in-place VACUUM holds a single write transaction across copy
  // and page replacement to prevent losing concurrent commits).
  std::optional<TransactionStatement> read_stmt;
  StatementRollbackGuard read_rollback_guard{read_stmt};
  if (!source_already_locked && ctx.source_coordinator != nullptr) {
    auto begun = ctx.source_coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    read_stmt.emplace(std::move(*begun));
  }

  const auto cleanup_read = [&](Status result) -> Status {
    read_rollback_guard.Disarm();
    if (read_stmt.has_value() && read_stmt->valid()) {
      if (result.has_value()) {
        return read_stmt->Succeed();
      }
      [[maybe_unused]] const Status rb = read_stmt->Rollback(result.error().code());
    }
    return result;
  };

  const AutoVacuumMode target_auto_vacuum =
      ctx.source_coordinator != nullptr
          ? ctx.source_coordinator->pending_auto_vacuum_mode().value_or(
                ctx.source_coordinator->effective_auto_vacuum_mode())
          : AutoVacuumMode::None;

  if (ctx.source_pager != nullptr && ctx.source_database != nullptr &&
      ctx.source_pager->page_count() > 0U) {
    if (const DatabaseHeader* const hdr = ctx.source_pager->header(); hdr != nullptr) {
      snap.page_size = static_cast<std::uint32_t>(hdr->page_size().value());
      snap.user_version = hdr->user_version();
      snap.application_id = hdr->application_id();
      snap.schema_format = hdr->schema_format();
    }
    auto rec_opts = RecordOptionsForFormat(snap.schema_format);
    if (!rec_opts.has_value()) {
      return cleanup_read(std::unexpected(std::move(rec_opts.error())));
    }
    auto loaded = LoadCatalog(*ctx.source_database);
    if (!loaded.has_value()) {
      return cleanup_read(std::unexpected(std::move(loaded.error())));
    }
    snap.catalog = std::move(*loaded);

    auto schema_cursor = TableBtreeCursor::Open(*ctx.source_database, PageNumber{1U});
    if (!schema_cursor.has_value()) {
      return cleanup_read(std::unexpected(std::move(schema_cursor.error())));
    }
    auto pos = schema_cursor->First();
    if (!pos.has_value()) {
      return cleanup_read(std::unexpected(std::move(pos.error())));
    }
    while (*pos) {
      if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
        return cleanup_read(std::move(ok));
      }
      auto payload = schema_cursor->CopyPayload();
      if (!payload.has_value()) {
        return cleanup_read(std::unexpected(std::move(payload.error())));
      }
      auto decoded = DecodeRecord(payload->view(), *rec_opts);
      if (!decoded.has_value()) {
        return cleanup_read(std::unexpected(std::move(decoded.error())));
      }
      if (decoded->size() >= 5U) {
        const auto row_type = (*decoded)[0].text_value();
        const auto row_name = (*decoded)[1].text_value();
        const auto row_sql = (*decoded)[4].text_value();
        if (row_type.has_value() && row_name.has_value()) {
          const std::string_view type_sv = row_type->bytes();
          const std::string_view name_sv = row_name->bytes();
          if (CatalogNamesEqual(type_sv, "table") &&
              CatalogNamesEqual(name_sv, "sqlite_sequence")) {
            snap.has_sqlite_sequence = true;
          } else if (row_sql.has_value() && !row_sql->bytes().empty()) {
            CapturedSchemaEntry entry{
                .type = std::string{type_sv},
                .name = std::string{name_sv},
                .sql = std::string{row_sql->bytes()},
            };
            if (CatalogNamesEqual(type_sv, "table")) {
              if (IsSqliteStatTableName(name_sv)) {
                snap.stat_ddls.push_back(std::move(entry));
              } else if (snap.catalog != nullptr &&
                         snap.catalog->FindVirtualTable(name_sv).has_value()) {
                snap.vtab_ddls.push_back(std::move(entry));
              } else {
                snap.table_ddls.push_back(std::move(entry));
              }
            } else if (CatalogNamesEqual(type_sv, "index")) {
              snap.index_ddls.push_back(std::move(entry));
            } else if (CatalogNamesEqual(type_sv, "view")) {
              snap.view_ddls.push_back(std::move(entry));
            } else if (CatalogNamesEqual(type_sv, "trigger")) {
              snap.trigger_ddls.push_back(std::move(entry));
            }
          }
        }
      }
      pos = schema_cursor->Next();
      if (!pos.has_value()) {
        return cleanup_read(std::unexpected(std::move(pos.error())));
      }
    }
  }

  if (out_page_size != nullptr) {
    *out_page_size = snap.page_size;
  }

  // Configure page size & auto_vacuum mode on empty target before creating any tables.
  if (auto st =
          ExecTargetSql(target_session, "PRAGMA page_size = " + std::to_string(snap.page_size));
      !st.has_value()) {
    return cleanup_read(std::move(st));
  }
  if (auto st =
          ExecTargetSql(target_session, "PRAGMA auto_vacuum = " +
                                            std::to_string(static_cast<int>(target_auto_vacuum)));
      !st.has_value()) {
    return cleanup_read(std::move(st));
  }
  if (auto st = ExecTargetSql(target_session, "PRAGMA foreign_keys = OFF"); !st.has_value()) {
    return cleanup_read(std::move(st));
  }
  if (auto st = ExecTargetSql(target_session, "BEGIN"); !st.has_value()) {
    return cleanup_read(std::move(st));
  }

  const auto abort_target = [&](Status err) -> Status {
    [[maybe_unused]] const Status rb = ExecTargetSql(target_session, "ROLLBACK");
    return cleanup_read(std::move(err));
  };

  // 1a. Recreate virtual tables first (this also creates their shadow tables such as FTS5
  //     <name>_content so Step 1b will not collide when recreating regular tables).
  for (const CapturedSchemaEntry& entry : snap.vtab_ddls) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return abort_target(std::move(ok));
    }
    if (auto st = ExecTargetSql(target_session, entry.sql); !st.has_value()) {
      return abort_target(std::move(st));
    }
  }

  // 1b. Create all user tables (skipping shadow tables already created by virtual tables in 1a).
  std::vector<std::string> precreated_shadow_tables;
  for (const CapturedSchemaEntry& entry : snap.table_ddls) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return abort_target(std::move(ok));
    }
    if (!snap.vtab_ddls.empty()) {
      auto exists = TargetTableExists(target_session, entry.name);
      if (!exists.has_value()) {
        return abort_target(std::unexpected(std::move(exists.error())));
      }
      if (*exists) {
        precreated_shadow_tables.push_back(entry.name);
        continue;
      }
    }
    if (auto st = ExecTargetSql(target_session, entry.sql); !st.has_value()) {
      return abort_target(std::move(st));
    }
  }

  // 2. Copy all rows from user tables and virtual-table shadow tables (before indexes/triggers).
  if (snap.catalog != nullptr && ctx.source_database != nullptr) {
    auto rec_opts = RecordOptionsForFormat(snap.schema_format);
    if (!rec_opts.has_value()) {
      return abort_target(std::unexpected(std::move(rec_opts.error())));
    }
    for (const CapturedSchemaEntry& entry : snap.table_ddls) {
      const auto tid = snap.catalog->FindTable(entry.name, kMainDatabaseIndex);
      if (!tid.has_value()) {
        continue;
      }
      const bool was_precreated = std::ranges::any_of(
          precreated_shadow_tables,
          [&](const std::string& pre) { return CatalogNamesEqual(pre, entry.name); });
      if (was_precreated) {
        if (auto del = ExecTargetSql(target_session, "DELETE FROM " + QuoteSqlIdent(entry.name));
            !del.has_value()) {
          return abort_target(std::move(del));
        }
      }
      if (auto st = CopyTableRows(*ctx.source_database, *snap.catalog, *tid, *rec_opts,
                                  target_session, ctx.interrupted);
          !st.has_value()) {
        return abort_target(std::move(st));
      }
    }

    // 3. Preserve sqlite_sequence exact values if an active AUTOINCREMENT table created it.
    if (snap.has_sqlite_sequence) {
      auto seq_exists = TargetTableExists(target_session, "sqlite_sequence");
      if (!seq_exists.has_value()) {
        return abort_target(std::unexpected(std::move(seq_exists.error())));
      }
      if (*seq_exists) {
        if (const auto seq_tid = snap.catalog->FindTable("sqlite_sequence", kMainDatabaseIndex);
            seq_tid.has_value()) {
          if (auto del = ExecTargetSql(target_session, "DELETE FROM sqlite_sequence");
              !del.has_value()) {
            return abort_target(std::move(del));
          }
          if (auto st = CopyTableRows(*ctx.source_database, *snap.catalog, *seq_tid, *rec_opts,
                                      target_session, ctx.interrupted);
              !st.has_value()) {
            return abort_target(std::move(st));
          }
        }
      }
    }
  }

  // 4. Rebuild explicit secondary indexes (uses bottom-up bulk index builder).
  for (const CapturedSchemaEntry& entry : snap.index_ddls) {
    if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
      return abort_target(std::move(ok));
    }
    if (auto st = ExecTargetSql(target_session, entry.sql); !st.has_value()) {
      return abort_target(std::move(st));
    }
  }

  // 5. Recreate views and triggers.
  for (const CapturedSchemaEntry& entry : snap.view_ddls) {
    if (auto st = ExecTargetSql(target_session, entry.sql); !st.has_value()) {
      return abort_target(std::move(st));
    }
  }
  for (const CapturedSchemaEntry& entry : snap.trigger_ddls) {
    if (auto st = ExecTargetSql(target_session, entry.sql); !st.has_value()) {
      return abort_target(std::move(st));
    }
  }

  // 6. Recreate and copy sqlite_stat1 if present (ANALYZE initializes the reserved table).
  if (snap.catalog != nullptr && ctx.source_database != nullptr && !snap.stat_ddls.empty()) {
    auto rec_opts = RecordOptionsForFormat(snap.schema_format);
    if (!rec_opts.has_value()) {
      return abort_target(std::unexpected(std::move(rec_opts.error())));
    }
    if (const auto tid = snap.catalog->FindTable("sqlite_stat1", kMainDatabaseIndex);
        tid.has_value()) {
      if (auto st = ExecTargetSql(target_session, "ANALYZE"); !st.has_value()) {
        return abort_target(std::move(st));
      }
      if (auto del = ExecTargetSql(target_session, "DELETE FROM sqlite_stat1"); !del.has_value()) {
        return abort_target(std::move(del));
      }
      if (auto st = CopyTableRows(*ctx.source_database, *snap.catalog, *tid, *rec_opts,
                                  target_session, ctx.interrupted);
          !st.has_value()) {
        return abort_target(std::move(st));
      }
    }
  }

  // 7. Preserve header metadata (and ensure page 1 is initialized even for an empty DB).
  if (auto st = ExecTargetSql(target_session,
                              "PRAGMA user_version = " + std::to_string(snap.user_version));
      !st.has_value()) {
    return abort_target(std::move(st));
  }
  if (snap.application_id != 0U) {
    if (auto st = ExecTargetSql(target_session,
                                "PRAGMA application_id = " + std::to_string(snap.application_id));
        !st.has_value()) {
      return abort_target(std::move(st));
    }
  }

  if (auto committed = ExecTargetSql(target_session, "COMMIT"); !committed.has_value()) {
    return abort_target(std::move(committed));
  }
  return cleanup_read({});
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

}  // namespace

Status ExecuteVacuum(const VacuumExecutionContext& ctx, bool has_into,
                     std::string_view into_path) try {
  if (auto ok = CheckInterrupted(ctx.interrupted); !ok.has_value()) {
    return ok;
  }

  if (has_into) {
    const bool memory_target = into_path.empty() || into_path == ":memory:";
    std::filesystem::path target_fs_path;
    bool existed_before = false;
    if (!memory_target) {
      target_fs_path = Utf8ToFsPath(into_path);
      std::error_code ec;
      existed_before = std::filesystem::exists(target_fs_path, ec);
      if (!ec && existed_before) {
        if (std::filesystem::is_directory(target_fs_path, ec)) {
          return std::unexpected(
              VacuumError(ErrorCode::CannotOpen, "VACUUM INTO target is a directory"));
        }
        const auto sz = std::filesystem::file_size(target_fs_path, ec);
        if (!ec && sz > 0U) {
          return std::unexpected(VacuumError(ErrorCode::Generic, "output file already exists"));
        }
      }
    }
    Status populated;
    try {
      auto opened = WriteSession::Open(memory_target ? std::string_view{":memory:"} : into_path,
                                       WriteSessionOptions{.create_if_missing = true});
      if (!opened.has_value()) {
        populated = std::unexpected(std::move(opened.error()));
      } else {
        populated = PopulateVacuumTarget(ctx, *opened, false);
      }
    } catch (const std::bad_alloc&) {
      populated = std::unexpected(Error::OutOfMemory());
    } catch (const std::length_error&) {
      populated = std::unexpected(Error::OutOfMemory());
    }
    if (!populated.has_value()) {
      if (!memory_target && !existed_before) {
        std::error_code ec;
        std::filesystem::remove(target_fs_path, ec);
      }
      return populated;
    }
    return {};
  }

  // In-place VACUUM: hold a single write transaction across snapshot copy AND page replacement
  // so no concurrent transaction can commit in between and be silently overwritten.
  if (ctx.source_read_only) {
    return std::unexpected(
        VacuumError(ErrorCode::ReadOnly, "attempt to write a readonly database"));
  }
  if (ctx.source_database == nullptr || ctx.source_pager == nullptr ||
      ctx.source_coordinator == nullptr) {
    return {};
  }

  std::optional<TransactionStatement> write_tx_opt;
  StatementRollbackGuard write_rollback_guard{write_tx_opt};
  {
    auto begun = ctx.source_coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Write,
        .rollback = StatementRollbackMode::TransactionScope,
        .uses_statement_journal = false,
        .read_only = false,
    });
    if (!begun.has_value()) {
      return std::unexpected(std::move(begun.error()));
    }
    write_tx_opt.emplace(std::move(*begun));
  }
  TransactionStatement& write_tx = *write_tx_opt;
  const auto fail_write = [&](Status err) -> Status {
    write_rollback_guard.Disarm();
    [[maybe_unused]] const Status rb = write_tx.Rollback(err.error().code());
    return err;
  };
  TransactionWriter* const writer = write_tx.writer();
  if (writer == nullptr) {
    return fail_write(
        std::unexpected(VacuumError(ErrorCode::Internal, "VACUUM requires a transaction writer")));
  }

  std::size_t page_size = ctx.source_pager->page_size().value();
  const auto mem_vfs = std::make_shared<MemoryVfs>();
  {
    auto staging_vfs = std::make_unique<RetainedMemoryVfs>(mem_vfs);
    auto opened = WriteSession::Open(std::move(staging_vfs), kStagingFilename,
                                     WriteSessionOptions{.create_if_missing = true});
    if (!opened.has_value()) {
      return fail_write(std::unexpected(std::move(opened.error())));
    }
    if (auto populated = PopulateVacuumTarget(ctx, *opened, true, &page_size);
        !populated.has_value()) {
      return fail_write(std::move(populated));
    }
  }

  // Read the committed compacted database image back out of MemoryVfs.
  auto opened_file = mem_vfs->Open(kStagingFilename, FileOpenOptions{
                                                         .kind = FileKind::MainDatabase,
                                                         .access = FileAccessMode::ReadOnly,
                                                         .create = false,
                                                         .exclusive_create = false,
                                                         .delete_on_close = false,
                                                     });
  if (!opened_file.has_value()) {
    return fail_write(std::unexpected(std::move(opened_file.error())));
  }
  auto file_size = opened_file->file->Size();
  if (!file_size.has_value()) {
    return fail_write(std::unexpected(std::move(file_size.error())));
  }
  const std::size_t total_bytes = file_size->value();
  if (total_bytes == 0U || page_size == 0U || (total_bytes % page_size) != 0U) {
    return fail_write(std::unexpected(
        VacuumError(ErrorCode::Internal, "VACUUM produced an invalid compacted database image")));
  }
  ByteBuffer image{ByteCount{total_bytes}};
  auto read_st = opened_file->file->ReadAt(image.mutable_view(), FileOffset{0U});
  if (!read_st.has_value()) {
    return fail_write(std::unexpected(std::move(read_st.error())));
  }
  if (read_st->bytes_read().value() != total_bytes) {
    return fail_write(
        std::unexpected(VacuumError(ErrorCode::Io, "short read reading VACUUM staging image")));
  }

  const std::size_t num_pages = total_bytes / page_size;
  std::vector<ByteView> page_views;
  page_views.reserve(num_pages);
  for (std::size_t i = 0U; i < num_pages; ++i) {
    page_views.push_back(image.view().subspan(i * page_size, page_size));
  }

  if (auto replaced = writer->ReplaceDatabasePages(page_views); !replaced.has_value()) {
    return fail_write(std::move(replaced));
  }
  write_rollback_guard.Disarm();
  return write_tx.Succeed();
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
} catch (const std::length_error&) {
  return std::unexpected(Error::OutOfMemory());
}

}  // namespace modern_sqlite::session_detail
