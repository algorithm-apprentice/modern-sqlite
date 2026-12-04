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
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"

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

SessionRegistrationTable::SessionRegistrationTable() : snapshot_(DefaultSnapshot()) {}

Status SessionRegistrationTable::RegisterScalar(std::string name, FunctionArity arity,
                                                FunctionDeterminism determinism,
                                                CustomScalarFunctionCallback callback,
                                                std::shared_ptr<void> user_data) try {
  if (name.empty() || callback == nullptr) {
    return std::unexpected(
        Error::Create(ErrorCode::kMisuse, "custom scalar function requires name and callback"));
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
        ErrorCode::kMisuse, "custom aggregate function requires name, step, and finalize"));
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
    return std::unexpected(Error::Create(ErrorCode::kMisuse, "function name cannot be empty"));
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
    return std::unexpected(
        Error::Create(ErrorCode::kMisuse, "collation requires a non-empty name"));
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
    return std::unexpected(Error::Create(ErrorCode::kMisuse, "collation name cannot be empty"));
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
  next->scalars.reserve(core.functions().size() + custom_scalars_.size());
  for (const ScalarFunction& builtin : core.functions()) {
    if (!is_overridden_or_deleted(builtin.name(), builtin.arity())) {
      next->scalars.push_back(builtin);
    }
  }
  std::size_t name_idx = 0U;
  for (const CustomScalarEntry& entry : custom_scalars_) {
    next->scalars.emplace_back(next->owned_names[name_idx++], entry.arity, entry.determinism,
                               FunctionCollationUse::kNone, entry.callback, entry.user_data.get());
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

  next->registry.emplace(next->scalars, next->aggregate_ptrs);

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
