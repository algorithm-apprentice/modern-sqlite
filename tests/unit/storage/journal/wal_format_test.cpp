#include "modern_sqlite/storage/journal/wal_format.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite {
namespace {

TEST(WalFormatTest, ConstantsMatchSqliteSpecification) {
  EXPECT_EQ(0x377f0682U, kWalMagicLittleEndian);
  EXPECT_EQ(0x377f0683U, kWalMagicBigEndian);
  EXPECT_EQ(3007000U, kWalFormatVersion);
  EXPECT_EQ(32U, kWalHeaderSize);
  EXPECT_EQ(24U, kWalFrameHeaderSize);
  EXPECT_EQ(48U, kWalIndexHdrSize);
  EXPECT_EQ(40U, kWalCkptInfoSize);
  EXPECT_EQ(136U, kWalIndexTotalHdrSize);
  EXPECT_EQ(120U, kWalIndexLockOffset);
  EXPECT_EQ(4062U, kWalHashtableNPageOne);
  EXPECT_EQ(4096U, kWalHashtableNPage);
  EXPECT_EQ(8192U, kWalHashtableNSlot);
  EXPECT_EQ(32768U, kWalIndexRegionSize);
}

TEST(WalFormatTest, PageSizeEncodingAndRegionMath) {
  for (const std::size_t ps : {512U, 1024U, 2048U, 4096U, 8192U, 16384U, 32768U, 65536U}) {
    EXPECT_TRUE(IsValidWalPageSize(ByteCount{ps}));
    const std::uint16_t encoded = EncodeWalIndexPageSize(ByteCount{ps});
    if (ps == 65536U) {
      EXPECT_EQ(1U, encoded);
    } else {
      EXPECT_EQ(ps, encoded);
    }
    EXPECT_EQ(ByteCount{ps}, DecodeWalIndexPageSize(encoded));
  }
  EXPECT_FALSE(IsValidWalPageSize(ByteCount{256}));
  EXPECT_FALSE(IsValidWalPageSize(ByteCount{3000}));
  EXPECT_FALSE(IsValidWalPageSize(ByteCount{131072}));

  EXPECT_EQ(0U, WalFrameRegion(1U));
  EXPECT_EQ(0U, WalFrameRegion(4062U));
  EXPECT_EQ(1U, WalFrameRegion(4063U));
  EXPECT_EQ(1U, WalFrameRegion(4062U + 4096U));
  EXPECT_EQ(2U, WalFrameRegion(4062U + 4096U + 1U));

  EXPECT_EQ(0U, WalRegionZeroFrame(0U));
  EXPECT_EQ(4062U, WalRegionZeroFrame(1U));
  EXPECT_EQ(4062U + 4096U, WalRegionZeroFrame(2U));

  EXPECT_EQ(32U, WalFrameOffset(1U, ByteCount{4096}));
  EXPECT_EQ(32U + 24U + 4096U, WalFrameOffset(2U, ByteCount{4096}));
}

TEST(WalFormatTest, WalHeaderRoundTripsAndValidatesChecksums) {
  for (const WalChecksumByteOrder order :
       {WalChecksumByteOrder::kLittleEndian, WalChecksumByteOrder::kBigEndian}) {
    WalHeader hdr{
        .checksum_order = order,
        .format_version = kWalFormatVersion,
        .page_size = ByteCount{4096},
        .checkpoint_sequence = 7U,
        .salt = {std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44},
                 std::byte{0x55}, std::byte{0x66}, std::byte{0x77}, std::byte{0x88}},
        .checksum = {},
    };
    std::array<std::byte, kWalHeaderSize> raw{};
    ASSERT_TRUE(EncodeWalHeader(hdr, raw).has_value());

    const auto decoded = DecodeWalHeader(raw);
    ASSERT_TRUE(decoded.has_value());
    ASSERT_TRUE(decoded->has_value());
    EXPECT_EQ(hdr, **decoded);

    // Corrupting a payload byte invalidates header checksum -> returns std::nullopt.
    raw[15] ^= std::byte{0x01};
    const auto corrupt = DecodeWalHeader(raw);
    ASSERT_TRUE(corrupt.has_value());
    EXPECT_FALSE(corrupt->has_value());

    // Restoring and breaking magic -> returns std::nullopt.
    raw[15] ^= std::byte{0x01};
    raw[0] = std::byte{0x00};
    const auto bad_magic = DecodeWalHeader(raw);
    ASSERT_TRUE(bad_magic.has_value());
    EXPECT_FALSE(bad_magic->has_value());
  }
}

TEST(WalFormatTest, WalFrameChainingDetectsSaltAndChecksumCorruption) {
  WalHeader hdr{
      .checksum_order = WalChecksumByteOrder::kLittleEndian,
      .format_version = kWalFormatVersion,
      .page_size = ByteCount{512},
      .checkpoint_sequence = 1U,
      .salt = {std::byte{0xaa}, std::byte{0xbb}, std::byte{0xcc}, std::byte{0xdd}, std::byte{0x10},
               std::byte{0x20}, std::byte{0x30}, std::byte{0x40}},
      .checksum = {},
  };
  std::array<std::byte, kWalHeaderSize> raw_hdr{};
  ASSERT_TRUE(EncodeWalHeader(hdr, raw_hdr).has_value());

  std::vector<std::byte> page1(512U, std::byte{0x2a});
  std::vector<std::byte> page2(512U, std::byte{0x5c});
  std::array<std::byte, kWalFrameHeaderSize> f1{};
  std::array<std::byte, kWalFrameHeaderSize> f2{};

  WalChecksum enc_cksum = hdr.checksum;
  ASSERT_TRUE(
      EncodeWalFrameHeader(PageNumber{1}, 0U, hdr.salt, hdr.checksum_order, enc_cksum, page1, f1)
          .has_value());
  ASSERT_TRUE(
      EncodeWalFrameHeader(PageNumber{2}, 2U, hdr.salt, hdr.checksum_order, enc_cksum, page2, f2)
          .has_value());

  WalChecksum dec_cksum = hdr.checksum;
  const auto d1 = DecodeWalFrame(f1, page1, hdr.salt, hdr.checksum_order, dec_cksum);
  ASSERT_TRUE(d1.has_value());
  ASSERT_TRUE(d1->has_value());
  EXPECT_EQ(PageNumber{1}, (*d1)->page_number);
  EXPECT_EQ(0U, (*d1)->db_size);

  const auto d2 = DecodeWalFrame(f2, page2, hdr.salt, hdr.checksum_order, dec_cksum);
  ASSERT_TRUE(d2.has_value());
  ASSERT_TRUE(d2->has_value());
  EXPECT_EQ(PageNumber{2}, (*d2)->page_number);
  EXPECT_EQ(2U, (*d2)->db_size);
  EXPECT_EQ(enc_cksum, dec_cksum);

  // Wrong salt stops scan cleanly.
  auto wrong_salt = hdr.salt;
  wrong_salt[0] ^= std::byte{0xff};
  WalChecksum bad_cksum = hdr.checksum;
  const auto d_salt = DecodeWalFrame(f1, page1, wrong_salt, hdr.checksum_order, bad_cksum);
  ASSERT_TRUE(d_salt.has_value());
  EXPECT_FALSE(d_salt->has_value());

  // Corrupted page data stops scan cleanly.
  page1[17] ^= std::byte{0x04};
  bad_cksum = hdr.checksum;
  const auto d_corrupt = DecodeWalFrame(f1, page1, hdr.salt, hdr.checksum_order, bad_cksum);
  ASSERT_TRUE(d_corrupt.has_value());
  EXPECT_FALSE(d_corrupt->has_value());
}

TEST(WalFormatTest, WalIndexHeaderAndCheckpointInfoPreserveLockBytes) {
  WalIndexHeader idx{
      .version = kWalFormatVersion,
      .unused = 0U,
      .change_counter = 42U,
      .is_init = 1U,
      .big_endian_checksum = 0U,
      .encoded_page_size = EncodeWalIndexPageSize(ByteCount{65536}),
      .max_frame = 123U,
      .page_count = 17U,
      .frame_checksum = {0x12345678U, 0x9abcdef0U},
      .salt = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6},
               std::byte{7}, std::byte{8}},
      .header_checksum = {},
  };
  std::array<std::byte, kWalIndexHdrSize> encoded{};
  EncodeWalIndexHeader(idx, encoded);
  const WalIndexHeader decoded = DecodeWalIndexHeader(encoded);
  EXPECT_EQ(idx, decoded);
  EXPECT_TRUE(ValidateWalIndexHeader(decoded));

  WalIndexHeader tampered = decoded;
  tampered.max_frame += 1U;
  EXPECT_FALSE(ValidateWalIndexHeader(tampered));

  // Verify WriteWalCheckpointInfo never touches bytes 24..31 (aLock[8]).
  std::array<std::byte, kWalCkptInfoSize> ckpt_bytes{};
  for (std::size_t i = 24U; i < 32U; ++i) {
    ckpt_bytes[i] = static_cast<std::byte>(0xa0U + i);
  }
  const WalCheckpointInfo info{
      .backfill = 19U,
      .read_marks = {0U, 19U, 25U, kWalReadMarkNotUsed, kWalReadMarkNotUsed},
      .backfill_attempted = 25U,
      .not_used = 0U,
  };
  WriteWalCheckpointInfo(info, ckpt_bytes);
  for (std::size_t i = 24U; i < 32U; ++i) {
    EXPECT_EQ(static_cast<std::byte>(0xa0U + i), ckpt_bytes[i]);
  }
  EXPECT_EQ(info, ReadWalCheckpointInfo(ckpt_bytes));
}

}  // namespace
}  // namespace modern_sqlite
