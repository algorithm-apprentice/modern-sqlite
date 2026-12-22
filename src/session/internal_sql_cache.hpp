#ifndef MODERN_SQLITE_SRC_SESSION_INTERNAL_SQL_CACHE_HPP_
#define MODERN_SQLITE_SRC_SESSION_INTERNAL_SQL_CACHE_HPP_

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

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/catalog/catalog.hpp"
#include "modern_sqlite/vm/vm.hpp"
#include "session_registrations.hpp"

namespace modern_sqlite::session_detail {

struct CompiledInternalProgram final {
  // registrations is declared before program so any Vm holding this shared_ptr drops before both.
  std::shared_ptr<const SessionRegistrationSnapshot> registrations{};
  std::unique_ptr<BytecodeProgram> program{};
  std::uint32_t user_parameter_count = 0U;
  std::vector<TriggerBoundValueSlot> trigger_slots{};
  std::vector<std::string> column_names{};
};

struct TriggerRowSchemaKey final {
  std::vector<std::string> column_names{};
  std::vector<TypeAffinity> column_affinities{};
  std::vector<std::string> column_collations{};
  std::vector<bool> merged_using_hidden{};
  std::optional<std::size_t> rowid_alias{};
  bool has_rowid = true;
  bool duplicate_columns_ambiguous = false;

  [[nodiscard]] static bool StringVectorsEqual(const std::vector<std::string>& a,
                                               const std::vector<std::string>& b) noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i) {
      if (a[i] != b[i]) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static bool AffinityVectorsEqual(const std::vector<TypeAffinity>& a,
                                                 const std::vector<TypeAffinity>& b) noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i) {
      if (a[i] != b[i]) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static bool BoolVectorsEqual(const std::vector<bool>& a,
                                             const std::vector<bool>& b) noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i) {
      if (a[i] != b[i]) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] bool Matches(const TriggerRowValues& live) const noexcept {
    return rowid_alias == live.rowid_alias && has_rowid == live.has_rowid &&
           duplicate_columns_ambiguous == live.duplicate_columns_ambiguous &&
           StringVectorsEqual(column_names, live.column_names) &&
           AffinityVectorsEqual(column_affinities, live.column_affinities) &&
           StringVectorsEqual(column_collations, live.column_collations) &&
           BoolVectorsEqual(merged_using_hidden, live.merged_using_hidden);
  }

  [[nodiscard]] static TriggerRowSchemaKey From(const TriggerRowValues& live) {
    return TriggerRowSchemaKey{
        .column_names = live.column_names,
        .column_affinities = live.column_affinities,
        .column_collations = live.column_collations,
        .merged_using_hidden = live.merged_using_hidden,
        .rowid_alias = live.rowid_alias,
        .has_rowid = live.has_rowid,
        .duplicate_columns_ambiguous = live.duplicate_columns_ambiguous,
    };
  }
};

struct TriggerNamedRowSchemaKey final {
  std::string schema_name{};
  std::string qualifier{};
  std::optional<TriggerRowSchemaKey> row{};

  [[nodiscard]] bool Matches(const TriggerNamedRow& live) const noexcept {
    if (schema_name != live.schema_name || qualifier != live.qualifier ||
        row.has_value() != (live.row != nullptr)) {
      return false;
    }
    return !row.has_value() || row->Matches(*live.row);
  }
};

struct TriggerContextSchemaKey final {
  ConflictAction conflict_override = ConflictAction::Default;
  std::string returning_schema_name{};
  std::string returning_table_name{};
  std::optional<TriggerRowSchemaKey> old_row{};
  std::optional<TriggerRowSchemaKey> new_row{};
  std::optional<TriggerRowSchemaKey> excluded_row{};
  std::optional<TriggerRowSchemaKey> returning_row{};
  std::vector<TriggerNamedRowSchemaKey> extra_outer_rows{};

  [[nodiscard]] static bool MatchesOptionalRow(const std::optional<TriggerRowSchemaKey>& stored,
                                               const TriggerRowValues* live) noexcept {
    if (stored.has_value() != (live != nullptr)) {
      return false;
    }
    return !stored.has_value() || stored->Matches(*live);
  }

  [[nodiscard]] bool Matches(const TriggerBindContext& live) const noexcept {
    if (conflict_override != live.conflict_override ||
        returning_schema_name != live.returning_schema_name ||
        returning_table_name != live.returning_table_name ||
        extra_outer_rows.size() != live.extra_outer_rows.size() ||
        !MatchesOptionalRow(old_row, live.old_row) || !MatchesOptionalRow(new_row, live.new_row) ||
        !MatchesOptionalRow(excluded_row, live.excluded_row) ||
        !MatchesOptionalRow(returning_row, live.returning_row)) {
      return false;
    }
    for (std::size_t i = 0U; i < extra_outer_rows.size(); ++i) {
      if (!extra_outer_rows[i].Matches(live.extra_outer_rows[i])) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static TriggerContextSchemaKey From(const TriggerBindContext& live) {
    TriggerContextSchemaKey key{
        .conflict_override = live.conflict_override,
        .returning_schema_name = std::string{live.returning_schema_name},
        .returning_table_name = std::string{live.returning_table_name},
    };
    if (live.old_row != nullptr) {
      key.old_row = TriggerRowSchemaKey::From(*live.old_row);
    }
    if (live.new_row != nullptr) {
      key.new_row = TriggerRowSchemaKey::From(*live.new_row);
    }
    if (live.excluded_row != nullptr) {
      key.excluded_row = TriggerRowSchemaKey::From(*live.excluded_row);
    }
    if (live.returning_row != nullptr) {
      key.returning_row = TriggerRowSchemaKey::From(*live.returning_row);
    }
    key.extra_outer_rows.reserve(live.extra_outer_rows.size());
    for (const TriggerNamedRow& extra : live.extra_outer_rows) {
      TriggerNamedRowSchemaKey item{
          .schema_name = std::string{extra.schema_name},
          .qualifier = std::string{extra.qualifier},
      };
      if (extra.row != nullptr) {
        item.row = TriggerRowSchemaKey::From(*extra.row);
      }
      key.extra_outer_rows.push_back(std::move(item));
    }
    return key;
  }
};

class InternalSqlCache final {
 public:
  static constexpr std::size_t kSetCount = 16U;
  static constexpr std::size_t kWays = 4U;
  static constexpr std::size_t kCapacity = kSetCount * kWays;
  static constexpr std::size_t kNoSlot = std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t kMaxCachedSqlBytes = 4096U;
  static constexpr std::uint32_t kMaxCachedRegisters = 512U;

  struct LookupKey {
    std::string_view sql{};
    std::uint64_t catalog_generation = 0U;
    CatalogVersion catalog_version{};
    std::uint64_t registration_generation = 0U;
    VmLimits vm_limits{};
    bool expect_mutation = false;
    bool allow_auto_index = false;
    bool reverse_unordered_selects = false;
    bool limits_checked = false;
    std::size_t synthetic_parameter_count = 0U;
    const TriggerBindContext* trigger_bind_context = nullptr;
  };

  struct BorrowedExecution final {
    BorrowedExecution() noexcept = default;
    BorrowedExecution(std::size_t borrowed_slot,
                      std::shared_ptr<const CompiledInternalProgram> owned_compiled,
                      std::optional<Vm> owned_vm) noexcept
        : slot(borrowed_slot), compiled(std::move(owned_compiled)), vm(std::move(owned_vm)) {}
    BorrowedExecution(const BorrowedExecution&) = delete;
    BorrowedExecution& operator=(const BorrowedExecution&) = delete;
    BorrowedExecution(BorrowedExecution&&) noexcept = default;
    // Deleted so forward-order member move-assignment can never destroy compiled before vm.
    BorrowedExecution& operator=(BorrowedExecution&&) = delete;
    ~BorrowedExecution() = default;

    std::size_t slot = kNoSlot;
    // compiled is declared before vm so vm always drops before program and registrations.
    std::shared_ptr<const CompiledInternalProgram> compiled{};
    std::optional<Vm> vm{};
  };

  InternalSqlCache() = default;
  InternalSqlCache(const InternalSqlCache&) = delete;
  InternalSqlCache& operator=(const InternalSqlCache&) = delete;
  InternalSqlCache(InternalSqlCache&&) = delete;
  InternalSqlCache& operator=(InternalSqlCache&&) = delete;
  ~InternalSqlCache() { Clear(); }

  void Clear() noexcept {
    for (Entry& entry : entries_) {
      entry.Reset();
    }
    set_next_way_.fill(0U);
    size_ = 0U;
  }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }

  [[nodiscard]] static bool IsCacheableProgram(const BytecodeProgram& prog) noexcept {
    if (prog.register_count() > kMaxCachedRegisters) {
      return false;
    }
    for (const ReadCursorDescriptor& c : prog.cursors()) {
      if (c.storage == CursorStorageKind::VirtualTable) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static std::uint64_t Mix(std::uint64_t h, std::uint64_t v) noexcept {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6U) + (h >> 2U);
    return h;
  }

  [[nodiscard]] static std::uint64_t HashBytes(std::uint64_t seed, std::string_view s) noexcept {
    const char* p = s.data();
    std::size_t n = s.size();
    std::uint64_t h = Mix(seed, static_cast<std::uint64_t>(n));
    while (n >= 8U) {
      std::uint64_t w = 0U;
      std::memcpy(&w, p, sizeof(w));
      h = Mix(h, w);
      p += 8U;
      n -= 8U;
    }
    if (n != 0U) {
      std::uint64_t tail = 0U;
      std::memcpy(&tail, p, n);
      h = Mix(h, tail);
    }
    return h;
  }

  [[nodiscard]] static std::uint64_t HashRowSchema(std::uint64_t h,
                                                   const TriggerRowValues* row) noexcept {
    if (row == nullptr) {
      return Mix(h, 0U);
    }
    h = Mix(h, 1U + static_cast<std::uint64_t>(row->column_names.size()));
    h = Mix(h, row->rowid_alias.has_value() ? (*row->rowid_alias + 1U) : 0U);
    h = Mix(h, (row->has_rowid ? 1ULL : 0ULL) | (row->duplicate_columns_ambiguous ? 2ULL : 0ULL));
    for (const std::string& col : row->column_names) {
      h = HashBytes(h, col);
    }
    return h;
  }

  [[nodiscard]] static std::uint64_t ComputeHash(const LookupKey& key) noexcept {
    std::uint64_t h = HashBytes(14695981039346656037ULL, key.sql);
    const std::uint64_t flags =
        (key.expect_mutation ? 1ULL : 0ULL) | (key.allow_auto_index ? 2ULL : 0ULL) |
        (key.reverse_unordered_selects ? 4ULL : 0ULL) | (key.limits_checked ? 8ULL : 0ULL) |
        (key.trigger_bind_context != nullptr ? 16ULL : 0ULL);
    h = Mix(h, flags);
    if (const TriggerBindContext* tc = key.trigger_bind_context; tc != nullptr) {
      h = Mix(h, static_cast<std::uint64_t>(tc->conflict_override));
      h = HashBytes(h, tc->returning_schema_name);
      h = HashBytes(h, tc->returning_table_name);
      h = HashRowSchema(h, tc->old_row);
      h = HashRowSchema(h, tc->new_row);
      h = HashRowSchema(h, tc->excluded_row);
      h = HashRowSchema(h, tc->returning_row);
      h = Mix(h, static_cast<std::uint64_t>(tc->extra_outer_rows.size()));
      for (const TriggerNamedRow& extra : tc->extra_outer_rows) {
        h = HashBytes(h, extra.schema_name);
        h = HashBytes(h, extra.qualifier);
        h = HashRowSchema(h, extra.row);
      }
    }
    return h;
  }

  [[nodiscard]] std::optional<BorrowedExecution> TryBorrow(const LookupKey& key) noexcept {
    if (size_ == 0U || key.sql.empty() || key.sql.size() > kMaxCachedSqlBytes) {
      return std::nullopt;
    }
    const std::uint64_t hash = ComputeHash(key);
    const std::size_t base = (static_cast<std::size_t>(hash) & (kSetCount - 1U)) * kWays;
    for (std::size_t way = 0U; way < kWays; ++way) {
      Entry& entry = entries_[base + way];
      if (!entry.occupied || entry.hash != hash) {
        continue;
      }
      if (!entry.MatchesKey(key)) {
        continue;
      }
      std::optional<Vm> moved_vm;
      if (entry.idle_vm.has_value()) {
        moved_vm = std::move(entry.idle_vm);
        entry.idle_vm.reset();
      }
      return BorrowedExecution{base + way, entry.compiled, std::move(moved_vm)};
    }
    return std::nullopt;
  }

  std::size_t Insert(const LookupKey& key,
                     std::shared_ptr<const CompiledInternalProgram> compiled) noexcept {
    if (compiled == nullptr || compiled->program == nullptr || key.sql.empty() ||
        key.sql.size() > kMaxCachedSqlBytes || !IsCacheableProgram(*compiled->program)) {
      return kNoSlot;
    }
    try {
      const std::uint64_t hash = ComputeHash(key);
      const std::size_t set_idx = static_cast<std::size_t>(hash) & (kSetCount - 1U);
      const std::size_t base = set_idx * kWays;
      std::size_t target = kNoSlot;
      for (std::size_t way = 0U; way < kWays; ++way) {
        const Entry& entry = entries_[base + way];
        if (entry.occupied && entry.hash == hash && entry.MatchesKey(key)) {
          target = base + way;
          break;
        }
        if (!entry.occupied && target == kNoSlot) {
          target = base + way;
        }
      }
      if (target == kNoSlot) {
        const std::size_t victim_way = set_next_way_[set_idx] % kWays;
        set_next_way_[set_idx] = static_cast<std::uint8_t>((victim_way + 1U) % kWays);
        target = base + victim_way;
      }
      std::string owned_sql{key.sql};
      std::optional<TriggerContextSchemaKey> owned_trigger_schema;
      if (key.trigger_bind_context != nullptr) {
        owned_trigger_schema = TriggerContextSchemaKey::From(*key.trigger_bind_context);
      }
      Entry& dst = entries_[target];
      const bool was_occupied = dst.occupied;
      dst.Reset();
      dst.occupied = true;
      dst.hash = hash;
      dst.sql = std::move(owned_sql);
      dst.catalog_generation = key.catalog_generation;
      dst.catalog_version = key.catalog_version;
      dst.registration_generation = key.registration_generation;
      dst.vm_limits = key.vm_limits;
      dst.expect_mutation = key.expect_mutation;
      dst.allow_auto_index = key.allow_auto_index;
      dst.reverse_unordered_selects = key.reverse_unordered_selects;
      dst.limits_checked = key.limits_checked;
      dst.synthetic_parameter_count = key.synthetic_parameter_count;
      dst.trigger_schema = std::move(owned_trigger_schema);
      dst.compiled = std::move(compiled);
      if (!was_occupied) {
        ++size_;
      }
      return target;
    } catch (...) {
      return kNoSlot;
    }
  }

  void ReturnVm(std::size_t slot, const std::shared_ptr<const CompiledInternalProgram>& compiled,
                Vm vm) noexcept {
    if (slot >= kCapacity || compiled == nullptr) {
      return;
    }
    Entry& entry = entries_[slot];
    if (entry.occupied && entry.compiled == compiled && !entry.idle_vm.has_value()) {
      entry.idle_vm.emplace(std::move(vm));
    }
  }

 private:
  struct Entry final {
    bool occupied = false;
    std::uint64_t hash = 0U;
    std::string sql{};
    std::uint64_t catalog_generation = 0U;
    CatalogVersion catalog_version{};
    std::uint64_t registration_generation = 0U;
    VmLimits vm_limits{};
    bool expect_mutation = false;
    bool allow_auto_index = false;
    bool reverse_unordered_selects = false;
    bool limits_checked = false;
    std::size_t synthetic_parameter_count = 0U;
    std::optional<TriggerContextSchemaKey> trigger_schema{};
    // compiled is declared before idle_vm so idle_vm always drops before program/registrations.
    std::shared_ptr<const CompiledInternalProgram> compiled{};
    std::optional<Vm> idle_vm{};

    void Reset() noexcept {
      idle_vm.reset();
      compiled.reset();
      trigger_schema.reset();
      sql.clear();
      occupied = false;
      hash = 0U;
    }

    [[nodiscard]] bool MatchesKey(const LookupKey& key) const noexcept {
      if (expect_mutation != key.expect_mutation || allow_auto_index != key.allow_auto_index ||
          reverse_unordered_selects != key.reverse_unordered_selects ||
          limits_checked != key.limits_checked ||
          (limits_checked && synthetic_parameter_count != key.synthetic_parameter_count) ||
          catalog_generation != key.catalog_generation || catalog_version != key.catalog_version ||
          registration_generation != key.registration_generation ||
          vm_limits.maximum_value_bytes != key.vm_limits.maximum_value_bytes ||
          vm_limits.maximum_instructions_per_step != key.vm_limits.maximum_instructions_per_step ||
          sql != key.sql || trigger_schema.has_value() != (key.trigger_bind_context != nullptr)) {
        return false;
      }
      return !trigger_schema.has_value() || trigger_schema->Matches(*key.trigger_bind_context);
    }
  };

  std::array<Entry, kCapacity> entries_{};
  std::array<std::uint8_t, kSetCount> set_next_way_{};
  std::size_t size_ = 0U;
};

}  // namespace modern_sqlite::session_detail

#endif  // MODERN_SQLITE_SRC_SESSION_INTERNAL_SQL_CACHE_HPP_
