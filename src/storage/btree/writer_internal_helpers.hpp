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
#include "modern_sqlite/storage/database_format.hpp"
#include "writer_internal.hpp"

namespace modern_sqlite::btree_internal {

inline constexpr std::uint32_t kMaximumPageNumber = kMaximumDatabasePageNumber;
inline constexpr std::uint64_t kMaximumPayloadSize = kMaximumBtreePayloadSize;

[[nodiscard]] inline std::uint16_t Load16(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian16(bytes, offset);
}

[[nodiscard]] inline std::uint32_t Load32(ByteView bytes, std::size_t offset) noexcept {
  return LoadBigEndian32(bytes, offset);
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
  return ComputeBtreeLocalPayloadSize(geometry, type, payload_size);
}

[[nodiscard]] inline Result<std::size_t> IndexLeafUnpaddedCellSize(ByteView cell,
                                                                   BtreePageGeometry geometry) {
  const auto payload = DecodeSqliteVarint(cell);
  if (!payload.has_value() || payload->value > kMaximumPayloadSize) {
    return std::unexpected(Error::Corruption("index leaf payload header is invalid"));
  }
  const std::size_t local = LocalPayloadSize(geometry, BtreePageType::LeafIndex, payload->value);
  const std::size_t size = payload->bytes_consumed.value() + local +
                           (local < payload->value ? sizeof(std::uint32_t) : 0U);
  if (size > cell.size() || std::max<std::size_t>(4U, size) != cell.size()) {
    return std::unexpected(Error::Corruption("index leaf cell size is inconsistent"));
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
