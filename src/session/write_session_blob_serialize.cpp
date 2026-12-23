#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/platform/vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "modern_sqlite/text/text.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "session_registrations.hpp"
#include "write_session_ext.hpp"
#include "write_session_state.hpp"

namespace modern_sqlite {
namespace {

[[nodiscard]] bool ColumnIsIndexed(const CatalogSnapshot& catalog, TableId table_id,
                                   ColumnId col_id) noexcept {
  for (const IndexId idx_id : catalog.table_indexes(table_id)) {
    const CatalogIndex& idx = catalog.index(idx_id);
    for (const CatalogIndexTerm& term : idx.terms) {
      if (const auto* col = std::get_if<ColumnId>(&term.target); col != nullptr && *col == col_id) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] std::string_view SqlValueTypeName(SqlValueType type) noexcept {
  switch (type) {
    case SqlValueType::Null:
      return "null";
    case SqlValueType::Integer:
      return "integer";
    case SqlValueType::Real:
      return "real";
    case SqlValueType::Text:
      return "text";
    case SqlValueType::Blob:
      return "blob";
  }
  return "unknown";
}

[[nodiscard]] Result<RecordCodecOptions> RecordCodecOptionsForDatabase(const Pager& pager) {
  RecordCodecOptions opts;
  if (const auto* const header = pager.header(); header != nullptr) {
    auto normalized = NormalizeSchemaFormat(header->schema_format());
    if (normalized.has_value()) {
      opts.schema_format = static_cast<RecordSchemaFormat>(*normalized);
    }
  }
  return opts;
}

}  // namespace

std::optional<WriteSession::State::TargetDatabaseHandle> WriteSession::State::ResolveTargetSchema(
    std::string_view schema) {
  if (schema.empty() || CatalogNamesEqual(schema, "main")) {
    return TargetDatabaseHandle{
        .database = database,
        .pager = pager,
        .coordinator = &coordinator,
        .database_index = kMainDatabaseIndex,
        .read_only = read_only,
        .is_main = true,
    };
  }
  if (CatalogNamesEqual(schema, "temp")) {
    if (!attached_dbs.has_temp_database()) {
      if (const auto st = EnsureTempDatabase(); !st.has_value()) {
        return std::nullopt;
      }
    }
    if (auto* slot = attached_dbs.FindSlot(kTempDatabaseIndex); slot != nullptr) {
      return TargetDatabaseHandle{
          .database = slot->database,
          .pager = slot->pager,
          .coordinator = &slot->coordinator,
          .database_index = kTempDatabaseIndex,
          .read_only = slot->read_only,
          .is_main = false,
      };
    }
    return std::nullopt;
  }
  if (auto* slot = attached_dbs.FindBySchemaName(schema); slot != nullptr) {
    return TargetDatabaseHandle{
        .database = slot->database,
        .pager = slot->pager,
        .coordinator = &slot->coordinator,
        .database_index = slot->database_index,
        .read_only = slot->read_only,
        .is_main = false,
    };
  }
  return std::nullopt;
}

Result<WriteSession::CapturedDatabaseImage> WriteSession::SerializeDatabase(
    std::string_view schema) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    const std::uint32_t page_count = target->pager->page_count();
    const auto page_size = static_cast<std::uint32_t>(target->pager->page_size().value());
    CapturedDatabaseImage result{
        .bytes = {},
        .page_size = page_size,
        .page_count = page_count,
    };
    if (page_count == 0U) {
      if (auto ok = stmt->Succeed(); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      return result;
    }
    const std::uint64_t total_bytes_u64 =
        static_cast<std::uint64_t>(page_count) * static_cast<std::uint64_t>(page_size);
    if (total_bytes_u64 > std::numeric_limits<std::size_t>::max()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::TooLarge);
      return std::unexpected(
          Error::Create(ErrorCode::TooLarge, "serialized database is too large"));
    }
    ByteBuffer out{ByteCount{static_cast<std::size_t>(total_bytes_u64)}};
    for (std::uint32_t p = 1U; p <= page_count; ++p) {
      auto pin = target->pager->ReadPage(PageNumber{p});
      if (!pin.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
        return std::unexpected(std::move(pin.error()));
      }
      const ByteView view = pin->frame().bytes();
      if (view.size() != page_size) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Corruption);
        return std::unexpected(Error::Create(ErrorCode::Corruption, "short page during serialize"));
      }
      const std::size_t offset = static_cast<std::size_t>(p - 1U) * page_size;
      std::memcpy(out.mutable_view().data() + offset, view.data(), page_size);
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    result.bytes = std::move(out);
    return result;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::DeserializeDatabase(std::string_view schema, ByteView image, bool read_only,
                                         std::optional<std::uint64_t> max_bytes) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!schema.empty() && !CatalogNamesEqual(schema, "main")) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "deserialize is only supported for the main database"));
    }
    if (state_->coordinator.statement_active() || !state_->coordinator.autocommit()) {
      return std::unexpected(Error::Create(
          ErrorCode::Busy, "cannot deserialize while a transaction or statement is active"));
    }

    static constexpr std::array<char, 16> kSqliteHeaderMagic = {
        'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f', 'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};
    const bool obviously_corrupt =
        !image.empty() &&
        (image.size() < 100U ||
         std::memcmp(image.data(), kSqliteHeaderMagic.data(), kSqliteHeaderMagic.size()) != 0);

    auto new_vfs = std::make_unique<MemoryVfs>();
    {
      auto file = new_vfs->Open(":memory:", FileOpenOptions{
                                                .kind = FileKind::MainDatabase,
                                                .access = FileAccessMode::ReadWrite,
                                                .create = true,
                                            });
      if (!file.has_value()) {
        return std::unexpected(std::move(file.error()));
      }
      if (!image.empty() && !obviously_corrupt) {
        if (auto written = file->file->WriteAt(image, FileOffset{0U}); !written.has_value()) {
          return std::unexpected(std::move(written.error()));
        }
      }
    }

    std::optional<Error> deferred_corrupt_error;
    if (obviously_corrupt) {
      deferred_corrupt_error = Error::Create(ErrorCode::NotDatabase, "file is not a database");
    }
    Result<std::unique_ptr<BtreeDatabase>> new_db =
        std::unexpected(Error::Create(ErrorCode::Internal, "uninitialized"));
    const auto open_memory_db = [&](MemoryVfs& vfs_ref,
                                    bool ro) -> Result<std::unique_ptr<BtreeDatabase>> {
      if (ro) {
        return BtreeDatabase::Open(vfs_ref, ":memory:", PagerOptions{.exclusive_in_memory = true});
      }
      RollbackJournalOptions journal_options;
      journal_options.statement_journal_spill_threshold = std::nullopt;
      return BtreeDatabase::OpenWritable(vfs_ref, ":memory:",
                                         WritablePagerOptions{
                                             .pager = {.exclusive_in_memory = true},
                                             .journal = journal_options,
                                             .create_if_missing = true,
                                         });
    };

    new_db = open_memory_db(*new_vfs, read_only);
    if (!new_db.has_value()) {
      if (new_db.error().code() == ErrorCode::NotDatabase ||
          new_db.error().code() == ErrorCode::Corruption ||
          new_db.error().code() == ErrorCode::Format) {
        // Defer corrupt-image detection during deserialize until the first SQL query.
        deferred_corrupt_error = Error::Create(ErrorCode::NotDatabase, "file is not a database");
        new_vfs = std::make_unique<MemoryVfs>();
        {
          auto file = new_vfs->Open(":memory:", FileOpenOptions{
                                                    .kind = FileKind::MainDatabase,
                                                    .access = FileAccessMode::ReadWrite,
                                                    .create = true,
                                                });
          if (!file.has_value()) {
            return std::unexpected(std::move(file.error()));
          }
        }
        new_db = open_memory_db(*new_vfs, read_only);
      }
      if (!new_db.has_value()) {
        return std::unexpected(std::move(new_db.error()));
      }
    }

    BtreeDatabase* const db_identity = new_db->get();
    TemporaryStorageOptions temp_opts;
    temp_opts.mode = TemporaryStoreMode::Memory;
    auto new_temp_storage =
        TemporaryStorageFactory::Create(*new_vfs, db_identity->pager(), temp_opts);
    if (!new_temp_storage.has_value()) {
      return std::unexpected(std::move(new_temp_storage.error()));
    }
    auto new_coord = read_only ? TransactionCoordinator::OpenReadOnly(std::move(*new_db))
                               : TransactionCoordinator::Open(std::move(*new_db));
    if (!new_coord.has_value()) {
      return std::unexpected(std::move(new_coord.error()));
    }

    if (!read_only && max_bytes.has_value()) {
      new_vfs->SetMainDatabaseMaxBytes(max_bytes);
    }

    // Prepare all potentially allocating coordinator settings BEFORE swapping live session state
    // so an OOM here never leaves the database partially replaced with stale metadata/generations.
    const std::uint32_t prev_auto_checkpoint = state_->coordinator.wal_auto_checkpoint();
    if (state_->custom_busy_handler) {
      new_coord->SetBusyHandler(state_->custom_busy_handler);
    } else if (state_->busy_timeout_ms > 0) {
      new_coord->SetBusyTimeout(std::chrono::milliseconds{state_->busy_timeout_ms});
    }
    new_coord->SetWalAutoCheckpoint(prev_auto_checkpoint);

    // Commit point: swap out coordinator and temporary storage before replacing VFS so old
    // handles close first. All operations below return Status or are noexcept (no C++ exceptions).
    state_->ClearStatementCaches();
    [[maybe_unused]] const Status cleaned = state_->CleanupPreparation();
    [[maybe_unused]] const Status cleared_vtabs =
        state_->registrations.ClearConnectedVirtualTables();
    state_->catalog.reset();
    state_->ClearRecycledPools();
    state_->catalog_initialized = false;
    state_->coordinator.SetInterruptFlag(nullptr);
    state_->coordinator = std::move(*new_coord);
    state_->temporary_storage = std::move(*new_temp_storage);
    state_->vfs = std::move(new_vfs);
    state_->database = db_identity;
    state_->pager = &db_identity->pager();
    state_->coordinator.SetInterruptFlag(&state_->interrupted);
    state_->in_memory = true;
    state_->read_only = read_only;
    state_->display_path.clear();
    state_->pending_deserialized_error = std::move(deferred_corrupt_error);
    ++state_->catalog_generation;
    state_->expired_catalog_generation = state_->catalog_generation;
    ++state_->mutation_generation;
    ++state_->shadow_vtab_mutation_generation;
    ++state_->blob_invalidation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<std::pair<std::uint32_t, std::uint32_t>> WriteSession::DatabasePageGeometry(
    std::string_view schema) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    const auto page_size = static_cast<std::uint32_t>(target->pager->page_size().value());
    const std::uint32_t page_count = target->pager->page_count();
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    return std::make_pair(page_size, page_count);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<ByteBuffer> WriteSession::ReadDatabasePage(std::string_view schema,
                                                  std::uint32_t page_number) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (page_number == 0U) {
      return std::unexpected(Error::Create(ErrorCode::OutOfRange, "page number must be >= 1"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "unknown database"));
    }
    if (target->is_main && state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    ByteBuffer copy{};
    {
      auto pin = target->pager->ReadPage(PageNumber{page_number});
      if (!pin.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
        return std::unexpected(std::move(pin.error()));
      }
      copy = ByteBuffer::CopyOf(pin->frame().bytes());
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    return copy;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::ReplaceDatabaseFromPages(std::string_view schema,
                                              std::span<const ByteView> pages,
                                              std::uint32_t page_size) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(schema);
    if (!target.has_value()) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "unknown database"));
    }
    if (target->read_only) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }
    if (!target->coordinator->autocommit() || target->coordinator->statement_active()) {
      return std::unexpected(Error::Create(
          ErrorCode::Generic, "cannot backup into a database with an open transaction"));
    }
    if (pages.empty() && target->is_main && state_->in_memory) {
      return DeserializeDatabase("main", ByteView{}, false);
    }

    // If the target is empty with a different page size, configure its empty page size first.
    if (!pages.empty() && target->pager->page_size().value() != page_size) {
      if (target->is_main && state_->in_memory) {
        ByteBuffer flat{ByteCount{pages.size() * page_size}};
        for (std::size_t i = 0U; i < pages.size(); ++i) {
          if (pages[i].size() != page_size) {
            return std::unexpected(Error::Create(ErrorCode::Misuse, "mismatched page buffer size"));
          }
          std::memcpy(flat.mutable_view().data() + (i * page_size), pages[i].data(), page_size);
        }
        return DeserializeDatabase("main", flat.view(), false);
      }
      if (auto set_ps = target->pager->SetEmptyDatabasePageSize(ByteCount{page_size});
          !set_ps.has_value()) {
        return std::unexpected(std::move(set_ps.error()));
      }
    }

    auto stmt = target->coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Write,
        .rollback = StatementRollbackMode::TransactionScope,
        .uses_statement_journal = false,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Internal);
      return std::unexpected(
          Error::Create(ErrorCode::Internal, "backup requires a transaction writer"));
    }
    std::vector<ByteBuffer> owned_empty_page;
    std::vector<ByteView> empty_page_views;
    if (pages.empty()) {
      if (target->pager->page_count() == 0U) {
        if (auto committed = stmt->Succeed(); !committed.has_value()) {
          return std::unexpected(std::move(committed.error()));
        }
        return {};
      }
      // Replace non-empty on-disk/attached destination with a valid 1-page empty SQLite database
      // of the target's page size so previous destination tables are cleared cleanly.
      const auto target_ps = static_cast<std::uint32_t>(target->pager->page_size().value());
      MemoryVfs scratch_vfs;
      RollbackJournalOptions j_opts;
      j_opts.statement_journal_spill_threshold = std::nullopt;
      auto scratch_db = BtreeDatabase::OpenWritable(scratch_vfs, ":memory:",
                                                    WritablePagerOptions{
                                                        .pager = {.exclusive_in_memory = true},
                                                        .journal = j_opts,
                                                        .create_if_missing = true,
                                                    });
      if (!scratch_db.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(scratch_db.error().code());
        return std::unexpected(std::move(scratch_db.error()));
      }
      BtreeDatabase* const scratch_db_ptr = scratch_db->get();
      if (auto set_ps = scratch_db_ptr->pager().SetEmptyDatabasePageSize(ByteCount{target_ps});
          !set_ps.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(set_ps.error().code());
        return std::unexpected(std::move(set_ps.error()));
      }
      auto scratch_coord = TransactionCoordinator::Open(std::move(*scratch_db));
      if (!scratch_coord.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(scratch_coord.error().code());
        return std::unexpected(std::move(scratch_coord.error()));
      }
      {
        auto init_stmt = scratch_coord->BeginStatement(TransactionStatementOptions{
            .access = StatementAccess::Write,
            .rollback = StatementRollbackMode::TransactionScope,
            .uses_statement_journal = false,
            .read_only = false,
        });
        if (!init_stmt.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(init_stmt.error().code());
          return std::unexpected(std::move(init_stmt.error()));
        }
        if (auto init = init_stmt->writer()->InitializeDatabase(); !init.has_value()) {
          [[maybe_unused]] const Status srb = init_stmt->Rollback(init.error().code());
          [[maybe_unused]] const Status rb = stmt->Rollback(init.error().code());
          return std::unexpected(std::move(init.error()));
        }
        if (auto ok = init_stmt->Succeed(); !ok.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(ok.error().code());
          return std::unexpected(std::move(ok.error()));
        }
      }
      {
        auto read_stmt = scratch_coord->BeginStatement(
            TransactionStatementOptions{.access = StatementAccess::Read});
        if (!read_stmt.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(read_stmt.error().code());
          return std::unexpected(std::move(read_stmt.error()));
        }
        {
          auto pin = scratch_db_ptr->pager().ReadPage(PageNumber{1U});
          if (!pin.has_value()) {
            [[maybe_unused]] const Status srb = read_stmt->Rollback(pin.error().code());
            [[maybe_unused]] const Status rb = stmt->Rollback(pin.error().code());
            return std::unexpected(std::move(pin.error()));
          }
          owned_empty_page.push_back(ByteBuffer::CopyOf(pin->frame().bytes()));
          empty_page_views.push_back(owned_empty_page.back().view());
        }
        if (auto ok = read_stmt->Succeed(); !ok.has_value()) {
          [[maybe_unused]] const Status rb = stmt->Rollback(ok.error().code());
          return std::unexpected(std::move(ok.error()));
        }
      }
      pages = empty_page_views;
    }
    if (auto replaced = writer->ReplaceDatabasePages(pages); !replaced.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(replaced.error().code());
      return std::unexpected(std::move(replaced.error()));
    }
    if (auto committed = stmt->Succeed(); !committed.has_value()) {
      return std::unexpected(std::move(committed.error()));
    }
    state_->ClearStatementCaches();
    state_->catalog_initialized = false;
    state_->pending_deserialized_error.reset();
    if (target->is_main) {
      [[maybe_unused]] const Status cleared_vtabs =
          state_->registrations.ClearConnectedVirtualTables();
    }
    ++state_->catalog_generation;
    state_->expired_catalog_generation = state_->catalog_generation;
    ++state_->mutation_generation;
    ++state_->shadow_vtab_mutation_generation;
    ++state_->blob_invalidation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
Result<WriteSession::BlobHandleState> WriteSession::OpenBlob(std::string_view schema,
                                                             std::string_view table,
                                                             std::string_view column,
                                                             std::int64_t rowid, bool writable) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (state_->pending_deserialized_error.has_value()) {
      return std::unexpected(*state_->pending_deserialized_error);
    }
    if (auto refreshed = state_->RefreshCatalog(); !refreshed.has_value()) {
      return std::unexpected(std::move(refreshed.error()));
    }
    if (state_->catalog == nullptr) {
      return std::unexpected(Error::Create(ErrorCode::Internal, "catalog unavailable"));
    }
    const std::string_view eff_schema = schema.empty() ? "main" : schema;
    const auto target = state_->ResolveTargetSchema(eff_schema);
    if (!target.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    if (writable && target->read_only) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }

    const auto found_table_id = state_->catalog->FindTable(table, target->database_index);
    if (!found_table_id.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "no such table: " + std::string{eff_schema} + "." + std::string{table}));
    }
    const CatalogTable& found_table = state_->catalog->table(*found_table_id);
    if (found_table.without_rowid) {
      return std::unexpected(Error::Create(ErrorCode::Generic,
                                           "cannot open table without rowid: " + found_table.name));
    }

    std::optional<std::size_t> stored_slot;
    std::size_t stored_cursor = 0U;
    std::optional<ColumnId> found_col_id;
    const CatalogColumn* found_col = nullptr;
    for (std::size_t col_idx = 0U; col_idx < found_table.columns.size(); ++col_idx) {
      const CatalogColumn& col = found_table.columns[col_idx];
      const bool is_stored = !col.is_virtual();
      if (CatalogNamesEqual(col.name, column)) {
        if (col.is_generated()) {
          return std::unexpected(Error::Create(ErrorCode::Generic,
                                               "cannot open generated column for incremental I/O"));
        }
        found_col = &col;
        found_col_id = ColumnId{static_cast<std::uint32_t>(col_idx)};
        stored_slot = stored_cursor;
        break;
      }
      if (is_stored) {
        ++stored_cursor;
      }
    }
    if (found_col == nullptr || !found_col_id.has_value() || !stored_slot.has_value()) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "no such column: \"" + std::string{column} + "\""));
    }
    if (writable && ColumnIsIndexed(*state_->catalog, *found_table_id, *found_col_id)) {
      return std::unexpected(
          Error::Create(ErrorCode::Generic, "cannot open indexed column for writing"));
    }

    BlobHandleState handle{
        .schema = std::string{eff_schema},
        .table = found_table.name,
        .column = found_col->name,
        .database_index = target->database_index,
        .stored_slot = *stored_slot,
        .rowid = rowid,
        .table_root_page = found_table.root_page.value,
        .catalog_generation = state_->catalog_generation,
        .mutation_generation = state_->mutation_generation,
        .invalidation_generation = state_->blob_invalidation_generation,
        .data = {},
        .is_text = false,
        .writable = writable,
        .expired = false,
    };
    if (auto opened = ReopenBlob(handle, rowid); !opened.has_value()) {
      return std::unexpected(std::move(opened.error()));
    }
    return handle;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

bool WriteSession::IsBlobValid(const BlobHandleState& blob) const noexcept {
  if (!valid() || blob.expired || blob.table_root_page < 2U) {
    return false;
  }
  if (!state_->catalog_initialized || blob.catalog_generation != state_->catalog_generation ||
      blob.catalog_generation <= state_->expired_catalog_generation ||
      blob.invalidation_generation != state_->blob_invalidation_generation ||
      state_->pending_deserialized_error.has_value()) {
    return false;
  }
  return true;
}

Status WriteSession::ReopenBlob(BlobHandleState& blob, std::int64_t rowid) {
  try {
    if (!valid()) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!state_->catalog_initialized || blob.catalog_generation != state_->catalog_generation ||
        blob.catalog_generation <= state_->expired_catalog_generation ||
        blob.invalidation_generation != state_->blob_invalidation_generation ||
        state_->pending_deserialized_error.has_value()) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value() || blob.table_root_page < 2U) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "blob handle expired"));
    }
    auto stmt = target->coordinator->BeginStatement(
        TransactionStatementOptions{.access = StatementAccess::Read});
    if (!stmt.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(stmt.error()));
    }
    ByteBuffer payload_copy{};
    {
      auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
      if (!cursor.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
        blob.expired = true;
        return std::unexpected(std::move(cursor.error()));
      }
      auto found = cursor->Seek(rowid, BtreeSeekMode::Equal);
      if (!found.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(found.error().code());
        blob.expired = true;
        return std::unexpected(std::move(found.error()));
      }
      if (!*found) {
        cursor->Close();
        [[maybe_unused]] const Status ok = stmt->Succeed();
        blob.expired = true;
        return std::unexpected(
            Error::Create(ErrorCode::Generic, "no such rowid: " + std::to_string(rowid)));
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
        blob.expired = true;
        return std::unexpected(std::move(payload.error()));
      }
      payload_copy = std::move(*payload);
    }
    auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
    if (!rec_opts.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
      blob.expired = true;
      return std::unexpected(std::move(rec_opts.error()));
    }
    auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
      blob.expired = true;
      return std::unexpected(std::move(decoded.error()));
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      blob.expired = true;
      return std::unexpected(std::move(ok.error()));
    }
    if (blob.stored_slot >= decoded->size()) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Generic, "cannot open value of type null"));
    }
    const SqlValue& cell = (*decoded)[blob.stored_slot];
    if (cell.type() == SqlValueType::Blob) {
      const auto bv = cell.blob_value();
      blob.data = bv.has_value() ? ByteBuffer::CopyOf(*bv) : ByteBuffer{};
      blob.is_text = false;
    } else if (cell.type() == SqlValueType::Text) {
      const auto tv = cell.text_value();
      if (tv.has_value() && !tv->empty()) {
        blob.data = ByteBuffer::CopyOf(
            ByteView{reinterpret_cast<const std::byte*>(tv->bytes().data()), tv->bytes().size()});
      } else {
        blob.data = ByteBuffer{};
      }
      blob.is_text = true;
    } else {
      blob.expired = true;
      return std::unexpected(
          Error::Create(ErrorCode::Generic,
                        "cannot open value of type " + std::string{SqlValueTypeName(cell.type())}));
    }
    blob.rowid = rowid;
    blob.mutation_generation = state_->mutation_generation;
    blob.invalidation_generation = state_->blob_invalidation_generation;
    blob.expired = false;
    return {};
  } catch (const std::bad_alloc&) {
    blob.expired = true;
    return std::unexpected(Error::OutOfMemory());
  }
}

namespace {

[[nodiscard]] bool IsTransientBlobError(ErrorCode code) noexcept {
  return code == ErrorCode::OutOfMemory || code == ErrorCode::Busy || code == ErrorCode::Locked ||
         code == ErrorCode::Io || code == ErrorCode::Interrupted;
}

template <typename SessionState>
[[nodiscard]] Status RefreshLiveBlobRow(SessionState& state, WriteSession::BlobHandleState& blob,
                                        std::size_t expected_len) {
  if (auto cleaned = state.CleanupPreparation(); !cleaned.has_value()) {
    return cleaned;
  }
  const auto target = state.ResolveTargetSchema(blob.schema);
  if (!target.has_value()) {
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "blob handle expired"));
  }
  auto stmt = target->coordinator->BeginStatement(
      TransactionStatementOptions{.access = StatementAccess::Read});
  if (!stmt.has_value()) {
    if (IsTransientBlobError(stmt.error().code())) {
      return std::unexpected(std::move(stmt.error()));
    }
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  ByteBuffer payload_copy{};
  {
    auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
    if (!cursor.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
      if (IsTransientBlobError(cursor.error().code())) {
        return std::unexpected(std::move(cursor.error()));
      }
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    auto found = cursor->Seek(blob.rowid, BtreeSeekMode::Equal);
    if (!found.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(found.error().code());
      if (IsTransientBlobError(found.error().code())) {
        return std::unexpected(std::move(found.error()));
      }
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (!*found) {
      cursor->Close();
      [[maybe_unused]] const Status ok = stmt->Succeed();
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    auto payload = cursor->CopyPayload();
    if (!payload.has_value()) {
      cursor->Close();
      [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
      if (IsTransientBlobError(payload.error().code())) {
        return std::unexpected(std::move(payload.error()));
      }
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    payload_copy = std::move(*payload);
  }
  auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
  if (!rec_opts.has_value()) {
    [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
    if (IsTransientBlobError(rec_opts.error().code())) {
      return std::unexpected(std::move(rec_opts.error()));
    }
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
  if (!decoded.has_value()) {
    [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
    if (IsTransientBlobError(decoded.error().code())) {
      return std::unexpected(std::move(decoded.error()));
    }
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  if (auto ok = stmt->Succeed(); !ok.has_value()) {
    if (IsTransientBlobError(ok.error().code())) {
      return std::unexpected(std::move(ok.error()));
    }
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  if (blob.stored_slot >= decoded->size()) {
    blob.expired = true;
    return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
  }
  const SqlValue& cell = (*decoded)[blob.stored_slot];
  if (blob.is_text) {
    const auto tv = cell.text_value();
    if (!tv.has_value() || tv->bytes().size() != expected_len) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (expected_len > 0U) {
      std::memcpy(blob.data.mutable_view().data(), tv->bytes().data(), expected_len);
    }
  } else {
    const auto bv = cell.blob_value();
    if (!bv.has_value() || bv->size() != expected_len) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    if (expected_len > 0U) {
      std::memcpy(blob.data.mutable_view().data(), bv->data(), expected_len);
    }
  }
  blob.mutation_generation = state.mutation_generation;
  return {};
}

}  // namespace

Status WriteSession::ReadBlob(BlobHandleState& blob, std::size_t offset, MutableByteView dst) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!IsBlobValid(blob)) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    const std::size_t blob_len = blob.data.size().value();
    if (offset > blob_len || dst.size() > blob_len - offset) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "invalid offset or length"));
    }
    // Always refresh against live B-tree storage so external-connection writes, concurrent blob
    // handles, and SQL updates/deletes are observed accurately without stale cached reads.
    if (auto refreshed = RefreshLiveBlobRow(*state_, blob, blob_len); !refreshed.has_value()) {
      return refreshed;
    }
    if (!dst.empty()) {
      std::memcpy(dst.data(), blob.data.view().data() + offset, dst.size());
    }
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status WriteSession::WriteBlob(BlobHandleState& blob, std::size_t offset, ByteView src) {
  try {
    if (!valid()) {
      return std::unexpected(Error::Create(ErrorCode::Misuse, "write session is invalid"));
    }
    if (!blob.writable) {
      return std::unexpected(Error::Create(ErrorCode::ReadOnly, "readonly blob handle"));
    }
    if (!IsBlobValid(blob)) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    const std::size_t blob_len = blob.data.size().value();
    if (offset > blob_len || src.size() > blob_len - offset) {
      return std::unexpected(Error::Create(ErrorCode::Generic, "invalid offset or length"));
    }
    if (auto cleaned = state_->CleanupPreparation(); !cleaned.has_value()) {
      return std::unexpected(std::move(cleaned.error()));
    }
    const auto target = state_->ResolveTargetSchema(blob.schema);
    if (!target.has_value()) {
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "blob handle expired"));
    }
    if (target->read_only) {
      return std::unexpected(
          Error::Create(ErrorCode::ReadOnly, "attempt to write a readonly database"));
    }
    if (src.empty()) {
      // Still validate row existence & length against live storage on zero-length writes.
      return RefreshLiveBlobRow(*state_, blob, blob_len);
    }
    auto stmt = target->coordinator->BeginStatement(TransactionStatementOptions{
        .access = StatementAccess::Write,
        .rollback = StatementRollbackMode::StatementScope,
        .uses_statement_journal = true,
        .read_only = false,
    });
    if (!stmt.has_value()) {
      return std::unexpected(std::move(stmt.error()));
    }
    TransactionWriter* const writer = stmt->writer();
    if (writer == nullptr) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Internal);
      return std::unexpected(Error::Create(ErrorCode::Internal, "blob write requires a writer"));
    }
    ByteBuffer payload_copy{};
    {
      auto cursor = TableBtreeCursor::Open(*target->database, PageNumber{blob.table_root_page});
      if (!cursor.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(cursor.error().code());
        blob.expired = true;
        return std::unexpected(std::move(cursor.error()));
      }
      auto found = cursor->Seek(blob.rowid, BtreeSeekMode::Equal);
      if (!found.has_value() || !*found) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      auto payload = cursor->CopyPayload();
      if (!payload.has_value()) {
        cursor->Close();
        [[maybe_unused]] const Status rb = stmt->Rollback(payload.error().code());
        return std::unexpected(std::move(payload.error()));
      }
      payload_copy = std::move(*payload);
    }
    auto rec_opts = RecordCodecOptionsForDatabase(*target->pager);
    if (!rec_opts.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(rec_opts.error().code());
      return std::unexpected(std::move(rec_opts.error()));
    }
    auto decoded = DecodeRecord(payload_copy.view(), *rec_opts);
    if (!decoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(decoded.error().code());
      return std::unexpected(std::move(decoded.error()));
    }
    if (blob.stored_slot >= decoded->size()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
      blob.expired = true;
      return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
    }
    // Copy from the live decoded column bytes (not stale cached blob.data) so concurrent writes
    // via another blob handle or same-length SQL UPDATE are preserved cleanly.
    const SqlValue& live = (*decoded)[blob.stored_slot];
    ByteBuffer updated{};
    if (blob.is_text) {
      const auto tv = live.text_value();
      if (!tv.has_value() || tv->bytes().size() != blob_len) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      updated = ByteBuffer::CopyOf(
          ByteView{reinterpret_cast<const std::byte*>(tv->bytes().data()), tv->bytes().size()});
    } else {
      const auto bv = live.blob_value();
      if (!bv.has_value() || bv->size() != blob_len) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
      updated = ByteBuffer::CopyOf(*bv);
    }
    if (!src.empty()) {
      std::memcpy(updated.mutable_view().data() + offset, src.data(), src.size());
    }
    if (blob.is_text) {
      std::string text(reinterpret_cast<const char*>(updated.view().data()),
                       updated.size().value());
      (*decoded)[blob.stored_slot] = SqlValue::Text(std::move(text));
    } else {
      (*decoded)[blob.stored_slot] = SqlValue::Blob(ByteBuffer::CopyOf(updated.view()));
    }
    auto encoded = EncodeRecord(*decoded, *rec_opts);
    if (!encoded.has_value()) {
      [[maybe_unused]] const Status rb = stmt->Rollback(encoded.error().code());
      return std::unexpected(std::move(encoded.error()));
    }
    {
      auto table_writer = writer->OpenTableBtree(PageNumber{blob.table_root_page});
      if (!table_writer.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(table_writer.error().code());
        return std::unexpected(std::move(table_writer.error()));
      }
      auto updated_row = table_writer->UpdateExisting(blob.rowid, encoded->view());
      if (!updated_row.has_value()) {
        [[maybe_unused]] const Status rb = stmt->Rollback(updated_row.error().code());
        return std::unexpected(std::move(updated_row.error()));
      }
      if (!*updated_row) {
        [[maybe_unused]] const Status rb = stmt->Rollback(ErrorCode::Aborted);
        blob.expired = true;
        return std::unexpected(Error::Create(ErrorCode::Aborted, "abort due to ROLLBACK"));
      }
    }
    if (auto ok = stmt->Succeed(); !ok.has_value()) {
      return std::unexpected(std::move(ok.error()));
    }
    blob.data = std::move(updated);
    ++state_->mutation_generation;
    ++state_->shadow_vtab_mutation_generation;
    blob.mutation_generation = state_->mutation_generation;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

}  // namespace modern_sqlite
