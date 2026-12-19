#ifndef MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
#include "temporary_storage_internal.hpp"

namespace modern_sqlite::ephemeral_detail {

[[nodiscard]] inline Error MakeError(ErrorCode code, std::string_view message) noexcept {
  return Error::Make(code, message);
}

[[nodiscard]] inline Error Misuse(std::string_view message) noexcept {
  return Error::Misuse(message);
}

[[nodiscard]] inline Error Corruption(std::string_view message) noexcept {
  return Error::Corruption(message);
}

[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return Error::Internal(message);
}

[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return Error::TooLarge(message);
}

[[nodiscard]] inline bool IsValid(EphemeralInsertMode mode) noexcept {
  return mode == EphemeralInsertMode::KeepExisting || mode == EphemeralInsertMode::ReplaceExisting;
}

[[nodiscard]] inline bool IsValid(RecordSchemaFormat format) noexcept {
  switch (format) {
    case RecordSchemaFormat::One:
    case RecordSchemaFormat::Two:
    case RecordSchemaFormat::Three:
    case RecordSchemaFormat::Four:
      return true;
  }
  return false;
}

[[nodiscard]] inline bool IsValid(IndexSortDirection direction) noexcept {
  return direction == IndexSortDirection::Ascending || direction == IndexSortDirection::Descending;
}

[[nodiscard]] inline bool IsValid(IndexNullPlacement placement) noexcept {
  return placement == IndexNullPlacement::First || placement == IndexNullPlacement::Last;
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
  if (descriptor.purpose != EphemeralRelationPurpose::Membership &&
      descriptor.purpose != EphemeralRelationPurpose::Lookup &&
      descriptor.purpose != EphemeralRelationPurpose::OrderedLookup &&
      descriptor.purpose != EphemeralRelationPurpose::ReusableMembership &&
      descriptor.purpose != EphemeralRelationPurpose::Materialized &&
      descriptor.purpose != EphemeralRelationPurpose::Queue) {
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
        descriptor.key_columns.front().direction() != IndexSortDirection::Ascending ||
        descriptor.key_columns.front().null_placement() != IndexNullPlacement::First))) {
    return std::unexpected(Misuse("reusable membership requires one ascending NULL-first key"));
  }
  if (descriptor.purpose == EphemeralRelationPurpose::Materialized &&
      (descriptor.field_count < 2U || descriptor.key_field_count != 1U ||
       descriptor.key_columns.front().direction() != IndexSortDirection::Ascending ||
       descriptor.key_columns.front().null_placement() != IndexNullPlacement::First)) {
    return std::unexpected(
        Misuse("materialized relation requires one ascending NULL-first sequence key"));
  }
  if (descriptor.purpose == EphemeralRelationPurpose::Queue &&
      (descriptor.field_count < 2U || descriptor.key_field_count >= descriptor.field_count ||
       descriptor.key_columns.back().direction() != IndexSortDirection::Ascending ||
       descriptor.key_columns.back().null_placement() != IndexNullPlacement::First)) {
    return std::unexpected(
        Misuse("queue relation requires a trailing ascending NULL-first sequence key"));
  }
  return {};
}

enum class BuiltinHashCollation : std::uint8_t {
  Binary,
  NoCase,
  RTrim,
};

[[nodiscard]] inline std::optional<BuiltinHashCollation> ClassifyHashCollation(
    const Collation& collation) noexcept {
  const std::string_view name = collation.name();
  if (EqualAsciiCaseInsensitive(name, "BINARY")) {
    return BuiltinHashCollation::Binary;
  }
  if (EqualAsciiCaseInsensitive(name, "NOCASE")) {
    return BuiltinHashCollation::NoCase;
  }
  if (EqualAsciiCaseInsensitive(name, "RTRIM")) {
    return BuiltinHashCollation::RTrim;
  }
  return std::nullopt;
}

[[nodiscard]] inline std::uint64_t Mix64(std::uint64_t x) noexcept {
  x ^= x >> 32U;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 32U;
  return x;
}

inline void HashCombine(std::uint64_t& seed, std::uint64_t value) noexcept {
  seed = Mix64(seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U)));
}

inline void HashRawBytes(std::uint64_t& seed, const void* raw_data, std::size_t len) noexcept {
  const auto* data = static_cast<const unsigned char*>(raw_data);
  std::uint64_t h =
      0x517cc1b727220a95ULL ^ (static_cast<std::uint64_t>(len) * 0x9e3779b185ebca87ULL);
  if (len >= 8U) {
    do {
      std::uint64_t w = 0U;
      std::memcpy(&w, data, 8U);
      h = (h ^ w) * 0x9e3779b185ebca87ULL;
      h ^= h >> 32U;
      data += 8U;
      len -= 8U;
    } while (len >= 8U);
  }
  if (len != 0U) {
    std::uint64_t tail = 0U;
    if ((len & 4U) != 0U) {
      std::uint32_t w4 = 0U;
      std::memcpy(&w4, data, 4U);
      tail = w4;
      data += 4U;
    }
    if ((len & 2U) != 0U) {
      std::uint16_t w2 = 0U;
      std::memcpy(&w2, data, 2U);
      tail = (tail << 16U) | w2;
      data += 2U;
    }
    if ((len & 1U) != 0U) {
      tail = (tail << 8U) | static_cast<std::uint64_t>(*data);
    }
    h = (h ^ tail) * 0x9e3779b185ebca87ULL;
    h ^= h >> 32U;
  }
  HashCombine(seed, h);
}

inline void HashBytes(std::uint64_t& seed, std::span<const std::byte> bytes) noexcept {
  HashRawBytes(seed, bytes.data(), bytes.size());
}

inline void HashText(std::uint64_t& seed, std::string_view text,
                     BuiltinHashCollation collation) noexcept {
  if (collation == BuiltinHashCollation::RTrim) {
    while (!text.empty() && text.back() == ' ') {
      text.remove_suffix(1U);
    }
  }
  if (collation != BuiltinHashCollation::NoCase) [[likely]] {
    HashRawBytes(seed, text.data(), text.size());
    return;
  }
  std::uint64_t h =
      0x517cc1b727220a95ULL ^ (static_cast<std::uint64_t>(text.size()) * 0x9e3779b185ebca87ULL);
  const auto* data = reinterpret_cast<const unsigned char*>(text.data());
  std::size_t len = text.size();
  while (len >= 8U) {
    std::uint64_t w = 0U;
    for (std::size_t i = 0U; i < 8U; ++i) {
      unsigned char c = data[i];
      if (static_cast<unsigned char>(c - 'A') <= 25U) {
        c = static_cast<unsigned char>(c | 0x20U);
      }
      w |= static_cast<std::uint64_t>(c) << (i * 8U);
    }
    h = (h ^ w) * 0x9e3779b185ebca87ULL;
    h ^= h >> 32U;
    data += 8U;
    len -= 8U;
  }
  if (len != 0U) {
    std::uint64_t tail = 0U;
    for (std::size_t i = 0U; i < len; ++i) {
      unsigned char c = data[i];
      if (static_cast<unsigned char>(c - 'A') <= 25U) {
        c = static_cast<unsigned char>(c | 0x20U);
      }
      tail = (tail << 8U) | static_cast<std::uint64_t>(c);
    }
    h = (h ^ tail) * 0x9e3779b185ebca87ULL;
    h ^= h >> 32U;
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
    case SqlValueType::Null:
      HashCombine(seed, 1ULL);
      return;
    case SqlValueType::Integer:
      if (const auto iv = value.integer_value(); iv.has_value()) {
        HashCombine(seed, 2ULL);
        HashCombine(seed, std::bit_cast<std::uint64_t>(*iv));
      }
      return;
    case SqlValueType::Real:
      if (const auto rv = value.real_value(); rv.has_value()) {
        HashRealCanonical(seed, *rv);
      }
      return;
    case SqlValueType::Text:
      if (const auto tv = value.text_value(); tv.has_value()) {
        HashCombine(seed, 4ULL);
        HashText(seed, tv->bytes(), collation);
      }
      return;
    case SqlValueType::Blob:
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
      case SqlValueType::Null:
        HashCombine(seed, 1ULL);
        break;
      case SqlValueType::Integer:
        if (const auto iv = field->integer_value(); iv.has_value()) {
          HashCombine(seed, 2ULL);
          HashCombine(seed, std::bit_cast<std::uint64_t>(*iv));
        }
        break;
      case SqlValueType::Real:
        if (const auto rv = field->real_value(); rv.has_value()) {
          HashRealCanonical(seed, *rv);
        }
        break;
      case SqlValueType::Text:
        if (const auto tv = field->text_value(); tv.has_value()) {
          HashCombine(seed, 4ULL);
          HashText(seed, tv->bytes(), collation);
        }
        break;
      case SqlValueType::Blob:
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

[[nodiscard]] inline std::uint64_t HashBinaryValueKeyPrefix(
    std::span<const SqlValue> key) noexcept {
  std::uint64_t seed = 0x517cc1b727220a95ULL;
  for (const SqlValue& value : key) {
    switch (value.type()) {
      case SqlValueType::Null:
        HashCombine(seed, 1ULL);
        break;
      case SqlValueType::Integer:
        if (const auto iv = value.integer_value(); iv.has_value()) {
          HashCombine(seed, 2ULL);
          HashCombine(seed, std::bit_cast<std::uint64_t>(*iv));
        }
        break;
      case SqlValueType::Real:
        if (const auto rv = value.real_value(); rv.has_value()) {
          HashRealCanonical(seed, *rv);
        }
        break;
      case SqlValueType::Text:
        if (const auto tv = value.text_value(); tv.has_value()) {
          HashCombine(seed, 4ULL);
          HashRawBytes(seed, tv->bytes().data(), tv->bytes().size());
        }
        break;
      case SqlValueType::Blob:
        if (const auto bv = value.blob_value(); bv.has_value()) {
          HashCombine(seed, 5ULL);
          HashRawBytes(seed, bv->data(), bv->size());
        }
        break;
    }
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
  std::vector<std::pair<std::int64_t, std::uint32_t>> int64_sorted_keys;
  std::vector<std::uint32_t> lookup_heads;
  std::vector<std::uint32_t> lookup_next;
  std::size_t lookup_prefix_width = 0;
  std::uint32_t lookup_cursor = std::numeric_limits<std::uint32_t>::max();
  std::size_t occupied_slots = 0;
  std::size_t scan_pos = 0;
  std::size_t queue_head = 0;
  std::size_t accounted_bytes = 0;
  std::vector<SqlValue> flat_rows;
  std::size_t flat_row_cols = 0;
  std::size_t flat_payload_bytes = 0;
  bool use_flat_rows = false;
  mutable ByteBuffer flat_record_scratch{};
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
      if (fast.kind == FastRecordScalarKind::Integer) {
        hash = 0x517cc1b727220a95ULL;
        HashCombine(hash, 2ULL);
        HashCombine(hash, std::bit_cast<std::uint64_t>(fast.integer_value));
        hashed = true;
      } else if (fast.kind == FastRecordScalarKind::Text) {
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

template <bool HasSeq>
[[nodiscard]] inline ByteView TryEncodeValuesStackImpl(std::int64_t seq,
                                                       std::span<const SqlValue> values,
                                                       bool allow_const,
                                                       std::array<std::byte, 256>& buf) noexcept {
  const std::size_t n = values.size();
  if constexpr (HasSeq) {
    if (n > 15U) {
      return {};
    }
  } else {
    if (n == 0U || n > 16U) {
      return {};
    }
  }
  const RecordIntSpec seq_spec = HasSeq ? SelectRecordIntSpec(seq, allow_const) : RecordIntSpec{};
  std::size_t total_st_bytes = HasSeq ? 1U : 0U;  // seq serial_type is always <= 9 (< 0x80)
  std::size_t total_body_bytes = HasSeq ? seq_spec.byte_len : 0U;
  std::array<std::uint64_t, 16> serial_types;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, 16> st_vlens;       // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::array<std::uint8_t, 16> int_lens;       // NOLINT(cppcoreguidelines-pro-type-member-init)
  for (std::size_t i = 0U; i < n; ++i) {
    const SqlValue& v = values[i];
    std::uint64_t st = 0U;
    std::size_t body = 0U;
    switch (v.type()) {
      case SqlValueType::Null:
        break;
      case SqlValueType::Integer: {
        const RecordIntSpec spec = SelectRecordIntSpec(SqlValueAccess::Integer(v), allow_const);
        st = spec.serial_type;
        body = spec.byte_len;
        int_lens[i] = spec.byte_len;
        break;
      }
      case SqlValueType::Real: {
        const double d = SqlValueAccess::Real(v);
        if (!std::isnan(d)) {
          st = 7U;
          body = 8U;
        }
        break;
      }
      case SqlValueType::Text: {
        const std::size_t len = SqlValueAccess::Text(v).bytes().size();
        if (len > 240U) {
          return {};
        }
        st = 13U + (2U * len);
        body = len;
        break;
      }
      case SqlValueType::Blob: {
        const std::size_t len = SqlValueAccess::Blob(v).size();
        if (len > 240U) {
          return {};
        }
        st = 12U + (2U * len);
        body = len;
        break;
      }
    }
    const std::uint8_t vlen = st < 0x80U ? 1U : (st < 0x4000U ? 2U : 0U);
    if (vlen == 0U) {
      return {};
    }
    serial_types[i] = st;
    st_vlens[i] = vlen;
    total_st_bytes += vlen;
    total_body_bytes += body;
  }
  const std::size_t hdr_vlen = (total_st_bytes + 1U) < 0x80U ? 1U : 2U;
  const std::size_t hdr_len = hdr_vlen + total_st_bytes;
  const std::size_t total_size = hdr_len + total_body_bytes;
  if (total_size > buf.size()) {
    return {};
  }
  std::size_t pos = 0U;
  if (hdr_vlen == 1U) {
    buf[pos++] = static_cast<std::byte>(hdr_len);
  } else {
    buf[pos++] = static_cast<std::byte>(0x80U | ((hdr_len >> 7U) & 0x7FU));
    buf[pos++] = static_cast<std::byte>(hdr_len & 0x7FU);
  }
  if constexpr (HasSeq) {
    buf[pos++] = static_cast<std::byte>(seq_spec.serial_type);
  }
  for (std::size_t i = 0U; i < n; ++i) {
    const std::uint64_t st = serial_types[i];
    if (st_vlens[i] == 1U) {
      buf[pos++] = static_cast<std::byte>(st);
    } else {
      buf[pos++] = static_cast<std::byte>(0x80U | ((st >> 7U) & 0x7FU));
      buf[pos++] = static_cast<std::byte>(st & 0x7FU);
    }
  }
  if constexpr (HasSeq) {
    EncodeRecordSignedInt(buf.data() + pos, seq, seq_spec.byte_len);
    pos += seq_spec.byte_len;
  }
  for (std::size_t i = 0U; i < n; ++i) {
    const SqlValue& v = values[i];
    switch (v.type()) {
      case SqlValueType::Null:
        break;
      case SqlValueType::Integer:
        EncodeRecordSignedInt(buf.data() + pos, SqlValueAccess::Integer(v), int_lens[i]);
        pos += int_lens[i];
        break;
      case SqlValueType::Real: {
        const double d = SqlValueAccess::Real(v);
        if (!std::isnan(d)) {
          StoreBigEndian<std::uint64_t>(MutableByteView{buf}.subspan(pos, 8U).first<8U>(),
                                        std::bit_cast<std::uint64_t>(d));
          pos += 8U;
        }
        break;
      }
      case SqlValueType::Text: {
        const std::string_view sv = SqlValueAccess::Text(v).bytes();
        if (!sv.empty()) {
          std::memcpy(buf.data() + pos, sv.data(), sv.size());
          pos += sv.size();
        }
        break;
      }
      case SqlValueType::Blob: {
        const ByteView bv = SqlValueAccess::Blob(v);
        if (!bv.empty()) {
          std::memcpy(buf.data() + pos, bv.data(), bv.size());
          pos += bv.size();
        }
        break;
      }
    }
  }
  return ByteView{buf.data(), total_size};
}

[[nodiscard]] inline ByteView TryEncodeValuesStack(std::span<const SqlValue> values,
                                                   bool allow_const,
                                                   std::array<std::byte, 256>& buf) noexcept {
  return TryEncodeValuesStackImpl<false>(0, values, allow_const, buf);
}

// Directly encodes `[seq, values...]` into `buf` without allocating or populating scratch
// SqlValues.
[[nodiscard]] inline ByteView TryEncodeSeqValuesStack(std::int64_t seq,
                                                      std::span<const SqlValue> values,
                                                      bool allow_const,
                                                      std::array<std::byte, 256>& buf) noexcept {
  return TryEncodeValuesStackImpl<true>(seq, values, allow_const, buf);
}

}  // namespace modern_sqlite::ephemeral_detail

namespace modern_sqlite {

struct EphemeralRelation::Impl final : public TemporaryStorageSpillTarget {
  static constexpr std::uint32_t kEmptyBucket = std::numeric_limits<std::uint32_t>::max();
  static constexpr std::uint32_t kTombstoneBucket = kEmptyBucket - 1U;

  using Slab = ephemeral_detail::EphemeralSlab;
  using MemoryEntry = ephemeral_detail::EphemeralMemoryEntry;
  using MemoryBackend = ephemeral_detail::EphemeralMemoryBackend;

  struct BtreeBackend {
    explicit BtreeBackend(temporary_storage_detail::RelationRootLease owned_root) noexcept
        : root(std::move(owned_root)) {}

    temporary_storage_detail::RelationRootLease root;
    std::optional<IndexBtreeCursor> cursor;
    ByteBuffer current_record;
    std::size_t current_bytes = 0;
  };

  struct ProbeResult {
    std::optional<std::uint32_t> found_entry;
    std::size_t insert_slot = 0;
    bool reused_tombstone = false;
  };

  Impl(EphemeralRelationDescriptor owned_descriptor,
       StatementTemporaryStorage& statement_storage) noexcept
      : descriptor(std::move(owned_descriptor)),
        statement_state(
            &temporary_storage_detail::StatementStorageAccess::State(statement_storage)),
        physical_file_mode(statement_storage.file_spill_enabled()) {}

  ~Impl() override {
    ClearPosition();
    ReleaseMemoryBackend();
    memory_account.reset();
  }

  [[nodiscard]] ByteCount reclaimable_bytes() const noexcept override {
    if (!physical_file_mode || !memory.has_value() ||
        (state != EphemeralRelationState::Writing &&
         state != EphemeralRelationState::LookupReady)) {
      return ByteCount{0};
    }
    return ByteCount{memory->accounted_bytes};
  }

  [[nodiscard]] Status SpillForPressure() override {
    if (!physical_file_mode || !memory.has_value() ||
        (state != EphemeralRelationState::Writing &&
         state != EphemeralRelationState::LookupReady)) {
      return std::unexpected(
          ephemeral_detail::Misuse("ephemeral relation cannot spill in its current state"));
    }
    return SpillMemoryToBtree();
  }

  [[nodiscard]] bool has_btree() const noexcept { return btree.has_value(); }

  [[nodiscard]] bool has_memory() const noexcept { return memory.has_value(); }

  [[nodiscard]] MemoryBackend& Memory() noexcept {
    if (!memory.has_value()) {
      std::terminate();
    }
    return *memory;
  }

  [[nodiscard]] const MemoryBackend& Memory() const noexcept {
    if (!memory.has_value()) {
      std::terminate();
    }
    return *memory;
  }

  [[nodiscard]] bool file_backed() const noexcept { return physical_file_mode && has_btree(); }

  [[nodiscard]] BtreeBackend& Btree() noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] const BtreeBackend& Btree() const noexcept {
    if (!btree.has_value()) {
      std::terminate();
    }
    return *btree;
  }

  [[nodiscard]] TemporaryMemoryAccount& Account() noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] const TemporaryMemoryAccount& Account() const noexcept {
    if (!memory_account.has_value()) {
      std::terminate();
    }
    return *memory_account;
  }

  [[nodiscard]] Result<void> CheckStorage() const {
    if (temporary_storage_detail::StatementStorageAccess::Failed(*statement_state)) {
      return std::unexpected(ephemeral_detail::Misuse("statement temporary storage is failed"));
    }
    return {};
  }

  void MarkStatementFailed() const noexcept {
    temporary_storage_detail::StatementStorageAccess::MarkFailed(*statement_state);
  }

  void MarkBtreeFailure() noexcept {
    if (btree.has_value()) {
      btree->root.MarkStatementFailed();
    } else {
      MarkStatementFailed();
    }
  }

  void ReleaseMemoryBackend() noexcept;
  void ReleaseMemoryDelta(MemoryBackend& mem, std::size_t delta) noexcept;
  [[nodiscard]] Status ReserveMemoryDelta(MemoryBackend& mem, std::size_t delta);
  [[nodiscard]] Result<MutableByteView> AllocateInSlab(MemoryBackend& mem, std::size_t size);
  [[nodiscard]] Status EnsureHashTableCapacity(MemoryBackend& mem);
  [[nodiscard]] Result<ProbeResult> ProbeMemoryRecord(const MemoryBackend& mem,
                                                      const RecordView& key_view,
                                                      std::uint64_t hash) const;
  [[nodiscard]] Result<bool> ContainsMemoryValues(const MemoryBackend& mem,
                                                  std::span<const SqlValue> key) const;
  [[nodiscard]] Status SpillMemoryToBtree();
  [[nodiscard]] Result<ProbeResult> ProbeMemoryValues(const MemoryBackend& mem,
                                                      std::span<const SqlValue> key,
                                                      std::uint64_t hash) const;
  [[nodiscard]] Result<EphemeralInsertResult> InsertMemoryValues(
      std::span<const SqlValue> values, EphemeralInsertMode mode,
      std::optional<std::uint64_t> precomputed_hash = std::nullopt);
  [[nodiscard]] Result<EphemeralInsertResult> InsertMemory(ByteView record, const RecordView& view,
                                                           EphemeralInsertMode mode);
  [[nodiscard]] Status LoadMemoryCurrent(ByteView bytes);
  [[nodiscard]] Result<bool> TryAppendFlatRow(std::span<const SqlValue> values);
  [[nodiscard]] Status LoadFlatRowCurrent(const MemoryBackend& mem, std::size_t row_index);
  [[nodiscard]] Result<RecordView> EncodeFlatRowView(const MemoryBackend& mem,
                                                     std::size_t row_index) const;
  [[nodiscard]] Status EnsureBtree();
  void ClearBtreeCurrent() noexcept;
  void ClearPosition() noexcept;
  [[nodiscard]] Result<bool> EnsureMemoryLookupIndex(MemoryBackend& mem, std::size_t prefix_width);
  [[nodiscard]] Result<bool> MatchMemoryLookupPrefix(ByteView entry_bytes,
                                                     std::span<const SqlValue> key) const;
  [[nodiscard]] Result<void> LoadBtreeCurrent();
  [[nodiscard]] Result<IndexBtreeCursor*> OpenBtreeCursor();
  [[nodiscard]] Result<bool> AdvancePosition();
  [[nodiscard]] Result<std::weak_ordering> CompareCurrentPrefix(std::span<const SqlValue> key);
  [[nodiscard]] Result<bool> SeekBtreeKey(std::span<const SqlValue> key);
  [[nodiscard]] Status LoadNullPresence();
  [[nodiscard]] Result<EphemeralInsertResult> InsertBtree(ByteView record,
                                                          EphemeralInsertMode mode);
  [[nodiscard]] Status AppendSequencedRow(std::span<const SqlValue> values,
                                          std::string_view duplicate_error, bool try_memory = true);
  [[nodiscard]] Result<bool> PopFirstFromMemory(std::size_t payload_count,
                                                std::span<SqlValue> output);
  [[nodiscard]] Result<bool> PopFirstFromBtree(std::size_t payload_count,
                                               std::span<SqlValue> output);

  EphemeralRelationDescriptor descriptor;
  temporary_storage_detail::StatementState* statement_state;
  bool physical_file_mode;
  bool memory_eligible = false;
  bool all_binary_key_collations = false;
  std::vector<ephemeral_detail::BuiltinHashCollation> hash_collations;
  std::optional<MemoryBackend> memory;
  std::optional<BtreeBackend> btree;
  mutable std::optional<RecordView> current_view;
  std::vector<SqlValue> append_scratch;
  std::size_t count = 0;
  std::int64_t next_sequence = 0;
  bool has_null_key = false;
  EphemeralRelationState state = EphemeralRelationState::Writing;
  std::optional<TemporaryMemoryAccount> memory_account;
};

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_SRC_TEMPORARY_STORAGE_EPHEMERAL_RELATION_INTERNAL_HPP_
