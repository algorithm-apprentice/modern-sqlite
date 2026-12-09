#include "../../../src/runtime/fts5_format.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "../../../src/runtime/fts5_tokenizer.hpp"
#include "modern_sqlite/base/bytes.hpp"

namespace modern_sqlite::fts5_detail {
namespace {

[[nodiscard]] ByteBuffer HexToBytes(std::string_view hex) {
  std::vector<std::uint8_t> out;
  out.reserve(hex.size() / 2U);
  const auto hex_nibble = [](char c) noexcept -> std::uint8_t {
    if (c >= '0' && c <= '9') {
      return static_cast<std::uint8_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
      return static_cast<std::uint8_t>(10 + (c - 'a'));
    }
    if (c >= 'A' && c <= 'F') {
      return static_cast<std::uint8_t>(10 + (c - 'A'));
    }
    return 0U;
  };
  for (std::size_t i = 0U; i + 1U < hex.size(); i += 2U) {
    const auto hi = static_cast<std::uint32_t>(hex_nibble(hex[i]));
    const auto lo = static_cast<std::uint32_t>(hex_nibble(hex[i + 1U]));
    out.push_back(static_cast<std::uint8_t>((hi << 4U) | lo));
  }
  return ByteBuffer::CopyOf(ByteView{reinterpret_cast<const std::byte*>(out.data()), out.size()});
}

[[nodiscard]] std::string BytesToHex(ByteView view) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(view.size() * 2U);
  for (const std::byte b : view) {
    const auto v = std::to_integer<std::uint8_t>(b);
    out.push_back(kHex[v >> 4U]);
    out.push_back(kHex[v & 0x0fU]);
  }
  return out;
}

TEST(Fts5FormatTest, AveragesDocsizeAndStructureMatchSqlite3541GoldenVectors) {
  // 1. Averages record (id = 1): empty for 0 rows, varints for >0 rows.
  auto empty_avg = EncodeFts5AveragesRecord(0U, std::array<std::uint64_t, 2>{0U, 0U});
  ASSERT_TRUE(empty_avg.has_value());
  EXPECT_TRUE(empty_avg->empty());

  auto avg_two = EncodeFts5AveragesRecord(2U, std::array<std::uint64_t, 2>{4U, 8U});
  ASSERT_TRUE(avg_two.has_value());
  EXPECT_EQ(BytesToHex(avg_two->view()), "020408");
  auto dec_avg = DecodeFts5AveragesRecord(avg_two->view(), 2U);
  ASSERT_TRUE(dec_avg.has_value());
  EXPECT_EQ(dec_avg->total_rows, 2U);
  EXPECT_EQ(dec_avg->col_token_totals, (std::vector<std::uint64_t>{4U, 8U}));

  // UNINDEXED columns emit 0 token counts.
  auto avg_unidx = EncodeFts5AveragesRecord(1U, std::array<std::uint64_t, 3>{0U, 3U, 0U});
  ASSERT_TRUE(avg_unidx.has_value());
  EXPECT_EQ(BytesToHex(avg_unidx->view()), "01000300");

  // 2. Docsize record (%_docsize).
  auto dsz = EncodeFts5DocsizeRecord(std::array<std::uint32_t, 3>{0U, 3U, 0U});
  ASSERT_TRUE(dsz.has_value());
  EXPECT_EQ(BytesToHex(dsz->view()), "000300");
  auto dec_dsz = DecodeFts5DocsizeRecord(dsz->view(), 3U);
  ASSERT_TRUE(dec_dsz.has_value());
  EXPECT_EQ(*dec_dsz, (std::vector<std::uint32_t>{0U, 3U, 0U}));

  // 3. Structure record (id = 10) golden vectors from SQLite 3.54.1.
  auto init_struct = EncodeFts5StructureRecord(Fts5StructureRecord{});
  ASSERT_TRUE(init_struct.has_value());
  EXPECT_EQ(BytesToHex(init_struct->view()), "00000000000000");

  // Post-optimize 2-level structure from SQLite 3.54.1:
  // cookie=1, nLvl=2, nSeg=1, nWrite=22, lvl0(0,0), lvl1(0,1 -> seg 12 [1..7]).
  const ByteBuffer sqlite_opt = HexToBytes("00000001020116000000010c0107");
  auto dec_opt = DecodeFts5StructureRecord(sqlite_opt.view());
  ASSERT_TRUE(dec_opt.has_value());
  EXPECT_EQ(dec_opt->cookie, 1U);
  EXPECT_EQ(dec_opt->write_counter, 22U);
  ASSERT_EQ(dec_opt->levels.size(), 2U);
  EXPECT_TRUE(dec_opt->levels[0].segments.empty());
  ASSERT_EQ(dec_opt->levels[1].segments.size(), 1U);
  EXPECT_EQ(dec_opt->levels[1].segments[0].segid, 12U);
  EXPECT_EQ(dec_opt->levels[1].segments[0].pgno_first, 1U);
  EXPECT_EQ(dec_opt->levels[1].segments[0].pgno_last, 7U);
  auto reenc_opt = EncodeFts5StructureRecord(*dec_opt);
  ASSERT_TRUE(reenc_opt.has_value());
  EXPECT_EQ(BytesToHex(reenc_opt->view()), "00000001020116000000010c0107");

  // Incremental merge structure from SQLite 3.54.1 (nMerge=4, pgno_first=3):
  const ByteBuffer sqlite_inc = HexToBytes("0000000102052004040103080203080303080403080001050108");
  auto dec_inc = DecodeFts5StructureRecord(sqlite_inc.view());
  ASSERT_TRUE(dec_inc.has_value());
  ASSERT_EQ(dec_inc->levels.size(), 2U);
  EXPECT_EQ(dec_inc->levels[0].n_merge, 4U);
  ASSERT_EQ(dec_inc->levels[0].segments.size(), 4U);
  EXPECT_EQ(dec_inc->levels[0].segments[0].pgno_first, 3U);
  EXPECT_EQ(dec_inc->levels[0].segments[0].pgno_last, 8U);
  ASSERT_EQ(dec_inc->levels[1].segments.size(), 1U);
  EXPECT_EQ(dec_inc->levels[1].segments[0].segid, 5U);
}

TEST(Fts5FormatTest, DecodesAndMatchesSqlite3541GoldenLeafPages) {
  // Exact leaf page emitted by SQLite 3.54.1 for:
  //   (1, 'Hello World', 'hello modern sqlite world')
  //   (5, 'Modern Engine', 'sqlite fts5 binary format')
  const ByteBuffer golden_leaf = HexToBytes(
      "0000006f073062696e61727905060101040106656e67696e650502030106666f726d617405060101050203747335"
      "0506010103010568656c6c6f01080201010201066d6f6465726e0106010103040202010673716c69746501060101"
      "0404060101020105776f726c64010803010105040d0b0d0a0d1012");
  std::map<std::int64_t, ByteView> data_map;
  data_map.emplace(Fts5LeafPageRowid(1U, 1U), golden_leaf.view());

  auto decoded = DecodeFts5Segment(Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U},
                                   data_map, Fts5DetailMode::Full);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message();
  ASSERT_EQ(decoded->size(), 8U);
  EXPECT_EQ(decoded->at("0hello").size(), 1U);
  EXPECT_EQ(decoded->at("0hello")[0].rowid, 1);
  EXPECT_EQ(decoded->at("0hello")[0].positions,
            (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0U, 0U}, {1U, 0U}}));
  EXPECT_EQ(decoded->at("0modern").size(), 2U);
  EXPECT_EQ(decoded->at("0modern")[0].rowid, 1);
  EXPECT_EQ(decoded->at("0modern")[1].rowid, 5);

  // Re-encoding the exact same postings produces the EXACT byte-for-byte SQLite 3.54.1 leaf page!
  auto reenc = EncodeFts5Segment(1U, *decoded, Fts5DetailMode::Full, kFts5DefaultPgsz);
  ASSERT_TRUE(reenc.has_value()) << reenc.error().message();
  ASSERT_EQ(reenc->data_rows.size(), 1U);
  EXPECT_EQ(BytesToHex(reenc->data_rows[0].second.view()), BytesToHex(golden_leaf.view()));
  ASSERT_EQ(reenc->idx_rows.size(), 1U);
  EXPECT_EQ(reenc->idx_rows[0].segid, 1);
  EXPECT_TRUE(reenc->idx_rows[0].term.empty());
  EXPECT_EQ(reenc->idx_rows[0].pgno_val, 2);

  // Negative rowid golden page from SQLite 3.54.1: rowids -100, -1, 0, 10.
  const ByteBuffer neg_leaf = HexToBytes(
      "000000360430626172ffffffffffffffff9c020363060101020103666f6fffffffffffffffff9c0a020401010263"
      "02020102020a02020415");
  std::map<std::int64_t, ByteView> neg_map;
  neg_map.emplace(Fts5LeafPageRowid(1U, 1U), neg_leaf.view());
  auto neg_dec = DecodeFts5Segment(Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U},
                                   neg_map, Fts5DetailMode::Full);
  ASSERT_TRUE(neg_dec.has_value()) << neg_dec.error().message();
  ASSERT_EQ(neg_dec->at("0foo").size(), 4U);
  EXPECT_EQ(neg_dec->at("0foo")[0].rowid, -100);
  EXPECT_EQ(neg_dec->at("0foo")[1].rowid, -1);
  EXPECT_EQ(neg_dec->at("0foo")[2].rowid, 0);
  EXPECT_EQ(neg_dec->at("0foo")[3].rowid, 10);
  auto neg_reenc = EncodeFts5Segment(1U, *neg_dec, Fts5DetailMode::Full, kFts5DefaultPgsz);
  ASSERT_TRUE(neg_reenc.has_value());
  EXPECT_EQ(BytesToHex(neg_reenc->data_rows[0].second.view()), BytesToHex(neg_leaf.view()));
}

TEST(Fts5FormatTest, MultiPageDoclistGiantPoslistAndTwoLevelDlidxRoundTrip) {
  Fts5SegmentPostings postings;
  auto& entries = postings["0x"];
  // 250 documents including negative rowids and one giant poslist spanning 5+ pages at pgsz=40.
  for (std::int64_t rid = -50; rid < 200; ++rid) {
    Fts5DocPosEntry e{.rowid = rid, .is_delete = false, .has_payload = true, .positions = {}};
    if (rid == 10) {
      for (std::uint32_t p = 0U; p < 180U; ++p) {
        e.positions.emplace_back(0U, p);
      }
    } else {
      e.positions = {{0U, 0U}, {0U, 1U}, {1U, 0U}, {1U, 2U}};
    }
    entries.push_back(std::move(e));
  }
  postings["0zebra"].push_back(Fts5DocPosEntry{
      .rowid = 500,
      .is_delete = false,
      .has_payload = true,
      .positions = {{0U, 0U}},
  });

  auto enc = EncodeFts5Segment(1U, postings, Fts5DetailMode::Full, 40U);
  ASSERT_TRUE(enc.has_value()) << enc.error().message();
  EXPECT_GT(enc->pgno_last, 20U);

  // Verify 2-level DLIDX was built (height=0 and height=1 pages present, dlidx bit set in %_idx).
  bool saw_h0 = false;
  bool saw_h1 = false;
  std::map<std::int64_t, ByteView> data_map;
  for (const auto& [rid, buf] : enc->data_rows) {
    data_map.emplace(rid, buf.view());
    if (Fts5IsDlidxDataRowid(rid)) {
      const std::uint32_t h = Fts5DlidxHeightFromDataRowid(rid);
      saw_h0 |= (h == 0U);
      saw_h1 |= (h == 1U);
    }
  }
  EXPECT_TRUE(saw_h0);
  EXPECT_TRUE(saw_h1);
  ASSERT_GE(enc->idx_rows.size(), 2U);
  EXPECT_EQ(static_cast<std::uint64_t>(enc->idx_rows[0].pgno_val) & std::uint64_t{1U},
            std::uint64_t{1U});

  const Fts5SegmentDesc desc{.segid = 1U, .pgno_first = 1U, .pgno_last = enc->pgno_last};
  EXPECT_TRUE(VerifyFts5SegmentIdxAndDlidx(desc, data_map, enc->idx_rows).has_value());

  auto dec = DecodeFts5Segment(desc, data_map, Fts5DetailMode::Full);
  ASSERT_TRUE(dec.has_value()) << dec.error().message();
  ASSERT_EQ(dec->size(), postings.size());
  ASSERT_EQ(dec->at("0x").size(), postings.at("0x").size());
  for (std::size_t i = 0U; i < postings.at("0x").size(); ++i) {
    EXPECT_EQ(dec->at("0x")[i].rowid, postings.at("0x")[i].rowid);
    EXPECT_EQ(dec->at("0x")[i].positions, postings.at("0x")[i].positions);
  }
  EXPECT_EQ(dec->at("0zebra")[0].rowid, 500);
}

TEST(Fts5FormatTest, DetailColumnDetailNoneTombstonesAndLsmMergeSemantics) {
  // Test Detail::None with negative/extreme rowids, pure delete, and delete+reinsert.
  for (const Fts5DetailMode mode :
       {Fts5DetailMode::Full, Fts5DetailMode::Column, Fts5DetailMode::None}) {
    Fts5SegmentPostings seg1;
    seg1["0alpha"] = {
        Fts5DocPosEntry{
            .rowid = (std::numeric_limits<std::int64_t>::min)(),
            .is_delete = false,
            .has_payload = true,
            .positions = (mode == Fts5DetailMode::None)
                             ? std::vector<std::pair<std::uint32_t, std::uint32_t>>{}
                             : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0U, 0U}}},
        Fts5DocPosEntry{
            .rowid = 0,
            .is_delete = false,
            .has_payload = true,
            .positions = (mode == Fts5DetailMode::None)
                             ? std::vector<std::pair<std::uint32_t, std::uint32_t>>{}
                             : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{2U, 0U}}},
        Fts5DocPosEntry{
            .rowid = (std::numeric_limits<std::int64_t>::max)(),
            .is_delete = false,
            .has_payload = true,
            .positions = (mode == Fts5DetailMode::None)
                             ? std::vector<std::pair<std::uint32_t, std::uint32_t>>{}
                             : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0U, 0U}}},
    };

    // Newer segment deletes rowid=0, replaces rowid=INT64_MAX with col=1, adds rowid=42.
    Fts5SegmentPostings seg2;
    seg2["0alpha"] = {
        Fts5DocPosEntry{.rowid = 0, .is_delete = true, .has_payload = false, .positions = {}},
        Fts5DocPosEntry{
            .rowid = 42,
            .is_delete = false,
            .has_payload = true,
            .positions = (mode == Fts5DetailMode::None)
                             ? std::vector<std::pair<std::uint32_t, std::uint32_t>>{}
                             : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{1U, 0U}}},
        Fts5DocPosEntry{
            .rowid = (std::numeric_limits<std::int64_t>::max)(),
            .is_delete = true,
            .has_payload = true,
            .positions = (mode == Fts5DetailMode::None)
                             ? std::vector<std::pair<std::uint32_t, std::uint32_t>>{}
                             : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{1U, 0U}}},
    };

    auto enc1 = EncodeFts5Segment(1U, seg1, mode, 48U);
    auto enc2 = EncodeFts5Segment(2U, seg2, mode, 48U);
    ASSERT_TRUE(enc1.has_value());
    ASSERT_TRUE(enc2.has_value());

    std::map<std::int64_t, ByteView> dm;
    for (const auto& [rid, b] : enc1->data_rows) {
      dm.emplace(rid, b.view());
    }
    for (const auto& [rid, b] : enc2->data_rows) {
      dm.emplace(rid, b.view());
    }
    auto d1 = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = enc1->pgno_last}, dm, mode);
    auto d2 = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 2U, .pgno_first = 1U, .pgno_last = enc2->pgno_last}, dm, mode);
    ASSERT_TRUE(d1.has_value());
    ASSERT_TRUE(d2.has_value());

    // Merge with drop_tombstones=false preserves tombstone for rowid=0.
    const std::array<const Fts5SegmentPostings*, 2> ordered = {&*d2, &*d1};
    auto keep_tomb = MergeFts5Segments(ordered, /*drop_tombstones=*/false);
    ASSERT_TRUE(keep_tomb.has_value());
    ASSERT_EQ(keep_tomb->at("0alpha").size(), 4U);
    EXPECT_EQ(keep_tomb->at("0alpha")[1].rowid, 0);
    EXPECT_TRUE(keep_tomb->at("0alpha")[1].is_delete);
    EXPECT_FALSE(keep_tomb->at("0alpha")[1].has_payload);

    // Merge with drop_tombstones=true drops rowid=0 and keeps INT64_MIN, 42, INT64_MAX (new col=1).
    auto drop_tomb = MergeFts5Segments(ordered, /*drop_tombstones=*/true);
    ASSERT_TRUE(drop_tomb.has_value());
    ASSERT_EQ(drop_tomb->at("0alpha").size(), 3U);
    EXPECT_EQ(drop_tomb->at("0alpha")[0].rowid, (std::numeric_limits<std::int64_t>::min)());
    EXPECT_EQ(drop_tomb->at("0alpha")[1].rowid, 42);
    EXPECT_EQ(drop_tomb->at("0alpha")[2].rowid, (std::numeric_limits<std::int64_t>::max)());
    if (mode != Fts5DetailMode::None) {
      EXPECT_EQ(drop_tomb->at("0alpha")[2].positions[0].first, 1U);
    }
  }
}

TEST(Fts5FormatTest, Utf8PrefixCodepointsAndMalformedInputRejection) {
  EXPECT_EQ(TruncateUtf8Codepoints("caf\xC3\xA9", 2U), "ca");
  EXPECT_EQ(TruncateUtf8Codepoints("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9Etest", 2U),
            "\xE6\x97\xA5\xE6\x9C\xAC");
  EXPECT_EQ(TruncateUtf8Codepoints("hi", 3U), std::nullopt);

  // Malformed structure records.
  EXPECT_FALSE(DecodeFts5StructureRecord(HexToBytes("0000").view()).has_value());
  EXPECT_FALSE(DecodeFts5StructureRecord(HexToBytes("00000000ff000001010101").view()).has_value());
  EXPECT_FALSE(
      DecodeFts5StructureRecord(HexToBytes("000000000102000001010101").view()).has_value());
  // Duplicate segid in structure record.
  EXPECT_FALSE(
      DecodeFts5StructureRecord(HexToBytes("000000000102020002010101010101").view()).has_value());

  // Malformed leaf pages: truncated, bad szLeaf, bad iRowidOff, huge poslist size, truncated
  // poslist.
  const std::vector<std::string_view> bad_leaves = {
      "0000",
      "00000002",
      "000000ff010203",
      "000300060102",
      "0000000a02306101ff7f04",
      "00000008023061010a04",
  };
  for (const std::string_view hex : bad_leaves) {
    const ByteBuffer bad = HexToBytes(hex);
    std::map<std::int64_t, ByteView> dm;
    dm.emplace(Fts5LeafPageRowid(1U, 1U), bad.view());
    const auto res = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U}, dm, Fts5DetailMode::Full);
    EXPECT_FALSE(res.has_value()) << "expected corruption error for hex=" << hex;
  }

  // Multi-page pruned incremental-merge continuation prefix (pgno_first > 1 where pgno_first starts
  // with continuation bytes of an already-merged pruned term, followed by new terms on later page).
  {
    Fts5SegmentPostings full_seg;
    for (std::int64_t i = 1; i <= 40; ++i) {
      full_seg["0aaa"].push_back(Fts5DocPosEntry{
          .rowid = i, .is_delete = false, .has_payload = true, .positions = {{0U, 0U}, {0U, 1U}}});
    }
    full_seg["0zzz"].push_back(Fts5DocPosEntry{
        .rowid = 1, .is_delete = false, .has_payload = true, .positions = {{0U, 0U}}});
    auto enc = EncodeFts5Segment(1U, full_seg, Fts5DetailMode::Full, 40U);
    ASSERT_TRUE(enc.has_value());
    ASSERT_GE(enc->pgno_last, 4U);
    std::map<std::int64_t, ByteView> dm;
    for (const auto& [rid, buf] : enc->data_rows) {
      dm.emplace(rid, buf.view());
    }
    // Decode starting from pgno_first = 2 (pruned page 1; pages 2.. are continuation of '0aaa').
    auto dec = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 1U, .pgno_first = 2U, .pgno_last = enc->pgno_last}, dm,
        Fts5DetailMode::Full);
    ASSERT_TRUE(dec.has_value()) << dec.error().message();
    EXPECT_FALSE(dec->contains("0aaa"));
    ASSERT_TRUE(dec->contains("0zzz"));
    EXPECT_EQ(dec->at("0zzz")[0].rowid, 1);
  }
}

TEST(Fts5FormatTest, ReviewerP0RegressionsPoslistVarintsDrainedSegmentsAndCrossPageCorruption) {
  // P0-1: Poslist leaf splitting must NEVER split a multi-byte varint or 0x01 <col> switch across
  // leaf pages. Use positions spaced by 127 (delta 129 = 2-byte varint 0x81 0x01) at pgsz=36.
  {
    Fts5SegmentPostings postings;
    auto& entries = postings["0hit"];
    for (std::int64_t rid = 1; rid <= 14; ++rid) {
      Fts5DocPosEntry e{.rowid = rid, .is_delete = false, .has_payload = true, .positions = {}};
      for (std::uint32_t k = 0U; k < 12U; ++k) {
        e.positions.emplace_back(0U, k * 127U);
      }
      e.positions.emplace_back(1U, 200U);
      entries.push_back(std::move(e));
    }
    auto enc = EncodeFts5Segment(1U, postings, Fts5DetailMode::Full, 36U);
    ASSERT_TRUE(enc.has_value()) << enc.error().message();
    ASSERT_GT(enc->pgno_last, 4U);
    std::map<std::int64_t, ByteView> dm;
    for (const auto& [rid, buf] : enc->data_rows) {
      dm.emplace(rid, buf.view());
      if (!Fts5IsDlidxDataRowid(rid)) {
        const ByteView v = buf.view();
        ASSERT_GE(v.size(), 4U);
        const std::size_t sz_leaf =
            (static_cast<std::size_t>(std::to_integer<std::uint8_t>(v[2])) << 8U) |
            static_cast<std::size_t>(std::to_integer<std::uint8_t>(v[3]));
        ASSERT_GT(sz_leaf, 4U);
        // If a multi-byte varint were split at sz_leaf-1, its continuation bit 0x80 would be set.
        const auto last_byte = std::to_integer<std::uint8_t>(v[sz_leaf - 1U]);
        EXPECT_EQ(last_byte & 0x80U, 0U) << "split varint at end of leaf page rid=" << rid;
      }
    }
    const Fts5SegmentDesc desc{.segid = 1U, .pgno_first = 1U, .pgno_last = enc->pgno_last};
    EXPECT_TRUE(VerifyFts5SegmentIdxAndDlidx(desc, dm, enc->idx_rows).has_value());
    auto dec = DecodeFts5Segment(desc, dm, Fts5DetailMode::Full);
    ASSERT_TRUE(dec.has_value()) << dec.error().message();
    ASSERT_EQ(dec->at("0hit").size(), 14U);
    for (std::size_t i = 0U; i < 14U; ++i) {
      EXPECT_EQ(dec->at("0hit")[i].positions, postings.at("0hit")[i].positions);
    }
  }

  // P0-2: Drained incremental-merge segment (pgno_first=0, pgno_last=0) is valid; (0, 5) is not.
  {
    const ByteBuffer drained = HexToBytes("0000000102020501010100000001020102");
    auto st = DecodeFts5StructureRecord(drained.view());
    ASSERT_TRUE(st.has_value()) << st.error().message();
    ASSERT_EQ(st->levels.size(), 2U);
    EXPECT_EQ(st->levels[0].segments[0].pgno_first, 0U);
    EXPECT_EQ(st->levels[0].segments[0].pgno_last, 0U);
    const std::map<std::int64_t, ByteView> empty_dm;
    auto dec = DecodeFts5Segment(st->levels[0].segments[0], empty_dm, Fts5DetailMode::Full);
    ASSERT_TRUE(dec.has_value());
    EXPECT_TRUE(dec->empty());
    EXPECT_TRUE(VerifyFts5SegmentIdxAndDlidx(st->levels[0].segments[0], empty_dm, {}).has_value());

    // pgno_first=0 with pgno_last=5 must still be rejected.
    const ByteBuffer bad_zero = HexToBytes("000000010101050001010005");
    EXPECT_FALSE(DecodeFts5StructureRecord(bad_zero.view()).has_value());
  }

  // P0-4: Cross-page out-of-order / duplicate rowid must be rejected as Corruption.
  {
    Fts5SegmentPostings p;
    for (std::int64_t rid = 100; rid < 125; ++rid) {
      p["0k"].push_back(Fts5DocPosEntry{.rowid = rid,
                                        .is_delete = false,
                                        .has_payload = true,
                                        .positions = {{0U, 0U}, {0U, 1U}}});
    }
    auto enc = EncodeFts5Segment(1U, p, Fts5DetailMode::Full, 40U);
    ASSERT_TRUE(enc.has_value());
    ASSERT_GE(enc->pgno_last, 2U);
    // Corrupt page 2's first rowid at iRowidOff from >=101 down to 50 (out-of-order!).
    ByteBuffer pg2 = ByteBuffer::CopyOf(enc->data_rows[1].second.view());
    const std::size_t rowid_off =
        (static_cast<std::size_t>(std::to_integer<std::uint8_t>(pg2.view()[0])) << 8U) |
        static_cast<std::size_t>(std::to_integer<std::uint8_t>(pg2.view()[1]));
    ASSERT_GE(rowid_off, 4U);
    pg2.mutable_view()[rowid_off] = static_cast<std::byte>(50U);
    std::map<std::int64_t, ByteView> dm;
    for (std::size_t i = 0U; i < enc->data_rows.size(); ++i) {
      dm.emplace(enc->data_rows[i].first, (i == 1U) ? pg2.view() : enc->data_rows[i].second.view());
    }
    const auto res = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = enc->pgno_last}, dm,
        Fts5DetailMode::Full);
    EXPECT_FALSE(res.has_value());
  }

  // P0-5: Single-page blob claiming 64 MiB poslist fails immediately without spilling/allocating.
  {
    // Header (0, 12), term "0a" (02 30 61), rowid 1 (01), sz_val = (64MiB << 1) = 0x8000000
    // encoded as 4-byte varint (c0 80 80 00), footer (04).
    const ByteBuffer bomb = HexToBytes("0000000e02306101c0808000020304");
    std::map<std::int64_t, ByteView> dm;
    dm.emplace(Fts5LeafPageRowid(1U, 1U), bomb.view());
    const auto res = DecodeFts5Segment(
        Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U}, dm, Fts5DetailMode::Full);
    EXPECT_FALSE(res.has_value());
  }

  // P1-2: Invalid poslist sequences (backward col switch, dangling 0x01 <col>, dup detail=column).
  {
    // detail=full: pos 0 in col 1 (01 01 02), then switch backward to col 0 (01 00 02).
    const ByteBuffer back_col = HexToBytes("00000010023061010c01010201000204");
    std::map<std::int64_t, ByteView> dm1;
    dm1.emplace(Fts5LeafPageRowid(1U, 1U), back_col.view());
    EXPECT_FALSE(DecodeFts5Segment(Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U},
                                   dm1, Fts5DetailMode::Full)
                     .has_value());

    // detail=full: dangling col switch 01 01 with no positions.
    const ByteBuffer dangling_col = HexToBytes("0000000c0230610104010104");
    std::map<std::int64_t, ByteView> dm2;
    dm2.emplace(Fts5LeafPageRowid(1U, 1U), dangling_col.view());
    EXPECT_FALSE(DecodeFts5Segment(Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U},
                                   dm2, Fts5DetailMode::Full)
                     .has_value());

    // detail=column: duplicate column delta 0 (val=2 twice -> 02 02).
    const ByteBuffer dup_col = HexToBytes("0000000c0230610104020204");
    std::map<std::int64_t, ByteView> dm3;
    dm3.emplace(Fts5LeafPageRowid(1U, 1U), dup_col.view());
    EXPECT_FALSE(DecodeFts5Segment(Fts5SegmentDesc{.segid = 1U, .pgno_first = 1U, .pgno_last = 1U},
                                   dm3, Fts5DetailMode::Column)
                     .has_value());
  }
}

}  // namespace
}  // namespace modern_sqlite::fts5_detail
