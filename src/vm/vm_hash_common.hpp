#ifndef MODERN_SQLITE_SRC_VM_VM_HASH_COMMON_HPP_
#define MODERN_SQLITE_SRC_VM_VM_HASH_COMMON_HPP_

#include <algorithm>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <vector>

#include "../runtime/sql_value_access.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::vm_detail {

enum class HashKeyCollationKind : std::uint8_t {
  Binary = 0,
  NoCase = 1,
  RTrim = 2,
  Custom = 3,
};

inline constexpr std::uint64_t kHashFnvOffsetBasis = 14695981039346656037ULL;
inline constexpr std::uint64_t kHashFnvPrime = 1099511628211ULL;
inline constexpr std::uint64_t kNullSqlHashTag = 0x9e3779b97f4a7c15ULL;
inline constexpr std::uint64_t kRealSqlHashTag = 0x2222222222222222ULL;
inline constexpr std::uint64_t kTextSqlHashTag = 0x3333333333333333ULL;
inline constexpr std::uint64_t kBlobSqlHashTag = 0x4444444444444444ULL;

[[nodiscard]] inline constexpr std::uint64_t MixHashInt64(std::int64_t value) noexcept {
  auto x = static_cast<std::uint64_t>(value);
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31U);
}

[[nodiscard]] inline std::uint64_t HashBinaryBytes64(std::string_view bytes) noexcept {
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

[[nodiscard]] inline std::uint64_t HashCollatedBytes(std::string_view bytes,
                                                     HashKeyCollationKind kind) noexcept {
  if (kind == HashKeyCollationKind::RTrim) {
    while (!bytes.empty() && bytes.back() == ' ') {
      bytes.remove_suffix(1U);
    }
  }
  if (kind == HashKeyCollationKind::NoCase) {
    std::uint64_t h = kHashFnvOffsetBasis;
    // Match NoCaseCollation: stop comparing at the first embedded NUL byte, then break ties
    // strictly by total byte length.
    for (const char ch : bytes) {
      if (ch == '\0') {
        break;
      }
      h ^= static_cast<std::uint64_t>(SqliteToLower(static_cast<unsigned char>(ch)));
      h *= kHashFnvPrime;
    }
    h ^= static_cast<std::uint64_t>(bytes.size());
    h *= kHashFnvPrime;
    return h;
  }
  return HashBinaryBytes64(bytes);
}

[[nodiscard]] inline std::uint64_t HashSingleSqlKey(const SqlValue& value,
                                                    HashKeyCollationKind kind) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return kNullSqlHashTag;
    case SqlValueType::Integer:
      return MixHashInt64(SqlValueAccess::Integer(value));
    case SqlValueType::Real: {
      const double rv = SqlValueAccess::Real(value);
      // Match SQLite numeric equivalence: 1 == 1.0, 0 == -0.0, INT64_MIN == -9223372036854775808.0.
      constexpr double kInt64MinAsDouble = -9223372036854775808.0;
      constexpr double kInt64UpperBound = 9223372036854775808.0;
      if (std::isfinite(rv) && rv >= kInt64MinAsDouble && rv < kInt64UpperBound) {
        const auto as_int = static_cast<std::int64_t>(rv);
        if (static_cast<double>(as_int) == rv) {
          return MixHashInt64(as_int);
        }
      }
      const double normalized = (rv == 0.0) ? 0.0 : rv;
      const auto bits = std::bit_cast<std::uint64_t>(normalized);
      return MixHashInt64(static_cast<std::int64_t>(bits)) ^ kRealSqlHashTag;
    }
    case SqlValueType::Text:
      if (kind == HashKeyCollationKind::Custom) {
        return kTextSqlHashTag;
      }
      return HashCollatedBytes(SqlValueAccess::Text(value).bytes(), kind) ^ kTextSqlHashTag;
    case SqlValueType::Blob: {
      const ByteView bv = SqlValueAccess::Blob(value);
      return HashCollatedBytes(AsStringView(bv), HashKeyCollationKind::Binary) ^ kBlobSqlHashTag;
    }
  }
  return kNullSqlHashTag;
}

[[nodiscard]] inline std::weak_ordering CompareSingleHashValue(
    const SqlValue& left, const SqlValue& right, const Collation& collation) noexcept {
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

[[nodiscard]] inline std::size_t EstimateSqlValueBytes(const SqlValue& value) noexcept {
  std::size_t bytes = sizeof(SqlValue);
  if (value.type() == SqlValueType::Text) {
    bytes += SqlValueAccess::Text(value).size_bytes();
  } else if (value.type() == SqlValueType::Blob) {
    bytes += SqlValueAccess::Blob(value).size();
  }
  return bytes;
}

template <typename T>
inline void ReserveGeometric(std::vector<T>& vec, std::size_t needed) {
  if (vec.capacity() < needed) {
    const std::size_t cap = vec.capacity();
    const std::size_t doubled =
        cap <= (std::numeric_limits<std::size_t>::max() / 2U) ? (cap * 2U) : needed;
    vec.reserve(std::max({needed, doubled, std::size_t{64U}}));
  }
}

[[nodiscard]] inline Status DecodeSpilledRecordFieldInto(const RecordFieldView& field,
                                                         std::size_t max_value_bytes,
                                                         SqlValue& dst) noexcept {
  dst.set_subtype(0U);
  switch (field.type()) {
    case SqlValueType::Null:
      SqlValueAccess::SetNull(dst);
      return {};
    case SqlValueType::Integer: {
      const auto iv = field.integer_value();
      if (!iv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash integer field is invalid"));
      }
      SqlValueAccess::SetInteger(dst, *iv);
      return {};
    }
    case SqlValueType::Real: {
      const auto rv = field.real_value();
      if (!rv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash real field is invalid"));
      }
      SqlValueAccess::SetReal(dst, *rv);
      return {};
    }
    case SqlValueType::Text: {
      const auto tv = field.text_value();
      if (!tv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash text field is invalid"));
      }
      if (tv->size_bytes() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash text field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyText(dst, *tv);
    }
    case SqlValueType::Blob: {
      const auto bv = field.blob_value();
      if (!bv.has_value()) {
        return std::unexpected(Error::Corruption("spilled hash blob field is invalid"));
      }
      if (bv->size() > max_value_bytes) {
        return std::unexpected(
            Error::TooLarge("spilled hash blob field exceeds the VM value limit"));
      }
      return SqlValueAccess::CopyBlob(dst, *bv);
    }
  }
  return {};
}

}  // namespace modern_sqlite::vm_detail

#endif  // MODERN_SQLITE_SRC_VM_VM_HASH_COMMON_HPP_
