#ifndef MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PREFIX_HPP_
#define MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PREFIX_HPP_

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite::temporary_storage_detail {

inline constexpr std::uint64_t kPayloadMask62 = (std::uint64_t{1} << 62U) - 1U;

[[nodiscard]] inline std::uint64_t PackBytesPrefix7(const std::byte* data,
                                                    std::size_t size) noexcept {
  std::uint64_t acc = 0U;
  const std::size_t n = size < 7U ? size : 7U;
  for (std::size_t i = 0U; i < n; ++i) {
    acc |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(data[i])) << (48U - (i * 8U));
  }
  return acc;
}

enum class SortClass : std::uint8_t {
  Numeric = 0,
  Text = 1,
  Blob = 2,
};

[[nodiscard]] inline std::uint64_t FinalizeSortablePrefix(SortClass sort_class,
                                                          std::uint64_t payload_62,
                                                          const IndexColumnOrder& order) noexcept {
  auto cls = static_cast<std::uint64_t>(sort_class);
  const bool desc = order.direction() == IndexSortDirection::Descending;
  const bool nulls_last = order.null_placement() == IndexNullPlacement::Last;
  if (desc) {
    cls = 2U - cls;
    payload_62 = (~payload_62) & kPayloadMask62;
  }
  const std::uint64_t tag = nulls_last ? cls : (cls + 1U);
  return (tag << 62U) | payload_62;
}

[[nodiscard]] inline std::uint64_t SortablePrefixNumeric(double d,
                                                         const IndexColumnOrder& order) noexcept {
  if (std::isnan(d)) {
    return order.null_placement() == IndexNullPlacement::Last ? ~std::uint64_t{0}
                                                              : std::uint64_t{0};
  }
  if (d == 0.0) {
    d = 0.0;
  }
  const auto bits = std::bit_cast<std::uint64_t>(d);
  const std::uint64_t ord =
      (bits & (std::uint64_t{1} << 63U)) != 0U ? ~bits : (bits ^ (std::uint64_t{1} << 63U));
  return FinalizeSortablePrefix(SortClass::Numeric, ord >> 2U, order);
}

[[nodiscard]] inline std::uint64_t SortablePrefixInt64(std::int64_t v,
                                                       const IndexColumnOrder& order) noexcept {
  const auto bits = std::bit_cast<std::uint64_t>(static_cast<double>(v));
  const std::uint64_t ord =
      (bits & (std::uint64_t{1} << 63U)) != 0U ? ~bits : (bits ^ (std::uint64_t{1} << 63U));
  return FinalizeSortablePrefix(SortClass::Numeric, ord >> 2U, order);
}

[[nodiscard]] inline std::uint64_t ComputeSortablePrefix64(const SqlValue& value,
                                                           const IndexColumnOrder& order,
                                                           bool is_binary_collation) noexcept {
  switch (value.type()) {
    case SqlValueType::Null:
      return order.null_placement() == IndexNullPlacement::Last ? ~std::uint64_t{0}
                                                                : std::uint64_t{0};
    case SqlValueType::Integer:
      return SortablePrefixNumeric(static_cast<double>(value.integer_value().value_or(0)), order);
    case SqlValueType::Real:
      return SortablePrefixNumeric(value.real_value().value_or(0.0), order);
    case SqlValueType::Text: {
      std::uint64_t payload = 0U;
      if (is_binary_collation) {
        if (const auto tv = value.text_value(); tv.has_value()) {
          const ByteView bytes = AsBytes(tv->bytes());
          payload = PackBytesPrefix7(bytes.data(), bytes.size());
        }
      }
      return FinalizeSortablePrefix(SortClass::Text, payload, order);
    }
    case SqlValueType::Blob: {
      std::uint64_t payload = 0U;
      if (const auto bv = value.blob_value(); bv.has_value()) {
        payload = PackBytesPrefix7(bv->data(), bv->size());
      }
      return FinalizeSortablePrefix(SortClass::Blob, payload, order);
    }
  }
  return 0U;
}

[[nodiscard]] inline std::uint64_t ComputeSortablePrefix64(const RecordFieldView& field,
                                                           const IndexColumnOrder& order,
                                                           bool is_binary_collation) noexcept {
  switch (field.type()) {
    case SqlValueType::Null:
      return order.null_placement() == IndexNullPlacement::Last ? ~std::uint64_t{0}
                                                                : std::uint64_t{0};
    case SqlValueType::Integer:
      return SortablePrefixNumeric(static_cast<double>(field.integer_value().value_or(0)), order);
    case SqlValueType::Real:
      return SortablePrefixNumeric(field.real_value().value_or(0.0), order);
    case SqlValueType::Text: {
      std::uint64_t payload = 0U;
      if (is_binary_collation) {
        if (const auto tv = field.text_value(); tv.has_value()) {
          const ByteView bytes = AsBytes(tv->bytes());
          payload = PackBytesPrefix7(bytes.data(), bytes.size());
        }
      }
      return FinalizeSortablePrefix(SortClass::Text, payload, order);
    }
    case SqlValueType::Blob: {
      std::uint64_t payload = 0U;
      if (const auto bv = field.blob_value(); bv.has_value()) {
        payload = PackBytesPrefix7(bv->data(), bv->size());
      }
      return FinalizeSortablePrefix(SortClass::Blob, payload, order);
    }
  }
  return 0U;
}

[[nodiscard]] inline bool IsExactSortableReal(double d) noexcept {
  if (std::isnan(d)) {
    return true;
  }
  if (d == 0.0) {
    d = 0.0;
  }
  return (std::bit_cast<std::uint64_t>(d) & 3ULL) == 0ULL;
}

[[nodiscard]] inline bool IsExactSortableKey(const SqlValue& value) noexcept {
  if (value.type() == SqlValueType::Null) {
    return true;
  }
  if (const auto iv = value.integer_value(); iv.has_value()) {
    constexpr auto kExactLimit = static_cast<std::int64_t>(std::uint64_t{1} << 50U);
    return *iv > -kExactLimit && *iv < kExactLimit;
  }
  if (const auto rv = value.real_value(); rv.has_value()) {
    return IsExactSortableReal(*rv);
  }
  return false;
}

[[nodiscard]] inline bool IsExactSortableKey(const RecordFieldView& field) noexcept {
  if (field.type() == SqlValueType::Null) {
    return true;
  }
  if (const auto iv = field.integer_value(); iv.has_value()) {
    constexpr auto kExactLimit = static_cast<std::int64_t>(std::uint64_t{1} << 50U);
    return *iv > -kExactLimit && *iv < kExactLimit;
  }
  if (const auto rv = field.real_value(); rv.has_value()) {
    return IsExactSortableReal(*rv);
  }
  return false;
}

}  // namespace modern_sqlite::temporary_storage_detail

#endif  // MODERN_SQLITE_SRC_TEMPORARY_STORAGE_RECORD_SORTER_PREFIX_HPP_
