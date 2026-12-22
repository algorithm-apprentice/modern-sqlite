#include "session_registrations.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "session_sql_runner.hpp"
#include "write_session_without_rowid.hpp"

namespace modern_sqlite::session_detail {
namespace {

[[nodiscard]] bool AritiesEqual(FunctionArity left, FunctionArity right) noexcept {
  return left.kind() == right.kind() &&
         left.minimum_argument_count() == right.minimum_argument_count();
}

[[nodiscard]] std::shared_ptr<const SessionRegistrationSnapshot> DefaultSnapshot() {
  static const auto kDefault = []() {
    auto snap = std::make_shared<SessionRegistrationSnapshot>();
    snap->generation = 0U;
    snap->collations = {&BinaryCollation(), &NoCaseCollation(), &RTrimCollation()};
    return std::const_pointer_cast<const SessionRegistrationSnapshot>(std::move(snap));
  }();
  return kDefault;
}

}  // namespace

SessionRegistrationTable::SessionRegistrationTable()
    : fallback_snapshot_(DefaultSnapshot()), snapshot_(fallback_snapshot_) {}

Status SessionRegistrationTable::RegisterScalar(std::string name, FunctionArity arity,
                                                FunctionDeterminism determinism,
                                                CustomScalarFunctionCallback callback,
                                                std::shared_ptr<void> user_data) try {
  if (name.empty() || callback == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "custom scalar function requires name and callback"));
  }
  auto next_scalars = custom_scalars_;
  auto next_aggregates = custom_aggregates_;
  auto next_deleted = deleted_builtins_;

  // Replacing an existing (name, arity) function removes any prior scalar, aggregate, or deletion
  // entry with the same signature (matching SQLite create_function_v2 replacement semantics).
  std::erase_if(next_scalars, [&](const CustomScalarEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && AritiesEqual(entry.arity, arity);
  });
  std::erase_if(next_aggregates, [&](const CustomAggregateEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && AritiesEqual(entry.arity, arity);
  });
  std::erase_if(next_deleted, [&](const DeletedBuiltinEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && entry.arity.has_value() &&
           AritiesEqual(*entry.arity, arity);
  });

  next_scalars.push_back(CustomScalarEntry{
      .name = std::move(name),
      .arity = arity,
      .determinism = determinism,
      .callback = callback,
      .user_data = std::move(user_data),
  });

  custom_scalars_.swap(next_scalars);
  custom_aggregates_.swap(next_aggregates);
  deleted_builtins_.swap(next_deleted);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_scalars_.swap(next_scalars);
    custom_aggregates_.swap(next_aggregates);
    deleted_builtins_.swap(next_deleted);
    return st;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RegisterAggregate(std::string name, FunctionArity arity,
                                                   FunctionDeterminism determinism,
                                                   CustomAggregateHooks hooks,
                                                   std::shared_ptr<void> user_data) try {
  if (name.empty() || hooks.step == nullptr || hooks.finalize == nullptr) {
    return std::unexpected(Error::Create(
        ErrorCode::Misuse, "custom aggregate function requires name, step, and finalize"));
  }
  auto next_scalars = custom_scalars_;
  auto next_aggregates = custom_aggregates_;
  auto next_deleted = deleted_builtins_;

  std::erase_if(next_scalars, [&](const CustomScalarEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && AritiesEqual(entry.arity, arity);
  });
  std::erase_if(next_aggregates, [&](const CustomAggregateEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && AritiesEqual(entry.arity, arity);
  });
  std::erase_if(next_deleted, [&](const DeletedBuiltinEntry& entry) {
    return CatalogNamesEqual(entry.name, name) && entry.arity.has_value() &&
           AritiesEqual(*entry.arity, arity);
  });

  next_aggregates.push_back(CustomAggregateEntry{
      .name = std::move(name),
      .arity = arity,
      .determinism = determinism,
      .hooks = hooks,
      .user_data = std::move(user_data),
  });

  custom_scalars_.swap(next_scalars);
  custom_aggregates_.swap(next_aggregates);
  deleted_builtins_.swap(next_deleted);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_scalars_.swap(next_scalars);
    custom_aggregates_.swap(next_aggregates);
    deleted_builtins_.swap(next_deleted);
    return st;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RemoveFunction(std::string_view name,
                                                std::optional<FunctionArity> arity) try {
  if (name.empty()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "function name cannot be empty"));
  }
  auto next_scalars = custom_scalars_;
  auto next_aggregates = custom_aggregates_;
  auto next_deleted = deleted_builtins_;

  std::erase_if(next_scalars, [&](const CustomScalarEntry& entry) {
    return CatalogNamesEqual(entry.name, name) &&
           (!arity.has_value() || AritiesEqual(entry.arity, *arity));
  });
  std::erase_if(next_aggregates, [&](const CustomAggregateEntry& entry) {
    return CatalogNamesEqual(entry.name, name) &&
           (!arity.has_value() || AritiesEqual(entry.arity, *arity));
  });
  const bool already_tombstoned =
      std::ranges::any_of(next_deleted, [&](const DeletedBuiltinEntry& entry) {
        return CatalogNamesEqual(entry.name, name) &&
               (!entry.arity.has_value() ||
                (arity.has_value() && AritiesEqual(*entry.arity, *arity)));
      });
  if (!already_tombstoned) {
    next_deleted.push_back(DeletedBuiltinEntry{.name = std::string{name}, .arity = arity});
  }

  custom_scalars_.swap(next_scalars);
  custom_aggregates_.swap(next_aggregates);
  deleted_builtins_.swap(next_deleted);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_scalars_.swap(next_scalars);
    custom_aggregates_.swap(next_aggregates);
    deleted_builtins_.swap(next_deleted);
    return st;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RegisterCollation(std::shared_ptr<Collation> collation) try {
  if (collation == nullptr || collation->name().empty()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "collation requires a non-empty name"));
  }
  auto next_collations = custom_collations_;
  std::erase_if(next_collations, [&](const std::shared_ptr<Collation>& existing) {
    return CatalogNamesEqual(existing->name(), collation->name());
  });
  next_collations.push_back(std::move(collation));

  custom_collations_.swap(next_collations);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_collations_.swap(next_collations);
    return st;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RemoveCollation(std::string_view name) try {
  if (name.empty()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "collation name cannot be empty"));
  }
  auto next_collations = custom_collations_;
  std::erase_if(next_collations, [&](const std::shared_ptr<Collation>& existing) {
    return CatalogNamesEqual(existing->name(), name);
  });

  custom_collations_.swap(next_collations);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_collations_.swap(next_collations);
    return st;
  }
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RegisterModule(std::shared_ptr<VirtualTableModule> module) try {
  if (module == nullptr || module->name().empty()) {
    return std::unexpected(
        Error::Create(ErrorCode::Misuse, "virtual table module requires a non-empty name"));
  }
  const std::string mod_name{module->name()};

  auto next_modules = custom_modules_;
  auto next_removed = removed_core_modules_;
  auto next_epon = eponymous_tables_;
  auto next_connected = connected_tables_;
  std::erase_if(next_modules, [&](const std::shared_ptr<VirtualTableModule>& existing) {
    return CatalogNamesEqual(existing->name(), mod_name);
  });
  std::erase_if(next_removed,
                [&](const std::string& removed) { return CatalogNamesEqual(removed, mod_name); });
  std::erase_if(next_epon,
                [&](const auto& entry) { return CatalogNamesEqual(entry.first, mod_name); });
  // Disconnect any tables previously bound to an older module of the same name.
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return CatalogNamesEqual(rec.entry.module_name, mod_name);
  });

  next_modules.push_back(std::move(module));

  custom_modules_.swap(next_modules);
  removed_core_modules_.swap(next_removed);
  eponymous_tables_.swap(next_epon);
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_modules_.swap(next_modules);
    removed_core_modules_.swap(next_removed);
    eponymous_tables_.swap(next_epon);
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RemoveModule(std::string_view name) try {
  if (name.empty()) {
    return std::unexpected(Error::Create(ErrorCode::Misuse, "module name cannot be empty"));
  }
  auto next_modules = custom_modules_;
  auto next_removed = removed_core_modules_;
  auto next_epon = eponymous_tables_;
  auto next_connected = connected_tables_;

  std::erase_if(next_modules, [&](const std::shared_ptr<VirtualTableModule>& existing) {
    return CatalogNamesEqual(existing->name(), name);
  });
  std::erase_if(next_epon, [&](const auto& entry) { return CatalogNamesEqual(entry.first, name); });
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return CatalogNamesEqual(rec.entry.module_name, name);
  });
  if (CoreVirtualTableRegistry().FindModule(name) != nullptr &&
      !std::ranges::any_of(next_removed,
                           [&](const std::string& r) { return CatalogNamesEqual(r, name); })) {
    next_removed.emplace_back(name);
  }

  custom_modules_.swap(next_modules);
  removed_core_modules_.swap(next_removed);
  eponymous_tables_.swap(next_epon);
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_modules_.swap(next_modules);
    removed_core_modules_.swap(next_removed);
    eponymous_tables_.swap(next_epon);
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::DropModules(std::span<const std::string_view> keep_names) try {
  const auto should_keep = [&](std::string_view name) {
    return std::ranges::any_of(
        keep_names, [&](std::string_view keep) { return CatalogNamesEqual(name, keep); });
  };
  auto next_modules = custom_modules_;
  auto next_removed = removed_core_modules_;
  auto next_epon = eponymous_tables_;
  auto next_connected = connected_tables_;

  std::erase_if(next_modules, [&](const std::shared_ptr<VirtualTableModule>& existing) {
    return !should_keep(existing->name());
  });
  std::erase_if(next_epon, [&](const auto& entry) { return !should_keep(entry.first); });
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return !should_keep(rec.entry.module_name);
  });
  for (const auto& core_mod : CoreVirtualTableRegistry().modules()) {
    if (!should_keep(core_mod->name()) &&
        !std::ranges::any_of(next_removed, [&](const std::string& r) {
          return CatalogNamesEqual(r, core_mod->name());
        })) {
      next_removed.emplace_back(core_mod->name());
    }
  }

  custom_modules_.swap(next_modules);
  removed_core_modules_.swap(next_removed);
  eponymous_tables_.swap(next_epon);
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    custom_modules_.swap(next_modules);
    removed_core_modules_.swap(next_removed);
    eponymous_tables_.swap(next_epon);
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::SetFallbackEponymousResolver(
    std::shared_ptr<const EponymousTableResolver> resolver) {
  fallback_eponymous_resolver_ = std::move(resolver);
  return RebuildSnapshot();
}

Status SessionRegistrationTable::SetConnectedVirtualTable(
    std::string table_name, std::string module_name, std::vector<std::string> module_arguments,
    std::shared_ptr<VirtualTable> instance, std::uint64_t data_version, RootPageId shadow_root_page,
    std::uint64_t mutation_generation, std::vector<RootPageId> shadow_root_pages) try {
  auto next_connected = connected_tables_;
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return CatalogNamesEqual(rec.entry.table_name, table_name);
  });
  const bool is_shadow = instance != nullptr && instance->uses_shadow_tables();
  const bool has_ext_content =
      is_shadow && !instance->shadow_persistence().external_content_table.empty();
  next_connected.push_back(ConnectedVirtualTableRecord{
      .entry =
          ConnectedVirtualTableEntry{
              .table_name = std::move(table_name),
              .module_name = std::move(module_name),
              .module_arguments = std::move(module_arguments),
              .instance = std::move(instance),
          },
      .is_shadow = is_shadow,
      .has_external_content = has_ext_content,
      .needs_load = false,
      .synced_data_version = data_version,
      .synced_mutation_generation = mutation_generation,
      .shadow_root_page = shadow_root_page,
      .shadow_root_pages = std::move(shadow_root_pages),
  });
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

void SessionRegistrationTable::StampShadowVirtualTableSynced(
    ShadowSyncStamp stamp,
    std::span<const std::shared_ptr<VirtualTable>> committed_instances) noexcept {
  for (ConnectedVirtualTableRecord& rec : connected_tables_) {
    if (!rec.is_shadow || rec.has_external_content || rec.needs_load ||
        rec.entry.instance == nullptr || rec.entry.instance->has_open_cursors()) {
      continue;
    }
    const bool is_committed = std::ranges::any_of(
        committed_instances, [&](const std::shared_ptr<VirtualTable>& p) noexcept {
          return p.get() == rec.entry.instance.get();
        });
    if (is_committed) {
      rec.synced_data_version = stamp.data_version;
      rec.synced_mutation_generation = stamp.mutation_generation;
    }
  }
}

Status SessionRegistrationTable::RemoveConnectedVirtualTable(std::string_view table_name) try {
  auto next_connected = connected_tables_;
  const std::size_t before = next_connected.size();
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return CatalogNamesEqual(rec.entry.table_name, table_name);
  });
  if (next_connected.size() == before) {
    return {};
  }
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RemoveConnectedVirtualTableIfMatches(
    std::string_view table_name, const VirtualTable* instance) try {
  auto next_connected = connected_tables_;
  const std::size_t before = next_connected.size();
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    return CatalogNamesEqual(rec.entry.table_name, table_name) &&
           rec.entry.instance.get() == instance;
  });
  if (next_connected.size() == before) {
    return {};
  }
  connected_tables_.swap(next_connected);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    connected_tables_.swap(next_connected);
    return st;
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::ClearConnectedVirtualTables() try {
  if (connected_tables_.empty()) {
    return {};
  }
  std::vector<ConnectedVirtualTableRecord> previous;
  connected_tables_.swap(previous);
  if (auto st = RebuildSnapshot(); !st.has_value()) {
    connected_tables_.swap(previous);
    return st;
  }
  has_shadow_tables_ = false;
  has_external_content_shadow_tables_ = false;
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

void SessionRegistrationTable::DisconnectAllVirtualTables() noexcept {
  std::vector<ConnectedVirtualTableRecord> previous_connected;
  connected_tables_.swap(previous_connected);
  decltype(eponymous_tables_) previous_epon;
  eponymous_tables_.swap(previous_epon);
  has_shadow_tables_ = false;
  has_external_content_shadow_tables_ = false;
  try {
    if (!RebuildSnapshot().has_value()) {
      snapshot_ = fallback_snapshot_;
    }
  } catch (...) {
    snapshot_ = fallback_snapshot_;
  }
  // Explicitly disconnect every virtual table so xDisconnect finalizes cached prepared statement
  // handles (which may hold an older SessionRegistrationSnapshot referencing this virtual table),
  // breaking any shared_ptr cycle before previous_connected/previous_epon destroy.
  for (const ConnectedVirtualTableRecord& rec : previous_connected) {
    if (rec.entry.instance != nullptr) {
      rec.entry.instance->Disconnect();
    }
  }
  for (const auto& [name, inst] : previous_epon) {
    if (inst != nullptr) {
      inst->Disconnect();
    }
  }
}

std::shared_ptr<VirtualTableModule> SessionRegistrationTable::FindModule(
    std::string_view name) const {
  return snapshot_->virtual_table_registry()->FindModule(name);
}

std::shared_ptr<VirtualTable> SessionRegistrationTable::FindConnectedVirtualTable(
    std::string_view table_name) const {
  return snapshot_->virtual_table_registry()->FindConnectedTable(table_name);
}

void SessionRegistrationTable::RefreshShadowFlags() noexcept {
  has_shadow_tables_ = false;
  has_external_content_shadow_tables_ = false;
  for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
    if (rec.is_shadow) {
      has_shadow_tables_ = true;
      if (rec.has_external_content) {
        has_external_content_shadow_tables_ = true;
      }
    }
  }
}

bool SessionRegistrationTable::MayTouchShadowTableRoot(std::uint16_t database_index,
                                                       RootPageId root_page) const noexcept {
  if (!has_shadow_tables_) {
    return false;
  }
  if (has_external_content_shadow_tables_ || root_page.value < 2U) {
    return true;
  }
  if (database_index != kMainDatabaseIndex) {
    return false;
  }
  for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
    if (!rec.is_shadow) {
      continue;
    }
    if (rec.shadow_root_pages.empty()) {
      return true;
    }
    for (const RootPageId shadow_root : rec.shadow_root_pages) {
      if (shadow_root.value == root_page.value) {
        return true;
      }
    }
  }
  return false;
}

bool SessionRegistrationTable::MayTouchShadowTables(const BytecodeProgram& program) const noexcept {
  if (!has_shadow_tables_) {
    return false;
  }
  const auto write_cursors = program.write_cursors();
  const auto read_cursors = program.cursors();
  if (has_external_content_shadow_tables_ || (write_cursors.empty() && read_cursors.empty())) {
    return true;
  }
  for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
    if (!rec.is_shadow) {
      continue;
    }
    if (rec.shadow_root_pages.empty()) {
      return true;
    }
    for (const WriteCursorDescriptor& wc : write_cursors) {
      if (wc.pending_root) {
        return true;
      }
      if (wc.database_index != kMainDatabaseIndex) {
        continue;
      }
      for (const RootPageId shadow_root : rec.shadow_root_pages) {
        if (shadow_root.value == wc.root_page.value()) {
          return true;
        }
      }
    }
    // TableScan/RowIdRange DELETE without secondary indexes mutates through a read cursor
    // (OpenMutationCursorInstruction) with empty write_cursors(), so check table/index read
    // cursors too.
    for (const ReadCursorDescriptor& rc : read_cursors) {
      if ((rc.storage != CursorStorageKind::RowIdTable && rc.storage != CursorStorageKind::Index) ||
          rc.database_index != kMainDatabaseIndex) {
        continue;
      }
      for (const RootPageId shadow_root : rec.shadow_root_pages) {
        if (shadow_root.value == rc.root_page.value()) {
          return true;
        }
      }
    }
  }
  return false;
}

std::optional<SessionRegistrationTable::ConnectedVirtualTableSnapshot>
SessionRegistrationTable::FindConnectedVirtualTableSnapshot(std::string_view table_name) const {
  for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
    if (CatalogNamesEqual(rec.entry.table_name, table_name)) {
      return ConnectedVirtualTableSnapshot{
          .entry = rec.entry,
          .synced_data_version = rec.synced_data_version,
          .synced_mutation_generation = rec.synced_mutation_generation,
          .shadow_root_page = rec.shadow_root_page,
          .shadow_root_pages = rec.shadow_root_pages,
      };
    }
  }
  return std::nullopt;
}

bool SessionRegistrationTable::NeedsShadowVirtualTableSync(
    std::uint64_t live_data_version, std::optional<std::uint64_t> live_mutation_generation,
    std::span<const std::shared_ptr<VirtualTable>> skip_reload_instances) const noexcept {
  if (!has_shadow_tables_) {
    return false;
  }
  const auto is_skipped = [&](const VirtualTable* ptr) noexcept {
    return std::ranges::any_of(
        skip_reload_instances,
        [&](const std::shared_ptr<VirtualTable>& p) noexcept { return p.get() == ptr; });
  };
  return std::ranges::any_of(
      connected_tables_, [&](const ConnectedVirtualTableRecord& rec) noexcept {
        if (!rec.is_shadow || rec.entry.instance == nullptr ||
            rec.entry.instance->has_open_cursors()) {
          return false;
        }
        if (is_skipped(rec.entry.instance.get()) && !rec.has_external_content) {
          return false;
        }
        if (rec.needs_load || rec.synced_data_version != live_data_version) {
          return true;
        }
        return live_mutation_generation.has_value() &&
               rec.synced_mutation_generation != *live_mutation_generation;
      });
}

namespace {

[[nodiscard]] std::string QuoteDoubleSqlIdent(std::string_view name) {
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

struct ExternalContentLoadResult {
  bool exists = false;
  std::vector<VirtualTableShadowRow> rows{};
  std::optional<Error> error{};
};

[[nodiscard]] ExternalContentLoadResult LoadExternalContentViaSql(
    const CatalogSnapshotPtr& catalog, BtreeDatabase& database,
    const SessionRegistrationSnapshot* registrations,
    const TemporaryStorageFactory* temporary_storage, const VirtualTableShadowPersistence& shadow) {
  ExternalContentLoadResult out{};
  if (catalog == nullptr || shadow.external_content_table.empty()) {
    return out;
  }

  thread_local bool in_external_content_query = false;
  if (in_external_content_query) {
    return out;
  }
  struct ReentrancyGuard final {
    bool& flag;
    ~ReentrancyGuard() noexcept { flag = false; }
  };
  in_external_content_query = true;
  const ReentrancyGuard guard{.flag = in_external_content_query};

  const auto ext_tbl_id = catalog->FindTable(shadow.external_content_table, kMainDatabaseIndex);
  const auto ext_view_id = catalog->FindView(shadow.external_content_table, SchemaScope::Main);
  const auto ext_vtab_id = catalog->FindVirtualTable(shadow.external_content_table);
  if (!ext_tbl_id.has_value() && !ext_view_id.has_value() && !ext_vtab_id.has_value()) {
    return out;
  }
  out.exists = true;

  std::string rid_expr;
  if (!shadow.external_content_rowid.empty()) {
    rid_expr = QuoteDoubleSqlIdent(shadow.external_content_rowid);
  } else if (ext_tbl_id.has_value() && !catalog->table(*ext_tbl_id).without_rowid) {
    const CatalogTable& ext_tbl = catalog->table(*ext_tbl_id);
    const auto is_shadowed = [&](std::string_view alias) noexcept {
      for (std::size_t i = 0U; i < ext_tbl.columns.size(); ++i) {
        if (CatalogNamesEqual(ext_tbl.columns[i].name, alias) &&
            !(ext_tbl.rowid_alias.has_value() && ext_tbl.rowid_alias->value == i)) {
          return true;
        }
      }
      return false;
    };
    if (!is_shadowed("rowid")) {
      rid_expr = "rowid";
    } else if (!is_shadowed("_rowid_")) {
      rid_expr = "_rowid_";
    } else {
      rid_expr = "oid";
    }
  } else {
    rid_expr = "rowid";
  }

  std::string sql = "SELECT ";
  sql.append(rid_expr);
  for (const std::string& col : shadow.external_content_columns) {
    sql.append(", ");
    sql.append(QuoteDoubleSqlIdent(col));
  }
  sql.append(" FROM main.");
  sql.append(QuoteDoubleSqlIdent(shadow.external_content_table));

  const InternalSqlContext sql_ctx{
      .catalog = catalog,
      .catalog_generation = catalog->version().generation,
      .database = &database,
      .temporary_storage = temporary_storage,
      .registrations = registrations,
      .check_limits = false,
      .check_authorizer = false,
      .allow_empty_sql = true,
  };
  auto query_res = RunInternalReadOnlyQuery(sql_ctx, sql);
  if (!query_res.has_value()) {
    out.error = std::move(query_res.error());
    return out;
  }
  out.rows.reserve(query_res->rows.size());
  for (std::vector<SqlValue>& qrow : query_res->rows) {
    if (qrow.empty()) {
      continue;
    }
    const auto rid_opt = qrow[0].integer_value();
    if (!rid_opt.has_value()) {
      continue;
    }
    VirtualTableShadowRow srow{};
    srow.rowid = *rid_opt;
    srow.columns.reserve(qrow.size() - 1U);
    for (std::size_t c = 1U; c < qrow.size(); ++c) {
      srow.columns.push_back(std::move(qrow[c]));
    }
    out.rows.push_back(std::move(srow));
  }
  return out;
}

[[nodiscard]] std::optional<RootPageId> LookupShadowRootPage(const CatalogSnapshot& catalog,
                                                             const VirtualTable& inst) {
  if (!inst.uses_shadow_tables()) {
    return std::nullopt;
  }
  const VirtualTableShadowPersistence shadow = inst.shadow_persistence();
  if (!shadow.uses_shadow_tables || shadow.primary_shadow_table.empty()) {
    return std::nullopt;
  }
  const auto shadow_id = catalog.FindTable(shadow.primary_shadow_table, kMainDatabaseIndex);
  if (!shadow_id.has_value()) {
    return std::nullopt;
  }
  return catalog.table(*shadow_id).root_page;
}

[[nodiscard]] std::vector<RootPageId> LookupAllShadowRootPages(const CatalogSnapshot& catalog,
                                                               const VirtualTable& inst) {
  std::vector<RootPageId> roots;
  if (!inst.uses_shadow_tables()) {
    return roots;
  }
  const VirtualTableShadowPersistence shadow = inst.shadow_persistence();
  if (!shadow.uses_shadow_tables) {
    return roots;
  }
  roots.reserve(shadow.tables.size());
  for (const VirtualTableShadowTableSpec& tspec : shadow.tables) {
    const auto shadow_id = catalog.FindTable(tspec.name, kMainDatabaseIndex);
    if (!shadow_id.has_value()) {
      roots.clear();
      return roots;
    }
    const RootPageId tbl_root = catalog.table(*shadow_id).root_page;
    if (tbl_root.value < 2U) {
      roots.clear();
      return roots;
    }
    roots.push_back(tbl_root);
    for (const IndexId idx_id : catalog.table_indexes(*shadow_id)) {
      const RootPageId idx_root = catalog.index(idx_id).root_page;
      if (idx_root.value < 2U) {
        roots.clear();
        return roots;
      }
      roots.push_back(idx_root);
    }
  }
  return roots;
}

[[nodiscard]] Status LoadShadowTables(const CatalogSnapshotPtr& catalog_ptr,
                                      BtreeDatabase& database, std::uint32_t schema_format,
                                      const SessionRegistrationSnapshot* registrations,
                                      const TemporaryStorageFactory* temporary_storage,
                                      VirtualTable& inst) {
  if (catalog_ptr == nullptr || !inst.uses_shadow_tables()) {
    return {};
  }
  const CatalogSnapshot& catalog = *catalog_ptr;
  const VirtualTableShadowPersistence shadow = inst.shadow_persistence();
  if (!shadow.uses_shadow_tables) {
    return {};
  }
  auto norm_fmt = NormalizeSchemaFormat(schema_format);
  if (!norm_fmt.has_value()) {
    return std::unexpected(std::move(norm_fmt.error()));
  }
  const RecordCodecOptions rec_opts{
      .schema_format = static_cast<RecordSchemaFormat>(*norm_fmt),
  };

  VirtualTableShadowSnapshot snap{};
  snap.tables.reserve(shadow.tables.size());

  for (const VirtualTableShadowTableSpec& tspec : shadow.tables) {
    VirtualTableShadowTableSnapshot tsnap{};
    tsnap.table_name = tspec.name;
    const auto shadow_id = catalog.FindTable(tspec.name, kMainDatabaseIndex);
    if (!shadow_id.has_value()) {
      tsnap.exists = false;
      snap.tables.push_back(std::move(tsnap));
      continue;
    }
    tsnap.exists = true;
    const CatalogTable& shadow_tbl = catalog.table(*shadow_id);
    if (shadow_tbl.root_page.value < 2U) {
      snap.tables.push_back(std::move(tsnap));
      continue;
    }

    if (shadow_tbl.without_rowid) {
      const auto pk_id = catalog.primary_key_index(*shadow_id);
      if (!pk_id.has_value()) {
        return std::unexpected(Error::Create(
            ErrorCode::Corruption, "WITHOUT ROWID shadow table is missing primary key index"));
      }
      const CatalogIndex& pk_idx = catalog.index(*pk_id);
      auto cmp = BuildWithoutRowIdPkComparisonInfo(pk_idx, registrations);
      if (!cmp.has_value()) {
        return std::unexpected(std::move(cmp.error()));
      }
      auto cursor =
          IndexBtreeCursor::Open(database, PageNumber{shadow_tbl.root_page.value}, std::move(*cmp));
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      auto pos = cursor->First();
      if (!pos.has_value()) {
        return std::unexpected(std::move(pos.error()));
      }
      while (*pos) {
        auto payload = cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        auto decoded = DecodeWithoutRowIdPkRecord(shadow_tbl, pk_idx, payload->view(), rec_opts);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        VirtualTableShadowRow row{};
        row.columns = std::move(*decoded);
        tsnap.rows.push_back(std::move(row));
        pos = cursor->Next();
        if (!pos.has_value()) {
          return std::unexpected(std::move(pos.error()));
        }
      }
    } else {
      auto cursor = TableBtreeCursor::Open(database, PageNumber{shadow_tbl.root_page.value});
      if (!cursor.has_value()) {
        return std::unexpected(std::move(cursor.error()));
      }
      auto pos = cursor->First();
      if (!pos.has_value()) {
        return std::unexpected(std::move(pos.error()));
      }
      while (*pos) {
        auto rid = cursor->rowid();
        if (!rid.has_value()) {
          return std::unexpected(std::move(rid.error()));
        }
        auto payload = cursor->CopyPayload();
        if (!payload.has_value()) {
          return std::unexpected(std::move(payload.error()));
        }
        auto decoded = DecodeRecord(payload->view(), rec_opts);
        if (!decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        VirtualTableShadowRow row{};
        row.rowid = *rid;
        if (decoded->size() > 1U) {
          row.columns.reserve(decoded->size() - 1U);
          for (std::size_t c = 1U; c < decoded->size(); ++c) {
            row.columns.push_back(std::move((*decoded)[c]));
          }
        }
        tsnap.rows.push_back(std::move(row));
        pos = cursor->Next();
        if (!pos.has_value()) {
          return std::unexpected(std::move(pos.error()));
        }
      }
    }
    snap.tables.push_back(std::move(tsnap));
  }

  // Load external content rows via internal SQL so ALTER TABLE ADD COLUMN DEFAULT, generated
  // columns, WITHOUT ROWID tables, and VIEWs all work identically to SQLite 3.54.1.
  if (!shadow.external_content_table.empty()) {
    ExternalContentLoadResult ext =
        LoadExternalContentViaSql(catalog_ptr, database, registrations, temporary_storage, shadow);
    snap.external_content_exists = ext.exists;
    snap.external_content_rows = std::move(ext.rows);
    snap.external_content_error = std::move(ext.error);
  }

  return inst.LoadPersistedShadowState(snap);
}

}  // namespace

Status SessionRegistrationTable::SyncConnectedVirtualTables(
    const CatalogSnapshotPtr& catalog_ptr, BtreeDatabase* database, std::uint32_t schema_format,
    std::optional<std::uint64_t> data_version,
    std::span<const std::shared_ptr<VirtualTable>> skip_reload_instances,
    std::optional<std::uint64_t> mutation_generation,
    const TemporaryStorageFactory* temporary_storage) try {
  if (catalog_ptr == nullptr) {
    return {};
  }
  const CatalogSnapshot& catalog = *catalog_ptr;
  if (connected_tables_.empty() && catalog.virtual_tables().empty()) {
    has_shadow_tables_ = false;
    has_external_content_shadow_tables_ = false;
    return {};
  }
  if (database == nullptr && connecting_vtabs_.empty()) {
    bool unchanged = true;
    for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
      const auto id = catalog.FindVirtualTable(rec.entry.table_name);
      if (!id.has_value()) {
        unchanged = false;
        break;
      }
      const CatalogVirtualTable& cvtab = catalog.virtual_table(*id);
      if (!CatalogNamesEqual(rec.entry.module_name, cvtab.module_name) ||
          rec.entry.module_arguments != cvtab.module_arguments) {
        unchanged = false;
        break;
      }
    }
    if (unchanged) {
      for (const CatalogVirtualTable& cvtab : catalog.virtual_tables()) {
        const bool already =
            std::ranges::any_of(connected_tables_, [&](const ConnectedVirtualTableRecord& rec) {
              return CatalogNamesEqual(rec.entry.table_name, cvtab.name);
            });
        if (!already && FindModule(cvtab.module_name) != nullptr) {
          unchanged = false;
          break;
        }
      }
    }
    if (unchanged) {
      return {};
    }
  }
  auto next_connected = connected_tables_;
  bool snapshot_changed = false;

  // Drop connected entries whose name, module, or arguments no longer match catalog.
  const std::size_t before = next_connected.size();
  std::erase_if(next_connected, [&](const ConnectedVirtualTableRecord& rec) {
    const auto id = catalog.FindVirtualTable(rec.entry.table_name);
    if (!id.has_value()) {
      return true;
    }
    const CatalogVirtualTable& cvtab = catalog.virtual_table(*id);
    return !CatalogNamesEqual(rec.entry.module_name, cvtab.module_name) ||
           rec.entry.module_arguments != cvtab.module_arguments;
  });
  if (next_connected.size() != before) {
    snapshot_changed = true;
  }

  const auto is_skipped = [&](const VirtualTable* ptr) noexcept {
    return std::ranges::any_of(
        skip_reload_instances,
        [&](const std::shared_ptr<VirtualTable>& p) noexcept { return p.get() == ptr; });
  };

  bool metadata_changed = false;
  if (database != nullptr) {
    for (ConnectedVirtualTableRecord& rec : next_connected) {
      if (!rec.is_shadow || rec.entry.instance == nullptr ||
          rec.entry.instance->has_open_cursors()) {
        continue;
      }
      const std::optional<RootPageId> live_root =
          LookupShadowRootPage(catalog, *rec.entry.instance);
      const bool root_changed = live_root.has_value() && *live_root != rec.shadow_root_page;
      const bool version_changed =
          data_version.has_value() && rec.synced_data_version != *data_version;
      const bool mutation_changed =
          mutation_generation.has_value() && rec.synced_mutation_generation != *mutation_generation;
      if (is_skipped(rec.entry.instance.get())) {
        // Enlisted instances own uncommitted shadow/LSM state so never discard them; however, if
        // an external-content FTS5 table's underlying table/view changed inside the same
        // transaction, refresh its external content rows in-place.
        if (rec.has_external_content && (version_changed || mutation_changed)) {
          const VirtualTableShadowPersistence shadow = rec.entry.instance->shadow_persistence();
          ExternalContentLoadResult ext = LoadExternalContentViaSql(
              catalog_ptr, *database, snapshot_.get(), temporary_storage, shadow);
          if (auto refreshed = rec.entry.instance->RefreshExternalContent(ext.exists, ext.rows,
                                                                          std::move(ext.error));
              !refreshed.has_value()) {
            return refreshed;
          }
          if (data_version.has_value()) {
            rec.synced_data_version = *data_version;
          }
          if (mutation_generation.has_value()) {
            rec.synced_mutation_generation = *mutation_generation;
          }
          metadata_changed = true;
        }
        continue;
      }
      if (rec.needs_load || root_changed || version_changed || mutation_changed) {
        if (auto loaded = LoadShadowTables(catalog_ptr, *database, schema_format, snapshot_.get(),
                                           temporary_storage, *rec.entry.instance);
            !loaded.has_value()) {
          return loaded;
        }
        rec.needs_load = false;
        if (data_version.has_value()) {
          rec.synced_data_version = *data_version;
        }
        if (mutation_generation.has_value()) {
          rec.synced_mutation_generation = *mutation_generation;
        }
        if (live_root.has_value()) {
          rec.shadow_root_page = *live_root;
        }
        rec.shadow_root_pages = LookupAllShadowRootPages(catalog, *rec.entry.instance);
        metadata_changed = true;
      } else if (rec.shadow_root_pages.empty()) {
        rec.shadow_root_pages = LookupAllShadowRootPages(catalog, *rec.entry.instance);
        if (!rec.shadow_root_pages.empty()) {
          metadata_changed = true;
        }
      }
    }
  }

  for (const CatalogVirtualTable& cvtab : catalog.virtual_tables()) {
    const bool already =
        std::ranges::any_of(next_connected,
                            [&](const ConnectedVirtualTableRecord& rec) {
                              return CatalogNamesEqual(rec.entry.table_name, cvtab.name);
                            }) ||
        std::ranges::any_of(connecting_vtabs_, [&](const std::string& active_name) {
          return CatalogNamesEqual(active_name, cvtab.name);
        });
    if (already) {
      continue;
    }
    const auto mod = FindModule(cvtab.module_name);
    if (mod == nullptr) {
      continue;
    }
    std::vector<std::string_view> arg_views;
    arg_views.reserve(cvtab.module_arguments.size());
    for (const std::string& arg : cvtab.module_arguments) {
      arg_views.emplace_back(arg);
    }
    connecting_vtabs_.push_back(cvtab.name);
    struct ConnectingVtabGuard final {
      std::vector<std::string>& active;
      ~ConnectingVtabGuard() noexcept {
        if (!active.empty()) {
          active.pop_back();
        }
      }
    };
    const ConnectingVtabGuard connecting_guard{connecting_vtabs_};
    auto inst = mod->Connect("main", cvtab.name, arg_views);
    if (!inst.has_value()) {
      continue;
    }
    const bool is_shadow = (*inst)->uses_shadow_tables();
    const bool has_ext_content =
        is_shadow && !(*inst)->shadow_persistence().external_content_table.empty();
    bool needs_load = false;
    RootPageId root_page{};
    std::vector<RootPageId> shadow_root_pages;
    if (is_shadow) {
      if (const auto live_root = LookupShadowRootPage(catalog, **inst); live_root.has_value()) {
        root_page = *live_root;
      }
      shadow_root_pages = LookupAllShadowRootPages(catalog, **inst);
      if (database != nullptr) {
        if (auto loaded = LoadShadowTables(catalog_ptr, *database, schema_format, snapshot_.get(),
                                           temporary_storage, **inst);
            !loaded.has_value()) {
          return loaded;
        }
      } else {
        needs_load = true;
      }
    }
    next_connected.push_back(ConnectedVirtualTableRecord{
        .entry =
            ConnectedVirtualTableEntry{
                .table_name = cvtab.name,
                .module_name = cvtab.module_name,
                .module_arguments = cvtab.module_arguments,
                .instance = std::move(*inst),
            },
        .is_shadow = is_shadow,
        .has_external_content = has_ext_content,
        .needs_load = needs_load,
        .synced_data_version =
            (database != nullptr && data_version.has_value()) ? *data_version : 0U,
        .synced_mutation_generation =
            (database != nullptr && mutation_generation.has_value()) ? *mutation_generation : 0U,
        .shadow_root_page = root_page,
        .shadow_root_pages = std::move(shadow_root_pages),
    });
    snapshot_changed = true;
  }
  if (snapshot_changed) {
    connected_tables_.swap(next_connected);
    if (auto st = RebuildSnapshot(); !st.has_value()) {
      connected_tables_.swap(next_connected);
      return st;
    }
  } else if (metadata_changed) {
    connected_tables_.swap(next_connected);
  }
  RefreshShadowFlags();
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

Status SessionRegistrationTable::RebuildSnapshot() try {
  auto next = std::make_shared<SessionRegistrationSnapshot>();
  next->generation = next_generation_++;

  const auto arity_overrides = [](FunctionArity custom_or_del, FunctionArity builtin) noexcept {
    return AritiesEqual(custom_or_del, builtin) ||
           (!custom_or_del.is_exact() && !builtin.is_exact());
  };

  const auto is_overridden_or_deleted = [&](std::string_view name, FunctionArity arity) -> bool {
    for (const DeletedBuiltinEntry& del : deleted_builtins_) {
      if (CatalogNamesEqual(del.name, name) &&
          (!del.arity.has_value() || arity_overrides(*del.arity, arity))) {
        return true;
      }
    }
    for (const CustomScalarEntry& sc : custom_scalars_) {
      if (CatalogNamesEqual(sc.name, name) && arity_overrides(sc.arity, arity)) {
        return true;
      }
    }
    for (const CustomAggregateEntry& agg : custom_aggregates_) {
      if (CatalogNamesEqual(agg.name, name) && arity_overrides(agg.arity, arity)) {
        return true;
      }
    }
    return false;
  };

  // Pre-populate owned_names completely before taking string_views into them.
  next->owned_names.reserve(custom_scalars_.size() + custom_aggregates_.size());
  for (const CustomScalarEntry& entry : custom_scalars_) {
    next->owned_names.push_back(entry.name);
  }
  for (const CustomAggregateEntry& entry : custom_aggregates_) {
    next->owned_names.push_back(entry.name);
  }

  const FunctionRegistry& core = CoreFunctionRegistry();
  if (custom_scalars_.empty() && custom_aggregates_.empty() && deleted_builtins_.empty()) {
    next->registry.emplace(core.functions(), core.aggregate_functions());
  } else {
    next->scalars.reserve(core.functions().size() + custom_scalars_.size());
    for (const ScalarFunction& builtin : core.functions()) {
      if (!is_overridden_or_deleted(builtin.name(), builtin.arity())) {
        next->scalars.push_back(builtin);
      }
    }
    std::size_t name_idx = 0U;
    for (const CustomScalarEntry& entry : custom_scalars_) {
      next->scalars.emplace_back(next->owned_names[name_idx++], entry.arity, entry.determinism,
                                 FunctionCollationUse::None, entry.callback, entry.user_data.get());
      if (entry.user_data != nullptr) {
        next->user_data_keepers.push_back(entry.user_data);
      }
    }

    next->owned_aggregates.reserve(custom_aggregates_.size());
    next->aggregate_ptrs.reserve(core.aggregate_functions().size() + custom_aggregates_.size());
    for (const AggregateFunction& builtin : core.aggregate_functions()) {
      if (!is_overridden_or_deleted(builtin.name(), builtin.arity())) {
        next->aggregate_ptrs.push_back(&builtin);
      }
    }
    for (const CustomAggregateEntry& entry : custom_aggregates_) {
      CustomAggregateHooks hooks = entry.hooks;
      hooks.user_data = entry.user_data.get();
      next->owned_aggregates.push_back(AggregateFunction::CreateCustom(
          next->owned_names[name_idx++], entry.arity, entry.determinism, hooks));
      next->aggregate_ptrs.push_back(next->owned_aggregates.back().get());
      if (entry.user_data != nullptr) {
        next->user_data_keepers.push_back(entry.user_data);
      }
    }

    next->scalar_index = FunctionLookupIndex::BuildScalars(next->scalars);
    next->aggregate_index = FunctionLookupIndex::BuildAggregates(next->aggregate_ptrs);
    next->registry.emplace(next->scalars, next->aggregate_ptrs, &next->scalar_index,
                           &next->aggregate_index);
  }

  // Built-in collations first unless overridden by a custom collation of the same name.
  next->owned_collations = custom_collations_;
  const auto has_custom_collation = [&](std::string_view name) {
    return std::ranges::any_of(next->owned_collations, [&](const std::shared_ptr<Collation>& c) {
      return CatalogNamesEqual(c->name(), name);
    });
  };
  next->collations.reserve(3U + next->owned_collations.size());
  if (!has_custom_collation("BINARY")) {
    next->collations.push_back(&BinaryCollation());
  }
  if (!has_custom_collation("NOCASE")) {
    next->collations.push_back(&NoCaseCollation());
  }
  if (!has_custom_collation("RTRIM")) {
    next->collations.push_back(&RTrimCollation());
  }
  for (const std::shared_ptr<Collation>& c : next->owned_collations) {
    next->collations.push_back(c.get());
  }

  // Build VirtualTableRegistry snapshot: core modules (unless overridden/removed) + custom modules
  // + connected virtual tables + eponymous tables.
  const auto& core_vtabs = CoreVirtualTableRegistry();
  const auto has_custom_mod = [&](std::string_view name) {
    return std::ranges::any_of(custom_modules_, [&](const std::shared_ptr<VirtualTableModule>& m) {
      return CatalogNamesEqual(m->name(), name);
    });
  };
  const auto is_removed_core_mod = [&](std::string_view name) {
    return std::ranges::any_of(removed_core_modules_,
                               [&](const std::string& r) { return CatalogNamesEqual(r, name); });
  };
  std::vector<std::shared_ptr<VirtualTableModule>> all_mods;
  std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> all_epon;
  for (const auto& core_mod : core_vtabs.modules()) {
    if (!has_custom_mod(core_mod->name()) && !is_removed_core_mod(core_mod->name())) {
      all_mods.push_back(core_mod);
      if (auto inst = core_vtabs.FindEponymousTable(core_mod->name()); inst != nullptr) {
        all_epon.emplace_back(std::string{core_mod->name()}, std::move(inst));
      }
    }
  }
  for (const auto& cm : custom_modules_) {
    all_mods.push_back(cm);
  }
  for (const auto& ep : eponymous_tables_) {
    all_epon.push_back(ep);
  }
  std::vector<ConnectedVirtualTableEntry> connected_entries;
  connected_entries.reserve(connected_tables_.size());
  for (const ConnectedVirtualTableRecord& rec : connected_tables_) {
    connected_entries.push_back(rec.entry);
  }
  next->virtual_tables =
      std::make_shared<VirtualTableRegistry>(std::move(all_mods), std::move(connected_entries),
                                             std::move(all_epon), fallback_eponymous_resolver_);

  snapshot_ = std::move(next);
  return {};
} catch (const std::bad_alloc&) {
  return std::unexpected(Error::OutOfMemory());
}

const Collation& ResolveSessionCollation(std::span<const Collation* const> collations,
                                         std::string_view name) noexcept {
  for (const Collation* collation : collations) {
    if (collation != nullptr && CatalogNamesEqual(collation->name(), name)) {
      return *collation;
    }
  }
  if (CatalogNamesEqual(name, "NOCASE")) {
    return NoCaseCollation();
  }
  if (CatalogNamesEqual(name, "RTRIM")) {
    return RTrimCollation();
  }
  return BinaryCollation();
}

}  // namespace modern_sqlite::session_detail
