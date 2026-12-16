#ifndef MODERN_SQLITE_SRC_SESSION_PREPARED_STATEMENT_CACHE_HPP_
#define MODERN_SQLITE_SRC_SESSION_PREPARED_STATEMENT_CACHE_HPP_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/bytecode/program_pool.hpp"
#include "modern_sqlite/transaction/transaction_coordinator.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

template <typename Statement>
inline void CopyParameterNames(const Statement& statement,
                               std::vector<std::optional<std::string>>& output) {
  output.reserve(statement.parameters().size());
  for (const BoundParameter& parameter : statement.parameters()) {
    output.push_back(parameter.name);
  }
}

[[nodiscard]] inline std::vector<std::optional<std::string>> ExtractParameterNames(
    const BoundStatement& statement) {
  std::vector<std::optional<std::string>> result;
  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, BoundSelect> || std::is_same_v<T, BoundInsert> ||
                      std::is_same_v<T, BoundUpdate> || std::is_same_v<T, BoundDelete>) {
          CopyParameterNames(value, result);
        } else if constexpr (std::is_same_v<T, BoundCreateTableAsSelect> ||
                             std::is_same_v<T, BoundAttachDatabase> ||
                             std::is_same_v<T, BoundVacuum>) {
          result = value.parameter_names;
        }
      },
      statement);
  return result;
}

[[nodiscard]] inline StatementAccess ToStatementAccess(ProgramTransactionAccess access) noexcept {
  return access == ProgramTransactionAccess::Write ? StatementAccess::Write : StatementAccess::Read;
}

[[nodiscard]] inline StatementRollbackMode ToRollbackMode(ProgramRollbackMode mode) noexcept {
  return mode == ProgramRollbackMode::StatementScope ? StatementRollbackMode::StatementScope
                                                     : StatementRollbackMode::TransactionScope;
}

struct PreparedStatementExecution {
  PreparedStatementExecution(std::shared_ptr<const SessionRegistrationSnapshot> owned_registrations,
                             std::shared_ptr<BytecodeProgram> owned_program, Vm owned_vm) noexcept
      : registrations(std::move(owned_registrations)),
        program(std::move(owned_program)),
        vm(std::move(owned_vm)),
        uses_virtual_tables(
            program != nullptr &&
            std::ranges::any_of(program->cursors(), [](const ReadCursorDescriptor& c) noexcept {
              return c.storage == CursorStorageKind::VirtualTable;
            })) {}

  PreparedStatementExecution(const PreparedStatementExecution&) = delete;
  PreparedStatementExecution& operator=(const PreparedStatementExecution&) = delete;
  PreparedStatementExecution(PreparedStatementExecution&&) noexcept = default;
  // Deleted so forward-order member move-assignment can never destroy registrations/program
  // before vm. Replace via PreparedStatementExecutionHandle (which resets before emplacing).
  PreparedStatementExecution& operator=(PreparedStatementExecution&&) = delete;
  ~PreparedStatementExecution() = default;

  // registrations and program are declared before vm so VM states release before either drops.
  std::shared_ptr<const SessionRegistrationSnapshot> registrations;
  std::shared_ptr<BytecodeProgram> program;
  Vm vm;
  bool uses_virtual_tables = false;
};

// Inline nullable execution owner with unique_ptr-like move semantics (moved-from is empty)
// so WriteSession::Prepare avoids an extra heap allocation per statement.
class PreparedStatementExecutionHandle final {
 public:
  PreparedStatementExecutionHandle() noexcept = default;
  // NOLINTNEXTLINE(google-explicit-constructor)
  PreparedStatementExecutionHandle(std::nullptr_t) noexcept {}
  explicit PreparedStatementExecutionHandle(PreparedStatementExecution value) noexcept
      : storage_(std::move(value)) {}
  PreparedStatementExecutionHandle(const PreparedStatementExecutionHandle&) = delete;
  PreparedStatementExecutionHandle& operator=(const PreparedStatementExecutionHandle&) = delete;
  PreparedStatementExecutionHandle(PreparedStatementExecutionHandle&& other) noexcept
      : storage_(std::move(other.storage_)) {
    other.storage_.reset();
  }
  PreparedStatementExecutionHandle& operator=(PreparedStatementExecutionHandle&& other) noexcept {
    if (this != &other) {
      // Reset first so old vm is destroyed before old program and registrations.
      storage_.reset();
      if (other.storage_.has_value()) {
        storage_.emplace(std::move(*other.storage_));  // NOLINT(bugprone-unchecked-optional-access)
        other.storage_.reset();
      }
    }
    return *this;
  }
  PreparedStatementExecutionHandle& operator=(std::nullptr_t) noexcept {
    storage_.reset();
    return *this;
  }
  ~PreparedStatementExecutionHandle() = default;

  [[nodiscard]] explicit operator bool() const noexcept { return storage_.has_value(); }
  [[nodiscard]] friend bool operator==(const PreparedStatementExecutionHandle& h,
                                       std::nullptr_t) noexcept {
    return !h.storage_.has_value();
  }
  [[nodiscard]] PreparedStatementExecution* operator->() noexcept {
    assert(storage_.has_value());
    return std::addressof(*storage_);  // NOLINT(bugprone-unchecked-optional-access)
  }
  [[nodiscard]] const PreparedStatementExecution* operator->() const noexcept {
    assert(storage_.has_value());
    return std::addressof(*storage_);  // NOLINT(bugprone-unchecked-optional-access)
  }
  void reset() noexcept { storage_.reset(); }

 private:
  std::optional<PreparedStatementExecution> storage_{};
};

class PreparedReadCache final {
 public:
  static constexpr std::size_t kCapacity = 64U;
  static constexpr std::size_t kNoSlot = std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t kMaxCachedSqlBytes = 4096U;
  static constexpr std::uint32_t kMaxCachedRegisters = 256U;

  struct LookupKey {
    std::string_view source_sql;
    std::uint64_t catalog_generation = 0U;
    std::uint64_t registration_generation = 0U;
    bool allow_virtual_tables = true;
    bool allow_auto_index = false;
    bool reverse_unordered_selects = false;
  };

  struct Hit {
    std::size_t slot = kNoSlot;
    std::size_t consumed_offset = 0U;
    std::string retained_sql;
    std::vector<std::optional<std::string>> parameter_names;
    PreparedStatementExecutionHandle execution;
  };

  PreparedReadCache() = default;
  PreparedReadCache(const PreparedReadCache&) = delete;
  PreparedReadCache& operator=(const PreparedReadCache&) = delete;
  PreparedReadCache(PreparedReadCache&&) = delete;
  PreparedReadCache& operator=(PreparedReadCache&&) = delete;
  ~PreparedReadCache() { Clear(); }

  void Clear() noexcept {
    for (Entry& entry : entries_) {
      entry.Reset();
    }
    set_next_way_.fill(0U);
    admission_ring_.fill(0U);
    size_ = 0U;
  }

  [[nodiscard]] static bool IsCacheableReadProgram(const BytecodeProgram& prog) noexcept {
    if (prog.statement_kind() != ProgramStatementKind::Select ||
        prog.transaction_access() != ProgramTransactionAccess::Read ||
        prog.register_count() > kMaxCachedRegisters) {
      return false;
    }
    for (const ReadCursorDescriptor& c : prog.cursors()) {
      if (c.storage == CursorStorageKind::VirtualTable) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }

  [[nodiscard]] static std::uint64_t HashSql(std::string_view sql) noexcept {
    const char* p = sql.data();
    std::size_t n = sql.size();
    std::uint64_t h =
        14695981039346656037ULL ^ (static_cast<std::uint64_t>(n) * 0x9e3779b97f4a7c15ULL);
    while (n >= 8U) {
      std::uint64_t w = 0U;
      std::memcpy(&w, p, sizeof(w));
      h ^= w;
      h *= 0xbf58476d1ce4e5b9ULL;
      h ^= h >> 31U;
      p += 8U;
      n -= 8U;
    }
    if (n != 0U) {
      std::uint64_t tail = 0U;
      std::memcpy(&tail, p, n);
      h ^= tail;
      h *= 0x94d049bb133111ebULL;
    }
    h ^= h >> 30U;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27U;
    return h;
  }

  [[nodiscard]] bool MightContain(
      std::string_view sql,
      std::optional<std::uint64_t> precomputed_hash = std::nullopt) const noexcept {
    if (size_ == 0U || sql.empty() || sql.size() > kMaxCachedSqlBytes) {
      return false;
    }
    const std::uint64_t hash = precomputed_hash.has_value() ? *precomputed_hash : HashSql(sql);
    const std::size_t base = (static_cast<std::size_t>(hash) & (kSetCount - 1U)) * kWays;
    for (std::size_t way = 0U; way < kWays; ++way) {
      const Entry& entry = entries_[base + way];
      if (entry.occupied && entry.hash == hash && entry.source_sql == sql) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] Result<std::optional<Hit>> Lookup(
      const LookupKey& key, VmLimits vm_limits = {},
      std::optional<std::uint64_t> precomputed_hash = std::nullopt,
      Vm::RecycledStorage* recycled_vm = nullptr) {
    if (size_ == 0U || key.source_sql.empty() || key.source_sql.size() > kMaxCachedSqlBytes) {
      return std::optional<Hit>{};
    }
    const std::uint64_t hash =
        precomputed_hash.has_value() ? *precomputed_hash : HashSql(key.source_sql);
    const std::size_t set_idx = static_cast<std::size_t>(hash) & (kSetCount - 1U);
    const std::size_t base = set_idx * kWays;
    for (std::size_t way = 0U; way < kWays; ++way) {
      const std::size_t slot = base + way;
      Entry& entry = entries_[slot];
      if (entry.occupied && entry.hash == hash &&
          entry.catalog_generation == key.catalog_generation &&
          entry.registration_generation == key.registration_generation &&
          entry.allow_virtual_tables == key.allow_virtual_tables &&
          entry.allow_auto_index == key.allow_auto_index &&
          entry.reverse_unordered_selects == key.reverse_unordered_selects &&
          entry.source_sql == key.source_sql) {
        set_next_way_[set_idx] = static_cast<std::uint8_t>(way ^ 1U);
        PreparedStatementExecutionHandle exec;
        if (entry.recycled_execution != nullptr) {
          exec = std::move(entry.recycled_execution);
        } else {
          auto vm =
              recycled_vm != nullptr
                  ? Vm::CreateReusing(*recycled_vm, *entry.program,
                                      entry.registrations->vm_environment(), vm_limits)
                  : Vm::Create(*entry.program, entry.registrations->vm_environment(), vm_limits);
          if (!vm.has_value()) {
            return std::unexpected(std::move(vm.error()));
          }
          exec = PreparedStatementExecutionHandle{
              PreparedStatementExecution{entry.registrations, entry.program, std::move(*vm)}};
        }
        Hit hit{
            .slot = slot,
            .consumed_offset = entry.consumed_offset,
            .retained_sql = entry.source_sql.substr(0U, entry.consumed_offset),
            .parameter_names = entry.parameter_names,
            .execution = std::move(exec),
        };
        return std::optional<Hit>{std::move(hit)};
      }
    }
    return std::optional<Hit>{};
  }

  // Best-effort insert: swallows std::bad_alloc so caching never introduces OOM failures.
  [[nodiscard]] std::size_t TryInsert(
      const LookupKey& key, std::size_t consumed_offset,
      std::shared_ptr<const SessionRegistrationSnapshot> registrations,
      std::shared_ptr<BytecodeProgram> program,
      const std::vector<std::optional<std::string>>& parameter_names,
      std::optional<std::uint64_t> precomputed_hash = std::nullopt,
      Vm::RecycledStorage* recycled_vm = nullptr,
      RecycledProgramStorage* recycled_program = nullptr) noexcept {
    if (key.source_sql.empty() || key.source_sql.size() > kMaxCachedSqlBytes ||
        consumed_offset > key.source_sql.size() || registrations == nullptr || program == nullptr ||
        program->register_count() > kMaxCachedRegisters) {
      return kNoSlot;
    }
    const std::uint64_t hash =
        precomputed_hash.has_value() ? *precomputed_hash : HashSql(key.source_sql);
    const std::uint64_t adm_tag = hash != 0U ? hash : 1U;
    const std::size_t adm_idx = static_cast<std::size_t>(hash) & (kAdmissionSlots - 1U);
    if (admission_ring_[adm_idx] != adm_tag) {
      admission_ring_[adm_idx] = adm_tag;
      return kNoSlot;
    }
    const std::size_t set_idx = static_cast<std::size_t>(hash) & (kSetCount - 1U);
    const std::size_t base = set_idx * kWays;
    std::size_t chosen_way = set_next_way_[set_idx];
    for (std::size_t way = 0U; way < kWays; ++way) {
      const Entry& cand = entries_[base + way];
      if (!cand.occupied || (cand.hash == hash && cand.source_sql == key.source_sql)) {
        chosen_way = way;
        break;
      }
    }
    const std::size_t slot = base + chosen_way;
    set_next_way_[set_idx] = static_cast<std::uint8_t>(chosen_way ^ 1U);
    try {
      Entry& entry = entries_[slot];
      const bool was_occupied = entry.occupied;
      if (was_occupied) {
        if (entry.recycled_execution != nullptr) {
          if (recycled_vm != nullptr && recycled_vm->empty()) {
            *recycled_vm = std::move(entry.recycled_execution->vm).ReleaseStorageForReuse();
          }
          entry.recycled_execution.reset();
        }
        if (recycled_program != nullptr && recycled_program->empty() && entry.program != nullptr) {
          recycled_program->TryRecycle(entry.program);
        }
      }
      entry.Reset();
      if (was_occupied) {
        --size_;
      }
      entry.hash = hash;
      entry.source_sql.assign(key.source_sql);
      entry.consumed_offset = consumed_offset;
      entry.catalog_generation = key.catalog_generation;
      entry.registration_generation = key.registration_generation;
      entry.allow_virtual_tables = key.allow_virtual_tables;
      entry.allow_auto_index = key.allow_auto_index;
      entry.reverse_unordered_selects = key.reverse_unordered_selects;
      entry.registrations = std::move(registrations);
      entry.program = std::move(program);
      entry.parameter_names = parameter_names;
      entry.occupied = true;
      ++size_;
      return slot;
    } catch (const std::bad_alloc&) {
      entries_[slot].Reset();
      return kNoSlot;
    } catch (const std::length_error&) {
      entries_[slot].Reset();
      return kNoSlot;
    }
  }

  void TryRecycle(std::size_t slot, PreparedStatementExecutionHandle exec,
                  std::uint64_t catalog_generation,
                  std::uint64_t registration_generation) noexcept {
    if (slot >= kCapacity || exec == nullptr) {
      return;
    }
    Entry& entry = entries_[slot];
    if (!entry.occupied || entry.recycled_execution != nullptr ||
        entry.catalog_generation != catalog_generation ||
        entry.registration_generation != registration_generation ||
        entry.program.get() != exec->program.get() || exec->vm.schema_expired() ||
        exec->vm.state() != VmState::Ready) {
      return;
    }
    if (!exec->vm.ClearBindings().has_value()) {
      return;
    }
    entry.recycled_execution = std::move(exec);
  }

 private:
  static constexpr std::size_t kWays = 2U;
  static constexpr std::size_t kSetCount = kCapacity / kWays;
  static constexpr std::size_t kAdmissionSlots = 128U;

  struct Entry {
    std::uint64_t hash = 0U;
    std::string source_sql;
    std::size_t consumed_offset = 0U;
    std::uint64_t catalog_generation = 0U;
    std::uint64_t registration_generation = 0U;
    bool allow_virtual_tables = true;
    bool allow_auto_index = false;
    bool reverse_unordered_selects = false;
    std::shared_ptr<const SessionRegistrationSnapshot> registrations;
    std::shared_ptr<BytecodeProgram> program;
    std::vector<std::optional<std::string>> parameter_names;
    // Declared AFTER registrations & program so recycled VM destroys first.
    PreparedStatementExecutionHandle recycled_execution;
    bool occupied = false;

    void Reset() noexcept {
      recycled_execution.reset();
      program.reset();
      registrations.reset();
      source_sql.clear();
      parameter_names.clear();
      occupied = false;
    }
  };

  std::array<Entry, kCapacity> entries_{};
  std::array<std::uint8_t, kSetCount> set_next_way_{};
  std::array<std::uint64_t, kAdmissionSlots> admission_ring_{};
  std::size_t size_ = 0U;
};

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_PREPARED_STATEMENT_CACHE_HPP_
