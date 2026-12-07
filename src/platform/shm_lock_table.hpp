#ifndef MODERN_SQLITE_PLATFORM_SHM_LOCK_TABLE_HPP_
#define MODERN_SQLITE_PLATFORM_SHM_LOCK_TABLE_HPP_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/platform/vfs.hpp"

namespace modern_sqlite::platform_detail {

inline constexpr std::int32_t kShmSlotUnlocked = 0;
inline constexpr std::int32_t kShmSlotExclusive = -1;
inline constexpr std::int32_t kShmSlotUnlocking = -2;

struct AtomicShmSlot {
  // >0: number of local connections holding a shared lock (OS shared byte-range lock is held).
  //  0: unlocked.
  // -1: held exclusively by one local connection (OS exclusive byte-range lock is held).
  // -2: 1->0 OS shared-unlock transition in progress under the state mutex.
  std::atomic<std::int32_t> state{kShmSlotUnlocked};
  // Pad to a 64-byte cache-line stride so concurrent readers on distinct WAL read-mark slots
  // never false-share a cache line.
  std::array<std::byte, 64U - sizeof(std::atomic<std::int32_t>)> pad{};
};

enum class ShmFastPathOutcome : std::uint8_t {
  Completed,
  FallbackToSlowPath,
  CounterOverflow,
};

// Shared lock-free fast-path + mutex-coordinated slow-path lock table for WAL shared-memory slots.
// Shared across POSIX and Windows VFS backends so both platforms maintain identical lock-ordering
// and 0 <-> 1 OS lock transition invariants.
class ShmLockTable final {
 public:
  [[nodiscard]] ShmFastPathOutcome TryAcquireSharedFast(std::size_t slot) noexcept {
    std::int32_t cur = slots_[slot].state.load(std::memory_order_acquire);
    while (cur >= 1) {
      if (cur == std::numeric_limits<std::int32_t>::max()) {
        return ShmFastPathOutcome::CounterOverflow;
      }
      if (slots_[slot].state.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
        return ShmFastPathOutcome::Completed;
      }
    }
    return ShmFastPathOutcome::FallbackToSlowPath;
  }

  [[nodiscard]] ShmFastPathOutcome TryReleaseSharedFast(std::size_t slot) noexcept {
    std::int32_t cur = slots_[slot].state.load(std::memory_order_acquire);
    while (cur >= 2) {
      if (slots_[slot].state.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
        return ShmFastPathOutcome::Completed;
      }
    }
    return ShmFastPathOutcome::FallbackToSlowPath;
  }

  // Caller must hold the owning SharedMemoryState mutex.
  template <typename OsSharedLockFn, typename BusyErrorFn, typename OverflowErrorFn>
  [[nodiscard]] Status AcquireSharedLocked(std::size_t slot, OsSharedLockFn&& os_lock,
                                           BusyErrorFn&& make_busy,
                                           OverflowErrorFn&& make_overflow) {
    std::int32_t cur = slots_[slot].state.load(std::memory_order_acquire);
    if (cur < 0) {
      return std::unexpected(make_busy());
    }
    if (cur == kShmSlotUnlocked) {
      if (auto acquired = std::forward<OsSharedLockFn>(os_lock)(); !acquired.has_value()) {
        return acquired;
      }
      slots_[slot].state.store(1, std::memory_order_release);
      return {};
    }
    while (cur >= 1) {
      if (cur == std::numeric_limits<std::int32_t>::max()) {
        return std::unexpected(make_overflow());
      }
      if (slots_[slot].state.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
        return {};
      }
    }
    return std::unexpected(make_busy());
  }

  // Caller must hold the owning SharedMemoryState mutex.
  template <typename OsUnlockFn>
  [[nodiscard]] Status ReleaseSharedLocked(std::size_t slot, OsUnlockFn&& os_unlock) {
    while (true) {
      std::int32_t cur = slots_[slot].state.load(std::memory_order_acquire);
      if (cur <= kShmSlotUnlocked) {
        return {};
      }
      if (cur >= 2) {
        if (slots_[slot].state.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
          return {};
        }
        continue;
      }
      std::int32_t expected = 1;
      if (slots_[slot].state.compare_exchange_strong(
              expected, kShmSlotUnlocking, std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (auto unlocked = std::forward<OsUnlockFn>(os_unlock)(); !unlocked.has_value()) {
          slots_[slot].state.store(1, std::memory_order_release);
          return unlocked;
        }
        slots_[slot].state.store(kShmSlotUnlocked, std::memory_order_release);
        return {};
      }
    }
  }

  // Caller must hold the owning SharedMemoryState mutex.
  template <typename BestEffortOsUnlockFn>
  void BestEffortReleaseSharedLocked(std::size_t slot, BestEffortOsUnlockFn&& os_unlock) noexcept {
    while (true) {
      std::int32_t cur = slots_[slot].state.load(std::memory_order_acquire);
      if (cur <= kShmSlotUnlocked) {
        return;
      }
      if (cur >= 2) {
        if (slots_[slot].state.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
          return;
        }
        continue;
      }
      std::int32_t expected = 1;
      if (slots_[slot].state.compare_exchange_strong(
              expected, kShmSlotUnlocking, std::memory_order_acq_rel, std::memory_order_acquire)) {
        std::forward<BestEffortOsUnlockFn>(os_unlock)();
        slots_[slot].state.store(kShmSlotUnlocked, std::memory_order_release);
        return;
      }
    }
  }

  [[nodiscard]] bool AreSlotsUnlocked(std::uint8_t offset, std::uint8_t count) const noexcept {
    for (std::uint8_t s = offset; s < static_cast<std::uint8_t>(offset + count); ++s) {
      if (slots_[s].state.load(std::memory_order_acquire) != kShmSlotUnlocked) {
        return false;
      }
    }
    return true;
  }

  void MarkSlotsExclusive(std::uint8_t offset, std::uint8_t count) noexcept {
    for (std::uint8_t s = offset; s < static_cast<std::uint8_t>(offset + count); ++s) {
      slots_[s].state.store(kShmSlotExclusive, std::memory_order_release);
    }
  }

  void MarkSlotsUnlocked(std::uint8_t offset, std::uint8_t count) noexcept {
    for (std::uint8_t s = offset; s < static_cast<std::uint8_t>(offset + count); ++s) {
      slots_[s].state.store(kShmSlotUnlocked, std::memory_order_release);
    }
  }

 private:
  std::array<AtomicShmSlot, kSharedMemoryLockSlotCount> slots_{};
};

}  // namespace modern_sqlite::platform_detail

#endif  // MODERN_SQLITE_PLATFORM_SHM_LOCK_TABLE_HPP_
