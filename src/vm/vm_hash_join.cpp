#include "vm_hash_join.hpp"

#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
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

[[nodiscard]] std::uint64_t HashBytes(std::string_view bytes, HashJoinCollationKind kind) noexcept {
  std::uint64_t h = kFnvOffsetBasis;
  if (kind == HashJoinCollationKind::RTrim) {
    while (!bytes.empty() && bytes.back() == ' ') {
      bytes.remove_suffix(1U);
    }
  }
  if (kind == HashJoinCollationKind::NoCase) {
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
                                          HashJoinCollationKind kind) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return kNullHashTag;
    case SqlValueType::Integer:
      return RuntimeHashJoin::MixInt64(SqlValueAccess::Integer(value));
    case SqlValueType::Real: {
      const double rv = SqlValueAccess::Real(value);
      // Match SQLite numeric equivalence: 1 == 1.0, 0 == -0.0, INT64_MIN == -9223372036854775808.0.
      constexpr double kInt64MinAsDouble = -9223372036854775808.0;
      constexpr double kInt64UpperBound = 9223372036854775808.0;
      if (std::isfinite(rv) && rv >= kInt64MinAsDouble && rv < kInt64UpperBound) {
        const auto as_int = static_cast<std::int64_t>(rv);
        if (static_cast<double>(as_int) == rv) {
          return RuntimeHashJoin::MixInt64(as_int);
        }
      }
      const double normalized = (rv == 0.0) ? 0.0 : rv;
      const auto bits = std::bit_cast<std::uint64_t>(normalized);
      return RuntimeHashJoin::MixInt64(static_cast<std::int64_t>(bits)) ^ kRealHashTag;
    }
    case SqlValueType::Text:
      if (kind == HashJoinCollationKind::Custom) {
        return kTextHashTag;
      }
      return HashBytes(SqlValueAccess::Text(value).bytes(), kind) ^ kTextHashTag;
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return HashBytes(AsStringView(bv), HashJoinCollationKind::Binary) ^ kBlobHashTag;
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
        return std::unexpected(Error::Corruption("spilled hash-join integer field is invalid"));
      }
      SqlValueAccess::SetInteger(dst, *iv);
      return {};
    }
    case SqlValueType::Real: {
      const auto rv = field.real_value();
      if (!rv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-join real field is invalid"));
      }
      SqlValueAccess::SetReal(dst, *rv);
      return {};
    }
    case SqlValueType::Text: {
      const auto tv = field.text_value();
      if (!tv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-join text field is invalid"));
      }
      if (tv->size_bytes() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash-join text field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyText(dst, *tv);
    }
    case SqlValueType::Blob: {
      const auto bv = field.blob_value();
      if (!bv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash-join blob field is invalid"));
      }
      if (bv->size() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash-join blob field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyBlob(dst, *bv);
    }
  }
  return {};
}

}  // namespace

RuntimeHashJoin::RuntimeHashJoin(const ResolvedHashJoinConfig& config,
                                 RecordCodecOptions record_options,
                                 RuntimeHashJoinOptions options) noexcept
    : config_(&config),
      record_options_(record_options),
      max_value_bytes_(options.max_value_bytes),
      memory_budget_bytes_(options.memory_budget_bytes),
      file_spill_enabled_(options.file_spill_enabled),
      all_keys_integer_(config.single_binary_key) {}

std::uint64_t RuntimeHashJoin::HashKeys(std::span<const SqlValue> keys) const noexcept {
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

bool RuntimeHashJoin::KeysEqual(std::span<const SqlValue> left,
                                std::span<const SqlValue> right) const noexcept {
  for (std::size_t i = 0U; i < config_->key_count; ++i) {
    if (CompareSingleValue(left[i], right[i], *config_->key_columns[i].collation) !=
        std::weak_ordering::equivalent) {
      return false;
    }
  }
  return true;
}

Status RuntimeHashJoin::InsertSpillRow(std::span<const SqlValue> values, bool row_overflowed) {
  if (!spill_relation_.has_value()) {
    return std::unexpected(Error::Internal("hash-join spill relation is unavailable"));
  }
  const std::size_t kc = config_->key_count;
  const std::size_t fc = config_->total_field_count;
  // Layout: [keys 0..kc-1, seq, payload kc..fc-1, subtype_blob_or_overflow_marker]
  spill_insert_buf_.resize(fc + 2U);
  bool any_subtype = false;
  for (std::size_t i = 0U; i < kc; ++i) {
    if (auto copied = SqlValueAccess::Copy(spill_insert_buf_[i], values[i]); !copied.has_value()) {
      return copied;
    }
    if (values[i].subtype() != 0U) {
      any_subtype = true;
    }
  }
  SqlValueAccess::SetInteger(spill_insert_buf_[kc], spill_seq_++);
  for (std::size_t i = kc; i < fc; ++i) {
    if (auto copied = SqlValueAccess::Copy(spill_insert_buf_[i + 1U], values[i]);
        !copied.has_value()) {
      return copied;
    }
    if (values[i].subtype() != 0U) {
      any_subtype = true;
    }
  }
  if (any_subtype) {
    ByteBuffer subtypes(ByteCount{fc + (row_overflowed ? 1U : 0U)});
    const MutableByteView dst = subtypes.mutable_view();
    for (std::size_t i = 0U; i < fc; ++i) {
      dst[i] = std::byte{values[i].subtype()};
    }
    if (row_overflowed) {
      dst[fc] = std::byte{1U};
    }
    spill_insert_buf_[fc + 1U] = SqlValue::Blob(std::move(subtypes));
  } else if (row_overflowed) {
    SqlValueAccess::SetInteger(spill_insert_buf_[fc + 1U], 1);
  } else {
    SqlValueAccess::SetNull(spill_insert_buf_[fc + 1U]);
  }
  auto inserted =
      spill_relation_->InsertValues(spill_insert_buf_, EphemeralInsertMode::KeepExisting);
  if (!inserted.has_value()) {
    return std::unexpected(std::move(inserted.error()));
  }
  return {};
}

Status RuntimeHashJoin::EnsureSpillRelation(const SpillStorageProvider& spill_provider) {
  if (spill_relation_.has_value()) {
    return {};
  }
  auto storage = spill_provider();
  if (!storage.has_value()) {
    return std::unexpected(std::move(storage.error()));
  }
  EphemeralRelationDescriptor desc;
  desc.field_count = static_cast<std::size_t>(config_->total_field_count) + 2U;
  desc.key_field_count = static_cast<std::size_t>(config_->key_count) + 1U;
  desc.record_options = record_options_;
  desc.purpose = EphemeralRelationPurpose::Lookup;
  desc.prefer_in_memory_hash = false;
  desc.key_columns.reserve(desc.key_field_count);
  for (const ResolvedHashJoinKeyColumn& col : config_->key_columns) {
    desc.key_columns.emplace_back(*col.collation, col.order, col.null_placement);
  }
  // Trailing monotonic sequence key prevents deduplication and preserves build scan order.
  desc.key_columns.emplace_back(BinaryCollation(), BytecodeSortOrder::Ascending,
                                BytecodeNullPlacement::First);
  auto created = (*storage)->CreateEphemeralRelation(desc);
  if (!created.has_value()) {
    return std::unexpected(std::move(created.error()));
  }
  spill_relation_.emplace(std::move(*created));

  // Flush all previously buffered in-memory rows into the disk-backed spill B-tree.
  const std::size_t fc = config_->total_field_count;
  for (std::size_t r = 0U; r < row_count_; ++r) {
    const std::span<const SqlValue> row =
        std::span<const SqlValue>{row_values_}.subspan(r * fc, fc);
    const bool row_ov =
        !overflow_rows_.empty() && r < overflow_rows_.size() && overflow_rows_[r] != 0U;
    if (auto flushed = InsertSpillRow(row, row_ov); !flushed.has_value()) {
      return flushed;
    }
  }
  row_values_.clear();
  row_values_.shrink_to_fit();
  int_slots_.clear();
  int_slots_.shrink_to_fit();
  int_dup_next_.clear();
  int_dup_next_.shrink_to_fit();
  heads_.clear();
  heads_.shrink_to_fit();
  nodes_.clear();
  nodes_.shrink_to_fit();
  overflow_rows_.clear();
  overflow_rows_.shrink_to_fit();
  estimated_bytes_ = 0U;
  return {};
}

Status RuntimeHashJoin::DecodeCurrentSpillRow(EphemeralRelation& relation) {
  auto record = relation.current_record();
  if (!record.has_value()) {
    return std::unexpected(std::move(record.error()));
  }
  const std::size_t kc = config_->key_count;
  const std::size_t fc = config_->total_field_count;
  spill_cur_row_.resize(fc);
  for (std::size_t i = 0U; i < kc; ++i) {
    auto f = record->field(i);
    if (!f.has_value()) {
      return std::unexpected(std::move(f.error()));
    }
    if (auto decoded = DecodeRecordFieldInto(*f, max_value_bytes_, spill_cur_row_[i]);
        !decoded.has_value()) {
      return decoded;
    }
  }
  for (std::size_t i = kc; i < fc; ++i) {
    auto f = record->field(i + 1U);
    if (!f.has_value()) {
      return std::unexpected(std::move(f.error()));
    }
    if (auto decoded = DecodeRecordFieldInto(*f, max_value_bytes_, spill_cur_row_[i]);
        !decoded.has_value()) {
      return decoded;
    }
  }
  auto subtype_field = record->field(fc + 1U);
  if (!subtype_field.has_value()) {
    return std::unexpected(std::move(subtype_field.error()));
  }
  spill_cur_overflow_ = false;
  if (subtype_field->type() == SqlValueType::Integer) {
    spill_cur_overflow_ = true;
  } else if (subtype_field->type() == SqlValueType::Blob) {
    const auto subtypes = subtype_field->blob_value();
    if (!subtypes.has_value() || (subtypes->size() != fc && subtypes->size() != fc + 1U)) {
      return std::unexpected(Error::Corruption("spilled hash-join subtype vector is invalid"));
    }
    for (std::size_t i = 0U; i < fc; ++i) {
      spill_cur_row_[i].set_subtype(std::to_integer<std::uint8_t>((*subtypes)[i]));
    }
    if (subtypes->size() == fc + 1U && (*subtypes)[fc] != std::byte{0U}) {
      spill_cur_overflow_ = true;
    }
  }
  return {};
}

Status RuntimeHashJoin::Build(std::span<const SqlValue> values,
                              const SpillStorageProvider& spill_provider, bool row_overflowed) {
  try {
    if (config_->any_reject_null) {
      for (std::size_t i = 0U; i < config_->key_count; ++i) {
        if (config_->key_columns[i].reject_null && values[i].type() == SqlValueType::Null) {
          return {};
        }
      }
    }

    const std::size_t fc = config_->total_field_count;
    std::size_t row_bytes = sizeof(ChainNode);
    for (std::size_t i = 0U; i < fc; ++i) {
      const std::size_t vbytes = EstimateValueBytes(values[i]);
      if (values[i].type() == SqlValueType::Text &&
          SqlValueAccess::Text(values[i]).size_bytes() > max_value_bytes_) {
        return std::unexpected(Error::TooLarge("hash-join text value exceeds the VM value limit"));
      }
      if (values[i].type() == SqlValueType::Blob &&
          SqlValueAccess::Blob(values[i]).size() > max_value_bytes_) {
        return std::unexpected(Error::TooLarge("hash-join blob value exceeds the VM value limit"));
      }
      row_bytes += vbytes;
    }

    const bool hit_file_budget = file_spill_enabled_ && memory_budget_bytes_ > 0U &&
                                 (estimated_bytes_ >= memory_budget_bytes_ ||
                                  row_bytes > memory_budget_bytes_ - estimated_bytes_);
    if (spill_relation_.has_value() || hit_file_budget) {
      if (auto ensured = EnsureSpillRelation(spill_provider); !ensured.has_value()) {
        return ensured;
      }
      if (auto inserted = InsertSpillRow(values, row_overflowed); !inserted.has_value()) {
        return inserted;
      }
      ++row_count_;
      return {};
    }

    if (row_count_ >= kEmptyNode) {
      return std::unexpected(Error::OutOfMemory());
    }

    // Pre-reserve geometrically and clone into reused scratch before committing so OOM cannot
    // leave partial row_values_.
    ReserveGeometric(row_values_, (row_count_ + 1U) * fc);
    if (row_overflowed) {
      ReserveGeometric(overflow_rows_, row_count_ + 1U);
    }
    build_scratch_.clear();
    build_scratch_.reserve(fc);
    for (std::size_t i = 0U; i < fc; ++i) {
      build_scratch_.push_back(values[i].Clone());
    }
    if (all_keys_integer_ && values[0].type() != SqlValueType::Integer) {
      all_keys_integer_ = false;
    }
    if (row_overflowed) {
      overflow_rows_.resize(row_count_ + 1U, std::uint8_t{0U});
      overflow_rows_[row_count_] = std::uint8_t{1U};
    }
    for (SqlValue& v : build_scratch_) {
      row_values_.push_back(std::move(v));
    }
    ++row_count_;
    estimated_bytes_ += row_bytes;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Status RuntimeHashJoin::Seal(const SpillStorageProvider& spill_provider) {
  try {
    if (row_count_ == 0U) {
      if (spill_relation_.has_value()) {
        if (auto sealed = spill_relation_->SealForLookup(); !sealed.has_value()) {
          return sealed;
        }
      }
      state_ = State::Empty;
      return {};
    }
    if (spill_relation_.has_value()) {
      if (auto sealed = spill_relation_->SealForLookup(); !sealed.has_value()) {
        return sealed;
      }
      state_ = State::Ready;
      return {};
    }

    const std::size_t min_buckets = std::max<std::size_t>(64U, row_count_ * 2U);
    const std::size_t bucket_count = std::bit_ceil(min_buckets);
    const std::size_t fc = config_->total_field_count;
    const std::size_t retained_capacity_bytes =
        row_values_.capacity() > row_count_ * fc
            ? (row_values_.capacity() - row_count_ * fc) * sizeof(SqlValue)
            : 0U;
    const std::size_t index_bytes =
        all_keys_integer_ ? (bucket_count * sizeof(FastIntSlot))
                          : (bucket_count * sizeof(std::uint32_t) + row_count_ * sizeof(ChainNode));
    if (file_spill_enabled_ && memory_budget_bytes_ > 0U &&
        estimated_bytes_ + retained_capacity_bytes + index_bytes > memory_budget_bytes_) {
      if (auto ensured = EnsureSpillRelation(spill_provider); !ensured.has_value()) {
        return ensured;
      }
      if (!spill_relation_.has_value()) {
        return std::unexpected(Error::Internal("spilled hash-join relation is missing"));
      }
      if (auto sealed = spill_relation_->SealForLookup(); !sealed.has_value()) {
        return sealed;
      }
      state_ = State::Ready;
      return {};
    }

    const std::size_t mask = bucket_count - 1U;
    if (all_keys_integer_) {
      std::vector<FastIntSlot> next_slots(bucket_count);
      std::vector<std::uint32_t> next_dups;
      // Insert in reverse order so duplicate chains iterate in exact build scan order!
      for (std::size_t r = row_count_; r > 0U; --r) {
        const std::size_t idx = r - 1U;
        const std::int64_t ikey = SqlValueAccess::Integer(row_values_[idx * fc]);
        std::size_t slot = static_cast<std::size_t>(MixInt64(ikey)) & mask;
        while (true) {
          FastIntSlot& s = next_slots[slot];
          if (s.row_index == kEmptyNode) {
            s.key = ikey;
            s.row_index = static_cast<std::uint32_t>(idx);
            s.next_dup = kEmptyNode;
            break;
          }
          if (s.key == ikey) {
            if (next_dups.empty()) {
              next_dups.assign(row_count_, kEmptyNode);
            }
            next_dups[idx] = s.row_index;
            s.next_dup = s.row_index;
            s.row_index = static_cast<std::uint32_t>(idx);
            break;
          }
          slot = (slot + 1U) & mask;
        }
      }
      int_slots_ = std::move(next_slots);
      int_dup_next_ = std::move(next_dups);
      state_ = State::Ready;
      return {};
    }

    std::vector<std::uint32_t> next_heads(bucket_count, kEmptyNode);
    std::vector<ChainNode> next_nodes(row_count_);
    const std::size_t kc = config_->key_count;
    const bool single_bin = config_->single_binary_key;

    // Link in reverse order so bucket chains iterate in exact build scan order!
    for (std::size_t r = row_count_; r > 0U; --r) {
      const std::size_t idx = r - 1U;
      const std::span<const SqlValue> keys =
          std::span<const SqlValue>{row_values_}.subspan(idx * fc, kc);
      const bool is_int = single_bin && keys[0].type() == SqlValueType::Integer;
      const std::int64_t ikey = is_int ? SqlValueAccess::Integer(keys[0]) : 0;
      const std::uint64_t h = is_int ? MixInt64(ikey) : HashKeys(keys);
      const std::size_t bucket = static_cast<std::size_t>(h) & mask;
      next_nodes[idx] = ChainNode{
          .hash = h,
          .int_key = ikey,
          .next = next_heads[bucket],
          .is_int_key = is_int ? std::uint8_t{1U} : std::uint8_t{0U},
      };
      next_heads[bucket] = static_cast<std::uint32_t>(idx);
    }
    heads_ = std::move(next_heads);
    nodes_ = std::move(next_nodes);
    state_ = State::Ready;
    return {};
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> RuntimeHashJoin::Probe(std::span<const SqlValue> keys) {
  try {
    null_row_ = false;
    current_row_ = kEmptyNode;
    active_probe_fast_int_ = false;
    spill_cur_overflow_ = false;
    if (state_ != State::Ready) {
      return false;
    }
    if (config_->any_reject_null) {
      for (std::size_t i = 0U; i < config_->key_count; ++i) {
        if (config_->key_columns[i].reject_null && keys[i].type() == SqlValueType::Null) {
          return false;
        }
      }
    }

    if (spill_relation_.has_value()) {
      EphemeralRelation& rel = *spill_relation_;
      active_probe_keys_.resize(config_->key_count);
      for (std::size_t i = 0U; i < config_->key_count; ++i) {
        if (auto copied = SqlValueAccess::Copy(active_probe_keys_[i], keys[i]);
            !copied.has_value()) {
          return std::unexpected(std::move(copied.error()));
        }
      }
      auto found = rel.SeekPrefix(active_probe_keys_);
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      if (!*found) {
        return false;
      }
      if (auto decoded = DecodeCurrentSpillRow(rel); !decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      return true;
    }

    if (!int_slots_.empty()) {
      const SqlValue& kv = keys[0];
      if (kv.type() == SqlValueType::Integer) {
        bool found = false;
        (void)ProbeInt64Direct(SqlValueAccess::Integer(kv), found);
        return found;
      }
      if (kv.type() == SqlValueType::Real) {
        const double rv = SqlValueAccess::Real(kv);
        constexpr double kInt64MinAsDouble = -9223372036854775808.0;
        constexpr double kInt64UpperBound = 9223372036854775808.0;
        if (std::isfinite(rv) && rv >= kInt64MinAsDouble && rv < kInt64UpperBound) {
          const auto as_int = static_cast<std::int64_t>(rv);
          if (static_cast<double>(as_int) == rv) {
            bool found = false;
            (void)ProbeInt64Direct(as_int, found);
            return found;
          }
        }
      }
      return false;
    }

    const bool single_int = config_->single_binary_key && keys[0].type() == SqlValueType::Integer;
    const std::int64_t ikey = single_int ? SqlValueAccess::Integer(keys[0]) : 0;
    const std::uint64_t h = single_int ? MixInt64(ikey) : HashKeys(keys);
    const std::size_t mask = heads_.size() - 1U;
    const std::size_t fc = config_->total_field_count;
    const std::size_t kc = config_->key_count;

    std::uint32_t idx = heads_[static_cast<std::size_t>(h) & mask];
    while (idx != kEmptyNode) {
      const ChainNode& node = nodes_[idx];
      bool match = false;
      if (single_int && node.is_int_key != 0U) {
        match = (node.int_key == ikey);
      } else if (node.hash == h) {
        const std::span<const SqlValue> build_keys =
            std::span<const SqlValue>{row_values_}.subspan(static_cast<std::size_t>(idx) * fc, kc);
        match = KeysEqual(build_keys, keys);
      }
      if (match) {
        // Only save probe keys if there is another node further down the bucket chain!
        if (node.next != kEmptyNode) {
          active_probe_keys_.resize(kc);
          for (std::size_t i = 0U; i < kc; ++i) {
            if (auto copied = SqlValueAccess::Copy(active_probe_keys_[i], keys[i]);
                !copied.has_value()) {
              return std::unexpected(std::move(copied.error()));
            }
          }
          active_probe_hash_ = h;
          active_probe_int_key_ = ikey;
        }
        current_row_ = idx;
        return true;
      }
      idx = node.next;
    }
    return false;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

Result<bool> RuntimeHashJoin::Next() {
  try {
    if (null_row_) {
      null_row_ = false;
      current_row_ = kEmptyNode;
      active_probe_fast_int_ = false;
      return false;
    }
    if (spill_relation_.has_value()) {
      EphemeralRelation& rel = *spill_relation_;
      auto found = rel.NextPrefix(active_probe_keys_);
      if (!found.has_value()) {
        return std::unexpected(std::move(found.error()));
      }
      if (!*found) {
        return false;
      }
      if (auto decoded = DecodeCurrentSpillRow(rel); !decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      return true;
    }
    if (active_probe_fast_int_) {
      bool found = false;
      (void)TryNextFastInt(found);
      return found;
    }
    if (current_row_ == kEmptyNode) {
      return false;
    }
    std::uint32_t idx = nodes_[current_row_].next;
    if (idx == kEmptyNode) {
      current_row_ = kEmptyNode;
      active_probe_fast_int_ = false;
      return false;
    }
    const std::size_t fc = config_->total_field_count;
    const std::size_t kc = config_->key_count;
    const bool single_int =
        config_->single_binary_key && active_probe_keys_[0].type() == SqlValueType::Integer;
    while (idx != kEmptyNode) {
      const ChainNode& node = nodes_[idx];
      bool match = false;
      if (single_int && node.is_int_key != 0U) {
        match = (node.int_key == active_probe_int_key_);
      } else if (node.hash == active_probe_hash_) {
        const std::span<const SqlValue> build_keys =
            std::span<const SqlValue>{row_values_}.subspan(static_cast<std::size_t>(idx) * fc, kc);
        match = KeysEqual(build_keys, active_probe_keys_);
      }
      if (match) {
        current_row_ = idx;
        return true;
      }
      idx = node.next;
    }
    current_row_ = kEmptyNode;
    active_probe_fast_int_ = false;
    return false;
  } catch (const std::bad_alloc&) {
    return std::unexpected(Error::OutOfMemory());
  } catch (const std::length_error&) {
    return std::unexpected(Error::OutOfMemory());
  }
}

void RuntimeHashJoin::Close() noexcept {
  if (spill_relation_.has_value()) {
    spill_relation_->Close();
    spill_relation_.reset();
  }
  row_values_.clear();
  build_scratch_.clear();
  int_slots_.clear();
  int_dup_next_.clear();
  heads_.clear();
  nodes_.clear();
  active_probe_keys_.clear();
  spill_insert_buf_.clear();
  spill_cur_row_.clear();
  overflow_rows_.clear();
  spill_cur_overflow_ = false;
  state_ = State::Building;
  all_keys_integer_ = config_ != nullptr && config_->single_binary_key;
  null_row_ = false;
  row_count_ = 0U;
  estimated_bytes_ = 0U;
  spill_seq_ = 0;
  current_row_ = kEmptyNode;
  next_row_ = kEmptyNode;
  active_probe_hash_ = 0U;
  active_probe_int_key_ = 0;
  active_probe_fast_int_ = false;
}

}  // namespace modern_sqlite::vm_detail
