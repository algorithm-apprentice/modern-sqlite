#include "modern_sqlite/storage/journal/wal_format.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace modern_sqlite {
namespace {

[[nodiscard]] Error Misuse(const char* message) {
  return Error::Create(ErrorCode::kMisuse, message);
}

[[nodiscard]] Error CannotOpen(const char* message) {
  return Error::Create(ErrorCode::kCannotOpen, message);
}

[[nodiscard]] Error Internal(const char* message) {
  return Error::Create(ErrorCode::kInternal, message);
}

void EncodeWalIndexHeaderPrefix(const WalIndexHeader& header,
                                std::span<std::byte, 40U> output) noexcept {
  StoreNativeUint32(output.subspan<0U, 4U>(), header.version);
  StoreNativeUint32(output.subspan<4U, 4U>(), header.unused);
  StoreNativeUint32(output.subspan<8U, 4U>(), header.change_counter);
  output[12U] = static_cast<std::byte>(header.is_init);
  output[13U] = static_cast<std::byte>(header.big_endian_checksum);
  StoreNativeUint16(output.subspan<14U, 2U>(), header.encoded_page_size);
  StoreNativeUint32(output.subspan<16U, 4U>(), header.max_frame);
  StoreNativeUint32(output.subspan<20U, 4U>(), header.page_count);
  StoreNativeUint32(output.subspan<24U, 4U>(), header.frame_checksum.first);
  StoreNativeUint32(output.subspan<28U, 4U>(), header.frame_checksum.second);
  std::ranges::copy(header.salt, output.subspan<32U, 8U>().begin());
}

}  // namespace

WalChecksumByteOrder NativeWalChecksumOrder() noexcept {
  return std::endian::native == std::endian::big ? WalChecksumByteOrder::kBigEndian
                                                 : WalChecksumByteOrder::kLittleEndian;
}

std::uint32_t LoadNativeUint32(std::span<const std::byte, sizeof(std::uint32_t)> input) noexcept {
  std::uint32_t value = 0;
  std::memcpy(&value, input.data(), sizeof(value));
  return value;
}

void StoreNativeUint32(std::span<std::byte, sizeof(std::uint32_t)> output,
                       std::uint32_t value) noexcept {
  std::memcpy(output.data(), &value, sizeof(value));
}

std::uint16_t LoadNativeUint16(std::span<const std::byte, sizeof(std::uint16_t)> input) noexcept {
  std::uint16_t value = 0;
  std::memcpy(&value, input.data(), sizeof(value));
  return value;
}

void StoreNativeUint16(std::span<std::byte, sizeof(std::uint16_t)> output,
                       std::uint16_t value) noexcept {
  std::memcpy(output.data(), &value, sizeof(value));
}

Status EncodeWalHeader(WalHeader& header, std::span<std::byte, kWalHeaderSize> output) {
  if (!IsValidWalPageSize(header.page_size)) {
    return std::unexpected(Misuse("WAL header requires a valid power-of-two page size"));
  }
  const std::uint32_t magic = header.checksum_order == WalChecksumByteOrder::kBigEndian
                                  ? kWalMagicBigEndian
                                  : kWalMagicLittleEndian;
  StoreBigEndian<std::uint32_t>(output.subspan<0U, 4U>(), magic);
  StoreBigEndian<std::uint32_t>(output.subspan<4U, 4U>(), header.format_version);
  StoreBigEndian<std::uint32_t>(output.subspan<8U, 4U>(),
                                static_cast<std::uint32_t>(header.page_size.value()));
  StoreBigEndian<std::uint32_t>(output.subspan<12U, 4U>(), header.checkpoint_sequence);
  std::ranges::copy(header.salt, output.subspan<16U, 8U>().begin());

  const auto checksum =
      ComputeWalChecksum(ByteView{output.data(), 24U}, header.checksum_order, WalChecksum{});
  if (!checksum.has_value()) {
    return std::unexpected(Internal("failed to compute WAL header checksum"));
  }
  header.checksum = *checksum;
  StoreBigEndian<std::uint32_t>(output.subspan<24U, 4U>(), header.checksum.first);
  StoreBigEndian<std::uint32_t>(output.subspan<28U, 4U>(), header.checksum.second);
  return {};
}

Result<std::optional<WalHeader>> DecodeWalHeader(std::span<const std::byte, kWalHeaderSize> input) {
  const auto magic = LoadBigEndian<std::uint32_t>(input.subspan<0U, 4U>());
  if ((magic & 0xfffffffeU) != kWalMagicLittleEndian) {
    return std::optional<WalHeader>{};
  }
  const WalChecksumByteOrder order = (magic & 0x00000001U) != 0U
                                         ? WalChecksumByteOrder::kBigEndian
                                         : WalChecksumByteOrder::kLittleEndian;
  const auto page_size_raw = LoadBigEndian<std::uint32_t>(input.subspan<8U, 4U>());
  const ByteCount page_size{page_size_raw};
  if (!IsValidWalPageSize(page_size)) {
    return std::optional<WalHeader>{};
  }

  const auto computed = ComputeWalChecksum(ByteView{input.data(), 24U}, order, WalChecksum{});
  if (!computed.has_value()) {
    return std::unexpected(Internal("failed to verify WAL header checksum"));
  }
  const auto stored_c0 = LoadBigEndian<std::uint32_t>(input.subspan<24U, 4U>());
  const auto stored_c1 = LoadBigEndian<std::uint32_t>(input.subspan<28U, 4U>());
  if (computed->first != stored_c0 || computed->second != stored_c1) {
    return std::optional<WalHeader>{};
  }

  const auto version = LoadBigEndian<std::uint32_t>(input.subspan<4U, 4U>());
  if (version != kWalFormatVersion) {
    return std::unexpected(CannotOpen("unsupported WAL file format version"));
  }

  WalHeader header;
  header.checksum_order = order;
  header.format_version = version;
  header.page_size = page_size;
  header.checkpoint_sequence = LoadBigEndian<std::uint32_t>(input.subspan<12U, 4U>());
  std::ranges::copy(input.subspan<16U, 8U>(), header.salt.begin());
  header.checksum = *computed;
  return std::optional<WalHeader>{header};
}

Status EncodeWalFrameHeader(PageNumber page_number, std::uint32_t db_size,
                            std::span<const std::byte, 8> salt, WalChecksumByteOrder checksum_order,
                            WalChecksum& running_checksum, ByteView page_data,
                            std::span<std::byte, kWalFrameHeaderSize> output) {
  if (page_number.value() == 0U) {
    return std::unexpected(Misuse("WAL frame page number must be positive"));
  }
  if (!IsValidWalPageSize(ByteCount{page_data.size()})) {
    return std::unexpected(Misuse("WAL frame payload must match a valid database page size"));
  }

  StoreBigEndian<std::uint32_t>(output.subspan<0U, 4U>(), page_number.value());
  StoreBigEndian<std::uint32_t>(output.subspan<4U, 4U>(), db_size);
  std::ranges::copy(salt, output.subspan<8U, 8U>().begin());

  const auto after_header =
      ComputeWalChecksum(ByteView{output.data(), 8U}, checksum_order, running_checksum);
  if (!after_header.has_value()) {
    return std::unexpected(Internal("failed to compute WAL frame header checksum"));
  }
  const auto after_page = ComputeWalChecksum(page_data, checksum_order, *after_header);
  if (!after_page.has_value()) {
    return std::unexpected(Internal("failed to compute WAL frame page checksum"));
  }

  running_checksum = *after_page;
  StoreBigEndian<std::uint32_t>(output.subspan<16U, 4U>(), running_checksum.first);
  StoreBigEndian<std::uint32_t>(output.subspan<20U, 4U>(), running_checksum.second);
  return {};
}

Result<std::optional<WalFrameHeader>> DecodeWalFrame(
    std::span<const std::byte, kWalFrameHeaderSize> frame_header, ByteView page_data,
    std::span<const std::byte, 8> expected_salt, WalChecksumByteOrder checksum_order,
    WalChecksum& running_checksum) {
  if (!IsValidWalPageSize(ByteCount{page_data.size()})) {
    return std::unexpected(Misuse("WAL frame decode requires a valid page size"));
  }
  if (!std::ranges::equal(frame_header.subspan<8U, 8U>(), expected_salt)) {
    return std::optional<WalFrameHeader>{};
  }
  const auto pgno = LoadBigEndian<std::uint32_t>(frame_header.subspan<0U, 4U>());
  if (pgno == 0U) {
    return std::optional<WalFrameHeader>{};
  }
  const auto db_size = LoadBigEndian<std::uint32_t>(frame_header.subspan<4U, 4U>());

  const auto after_header =
      ComputeWalChecksum(ByteView{frame_header.data(), 8U}, checksum_order, running_checksum);
  if (!after_header.has_value()) {
    return std::unexpected(Internal("failed to verify WAL frame header checksum"));
  }
  const auto after_page = ComputeWalChecksum(page_data, checksum_order, *after_header);
  if (!after_page.has_value()) {
    return std::unexpected(Internal("failed to verify WAL frame page checksum"));
  }

  const auto stored_c0 = LoadBigEndian<std::uint32_t>(frame_header.subspan<16U, 4U>());
  const auto stored_c1 = LoadBigEndian<std::uint32_t>(frame_header.subspan<20U, 4U>());
  if (after_page->first != stored_c0 || after_page->second != stored_c1) {
    return std::optional<WalFrameHeader>{};
  }

  running_checksum = *after_page;
  WalFrameHeader decoded;
  decoded.page_number = PageNumber{pgno};
  decoded.db_size = db_size;
  std::ranges::copy(frame_header.subspan<8U, 8U>(), decoded.salt.begin());
  decoded.checksum = running_checksum;
  return std::optional<WalFrameHeader>{decoded};
}

void EncodeWalIndexHeader(WalIndexHeader& header,
                          std::span<std::byte, kWalIndexHdrSize> output) noexcept {
  header.version = kWalFormatVersion;
  header.is_init = 1U;
  EncodeWalIndexHeaderPrefix(header, output.subspan<0U, 40U>());
  const auto checksum =
      ComputeWalChecksum(ByteView{output.data(), 40U}, NativeWalChecksumOrder(), WalChecksum{});
  header.header_checksum = checksum.value_or(WalChecksum{});
  StoreNativeUint32(output.subspan<40U, 4U>(), header.header_checksum.first);
  StoreNativeUint32(output.subspan<44U, 4U>(), header.header_checksum.second);
}

WalIndexHeader DecodeWalIndexHeader(std::span<const std::byte, kWalIndexHdrSize> input) noexcept {
  WalIndexHeader header;
  header.version = LoadNativeUint32(input.subspan<0U, 4U>());
  header.unused = LoadNativeUint32(input.subspan<4U, 4U>());
  header.change_counter = LoadNativeUint32(input.subspan<8U, 4U>());
  header.is_init = std::to_integer<std::uint8_t>(input[12U]);
  header.big_endian_checksum = std::to_integer<std::uint8_t>(input[13U]);
  header.encoded_page_size = LoadNativeUint16(input.subspan<14U, 2U>());
  header.max_frame = LoadNativeUint32(input.subspan<16U, 4U>());
  header.page_count = LoadNativeUint32(input.subspan<20U, 4U>());
  header.frame_checksum.first = LoadNativeUint32(input.subspan<24U, 4U>());
  header.frame_checksum.second = LoadNativeUint32(input.subspan<28U, 4U>());
  std::ranges::copy(input.subspan<32U, 8U>(), header.salt.begin());
  header.header_checksum.first = LoadNativeUint32(input.subspan<40U, 4U>());
  header.header_checksum.second = LoadNativeUint32(input.subspan<44U, 4U>());
  return header;
}

bool ValidateWalIndexHeader(const WalIndexHeader& header) noexcept {
  if (header.is_init == 0U || header.version != kWalFormatVersion) {
    return false;
  }
  std::array<std::byte, 40U> prefix{};
  EncodeWalIndexHeaderPrefix(header, prefix);
  const auto checksum = ComputeWalChecksum(ByteView{prefix.data(), prefix.size()},
                                           NativeWalChecksumOrder(), WalChecksum{});
  if (!checksum.has_value()) {
    return false;
  }
  return checksum->first == header.header_checksum.first &&
         checksum->second == header.header_checksum.second;
}

void WriteWalCheckpointInfo(const WalCheckpointInfo& info,
                            std::span<std::byte, kWalCkptInfoSize> output) noexcept {
  StoreNativeUint32(output.subspan<0U, 4U>(), info.backfill);
  for (std::size_t i = 0; i < kWalReadMarkCount; ++i) {
    StoreNativeUint32(output.subspan(4U + (i * 4U), 4U).first<4U>(), info.read_marks[i]);
  }
  // Bytes 24..31 are aLock[8] (offsets 120..127 in -shm); never read or write them.
  StoreNativeUint32(output.subspan<32U, 4U>(), info.backfill_attempted);
  StoreNativeUint32(output.subspan<36U, 4U>(), info.not_used);
}

WalCheckpointInfo ReadWalCheckpointInfo(
    std::span<const std::byte, kWalCkptInfoSize> input) noexcept {
  WalCheckpointInfo info;
  info.backfill = LoadNativeUint32(input.subspan<0U, 4U>());
  for (std::size_t i = 0; i < kWalReadMarkCount; ++i) {
    info.read_marks[i] = LoadNativeUint32(input.subspan(4U + (i * 4U), 4U).first<4U>());
  }
  info.backfill_attempted = LoadNativeUint32(input.subspan<32U, 4U>());
  info.not_used = LoadNativeUint32(input.subspan<36U, 4U>());
  return info;
}

}  // namespace modern_sqlite
