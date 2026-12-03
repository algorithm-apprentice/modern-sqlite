#ifndef MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_INTERNAL_HELPERS_HPP_
#define MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_INTERNAL_HELPERS_HPP_

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "cursor_search.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {

inline constexpr std::uint32_t kMaximumPageNumber = 0xfffffffeU;
inline constexpr std::uint64_t kMaximumPayloadSize = 0x7fffffffULL;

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

[[nodiscard]] inline Error TooLarge(std::string_view message) noexcept {
  return MakeError(ErrorCode::kTooLarge, message);
}

[[nodiscard]] inline Error Constraint(std::string_view message) noexcept {
  return MakeError(ErrorCode::kConstraint, message);
}

[[nodiscard]] inline Error NotFound(std::string_view message) noexcept {
  return MakeError(ErrorCode::kNotFound, message);
}

[[nodiscard]] inline Error Busy(std::string_view message) noexcept {
  return MakeError(ErrorCode::kBusy, message);
}

[[nodiscard]] inline Error Internal(std::string_view message) noexcept {
  return MakeError(ErrorCode::kInternal, message);
}

[[nodiscard]] inline Error SchemaChanged(std::string_view message) noexcept {
  return MakeError(ErrorCode::kSchemaChanged, message);
}

[[nodiscard]] inline std::uint16_t Load16(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint16_t>(std::span<const std::byte, sizeof(std::uint16_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint16_t)});
}

[[nodiscard]] inline std::uint32_t Load32(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian<std::uint32_t>(std::span<const std::byte, sizeof(std::uint32_t)>{
      bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)});
}

struct BigEndian16 {
  std::size_t offset;
  std::size_t value;
};

inline void Store16(MutableByteView bytes, BigEndian16 encoded_value) noexcept {
  const auto encoded =
      static_cast<std::uint16_t>(encoded_value.value == 65536U ? 0U : encoded_value.value);
  StoreBigEndian<std::uint16_t>(
      std::span<std::byte, sizeof(std::uint16_t)>{
          bytes.data() + static_cast<std::ptrdiff_t>(encoded_value.offset), sizeof(std::uint16_t)},
      encoded);
}

inline void Store32(MutableByteView bytes, std::size_t offset, std::uint32_t value) noexcept {
  StoreBigEndian<std::uint32_t>(
      std::span<std::byte, sizeof(std::uint32_t)>{
          bytes.data() + static_cast<std::ptrdiff_t>(offset), sizeof(std::uint32_t)},
      value);
}

[[nodiscard]] inline std::size_t LocalPayloadSize(BtreePageGeometry geometry, BtreePageType type,
                                                  std::size_t payload_size) noexcept {
  const std::size_t maximum = type == BtreePageType::kLeafTable
                                  ? geometry.maximum_table_leaf_local_payload().value()
                                  : geometry.maximum_index_local_payload().value();
  if (payload_size <= maximum) {
    return payload_size;
  }
  const std::size_t minimum = geometry.minimum_local_payload().value();
  const std::size_t candidate =
      minimum + (payload_size - minimum) % geometry.overflow_payload_capacity().value();
  return candidate <= maximum ? candidate : minimum;
}

[[nodiscard]] inline Result<std::size_t> IndexLeafUnpaddedCellSize(ByteView cell,
                                                                   BtreePageGeometry geometry) {
  const auto payload = DecodeSqliteVarint(cell);
  if (!payload.has_value() || payload->value > kMaximumPayloadSize) {
    return std::unexpected(Corruption("index leaf payload header is invalid"));
  }
  const std::size_t local = LocalPayloadSize(geometry, BtreePageType::kLeafIndex, payload->value);
  const std::size_t size = payload->bytes_consumed.value() + local +
                           (local < payload->value ? sizeof(std::uint32_t) : 0U);
  if (size > cell.size() || std::max<std::size_t>(4U, size) != cell.size()) {
    return std::unexpected(Corruption("index leaf cell size is inconsistent"));
  }
  return size;
}

[[nodiscard]] inline bool IsValidPageReference(PageNumber page_number,
                                               BtreePageGeometry geometry) noexcept {
  return page_number.value() != 0U && page_number.value() <= kMaximumPageNumber &&
         page_number != geometry.locking_page();
}

[[nodiscard]] inline Result<std::size_t> OwnRead(MutationPageOwner& owner, PageNumber page_number) {
  if (owner.Find(page_number).has_value()) {
    return owner.Borrow(page_number);
  }
  return owner.AcquireRead(page_number);
}

[[nodiscard]] inline Result<std::size_t> OwnWrite(MutationPageOwner& owner,
                                                  PageNumber page_number) {
  if (owner.Find(page_number).has_value()) {
    auto slot = owner.Borrow(page_number);
    if (!slot.has_value()) {
      return std::unexpected(std::move(slot.error()));
    }
    auto promoted = owner.Promote(*slot);
    if (!promoted.has_value()) {
      return std::unexpected(std::move(promoted.error()));
    }
    return *slot;
  }
  return owner.AcquireWrite(page_number);
}

}  // namespace modern_sqlite::btree_internal

#endif  // MODERN_SQLITE_SRC_STORAGE_BTREE_WRITER_INTERNAL_HELPERS_HPP_
