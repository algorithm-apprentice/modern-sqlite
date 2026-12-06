#ifndef MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite::ephemeral_detail {

[[nodiscard]] inline Error MakeError(ErrorCode code, std::string_view message) noexcept {
  try {
    return Error::Create(code, std::string{message});
  } catch (const std::bad_alloc&) {
    return Error::OutOfMemory();
  } catch (const std::length_error&) {
    return Error::OutOfMemory();
  }
}

[[nodiscard]] inline Error Misuse(std::string_view message) noexcept {
  return MakeError(ErrorCode::kMisuse, message);
}

[[nodiscard]] inline Error Corruption(std::string_view message) noexcept {
  return MakeError(ErrorCode::kCorruption, message);
}

[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return MakeError(ErrorCode::kInternal, message);
}

[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return MakeError(ErrorCode::kTooLarge, message);
}

[[nodiscard]] inline bool IsValid(EphemeralInsertMode mode) noexcept {
  return mode == EphemeralInsertMode::kKeepExisting ||
         mode == EphemeralInsertMode::kReplaceExisting;
}

[[nodiscard]] inline bool IsValid(RecordSchemaFormat format) noexcept {
  switch (format) {
    case RecordSchemaFormat::kOne:
    case RecordSchemaFormat::kTwo:
    case RecordSchemaFormat::kThree:
    case RecordSchemaFormat::kFour:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(IndexSortDirection direction) noexcept {
  return direction == IndexSortDirection::kAscending ||
         direction == IndexSortDirection::kDescending;
}

[[nodiscard]] inline bool IsValid(IndexNullPlacement placement) noexcept {
  return placement == IndexNullPlacement::kFirst || placement == IndexNullPlacement::kLast;
}

[[nodiscard]] inline Result<void> ValidateDescriptor(
    const EphemeralRelationDescriptor& descriptor) {
  if (descriptor.field_count == 0 || descriptor.field_count > kMaximumRecordFieldCount ||
      descriptor.key_field_count == 0 || descriptor.key_field_count > descriptor.field_count ||
      descriptor.key_columns.size() != descriptor.key_field_count) {
    return std::unexpected(Misuse("ephemeral relation descriptor has an invalid field shape"));
  }
  if (!IsValid(descriptor.record_options.schema_format)) {
    return std::unexpected(Misuse("ephemeral relation descriptor has an invalid record format"));
  }
  if (descriptor.purpose != EphemeralRelationPurpose::kMembership &&
      descriptor.purpose != EphemeralRelationPurpose::kLookup &&
      descriptor.purpose != EphemeralRelationPurpose::ReusableMembership &&
      descriptor.purpose != EphemeralRelationPurpose::kMaterialized &&
      descriptor.purpose != EphemeralRelationPurpose::kQueue) {
    return std::unexpected(Misuse("ephemeral relation descriptor has an invalid purpose"));
  }
  for (const IndexColumnOrder& column : descriptor.key_columns) {
    if (!IsValid(column.direction()) || !IsValid(column.null_placement())) {
      return std::unexpected(Misuse("ephemeral relation descriptor has invalid ordering metadata"));
    }
  }
  const bool reusable = descriptor.purpose == EphemeralRelationPurpose::ReusableMembership;
  if ((descriptor.track_nulls && !reusable) ||
      (reusable &&
       (descriptor.field_count != 1U ||
        descriptor.key_columns.front().direction() != IndexSortDirection::kAscending ||
        descriptor.key_columns.front().null_placement() != IndexNullPlacement::kFirst))) {
    return std::unexpected(Misuse("reusable membership requires one ascending NULL-first key"));
  }
  if (descriptor.purpose == EphemeralRelationPurpose::kMaterialized &&
      (descriptor.field_count < 2U || descriptor.key_field_count != 1U ||
       descriptor.key_columns.front().direction() != IndexSortDirection::kAscending ||
       descriptor.key_columns.front().null_placement() != IndexNullPlacement::kFirst)) {
    return std::unexpected(
        Misuse("materialized relation requires one ascending NULL-first sequence key"));
  }
  if (descriptor.purpose == EphemeralRelationPurpose::kQueue &&
      (descriptor.field_count < 2U || descriptor.key_field_count >= descriptor.field_count ||
       descriptor.key_columns.back().direction() != IndexSortDirection::kAscending ||
       descriptor.key_columns.back().null_placement() != IndexNullPlacement::kFirst)) {
    return std::unexpected(
        Misuse("queue relation requires a trailing ascending NULL-first sequence key"));
  }
  return {};
}

enum class BuiltinHashCollation : std::uint8_t {
  kBinary,
  kNoCase,
  kRTrim,
};

[[nodiscard]] inline bool EqualAsciiCaseInsensitive(std::string_view left,
                                                    std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < left.size(); ++i) {
    const auto a = static_cast<unsigned char>(left[i]);
    const auto b = static_cast<unsigned char>(right[i]);
    const unsigned char la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32U) : a;
    const unsigned char lb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32U) : b;
    if (la != lb) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline std::optional<BuiltinHashCollation> ClassifyHashCollation(
    const Collation& collation) noexcept {
  const std::string_view name = collation.name();
  if (EqualAsciiCaseInsensitive(name, "BINARY")) {
    return BuiltinHashCollation::kBinary;
  }
  if (EqualAsciiCaseInsensitive(name, "NOCASE")) {
    return BuiltinHashCollation::kNoCase;
  }
  if (EqualAsciiCaseInsensitive(name, "RTRIM")) {
    return BuiltinHashCollation::kRTrim;
  }
  return std::nullopt;
}

[[nodiscard]] inline std::uint64_t Mix64(std::uint64_t x) noexcept {
  x ^= x >> 30U;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27U;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31U;
  return x;
}

inline void HashCombine(std::uint64_t& seed, std::uint64_t value) noexcept {
  seed = Mix64(seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U)));
}

inline void HashBytes(std::uint64_t& seed, std::span<const std::byte> bytes) noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  for (const std::byte b : bytes) {
    h ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(b));
    h *= 1099511628211ULL;
  }
  HashCombine(seed, h);
}

inline void HashText(std::uint64_t& seed, std::string_view text,
                     BuiltinHashCollation collation) noexcept {
  if (collation == BuiltinHashCollation::kRTrim) {
    while (!text.empty() && text.back() == ' ') {
      text.remove_suffix(1U);
    }
  }
  std::uint64_t h = 14695981039346656037ULL;
  if (collation == BuiltinHashCollation::kNoCase) {
    for (const char ch : text) {
      auto c = static_cast<unsigned char>(ch);
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<unsigned char>(c + 32U);
      }
      h ^= static_cast<std::uint64_t>(c);
      h *= 1099511628211ULL;
    }
  } else {
    for (const char ch : text) {
      h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
      h *= 1099511628211ULL;
    }
  }
  HashCombine(seed, h);
}

inline void HashRealCanonical(std::uint64_t& seed, double value) noexcept {
  if (std::isnan(value)) {
    HashCombine(seed, 1ULL);
    return;
  }
  constexpr double kMinInt64 = -9223372036854775808.0;        // -2^63 (exact IEEE-754)
  constexpr double kMaxInt64PlusOne = 9223372036854775808.0;  // 2^63 (exact IEEE-754)
  if (std::isfinite(value) && std::trunc(value) == value && value >= kMinInt64 &&
      value < kMaxInt64PlusOne) {
    const auto integer = static_cast<std::int64_t>(value);
    HashCombine(seed, 2ULL);
    HashCombine(seed, std::bit_cast<std::uint64_t>(integer));
    return;
  }
  HashCombine(seed, 3ULL);
  const double normalized = value == 0.0 ? 0.0 : value;
  HashCombine(seed, std::bit_cast<std::uint64_t>(normalized));
}

inline void HashSqlValueField(std::uint64_t& seed, const SqlValue& value,
                              BuiltinHashCollation collation) noexcept {
  switch (value.type()) {
    case SqlValueType::kNull:
      HashCombine(seed, 1ULL);
      return;
    case SqlValueType::kInteger:
      if (const auto iv = value.integer_value(); iv.has_value()) {
        HashCombine(seed, 2ULL);
        HashCombine(seed, std::bit_cast<std::uint64_t>(*iv));
      }
      return;
    case SqlValueType::kReal:
      if (const auto rv = value.real_value(); rv.has_value()) {
        HashRealCanonical(seed, *rv);
      }
      return;
    case SqlValueType::kText:
      if (const auto tv = value.text_value(); tv.has_value()) {
        HashCombine(seed, 4ULL);
        HashText(seed, tv->bytes(), collation);
      }
      return;
    case SqlValueType::kBlob:
      if (const auto bv = value.blob_value(); bv.has_value()) {
        HashCombine(seed, 5ULL);
        HashBytes(seed, *bv);
      }
      return;
  }
}

[[nodiscard]] inline std::uint64_t HashRecordKeyPrefix(
    const RecordView& view, std::span<const BuiltinHashCollation> collations) noexcept {
  std::uint64_t seed = 0x517cc1b727220a95ULL;
  RecordCursor cursor = view.cursor();
  for (const BuiltinHashCollation collation : collations) {
    const std::optional<RecordFieldView> field = cursor.Next();
    if (!field.has_value()) {
      break;
    }
    switch (field->type()) {
      case SqlValueType::kNull:
        HashCombine(seed, 1ULL);
        break;
      case SqlValueType::kInteger:
        if (const auto iv = field->integer_value(); iv.has_value()) {
          HashCombine(seed, 2ULL);
          HashCombine(seed, std::bit_cast<std::uint64_t>(*iv));
        }
        break;
      case SqlValueType::kReal:
        if (const auto rv = field->real_value(); rv.has_value()) {
          HashRealCanonical(seed, *rv);
        }
        break;
      case SqlValueType::kText:
        if (const auto tv = field->text_value(); tv.has_value()) {
          HashCombine(seed, 4ULL);
          HashText(seed, tv->bytes(), collation);
        }
        break;
      case SqlValueType::kBlob:
        if (const auto bv = field->blob_value(); bv.has_value()) {
          HashCombine(seed, 5ULL);
          HashBytes(seed, *bv);
        }
        break;
    }
  }
  return seed;
}

[[nodiscard]] inline std::uint64_t HashValueKeyPrefix(
    std::span<const SqlValue> key, std::span<const BuiltinHashCollation> collations) noexcept {
  std::uint64_t seed = 0x517cc1b727220a95ULL;
  for (std::size_t i = 0U; i < key.size() && i < collations.size(); ++i) {
    HashSqlValueField(seed, key[i], collations[i]);
  }
  return seed;
}

struct EphemeralSlab {
  ByteBuffer bytes;
  std::size_t used = 0;
};

struct EphemeralMemoryEntry {
  ByteView bytes;
  std::uint64_t hash = 0;
  bool live = true;
};

struct EphemeralMemoryBackend {
  std::vector<EphemeralSlab> slabs;
  std::vector<EphemeralMemoryEntry> entries;
  std::vector<std::uint32_t> buckets;
  std::vector<std::uint32_t> sorted_order;
  std::vector<std::uint32_t> lookup_heads;
  std::vector<std::uint32_t> lookup_next;
  std::size_t lookup_prefix_width = 0;
  std::uint32_t lookup_cursor = std::numeric_limits<std::uint32_t>::max();
  std::size_t occupied_slots = 0;
  std::size_t scan_pos = 0;
  std::size_t accounted_bytes = 0;
};

[[nodiscard]] inline Result<void> PopulateMemoryLookupBuckets(
    EphemeralMemoryBackend& mem, std::size_t cap, std::size_t prefix_width,
    std::span<const BuiltinHashCollation> hash_collations,
    std::span<const IndexColumnOrder> key_columns, RecordCodecOptions record_options) {
  constexpr std::uint32_t kEmpty = std::numeric_limits<std::uint32_t>::max();
  mem.lookup_heads.assign(cap, kEmpty);
  mem.lookup_next.assign(mem.entries.size(), kEmpty);
  const std::size_t mask = cap - 1U;
  const auto prefix_colls = hash_collations.first(std::min(prefix_width, hash_collations.size()));
  const bool single_col = prefix_width == 1U && !prefix_colls.empty();
  for (std::size_t i = mem.entries.size(); i-- > 0U;) {
    const EphemeralMemoryEntry& entry = mem.entries[i];
    if (!entry.live) {
      continue;
    }
    std::uint64_t hash = 0U;
    bool hashed = false;
    if (single_col) {
      const FastRecordScalar fast = TryReadInlineRecordField(entry.bytes, 0U, true);
      if (fast.kind == FastRecordScalarKind::kInteger) {
        hash = 0x517cc1b727220a95ULL;
        HashCombine(hash, 2ULL);
        HashCombine(hash, std::bit_cast<std::uint64_t>(fast.integer_value));
        hashed = true;
      } else if (fast.kind == FastRecordScalarKind::kText) {
        hash = 0x517cc1b727220a95ULL;
        HashCombine(hash, 4ULL);
        HashText(hash,
                 std::string_view{reinterpret_cast<const char*>(fast.bytes_value.data()),
                                  fast.bytes_value.size()},
                 prefix_colls[0]);
        hashed = true;
      }
    }
    if (!hashed) {
      auto parsed = RecordView::Parse(entry.bytes, record_options);
      if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
      }
      hash = HashRecordKeyPrefix(*parsed, prefix_colls);
    }
    const std::size_t bucket = static_cast<std::size_t>(hash) & mask;
    mem.lookup_next[i] = mem.lookup_heads[bucket];
    mem.lookup_heads[bucket] = static_cast<std::uint32_t>(i);
  }
  // Preserve exact key_columns ordering within buckets that contain > 1 entry.
  std::vector<std::uint32_t> chain;
  std::optional<Error> sort_error;
  for (std::size_t b = 0U; b < cap; ++b) {
    const std::uint32_t head = mem.lookup_heads[b];
    if (head == kEmpty || mem.lookup_next[head] == kEmpty) {
      continue;
    }
    chain.clear();
    for (std::uint32_t cur = head; cur != kEmpty; cur = mem.lookup_next[cur]) {
      chain.push_back(cur);
    }
    std::ranges::stable_sort(chain, [&](std::uint32_t lhs_idx, std::uint32_t rhs_idx) -> bool {
      if (sort_error.has_value()) {
        return false;
      }
      auto lhs = RecordView::Parse(mem.entries[lhs_idx].bytes, record_options);
      if (!lhs.has_value()) {
        sort_error = std::move(lhs.error());
        return false;
      }
      auto rhs = RecordView::Parse(mem.entries[rhs_idx].bytes, record_options);
      if (!rhs.has_value()) {
        sort_error = std::move(rhs.error());
        return false;
      }
      auto cmp = CompareRecordPrefixes(*lhs, *rhs, key_columns);
      if (!cmp.has_value()) {
        sort_error = std::move(cmp.error());
        return false;
      }
      return *cmp == std::weak_ordering::less;
    });
    if (sort_error.has_value()) {
      return std::unexpected(std::move(*sort_error));
    }
    mem.lookup_heads[b] = chain.front();
    for (std::size_t k = 0U; k + 1U < chain.size(); ++k) {
      mem.lookup_next[chain[k]] = chain[k + 1U];
    }
    mem.lookup_next[chain.back()] = kEmpty;
  }
  mem.lookup_prefix_width = prefix_width;
  return {};
}

}  // namespace modern_sqlite::ephemeral_detail

#endif  // MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
