#ifndef MODERN_SQLITE_SRC_VM_VM_HASH_GROUP_HPP_
#define MODERN_SQLITE_SRC_VM_VM_HASH_GROUP_HPP_

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite::vm_detail {

enum class HashGroupCollationKind : std::uint8_t {
  Binary = 0,
  NoCase = 1,
  RTrim = 2,
  Custom = 3,
};

struct ResolvedHashGroupKeyColumn {
  const Collation* collation = nullptr;
  HashGroupCollationKind kind = HashGroupCollationKind::Binary;
  BytecodeSortOrder order = BytecodeSortOrder::Ascending;
  BytecodeNullPlacement null_placement = BytecodeNullPlacement::First;
};

struct ResolvedHashGroupAggregate {
  const AggregateFunction* function = nullptr;
  const Collation* collation = nullptr;
  std::uint32_t arg_count = 0;
  std::uint32_t arg_offset = 0;
  std::uint32_t filter_offset = 0;
  bool has_filter = false;
  bool defer_integer_overflow = false;
};

struct ResolvedHashGroupConfig {
  std::vector<ResolvedHashGroupKeyColumn> key_columns{};
  std::vector<ResolvedHashGroupAggregate> aggregates{};
  std::uint32_t key_count = 0;
  std::uint32_t rep_count = 0;
  std::uint32_t step_value_count = 0;
  std::uint32_t output_field_count = 0;
  bool single_binary_key = false;
  bool all_keys_builtin_collation = false;
  bool all_aggregates_pure_builtin = false;
  bool any_defer_integer_overflow = false;
};

struct RuntimeHashGroupOptions {
  std::size_t max_value_bytes = 0;
  std::size_t memory_budget_bytes = 0;
  bool file_spill_enabled = false;
};

class RuntimeHashGroup final {
 public:
  static constexpr std::uint32_t kEmptyBucket = std::numeric_limits<std::uint32_t>::max();
  static constexpr std::size_t kMaxInMemoryGroups = 65536U;

  struct Bucket {
    std::uint64_t hash = 0;
    std::int64_t int_key = 0;
    std::uint32_t group_index = kEmptyBucket;
    std::uint8_t is_int_key = 0;
  };

  struct FastMissHint {
    std::uint64_t hash = 0;
    std::size_t slot = 0;
    bool valid = false;
  };

  struct TextKeySpan {
    std::uint32_t offset = 0;
    std::uint32_t len = 0;
    std::uint8_t subtype = 0;
  };

  using SpillStorageProvider = std::function<Result<StatementTemporaryStorage*>()>;

  RuntimeHashGroup(const ResolvedHashGroupConfig& config, RecordCodecOptions record_options,
                   RuntimeHashGroupOptions options) noexcept;

  // Ultra-fast zero-allocation inline path for single-column BINARY integer group keys hitting an
  // existing group. Returns true if the group was found and all aggregates were stepped (with any
  // slow-aggregate error reported via `status_out`), or false if the key missed / is non-integer
  // (guaranteed zero side effects on false).
  [[nodiscard]] bool TryStepFastIntHit(std::span<const SqlValue> values, Status& status_out,
                                       bool* used_slow_out = nullptr) {
    if (!config_->single_binary_key || buckets_.empty()) {
      return false;
    }
    const auto key_opt = values[0].integer_value();
    if (!key_opt.has_value()) {
      return false;
    }
    const std::int64_t key = *key_opt;
    const std::uint64_t h = MixInt64(key);
    const std::size_t mask = buckets_.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(h) & mask;
    while (true) {
      const Bucket& b = buckets_[slot];
      if (b.group_index == kEmptyBucket) {
        return false;
      }
      if (b.is_int_key != 0U && b.int_key == key) {
        const std::size_t agg_count = config_->aggregates.size();
        const std::size_t base = static_cast<std::size_t>(b.group_index) * agg_count;
        for (std::size_t i = 0U; i < agg_count; ++i) {
          const ResolvedHashGroupAggregate& agg = config_->aggregates[i];
          if (agg.has_filter &&
              EvaluateSqlTruth(values[agg.filter_offset]) != SqlTruthValue::True) {
            continue;
          }
          const std::span<const SqlValue> args =
              agg.arg_count == 0U ? std::span<const SqlValue>{}
                                  : values.subspan(agg.arg_offset, agg.arg_count);
          AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
          if (!(agg.arg_count == 0U && agg.function->TryStepCountStarFast(agg_states_[base + i])) &&
              !agg.function->TryStepFast(agg_states_[base + i], args, effect)) {
            if (used_slow_out != nullptr) {
              *used_slow_out = true;
            }
            status_out = StepAggregatesAt(
                std::span<AggregateState>{agg_states_}.subspan(base, agg_count), values, i);
            return true;
          }
        }
        status_out = {};
        return true;
      }
      slot = (slot + 1U) & mask;
    }
  }

  // Ultra-fast zero-allocation inline path for single-column BINARY TEXT group keys hitting an
  // existing group (with 1-slot consecutive-key cache for clustered outer-join keys). On a hash
  // table miss, optionally records the computed hash and empty slot in `miss_out` so Step() avoids
  // hashing and probing a second time.
  [[nodiscard]] bool TryStepFastTextHit(std::span<const SqlValue> values, Status& status_out,
                                        bool* used_slow_out = nullptr,
                                        FastMissHint* miss_out = nullptr) {
    if (!config_->single_binary_key || buckets_.empty()) {
      return false;
    }
    const auto key_opt = values[0].text_value();
    if (!key_opt.has_value()) {
      return false;
    }
    const std::string_view key = key_opt->bytes();
    const auto key_matches = [&](std::uint32_t group_index) noexcept -> bool {
      if (text_arena_active_) {
        const TextKeySpan& sp = text_key_spans_[group_index];
        return sp.len == key.size() &&
               (sp.len == 0U ||
                std::memcmp(text_key_arena_.data() + sp.offset, key.data(), sp.len) == 0);
      }
      const auto gk_opt = group_keys_[group_index].text_value();
      return gk_opt.has_value() && gk_opt->bytes() == key;
    };
    const auto step_at = [&](std::uint32_t group_index) -> bool {
      const std::size_t agg_count = config_->aggregates.size();
      const std::size_t base = static_cast<std::size_t>(group_index) * agg_count;
      for (std::size_t i = 0U; i < agg_count; ++i) {
        const ResolvedHashGroupAggregate& agg = config_->aggregates[i];
        if (agg.has_filter && EvaluateSqlTruth(values[agg.filter_offset]) != SqlTruthValue::True) {
          continue;
        }
        const std::span<const SqlValue> args = agg.arg_count == 0U
                                                   ? std::span<const SqlValue>{}
                                                   : values.subspan(agg.arg_offset, agg.arg_count);
        AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
        if (!(agg.arg_count == 0U && agg.function->TryStepCountStarFast(agg_states_[base + i])) &&
            !agg.function->TryStepFast(agg_states_[base + i], args, effect)) {
          if (used_slow_out != nullptr) {
            *used_slow_out = true;
          }
          status_out = StepAggregatesAt(
              std::span<AggregateState>{agg_states_}.subspan(base, agg_count), values, i);
          return true;
        }
      }
      status_out = {};
      return true;
    };
    if (last_text_slot_ < buckets_.size()) {
      const Bucket& cached = buckets_[last_text_slot_];
      if (cached.group_index != kEmptyBucket && cached.is_int_key == 0U &&
          key_matches(cached.group_index)) {
        return step_at(cached.group_index);
      }
    }
    const std::uint64_t h = HashBinaryBytes(key) ^ 0x3333333333333333ULL;
    const std::size_t mask = buckets_.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(h) & mask;
    while (true) {
      const Bucket& b = buckets_[slot];
      if (b.group_index == kEmptyBucket) {
        if (miss_out != nullptr) {
          miss_out->hash = h;
          miss_out->slot = slot;
          miss_out->valid = true;
        }
        return false;
      }
      if (b.is_int_key == 0U && b.hash == h && key_matches(b.group_index)) {
        last_text_slot_ = static_cast<std::uint32_t>(slot);
        return step_at(b.group_index);
      }
      slot = (slot + 1U) & mask;
    }
  }

  [[nodiscard]] Status Step(std::span<const SqlValue> values,
                            const SpillStorageProvider& spill_provider,
                            const FastMissHint* miss_hint = nullptr);
  [[nodiscard]] Result<bool> Rewind();
  [[nodiscard]] Result<bool> Next();
  [[nodiscard]] const SqlValue& field(std::uint32_t index) const noexcept {
    return current_outputs_[index];
  }
  [[nodiscard]] bool current_group_overflowed() const noexcept { return current_group_overflowed_; }
  void Close() noexcept;

  [[nodiscard]] static std::uint64_t HashBinaryBytes(std::string_view bytes) noexcept {
    constexpr std::uint64_t kMul = 0x9e3779b97f4a7c15ULL;
    std::uint64_t h = 0xcbf29ce484222325ULL ^ (static_cast<std::uint64_t>(bytes.size()) * kMul);
    const char* p = bytes.data();
    std::size_t rem = bytes.size();
    while (rem >= 8U) {
      std::uint64_t w = 0U;
      std::memcpy(&w, p, 8U);
      h ^= w;
      h = (h ^ (h >> 30U)) * 0xbf58476d1ce4e5b9ULL;
      p += 8U;
      rem -= 8U;
    }
    if (rem != 0U) {
      std::uint64_t tail = 0U;
      std::memcpy(&tail, p, rem);
      h ^= tail;
      h = (h ^ (h >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    }
    return h ^ (h >> 31U);
  }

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
  [[nodiscard]] std::weak_ordering CompareKeysOrdered(
      std::span<const SqlValue> left, std::span<const SqlValue> right) const noexcept;
  [[nodiscard]] Status StepGroupAggregates(std::size_t group_index,
                                           std::span<const SqlValue> values);
  [[nodiscard]] Status StepAggregatesAt(std::span<AggregateState> states,
                                        std::span<const SqlValue> values,
                                        std::size_t start_index = 0U) const;
  [[nodiscard]] Status GrowTable();
  [[nodiscard]] Status SpillRow(std::span<const SqlValue> values,
                                const SpillStorageProvider& spill_provider);
  [[nodiscard]] Status DecodeCurrentSpillRow(RecordSorter& sorter);
  [[nodiscard]] Result<bool> AdvanceOutput();

  void MaterializeTextArenaToGroupKeys();
  [[nodiscard]] std::string_view TextArenaKey(std::uint32_t group_index) const noexcept {
    const TextKeySpan& sp = text_key_spans_[group_index];
    return std::string_view{text_key_arena_.data() + sp.offset, sp.len};
  }
  [[nodiscard]] std::weak_ordering CompareTextArenaKeyToValue(std::uint32_t group_index,
                                                              const SqlValue& right) const noexcept;
  void SortTextArenaGroups();

  const ResolvedHashGroupConfig* config_ = nullptr;
  RecordCodecOptions record_options_{};
  std::size_t max_value_bytes_ = 0;
  std::size_t memory_budget_bytes_ = 0;
  bool file_spill_enabled_ = false;
  bool text_arena_active_ = false;

  std::vector<Bucket> buckets_{};
  std::vector<SqlValue> group_keys_{};
  std::vector<char> text_key_arena_{};
  std::vector<TextKeySpan> text_key_spans_{};
  std::vector<SqlValue> group_reps_{};
  std::vector<AggregateState> agg_states_{};
  std::size_t group_count_ = 0;
  std::size_t estimated_bytes_ = 0;

  std::optional<RecordSorter> spill_sorter_{};
  std::vector<SqlValue> spill_insert_buf_{};
  std::vector<SqlValue> spill_cur_row_{};
  bool spill_has_row_ = false;

  std::vector<std::uint32_t> sorted_order_{};
  std::size_t sorted_pos_ = 0;
  std::vector<SqlValue> current_outputs_{};
  std::uint32_t last_text_slot_ = kEmptyBucket;
  bool current_group_overflowed_ = false;
};

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_HASH_GROUP_HPP_
