#include "vm_hash_group.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::vm_detail {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::uint64_t kNullHashTag = 0x9e3779b97f4a7c15ULL;
constexpr std::uint64_t kRealHashTag = 0x2222222222222222ULL;
constexpr std::uint64_t kTextHashTag = 0x3333333333333333ULL;
constexpr std::uint64_t kBlobHashTag = 0x4444444444444444ULL;

[[nodiscard]] std::uint64_t HashBytes(std::string_view bytes,
                                      HashGroupCollationKind kind) noexcept {
  std::uint64_t h = kFnvOffsetBasis;
  if (kind == HashGroupCollationKind::RTrim) {
    while (!bytes.empty() && bytes.back() == ' ') {
      bytes.remove_suffix(1U);
    }
  }
  if (kind == HashGroupCollationKind::NoCase) {
    // Match NoCaseCollation: stop comparing at the first embedded NUL byte, then break ties
    // strictly by total byte length.
    for (const char ch : bytes) {
      if (ch == '\0') {
        break;
      }
      h ^= static_cast<std::uint64_t>(SqliteToLower(static_cast<unsigned char>(ch)));
      h *= kFnvPrime;
    }
    h ^= static_cast<std::uint64_t>(bytes.size());
    h *= kFnvPrime;
  } else {
    for (const char ch : bytes) {
      h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
      h *= kFnvPrime;
    }
  }
  return h;
}

[[nodiscard]] std::uint64_t HashSingleKey(const SqlValue& value,
                                          HashGroupCollationKind kind) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return kNullHashTag;
    case SqlValueType::Integer:
      return RuntimeHashGroup::MixInt64(SqlValueAccess::Integer(value));
    case SqlValueType::Real: {
      const double rv = SqlValueAccess::Real(value);
      // Match SQLite numeric equivalence: 1 == 1.0 and -0.0 == 0.
      constexpr double kInt64MinAsDouble = -9223372036854775808.0;
      constexpr double kInt64UpperBound = 9223372036854775808.0;
      if (std::isfinite(rv) && rv >= kInt64MinAsDouble && rv < kInt64UpperBound) {
        const auto as_int = static_cast<std::int64_t>(rv);
        if (static_cast<double>(as_int) == rv) {
          return RuntimeHashGroup::MixInt64(as_int);
        }
      }
      const double normalized = (rv == 0.0) ? 0.0 : rv;
      const auto bits = std::bit_cast<std::uint64_t>(normalized);
      return RuntimeHashGroup::MixInt64(static_cast<std::int64_t>(bits)) ^ kRealHashTag;
    }
    case SqlValueType::Text:
      if (kind == HashGroupCollationKind::Custom) {
        return kTextHashTag;
      }
      return HashBytes(SqlValueAccess::Text(value).bytes(), kind) ^ kTextHashTag;
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return HashBytes(AsStringView(bv), HashGroupCollationKind::Binary) ^ kBlobHashTag;
    }
  }
  return kNullHashTag;
}

[[nodiscard]] std::weak_ordering CompareSingleValue(const SqlValue& left, const SqlValue& right,
                                                    const Collation& collation) noexcept {
  const SqlValueType lt = left.type();
  const SqlValueType rt = right.type();
  if (lt == SqlValueType::Integer && rt == SqlValueType::Integer) {
    return CompareSqlIntegers(SqlValueAccess::Integer(left), SqlValueAccess::Integer(right));
  }
  if (lt == SqlValueType::Text && rt == SqlValueType::Text) {
    return collation.Compare(SqlValueAccess::Text(left), SqlValueAccess::Text(right));
  }
  return CompareSqlValues(left, right);
}

[[nodiscard]] std::size_t EstimateValueBytes(const SqlValue& value) noexcept {
  std::size_t bytes = sizeof(SqlValue);
  if (value.type() == SqlValueType::Text) {
    bytes += SqlValueAccess::Text(value).size_bytes();
  } else if (value.type() == SqlValueType::Blob) {
    bytes += SqlValueAccess::Blob(value).size();
  }
  return bytes;
}

template <typename T>
void ReserveGeometric(std::vector<T>& vec, std::size_t needed) {
  if (vec.capacity() < needed) {
    const std::size_t cap = vec.capacity();
    const std::size_t doubled =
        cap <= (std::numeric_limits<std::size_t>::max() / 2U) ? (cap * 2U) : needed;
    vec.reserve(std::max({needed, doubled, std::size_t{64U}}));
  }
}

[[nodiscard]] Status DecodeRecordFieldInto(const RecordFieldView& field,
                                           std::size_t max_value_bytes, SqlValue& dst) noexcept {
  dst.set_subtype(0U);
  switch (field.type()) {
    case SqlValueType::Null:
      SqlValueAccess::SetNull(dst);
      return {};
    case SqlValueType::Integer: {
      const auto iv = field.integer_value();
      if (!iv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-group integer field is invalid"));
      }
      SqlValueAccess::SetInteger(dst, *iv);
      return {};
    }
    case SqlValueType::Real: {
      const auto rv = field.real_value();
      if (!rv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-group real field is invalid"));
      }
      SqlValueAccess::SetReal(dst, *rv);
      return {};
    }
    case SqlValueType::Text: {
      const auto tv = field.text_value();
      if (!tv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-group text field is invalid"));
      }
      if (tv->size_bytes() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash-group text field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyText(dst, *tv);
    }
    case SqlValueType::Blob: {
      const auto bv = field.blob_value();
      if (!bv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-group blob field is invalid"));
      }
      if (bv->size() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash-group blob field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyBlob(dst, *bv);
    }
  }
  return {};
}

}  // namespace

RuntimeHashGroup::RuntimeHashGroup(const ResolvedHashGroupConfig& config,
                                   RecordCodecOptions record_options,
                                   RuntimeHashGroupOptions options) noexcept
    : config_(&config),
      record_options_(record_options),
      max_value_bytes_(options.max_value_bytes),
      memory_budget_bytes_(options.memory_budget_bytes),
      file_spill_enabled_(options.file_spill_enabled) {}

std::uint64_t RuntimeHashGroup::HashKeys(std::span<const SqlValue> keys) const noexcept {
  if (config_->single_binary_key && keys[0].type() == SqlValueType::Integer) {
    return MixInt64(SqlValueAccess::Integer(keys[0]));
  }
  std::uint64_t combined = HashSingleKey(keys[0], config_->key_columns[0].kind);
  for (std::size_t i = 1U; i < config_->key_count; ++i) {
    const std::uint64_t h = HashSingleKey(keys[i], config_->key_columns[i].kind);
    combined ^= h + 0x9e3779b97f4a7c15ULL + (combined << 6U) + (combined >> 2U);
  }
  return combined;
}

bool RuntimeHashGroup::KeysEqual(std::span<const SqlValue> left,
                                 std::span<const SqlValue> right) const noexcept {
  for (std::size_t i = 0U; i < config_->key_count; ++i) {
    if (CompareSingleValue(left[i], right[i], *config_->key_columns[i].collation) !=
        std::weak_ordering::equivalent) {
      return false;
    }
  }
  return true;
}

std::weak_ordering RuntimeHashGroup::CompareKeysOrdered(
    std::span<const SqlValue> left, std::span<const SqlValue> right) const noexcept {
  for (std::size_t i = 0U; i < config_->key_count; ++i) {
    const ResolvedHashGroupKeyColumn& col = config_->key_columns[i];
    const bool lnull = left[i].type() == SqlValueType::Null;
    const bool rnull = right[i].type() == SqlValueType::Null;
    if (lnull || rnull) {
      if (lnull && rnull) {
        continue;
      }
      const bool null_first = col.null_placement == BytecodeNullPlacement::First;
      if (lnull) {
        return null_first ? std::weak_ordering::less : std::weak_ordering::greater;
      }
      return null_first ? std::weak_ordering::greater : std::weak_ordering::less;
    }
    const std::weak_ordering cmp = CompareSingleValue(left[i], right[i], *col.collation);
    if (cmp != std::weak_ordering::equivalent) {
      if (col.order == BytecodeSortOrder::Descending) {
        return cmp == std::weak_ordering::less ? std::weak_ordering::greater
                                               : std::weak_ordering::less;
      }
      return cmp;
    }
  }
  return std::weak_ordering::equivalent;
}

Status RuntimeHashGroup::StepAggregatesAt(std::span<AggregateState> states,
                                          std::span<const SqlValue> values,
                                          std::size_t start_index) const {
  const std::size_t agg_count = config_->aggregates.size();
  for (std::size_t i = start_index; i < agg_count; ++i) {
    const ResolvedHashGroupAggregate& agg = config_->aggregates[i];
    if (agg.has_filter && EvaluateSqlTruth(values[agg.filter_offset]) != SqlTruthValue::True) {
      continue;
    }
    const std::span<const SqlValue> args = agg.arg_count == 0U
                                               ? std::span<const SqlValue>{}
                                               : values.subspan(agg.arg_offset, agg.arg_count);
    AggregateStepEffect effect = AggregateStepEffect::NoRepresentativePreference;
    if (agg.function->TryStepFast(states[i], args, effect)) {
      continue;
    }
    const AggregateFunctionContext ctx(*agg.collation, ByteCount{max_value_bytes_});
    auto stepped = agg.function->Step(states[i], ctx, args);
    if (!stepped.has_value()) {
      return std::unexpected(std::move(stepped.error()));
    }
  }
  return {};
}

Status RuntimeHashGroup::StepGroupAggregates(std::size_t group_index,
                                             std::span<const SqlValue> values) {
  const std::size_t agg_count = config_->aggregates.size();
  if (agg_count == 0U) {
    return {};
  }
  return StepAggregatesAt(
      std::span<AggregateState>{agg_states_}.subspan(group_index * agg_count, agg_count), values);
}

Status RuntimeHashGroup::GrowTable() {
  const std::size_t new_cap = buckets_.empty() ? 64U : (buckets_.size() * 2U);
  std::vector<Bucket> next(new_cap);
  const std::size_t mask = new_cap - 1U;
  for (const Bucket& b : buckets_) {
    if (b.group_index == kEmptyBucket) {
      continue;
    }
    std::size_t slot = static_cast<std::size_t>(b.hash) & mask;
    while (next[slot].group_index != kEmptyBucket) {
      slot = (slot + 1U) & mask;
    }
    next[slot] = b;
  }
  buckets_ = std::move(next);
  last_text_slot_ = kEmptyBucket;
  return {};
}

Status RuntimeHashGroup::SpillRow(std::span<const SqlValue> values,
                                  const SpillStorageProvider& spill_provider) {
  if (!spill_sorter_.has_value()) {
    auto storage = spill_provider();
    if (!storage.has_value()) {
      return std::unexpected(std::move(storage.error()));
    }
    RecordSorterDescriptor desc;
    // Append one trailing side-channel field (NULL when zero subtypes, or a step_value_count-byte
    // BLOB) so SqlValue::subtype() survives RecordSorter serialization for JSON/JSONB values.
    desc.field_count = static_cast<std::size_t>(config_->step_value_count) + 1U;
    desc.key_field_count = config_->key_count;
    desc.record_options = record_options_;
    desc.key_columns.reserve(config_->key_count);
    for (const ResolvedHashGroupKeyColumn& col : config_->key_columns) {
      desc.key_columns.emplace_back(*col.collation, col.order, col.null_placement);
    }
    auto created = (*storage)->CreateRecordSorter(desc);
    if (!created.has_value()) {
      return std::unexpected(std::move(created.error()));
    }
    spill_sorter_.emplace(std::move(*created));
  }
  const std::size_t step_count = config_->step_value_count;
  spill_insert_buf_.resize(step_count + 1U);
  bool any_subtype = false;
  for (std::size_t i = 0U; i < step_count; ++i) {
    if (auto copied = SqlValueAccess::Copy(spill_insert_buf_[i], values[i]); !copied.has_value()) {
      return copied;
    }
    if (values[i].subtype() != 0U) {
      any_subtype = true;
    }
  }
  if (any_subtype) {
    ByteBuffer subtypes(ByteCount{step_count});
    const MutableByteView subtype_dst = subtypes.mutable_view();
    for (std::size_t i = 0U; i < step_count; ++i) {
      subtype_dst[i] = std::byte{values[i].subtype()};
    }
    spill_insert_buf_[step_count] = SqlValue::Blob(std::move(subtypes));
  } else {
    SqlValueAccess::SetNull(spill_insert_buf_[step_count]);
  }
  return spill_sorter_->Insert(spill_insert_buf_);
}

Status RuntimeHashGroup::Step(std::span<const SqlValue> values,
                              const SpillStorageProvider& spill_provider) {
  try {
    const std::span<const SqlValue> keys = values.first(config_->key_count);
    const bool single_int = config_->single_binary_key && keys[0].type() == SqlValueType::Integer;
    const std::int64_t int_key = single_int ? SqlValueAccess::Integer(keys[0]) : 0;
    const std::uint64_t h = single_int ? MixInt64(int_key) : HashKeys(keys);

    if (!buckets_.empty()) {
      const std::size_t mask = buckets_.size() - 1U;
      std::size_t slot = static_cast<std::size_t>(h) & mask;
      while (true) {
        const Bucket& b = buckets_[slot];
        if (b.group_index == kEmptyBucket) {
          break;
        }
        if (single_int && b.is_int_key != 0U) {
          if (b.int_key == int_key) {
            return StepGroupAggregates(b.group_index, values);
          }
        } else if (b.hash == h) {
          const std::span<const SqlValue> existing_keys =
              std::span<const SqlValue>{group_keys_}.subspan(
                  static_cast<std::size_t>(b.group_index) * config_->key_count, config_->key_count);
          if (KeysEqual(existing_keys, keys)) {
            return StepGroupAggregates(b.group_index, values);
          }
        }
        slot = (slot + 1U) & mask;
      }
    }

    // Miss: check whether we should spill this new group to the hybrid disk-backed spill sorter.
    const bool hit_file_budget =
        file_spill_enabled_ &&
        (group_count_ >= kMaxInMemoryGroups ||
         (memory_budget_bytes_ > 0U && estimated_bytes_ >= memory_budget_bytes_));
    if (spill_sorter_.has_value() || hit_file_budget) {
      return SpillRow(values, spill_provider);
    }

    if (group_count_ >= kEmptyBucket) {
      return std::unexpected(Error::OutOfMemory());
    }
    if (buckets_.empty() || (group_count_ + 1U) * 2U > buckets_.size()) {
      if (auto grown = GrowTable(); !grown.has_value()) {
        return grown;
      }
    }

    const std::size_t new_group = group_count_;
    const std::size_t agg_count = config_->aggregates.size();
    // Pre-reserve geometrically and construct all group data before committing so OOM cannot leave
    // partial state.
    ReserveGeometric(group_keys_, (new_group + 1U) * config_->key_count);
    if (config_->rep_count > 0U) {
      ReserveGeometric(group_reps_, (new_group + 1U) * config_->rep_count);
    }
    if (agg_count > 0U) {
      ReserveGeometric(agg_states_, (new_group + 1U) * agg_count);
    }
    std::size_t added_bytes = sizeof(Bucket) * 2U;
    std::vector<SqlValue> cloned_keys;
    cloned_keys.reserve(config_->key_count);
    for (std::size_t i = 0U; i < config_->key_count; ++i) {
      added_bytes += EstimateValueBytes(keys[i]);
      cloned_keys.push_back(keys[i].Clone());
    }
    std::vector<SqlValue> cloned_reps;
    if (config_->rep_count > 0U) {
      cloned_reps.reserve(config_->rep_count);
      for (std::size_t i = 0U; i < config_->rep_count; ++i) {
        const SqlValue& rv = values[config_->key_count + i];
        added_bytes += EstimateValueBytes(rv);
        cloned_reps.push_back(rv.Clone());
      }
    }
    std::vector<AggregateState> new_states;
    if (agg_count > 0U) {
      new_states.reserve(agg_count);
      for (std::size_t i = 0U; i < agg_count; ++i) {
        new_states.push_back(config_->aggregates[i].function->CreateState());
      }
      added_bytes += agg_count * sizeof(AggregateState);
    }
    // No-throw commit into pre-reserved buffers and open-addressed hash table.
    for (SqlValue& kv : cloned_keys) {
      group_keys_.push_back(std::move(kv));
    }
    for (SqlValue& rv : cloned_reps) {
      group_reps_.push_back(std::move(rv));
    }
    for (AggregateState& st : new_states) {
      agg_states_.push_back(std::move(st));
    }

    const std::size_t mask = buckets_.size() - 1U;
    std::size_t slot = static_cast<std::size_t>(h) & mask;
    while (buckets_[slot].group_index != kEmptyBucket) {
      slot = (slot + 1U) & mask;
    }
    buckets_[slot] = Bucket{
        .hash = h,
        .int_key = int_key,
        .group_index = static_cast<std::uint32_t>(new_group),
        .is_int_key = single_int ? std::uint8_t{1U} : std::uint8_t{0U},
    };
    ++group_count_;
    estimated_bytes_ += added_bytes;
    return StepGroupAggregates(new_group, values);
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status RuntimeHashGroup::DecodeCurrentSpillRow(RecordSorter& sorter) {
  auto record = sorter.current_record();
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  spill_cur_row_.resize(config_->step_value_count);
  for (std::uint32_t i = 0U; i < config_->step_value_count; ++i) {
    auto f = record->field(i);
    if (!f.has_value()) {
      return std::unexpected(std::move(f.error()));
    }
    if (auto decoded = DecodeRecordFieldInto(*f, max_value_bytes_, spill_cur_row_[i]);
        !decoded.has_value()) {
      return decoded;
    }
  }
  auto subtype_field = record->field(config_->step_value_count);
  if (!subtype_field.has_value()) {
    return std::unexpected(std::move(subtype_field.error()));
  }
  if (subtype_field->type() == SqlValueType::Blob) {
    const auto subtypes = subtype_field->blob_value();
    if (!subtypes.has_value() || subtypes->size() != config_->step_value_count) {
      return std::unexpected(Error::Corruption("spilled hash-group subtype vector is invalid"));
    }
    for (std::uint32_t i = 0U; i < config_->step_value_count; ++i) {
      spill_cur_row_[i].set_subtype(std::to_integer<std::uint8_t>((*subtypes)[i]));
    }
  }
  return {};
}

Result<bool> RuntimeHashGroup::Rewind() {
  try {
    if (group_count_ == 0U && !spill_sorter_.has_value()) {
      return false;
    }
    sorted_order_.resize(group_count_);
    for (std::size_t i = 0U; i < group_count_; ++i) {
      sorted_order_[i] = static_cast<std::uint32_t>(i);
    }
    if (group_count_ > 1U) {
      std::ranges::sort(sorted_order_, [&](std::uint32_t a, std::uint32_t b) noexcept {
        const std::span<const SqlValue> ka = std::span<const SqlValue>{group_keys_}.subspan(
            static_cast<std::size_t>(a) * config_->key_count, config_->key_count);
        const std::span<const SqlValue> kb = std::span<const SqlValue>{group_keys_}.subspan(
            static_cast<std::size_t>(b) * config_->key_count, config_->key_count);
        return CompareKeysOrdered(ka, kb) == std::weak_ordering::less;
      });
    }
    sorted_pos_ = 0U;
    spill_has_row_ = false;
    if (spill_sorter_.has_value()) {
      RecordSorter& sorter = *spill_sorter_;
      auto rewound = sorter.Rewind();
      if (!rewound.has_value()) {
        return std::unexpected(std::move(rewound.error()));
      }
      if (sorter.state() != RecordSorterState::Exhausted) {
        if (auto decoded = DecodeCurrentSpillRow(sorter); !decoded.has_value()) {
          return std::unexpected(std::move(decoded.error()));
        }
        spill_has_row_ = true;
      }
    }
    current_outputs_.resize(config_->output_field_count);
    return AdvanceOutput();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> RuntimeHashGroup::Next() {
  try {
    return AdvanceOutput();
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> RuntimeHashGroup::AdvanceOutput() {
  const bool has_mem = sorted_pos_ < sorted_order_.size();
  if (!has_mem && !spill_has_row_) {
    return false;
  }

  bool take_mem = has_mem;
  if (has_mem && spill_has_row_) {
    const std::uint32_t g = sorted_order_[sorted_pos_];
    const std::span<const SqlValue> mem_keys = std::span<const SqlValue>{group_keys_}.subspan(
        static_cast<std::size_t>(g) * config_->key_count, config_->key_count);
    const std::span<const SqlValue> spill_keys =
        std::span<const SqlValue>{spill_cur_row_}.first(config_->key_count);
    take_mem = CompareKeysOrdered(mem_keys, spill_keys) != std::weak_ordering::greater;
  }

  const std::size_t agg_count = config_->aggregates.size();
  const std::size_t rep_base = config_->key_count;
  const std::size_t agg_base = rep_base + config_->rep_count;
  current_group_overflowed_ = false;

  if (take_mem) {
    const std::uint32_t g = sorted_order_[sorted_pos_++];
    for (std::size_t i = 0U; i < config_->key_count; ++i) {
      current_outputs_[i] =
          std::move(group_keys_[static_cast<std::size_t>(g) * config_->key_count + i]);
    }
    for (std::size_t i = 0U; i < config_->rep_count; ++i) {
      current_outputs_[rep_base + i] =
          std::move(group_reps_[static_cast<std::size_t>(g) * config_->rep_count + i]);
    }
    for (std::size_t i = 0U; i < agg_count; ++i) {
      const ResolvedHashGroupAggregate& agg = config_->aggregates[i];
      auto finalized =
          agg.function->Finalize(agg_states_[static_cast<std::size_t>(g) * agg_count + i],
                                 agg.defer_integer_overflow ? &current_group_overflowed_ : nullptr);
      if (!finalized.has_value()) {
        return std::unexpected(std::move(finalized.error()));
      }
      current_outputs_[agg_base + i] = std::move(*finalized);
    }
    return true;
  }

  // Drain one complete group from the sorted spill sorter.
  if (!spill_sorter_.has_value()) {
    spill_has_row_ = false;
    return false;
  }
  RecordSorter& sorter = *spill_sorter_;
  std::vector<SqlValue> active_keys;
  active_keys.reserve(config_->key_count);
  for (std::size_t i = 0U; i < config_->key_count; ++i) {
    active_keys.push_back(spill_cur_row_[i].Clone());
    current_outputs_[i] = spill_cur_row_[i].Clone();
  }
  for (std::size_t i = 0U; i < config_->rep_count; ++i) {
    current_outputs_[rep_base + i] = spill_cur_row_[rep_base + i].Clone();
  }
  std::vector<AggregateState> spill_states;
  spill_states.reserve(agg_count);
  for (std::size_t i = 0U; i < agg_count; ++i) {
    spill_states.push_back(config_->aggregates[i].function->CreateState());
  }
  if (auto stepped = StepAggregatesAt(spill_states, spill_cur_row_); !stepped.has_value()) {
    return std::unexpected(std::move(stepped.error()));
  }
  while (true) {
    auto advanced = sorter.Next();
    if (!advanced.has_value()) {
      return std::unexpected(std::move(advanced.error()));
    }
    if (!*advanced) {
      spill_has_row_ = false;
      break;
    }
    if (auto decoded = DecodeCurrentSpillRow(sorter); !decoded.has_value()) {
      return std::unexpected(std::move(decoded.error()));
    }
    const std::span<const SqlValue> next_keys =
        std::span<const SqlValue>{spill_cur_row_}.first(config_->key_count);
    if (!KeysEqual(active_keys, next_keys)) {
      break;
    }
    if (auto stepped = StepAggregatesAt(spill_states, spill_cur_row_); !stepped.has_value()) {
      return std::unexpected(std::move(stepped.error()));
    }
  }
  for (std::size_t i = 0U; i < agg_count; ++i) {
    const ResolvedHashGroupAggregate& agg = config_->aggregates[i];
    auto finalized = agg.function->Finalize(
        spill_states[i], agg.defer_integer_overflow ? &current_group_overflowed_ : nullptr);
    if (!finalized.has_value()) {
      return std::unexpected(std::move(finalized.error()));
    }
    current_outputs_[agg_base + i] = std::move(*finalized);
  }
  return true;
}

void RuntimeHashGroup::Close() noexcept {
  if (spill_sorter_.has_value()) {
    spill_sorter_->Close();
    spill_sorter_.reset();
  }
  buckets_.clear();
  group_keys_.clear();
  group_reps_.clear();
  agg_states_.clear();
  sorted_order_.clear();
  spill_insert_buf_.clear();
  spill_cur_row_.clear();
  current_outputs_.clear();
  group_count_ = 0U;
  estimated_bytes_ = 0U;
  sorted_pos_ = 0U;
  last_text_slot_ = kEmptyBucket;
  spill_has_row_ = false;
  current_group_overflowed_ = false;
}

}  // namespace modern_sqlite::vm_detail
