#ifndef MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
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
  std::size_t occupied_slots = 0;
  std::size_t scan_pos = 0;
  std::size_t accounted_bytes = 0;
};

}  // namespace modern_sqlite::ephemeral_detail

#endif  // MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
