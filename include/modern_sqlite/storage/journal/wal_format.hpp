#ifndef MODERN_SQLITE_STORAGE_JOURNAL_WAL_FORMAT_HPP_
#define MODERN_SQLITE_STORAGE_JOURNAL_WAL_FORMAT_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/coding.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/storage/page_number.hpp"

namespace modern_sqlite {

inline constexpr std::uint32_t kWalMagicLittleEndian = 0x377f0682U;
inline constexpr std::uint32_t kWalMagicBigEndian = 0x377f0683U;
inline constexpr std::uint32_t kWalFormatVersion = 3007000U;
inline constexpr std::size_t kWalHeaderSize = 32U;
inline constexpr std::size_t kWalFrameHeaderSize = 24U;

inline constexpr std::size_t kWalIndexHdrSize = 48U;
inline constexpr std::size_t kWalCkptInfoSize = 40U;
inline constexpr std::size_t kWalIndexTotalHdrSize = (kWalIndexHdrSize * 2U) + kWalCkptInfoSize;
inline constexpr std::size_t kWalIndexLockOffset = 120U;
inline constexpr std::uint32_t kWalReadMarkCount = 5U;
inline constexpr std::uint32_t kWalReadMarkNotUsed = 0xffffffffU;

inline constexpr std::uint32_t kWalHashtableNPage = 4096U;
inline constexpr std::uint32_t kWalHashtableHashPrime = 383U;
inline constexpr std::uint32_t kWalHashtableNSlot = kWalHashtableNPage * 2U;
inline constexpr std::uint32_t kWalHashtableNPageOne =
    kWalHashtableNPage - static_cast<std::uint32_t>(kWalIndexTotalHdrSize / sizeof(std::uint32_t));
inline constexpr std::size_t kWalIndexRegionSize =
    (sizeof(std::uint16_t) * kWalHashtableNSlot) + (sizeof(std::uint32_t) * kWalHashtableNPage);

inline constexpr std::uint8_t kWalWriteLock = 0U;
inline constexpr std::uint8_t kWalCkptLock = 1U;
inline constexpr std::uint8_t kWalRecoverLock = 2U;

[[nodiscard]] constexpr std::uint8_t WalReadLockSlot(std::uint32_t index) noexcept {
  return static_cast<std::uint8_t>(3U + index);
}

enum class JournalMode : std::uint8_t {
  Delete = 0,
  Truncate = 1,
  Persist = 2,
  Memory = 3,
  Off = 4,
  Wal = 5,
};

[[nodiscard]] constexpr std::string_view JournalModeName(JournalMode mode) noexcept {
  switch (mode) {
    case JournalMode::Delete:
      return "delete";
    case JournalMode::Truncate:
      return "truncate";
    case JournalMode::Persist:
      return "persist";
    case JournalMode::Memory:
      return "memory";
    case JournalMode::Off:
      return "off";
    case JournalMode::Wal:
      return "wal";
  }
  return "delete";
}

enum class WalCheckpointMode : std::uint8_t {
  Passive = 0,
  Full = 1,
  Restart = 2,
  Truncate = 3,
  NoOp = 4,
};

struct WalCheckpointResult {
  bool busy = false;
  std::uint32_t log_frames = 0;
  std::uint32_t checkpointed_frames = 0;

  constexpr bool operator==(const WalCheckpointResult&) const noexcept = default;
};

struct WalHeader {
  WalChecksumByteOrder checksum_order = WalChecksumByteOrder::LittleEndian;
  std::uint32_t format_version = kWalFormatVersion;
  ByteCount page_size{4096};
  std::uint32_t checkpoint_sequence = 0;
  std::array<std::byte, 8> salt{};
  WalChecksum checksum{};

  constexpr bool operator==(const WalHeader&) const noexcept = default;
};

struct WalFrameHeader {
  PageNumber page_number{1};
  std::uint32_t db_size = 0;
  std::array<std::byte, 8> salt{};
  WalChecksum checksum{};

  constexpr bool operator==(const WalFrameHeader&) const noexcept = default;
};

struct WalIndexHeader {
  std::uint32_t version = kWalFormatVersion;
  std::uint32_t unused = 0;
  std::uint32_t change_counter = 0;
  std::uint8_t is_init = 0;
  std::uint8_t big_endian_checksum = 0;
  std::uint16_t encoded_page_size = 0;
  std::uint32_t max_frame = 0;
  std::uint32_t page_count = 0;
  WalChecksum frame_checksum{};
  std::array<std::byte, 8> salt{};
  WalChecksum header_checksum{};

  constexpr bool operator==(const WalIndexHeader&) const noexcept = default;
};

struct WalCheckpointInfo {
  std::uint32_t backfill = 0;
  std::array<std::uint32_t, kWalReadMarkCount> read_marks{};
  std::uint32_t backfill_attempted = 0;
  std::uint32_t not_used = 0;

  constexpr bool operator==(const WalCheckpointInfo&) const noexcept = default;
};

[[nodiscard]] constexpr bool IsValidWalPageSize(ByteCount page_size) noexcept {
  const std::size_t bytes = page_size.value();
  return bytes >= 512U && bytes <= 65536U && (bytes & (bytes - 1U)) == 0U;
}

[[nodiscard]] constexpr std::uint16_t EncodeWalIndexPageSize(ByteCount page_size) noexcept {
  const std::size_t bytes = page_size.value();
  return static_cast<std::uint16_t>((bytes & 0xff00U) | (bytes >> 16U));
}

[[nodiscard]] constexpr ByteCount DecodeWalIndexPageSize(std::uint16_t encoded) noexcept {
  const std::size_t bytes = static_cast<std::size_t>(encoded & 0xfe00U) +
                            (static_cast<std::size_t>(encoded & 0x0001U) << 16U);
  return ByteCount{bytes};
}

[[nodiscard]] constexpr std::uint16_t WalHash(PageNumber page_number) noexcept {
  return static_cast<std::uint16_t>((page_number.value() * kWalHashtableHashPrime) &
                                    (kWalHashtableNSlot - 1U));
}

[[nodiscard]] constexpr std::uint16_t WalNextHash(std::uint16_t hash) noexcept {
  return static_cast<std::uint16_t>((hash + 1U) & (kWalHashtableNSlot - 1U));
}

[[nodiscard]] constexpr std::uint32_t WalFrameRegion(std::uint32_t frame) noexcept {
  if (frame <= kWalHashtableNPageOne) {
    return 0U;
  }
  return 1U + ((frame - kWalHashtableNPageOne - 1U) / kWalHashtableNPage);
}

[[nodiscard]] constexpr std::uint32_t WalRegionZeroFrame(std::uint32_t region) noexcept {
  if (region == 0U) {
    return 0U;
  }
  return kWalHashtableNPageOne + ((region - 1U) * kWalHashtableNPage);
}

[[nodiscard]] constexpr std::uint64_t WalFrameOffset(std::uint32_t frame,
                                                     ByteCount page_size) noexcept {
  if (frame == 0U) {
    return kWalHeaderSize;
  }
  return kWalHeaderSize +
         (static_cast<std::uint64_t>(frame - 1U) * (kWalFrameHeaderSize + page_size.value()));
}

[[nodiscard]] WalChecksumByteOrder NativeWalChecksumOrder() noexcept;

[[nodiscard]] Status EncodeWalHeader(WalHeader& header,
                                     std::span<std::byte, kWalHeaderSize> output);
[[nodiscard]] Result<std::optional<WalHeader>> DecodeWalHeader(
    std::span<const std::byte, kWalHeaderSize> input);

[[nodiscard]] Status EncodeWalFrameHeader(PageNumber page_number, std::uint32_t db_size,
                                          std::span<const std::byte, 8> salt,
                                          WalChecksumByteOrder checksum_order,
                                          WalChecksum& running_checksum, ByteView page_data,
                                          std::span<std::byte, kWalFrameHeaderSize> output);

[[nodiscard]] Result<std::optional<WalFrameHeader>> DecodeWalFrame(
    std::span<const std::byte, kWalFrameHeaderSize> frame_header, ByteView page_data,
    std::span<const std::byte, 8> expected_salt, WalChecksumByteOrder checksum_order,
    WalChecksum& running_checksum);

void EncodeWalIndexHeader(WalIndexHeader& header,
                          std::span<std::byte, kWalIndexHdrSize> output) noexcept;
[[nodiscard]] WalIndexHeader DecodeWalIndexHeader(
    std::span<const std::byte, kWalIndexHdrSize> input) noexcept;
[[nodiscard]] bool ValidateWalIndexHeader(const WalIndexHeader& header) noexcept;

void WriteWalCheckpointInfo(const WalCheckpointInfo& info,
                            std::span<std::byte, kWalCkptInfoSize> output) noexcept;
[[nodiscard]] WalCheckpointInfo ReadWalCheckpointInfo(
    std::span<const std::byte, kWalCkptInfoSize> input) noexcept;

[[nodiscard]] std::uint32_t LoadNativeUint32(
    std::span<const std::byte, sizeof(std::uint32_t)> input) noexcept;
void StoreNativeUint32(std::span<std::byte, sizeof(std::uint32_t)> output,
                       std::uint32_t value) noexcept;
[[nodiscard]] std::uint16_t LoadNativeUint16(
    std::span<const std::byte, sizeof(std::uint16_t)> input) noexcept;
void StoreNativeUint16(std::span<std::byte, sizeof(std::uint16_t)> output,
                       std::uint16_t value) noexcept;

}  // namespace modern_sqlite

#endif  // MODERN_SQLITE_STORAGE_JOURNAL_WAL_FORMAT_HPP_
