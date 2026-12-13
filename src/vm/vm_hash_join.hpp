#ifndef MODERN_SQLITE_SRC_VM_VM_HASH_JOIN_HPP_
#define MODERN_SQLITE_SRC_VM_VM_HASH_JOIN_HPP_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite::vm_detail {

enum class HashJoinCollationKind : std::uint8_t {
  Binary = 0,
  NoCase = 1,
  RTrim = 2,
  Custom = 3,
};

struct ResolvedHashJoinKeyColumn {
  const Collation* collation = nullptr;
  HashJoinCollationKind kind = HashJoinCollationKind::Binary;
  BytecodeSortOrder order = BytecodeSortOrder::Ascending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::First;
  bool reject_null = true;
};

struct ResolvedHashJoinConfig {
  std::vector<ResolvedHashJoinKeyColumn> key_columns{};
  std::uint32_t key_count = 0;
  std::uint32_t total_field_count = 0;
  bool single_binary_key = false;
  bool all_keys_builtin_collation = false;
  bool any_reject_null = false;
  bool check_deferred_overflow = false;
};

struct RuntimeHashJoinOptions {
  std::size_t max_value_bytes = 0;
  std::size_t memory_budget_bytes = 0;
  bool file_spill_enabled = false;
};

class RuntimeHashJoin final {
 public:
  static constexpr std::uint32_t kEmptyNode = std::numeric_limits<std::uint32_t>::max();

  enum class State : std::uint8_t {
    Building = 0,
    Ready = 1,
    Empty = 2,
  };

  struct FastIntSlot {
    std::int64_t key = 0;
    std::uint32_t row_index = kEmptyNode;
    std::uint32_t next_dup = kEmptyNode;
  };

  struct ChainNode {
    std::uint64_t hash = 0;
    std::int64_t int_key = 0;
    std::uint32_t next = kEmptyNode;
    std::uint8_t is_int_key = 0;
  };

  using SpillStorageProvider = std::function<Result<StatementTemporaryStorage*>()>;

  RuntimeHashJoin(const ResolvedHashJoinConfig& config, RecordCodecOptions record_options,
                  RuntimeHashJoinOptions options) noexcept;

  [[nodiscard]] bool is_sealed() const noexcept { return state_ != State::Building; }
  [[nodiscard]] bool is_empty() const noexcept { return state_ == State::Empty; }
  [[nodiscard]] bool is_null_row() const noexcept { return null_row_; }

  void SetNullRow(bool enabled) noexcept {
    null_row_ = enabled;
    if (enabled) {
      current_row_ = kEmptyNode;
      next_row_ = kEmptyNode;
      active_probe_fast_int_ = false;
      spill_cur_overflow_ = false;
    }
  }

  [[nodiscard]] bool current_row_overflowed() const noexcept {
    if (null_row_) {
      return false;
    }
    if (spill_relation_.has_value()) {
      return spill_cur_overflow_;
    }
    return !overflow_rows_.empty() && current_row_ < overflow_rows_.size() &&
           overflow_rows_[current_row_] != 0U;
  }

  // Ultra-fast single-hop open-addressed inline probe for single-column BINARY integer equi-joins
  // where every build key is an integer. Returns true if handled completely (with match outcome in
  // `found_out`), or false to delegate to general Probe().
  [[nodiscard]] bool TryProbeFastInt(const SqlValue& key_val, bool& found_out) noexcept {
    if (int_slots_.empty() || spill_relation_.has_value() || state_ != State::Ready) {
      return false;
    }
    null_row_ = false;
    const auto key_opt = key_val.integer_value();
    if (!key_opt.has_value()) {
      if (key_val.type() == SqlValueType::Null) {
        current_row_ = kEmptyNode;
        next_row_ = kEmptyNode;
        active_probe_fast_int_ = false;
        found_out = false;
        return true;
      }
      return false;
    }
    return ProbeInt64Direct(*key_opt, found_out);
  }

  [[nodiscard]] bool ProbeInt64Direct(std::int64_t key, bool& found_out) noexcept {
    const std::size_t mask = int_slots_.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(MixInt64(key)) & mask;
    while (true) {
      const FastIntSlot& s = int_slots_[slot];
      if (s.row_index == kEmptyNode) {
        current_row_ = kEmptyNode;
        next_row_ = kEmptyNode;
        active_probe_fast_int_ = false;
        found_out = false;
        return true;
      }
      if (s.key == key) {
        current_row_ = s.row_index;
        next_row_ = s.next_dup;
        active_probe_fast_int_ = true;
        found_out = true;
        return true;
      }
      slot = (slot + 1U) & mask;
    }
  }

  // Ultra-fast inline continuation for TryProbeFastInt matches (and virtual-NULL rows).
  [[nodiscard]] bool TryNextFastInt(bool& found_out) noexcept {
    if (null_row_) {
      null_row_ = false;
      current_row_ = kEmptyNode;
      next_row_ = kEmptyNode;
      active_probe_fast_int_ = false;
      found_out = false;
      return true;
    }
    if (active_probe_fast_int_) {
      if (next_row_ == kEmptyNode) {
        current_row_ = kEmptyNode;
        active_probe_fast_int_ = false;
        found_out = false;
        return true;
      }
      current_row_ = next_row_;
      next_row_ = int_dup_next_[current_row_];
      found_out = true;
      return true;
    }
    if (!spill_relation_.has_value() && current_row_ != kEmptyNode &&
        nodes_[current_row_].next == kEmptyNode) {
      current_row_ = kEmptyNode;
      found_out = false;
      return true;
    }
    return false;
  }

  // Returns nullptr when positioned on a LEFT JOIN virtual-NULL row.
  [[nodiscard]] const SqlValue* TryCurrentFieldFast(std::uint32_t field) const noexcept {
    if (null_row_) {
      return nullptr;
    }
    if (!spill_relation_.has_value()) {
      return &row_values_[static_cast<std::size_t>(current_row_) * config_->total_field_count +
                          field];
    }
    return &spill_cur_row_[field];
  }

  [[nodiscard]] Status Build(std::span<const SqlValue> values,
                             const SpillStorageProvider& spill_provider,
                             bool row_overflowed = false);
  [[nodiscard]] Status Seal(const SpillStorageProvider& spill_provider);
  [[nodiscard]] Result<bool> Probe(std::span<const SqlValue> keys);
  [[nodiscard]] Result<bool> Next();
  void Close() noexcept;

  [[nodiscard]] static constexpr std::uint64_t MixInt64(std::int64_t value) noexcept {
    auto x = static_cast<std::uint64_t>(value);
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31U);
  }

 private:
  [[nodiscard]] std::uint64_t HashKeys(std::span<const SqlValue> keys) const noexcept;
  [[nodiscard]] bool KeysEqual(std::span<const SqlValue> left,
                               std::span<const SqlValue> right) const noexcept;
  [[nodiscard]] Status EnsureSpillRelation(const SpillStorageProvider& spill_provider);
  [[nodiscard]] Status InsertSpillRow(std::span<const SqlValue> values, bool row_overflowed);
  [[nodiscard]] Status DecodeCurrentSpillRow(EphemeralRelation& relation);

  const ResolvedHashJoinConfig* config_ = nullptr;
  RecordCodecOptions record_options_{};
  std::size_t max_value_bytes_ = 0;
  std::size_t memory_budget_bytes_ = 0;
  bool file_spill_enabled_ = false;

  State state_ = State::Building;
  bool all_keys_integer_ = false;
  bool null_row_ = false;
  std::size_t row_count_ = 0;
  std::size_t estimated_bytes_ = 0;
  std::int64_t spill_seq_ = 0;

  std::vector<SqlValue> row_values_{};
  std::vector<SqlValue> build_scratch_{};
  std::vector<FastIntSlot> int_slots_{};
  std::vector<std::uint32_t> int_dup_next_{};
  std::vector<std::uint32_t> heads_{};
  std::vector<ChainNode> nodes_{};

  std::uint32_t current_row_ = kEmptyNode;
  std::uint32_t next_row_ = kEmptyNode;
  std::uint64_t active_probe_hash_ = 0;
  std::int64_t active_probe_int_key_ = 0;
  bool active_probe_fast_int_ = false;
  std::vector<SqlValue> active_probe_keys_{};

  std::optional<EphemeralRelation> spill_relation_{};
  std::vector<SqlValue> spill_insert_buf_{};
  std::vector<SqlValue> spill_cur_row_{};
  std::vector<std::uint8_t> overflow_rows_{};
  bool spill_cur_overflow_ = false;
};

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_HASH_JOIN_HPP_
