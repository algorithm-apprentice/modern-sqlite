#ifndef MODERN_SQLITE_SRC_SESSION_SESSION_REGISTRATIONS_HPP_
#define MODERN_SQLITE_SRC_SESSION_SESSION_REGISTRATIONS_HPP_

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_select.hpp"
#include "modern_sqlite/optimizer/physical_plan.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/virtual_table.hpp"
#include "modern_sqlite/vm/vm.hpp"

namespace modern_sqlite {
class BtreeDatabase;
class TemporaryStorageFactory;
}  // namespace modern_sqlite

namespace modern_sqlite::session_detail {

// Immutable snapshot of active functions and collations for one session generation.
// Retained via shared_ptr by compiled statements so re-registering or deleting a
// function/collation never dangles pointers held by an existing VM.
struct SessionRegistrationSnapshot final {
  SessionRegistrationSnapshot() = default;
  SessionRegistrationSnapshot(const SessionRegistrationSnapshot&) = delete;
  SessionRegistrationSnapshot& operator=(const SessionRegistrationSnapshot&) = delete;
  SessionRegistrationSnapshot(SessionRegistrationSnapshot&&) = delete;
  SessionRegistrationSnapshot& operator=(SessionRegistrationSnapshot&&) = delete;
  ~SessionRegistrationSnapshot() = default;

  std::uint64_t generation = 0U;
  std::vector<std::string> owned_names;
  std::vector<ScalarFunction> scalars;
  std::vector<std::unique_ptr<AggregateFunction>> owned_aggregates;
  std::vector<const AggregateFunction*> aggregate_ptrs;
  FunctionLookupIndex scalar_index;
  FunctionLookupIndex aggregate_index;
  std::optional<FunctionRegistry> registry;
  std::vector<std::shared_ptr<Collation>> owned_collations;
  std::vector<const Collation*> collations;
  std::vector<std::shared_ptr<void>> user_data_keepers;
  std::shared_ptr<const VirtualTableRegistry> virtual_tables;

  [[nodiscard]] const FunctionRegistry& function_registry() const noexcept {
    return registry.has_value() ? *registry : CoreFunctionRegistry();
  }
  [[nodiscard]] std::span<const Collation* const> collation_span() const noexcept {
    return collations;
  }
  [[nodiscard]] const VirtualTableRegistry* virtual_table_registry() const noexcept {
    return virtual_tables != nullptr ? virtual_tables.get() : &CoreVirtualTableRegistry();
  }
  [[nodiscard]] BindEnvironment bind_environment() const noexcept {
    return BindEnvironment{function_registry(), collations, generation, virtual_tables.get()};
  }
  [[nodiscard]] VmEnvironment vm_environment() const noexcept {
    return VmEnvironment{function_registry(), collations, virtual_tables.get()};
  }
  [[nodiscard]] OptimizerOptions optimizer_options() const noexcept {
    return OptimizerOptions{.virtual_tables = virtual_tables.get()};
  }
};

class SessionRegistrationTable final {
 public:
  SessionRegistrationTable();

  [[nodiscard]] std::shared_ptr<const SessionRegistrationSnapshot> snapshot() const noexcept {
    return snapshot_;
  }
  [[nodiscard]] std::uint64_t generation() const noexcept { return snapshot_->generation; }

  [[nodiscard]] Status RegisterScalar(std::string name, FunctionArity arity,
                                      FunctionDeterminism determinism,
                                      CustomScalarFunctionCallback callback,
                                      std::shared_ptr<void> user_data);
  [[nodiscard]] Status RegisterAggregate(std::string name, FunctionArity arity,
                                         FunctionDeterminism determinism,
                                         CustomAggregateHooks hooks,
                                         std::shared_ptr<void> user_data);
  [[nodiscard]] Status RemoveFunction(std::string_view name, std::optional<FunctionArity> arity);
  [[nodiscard]] Status RegisterCollation(std::shared_ptr<Collation> collation);
  [[nodiscard]] Status RemoveCollation(std::string_view name);
  [[nodiscard]] Status RegisterModule(std::shared_ptr<VirtualTableModule> module);
  [[nodiscard]] Status RemoveModule(std::string_view name);
  [[nodiscard]] Status DropModules(std::span<const std::string_view> keep_names);
  [[nodiscard]] Status SetFallbackEponymousResolver(
      std::shared_ptr<const EponymousTableResolver> resolver);
  [[nodiscard]] Status SetConnectedVirtualTable(std::string table_name, std::string module_name,
                                                std::vector<std::string> module_arguments,
                                                std::shared_ptr<VirtualTable> instance,
                                                std::uint64_t data_version = 0U,
                                                RootPageId shadow_root_page = {},
                                                std::uint64_t mutation_generation = 0U,
                                                std::vector<RootPageId> shadow_root_pages = {});
  struct ShadowSyncStamp {
    std::uint64_t data_version = 0U;
    std::uint64_t mutation_generation = 0U;
  };
  void StampShadowVirtualTableSynced(
      ShadowSyncStamp stamp,
      std::span<const std::shared_ptr<VirtualTable>> committed_instances) noexcept;
  [[nodiscard]] Status RemoveConnectedVirtualTable(std::string_view table_name);
  [[nodiscard]] Status RemoveConnectedVirtualTableIfMatches(std::string_view table_name,
                                                            const VirtualTable* instance);
  [[nodiscard]] Status ClearConnectedVirtualTables();
  void DisconnectAllVirtualTables() noexcept;
  [[nodiscard]] std::shared_ptr<VirtualTableModule> FindModule(std::string_view name) const;
  [[nodiscard]] std::shared_ptr<VirtualTable> FindConnectedVirtualTable(
      std::string_view table_name) const;
  struct ConnectedVirtualTableSnapshot {
    ConnectedVirtualTableEntry entry{};
    std::uint64_t synced_data_version = 0U;
    std::uint64_t synced_mutation_generation = 0U;
    RootPageId shadow_root_page{};
    std::vector<RootPageId> shadow_root_pages{};
  };
  [[nodiscard]] std::optional<ConnectedVirtualTableSnapshot> FindConnectedVirtualTableSnapshot(
      std::string_view table_name) const;
  [[nodiscard]] bool has_shadow_tables() const noexcept { return has_shadow_tables_; }
  [[nodiscard]] bool MayTouchShadowTables(const BytecodeProgram& program) const noexcept;
  [[nodiscard]] bool MayTouchShadowTableRoot(std::uint16_t database_index,
                                             RootPageId root_page) const noexcept;
  [[nodiscard]] bool has_connected_virtual_tables() const noexcept {
    return !connected_tables_.empty();
  }
  [[nodiscard]] bool NeedsShadowVirtualTableSync(
      std::uint64_t live_data_version,
      std::optional<std::uint64_t> live_mutation_generation = std::nullopt,
      std::span<const std::shared_ptr<VirtualTable>> skip_reload_instances = {}) const noexcept;
  [[nodiscard]] Status SyncConnectedVirtualTables(
      const CatalogSnapshotPtr& catalog, BtreeDatabase* database = nullptr,
      std::uint32_t schema_format = 4U, std::optional<std::uint64_t> data_version = std::nullopt,
      std::span<const std::shared_ptr<VirtualTable>> skip_reload_instances = {},
      std::optional<std::uint64_t> mutation_generation = std::nullopt,
      const TemporaryStorageFactory* temporary_storage = nullptr);

 private:
  struct CustomScalarEntry {
    std::string name;
    FunctionArity arity = FunctionArity::AtLeast(0);
    FunctionDeterminism determinism = FunctionDeterminism::NonDeterministic;
    CustomScalarFunctionCallback callback = nullptr;
    std::shared_ptr<void> user_data;
  };

  struct CustomAggregateEntry {
    std::string name;
    FunctionArity arity = FunctionArity::AtLeast(0);
    FunctionDeterminism determinism = FunctionDeterminism::NonDeterministic;
    CustomAggregateHooks hooks{};
    std::shared_ptr<void> user_data;
  };

  struct DeletedBuiltinEntry {
    std::string name;
    std::optional<FunctionArity> arity;
  };

  struct ConnectedVirtualTableRecord {
    ConnectedVirtualTableEntry entry{};
    bool is_shadow = false;
    bool has_external_content = false;
    bool needs_load = false;
    std::uint64_t synced_data_version = 0U;
    std::uint64_t synced_mutation_generation = 0U;
    RootPageId shadow_root_page{};
    std::vector<RootPageId> shadow_root_pages{};
  };

  void RefreshShadowFlags() noexcept;
  [[nodiscard]] Status RebuildSnapshot();

  std::uint64_t next_generation_ = 1U;
  std::vector<CustomScalarEntry> custom_scalars_;
  std::vector<CustomAggregateEntry> custom_aggregates_;
  std::vector<DeletedBuiltinEntry> deleted_builtins_;
  std::vector<std::shared_ptr<Collation>> custom_collations_;
  std::vector<std::shared_ptr<VirtualTableModule>> custom_modules_;
  std::vector<std::string> removed_core_modules_;
  std::vector<std::pair<std::string, std::shared_ptr<VirtualTable>>> eponymous_tables_;
  std::vector<ConnectedVirtualTableRecord> connected_tables_;
  std::vector<std::string> connecting_vtabs_;
  std::shared_ptr<const EponymousTableResolver> fallback_eponymous_resolver_;
  bool has_shadow_tables_ = false;
  bool has_external_content_shadow_tables_ = false;
  std::shared_ptr<const SessionRegistrationSnapshot> fallback_snapshot_;
  std::shared_ptr<const SessionRegistrationSnapshot> snapshot_;
};

[[nodiscard]] const Collation& ResolveSessionCollation(std::span<const Collation* const> collations,
                                                       std::string_view name) noexcept;

[[nodiscard]] inline BindEnvironment BindEnvOrCore(
    const SessionRegistrationSnapshot* registrations) noexcept {
  return registrations != nullptr ? registrations->bind_environment() : BindEnvironment::Core();
}

[[nodiscard]] inline VmEnvironment VmEnvOrCore(
    const SessionRegistrationSnapshot* registrations) noexcept {
  return registrations != nullptr ? registrations->vm_environment() : VmEnvironment::Core();
}

[[nodiscard]] inline OptimizerOptions OptimizerOptionsOrCore(
    const SessionRegistrationSnapshot* registrations) noexcept {
  return registrations != nullptr ? registrations->optimizer_options() : OptimizerOptions{};
}

[[nodiscard]] inline std::span<const Collation* const> CollationsOrEmpty(
    const SessionRegistrationSnapshot* registrations) noexcept {
  return registrations != nullptr ? registrations->collation_span()
                                  : std::span<const Collation* const>{};
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_SESSION_REGISTRATIONS_HPP_
