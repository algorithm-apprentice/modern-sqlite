#ifndef MODERN_SQLITE_SRC_STORAGE_JOURNAL_WAL_INTERNAL_HPP_
#define MODERN_SQLITE_SRC_STORAGE_JOURNAL_WAL_INTERNAL_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "modern_sqlite/storage/journal/wal.hpp"

namespace modern_sqlite::wal_detail {

[[nodiscard]] inline bool IsFlagInterrupted(const std::atomic<bool>* flag) noexcept {
  return flag != nullptr && flag->load(std::memory_order_acquire);
}

[[nodiscard]] inline bool IsAllZeroSalt(const std::array<std::byte, 8>& salt) noexcept {
  return std::ranges::all_of(salt, [](std::byte b) { return b == std::byte{0}; });
}

[[nodiscard]] inline std::size_t RegionPgnoByteOffset(SharedMemoryRegionIndex region,
                                                      std::uint32_t slot_one_based) noexcept {
  const std::size_t base = region.value() == 0U ? kWalIndexTotalHdrSize : 0U;
  return base + (static_cast<std::size_t>(slot_one_based - 1U) * sizeof(std::uint32_t));
}

[[nodiscard]] inline std::uint32_t RegionCapacity(std::uint32_t region) noexcept {
  return region == 0U ? kWalHashtableNPageOne : kWalHashtableNPage;
}

[[nodiscard]] inline std::uint32_t AtomicLoadU32(
    MutableByteView region, ByteOffset byte_offset,
    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint32_t*>(region.data() + byte_offset.value());
  return std::atomic_ref<std::uint32_t>{*slot}.load(order);
}

inline void AtomicStoreU32(MutableByteView region, ByteOffset byte_offset, std::uint32_t value,
                           std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint32_t*>(region.data() + byte_offset.value());
  std::atomic_ref<std::uint32_t>{*slot}.store(value, order);
}

[[nodiscard]] inline std::uint16_t AtomicLoadU16(
    MutableByteView region, ByteOffset byte_offset,
    std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint16_t*>(region.data() + byte_offset.value());
  return std::atomic_ref<std::uint16_t>{*slot}.load(order);
}

inline void AtomicStoreU16(MutableByteView region, ByteOffset byte_offset, std::uint16_t value,
                           std::memory_order order = std::memory_order_relaxed) noexcept {
  auto* const slot = reinterpret_cast<std::uint16_t*>(region.data() + byte_offset.value());
  std::atomic_ref<std::uint16_t>{*slot}.store(value, order);
}

}  // namespace modern_sqlite::wal_detail

#endif  // MODERN_SQLITE_SRC_STORAGE_JOURNAL_WAL_INTERNAL_HPP_
