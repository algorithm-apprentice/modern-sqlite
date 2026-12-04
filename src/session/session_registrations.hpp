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
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/vm/vm.hpp"

namespace modern_sqlite::session_detail {

// Immutable snapshot of active functions and collations for one session generation.
// Retained via shared_ptr by compiled statements so re-registering or deleting a
// function/collation never dangles pointers held by an existing VM.
struct SessionRegistrationSnapshot final {
  std::uint64_t generation = 0U;
  std::vector<std::string> owned_names;
  std::vector<ScalarFunction> scalars;
  std::vector<std::unique_ptr<AggregateFunction>> owned_aggregates;
  std::vector<const AggregateFunction*> aggregate_ptrs;
  std::optional<FunctionRegistry> registry;
  std::vector<std::shared_ptr<Collation>> owned_collations;
  std::vector<const Collation*> collations;
  std::vector<std::shared_ptr<void>> user_data_keepers;

  [[nodiscard]] const FunctionRegistry& function_registry() const noexcept {
    return registry.has_value() ? *registry : CoreFunctionRegistry();
  }
  [[nodiscard]] std::span<const Collation* const> collation_span() const noexcept {
    return collations;
  }
  [[nodiscard]] BindEnvironment bind_environment() const noexcept {
    return BindEnvironment{function_registry(), collations, generation};
  }
  [[nodiscard]] VmEnvironment vm_environment() const noexcept {
    return VmEnvironment{function_registry(), collations};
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

 private:
  struct CustomScalarEntry {
    std::string name;
    FunctionArity arity = FunctionArity::AtLeast(0);
    FunctionDeterminism determinism = FunctionDeterminism::kNonDeterministic;
    CustomScalarFunctionCallback callback = nullptr;
    std::shared_ptr<void> user_data;
  };

  struct CustomAggregateEntry {
    std::string name;
    FunctionArity arity = FunctionArity::AtLeast(0);
    FunctionDeterminism determinism = FunctionDeterminism::kNonDeterministic;
    CustomAggregateHooks hooks{};
    std::shared_ptr<void> user_data;
  };

  struct DeletedBuiltinEntry {
    std::string name;
    std::optional<FunctionArity> arity;
  };

  [[nodiscard]] Status RebuildSnapshot();

  std::uint64_t next_generation_ = 1U;
  std::vector<CustomScalarEntry> custom_scalars_;
  std::vector<CustomAggregateEntry> custom_aggregates_;
  std::vector<DeletedBuiltinEntry> deleted_builtins_;
  std::vector<std::shared_ptr<Collation>> custom_collations_;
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

[[nodiscard]] inline std::span<const Collation* const> CollationsOrEmpty(
    const SessionRegistrationSnapshot* registrations) noexcept {
  return registrations != nullptr ? registrations->collation_span()
                                  : std::span<const Collation* const>{};
}

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_SESSION_REGISTRATIONS_HPP_
