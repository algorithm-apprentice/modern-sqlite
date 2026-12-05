#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/base/result.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/text/text.hpp"
#include "src/format/record_codec_internal.hpp"
#include "src/runtime/sql_value_access.hpp"

namespace modern_sqlite::formal_test {
namespace {

template <typename T>
T Must(Result<T> result, std::string_view context) {
  if (!result.has_value()) {
    ADD_FAILURE() << context << ": " << result.error().message();
    std::abort();
  }
  return std::move(*result);
}

void MustOk(Status status, std::string_view context) {
  if (!status.has_value()) {
    ADD_FAILURE() << context << ": " << status.error().message();
    std::abort();
  }
}

void ExecSql(WriteSession& session, std::string_view sql) {
  auto prepared = Must(session.Prepare(Utf8View{sql}), sql);
  ASSERT_TRUE(prepared.statement.has_value()) << sql;
  while (true) {
    const auto step = Must(prepared.statement->Step(), sql);
    if (step == WriteStep::kDone) {
      break;
    }
  }
  MustOk(prepared.statement->Finalize(), sql);
}

// ============================================================================
// Formal Proof 12: Branchless B-tree Search (SearchRowid / TrySearchIndexInt64),
// Post-Split Rightmost Table Insert + Sole-Dirty Borrow, Preserved HeaderHint
// In-Place Replace, Inline SqlValue/SqlValueAccess, and WriteStatement::BindInt64
// ============================================================================
TEST(FormalStorageInvariants, BranchlessBtreeSearchPreservedHintAndFastBindRefineModel) {
  // Part A: Exhaustive boundary refinement of branchless SearchRowid (1/2/3/9-byte
  // varints across multi-level table B-tree) and TrySearchIndexInt64Biased /
  // DecodeSignedInt64Fast (all signed widths st0 in {1..6, 8, 9}, including cells
  // near page end where usable_size - body_offset < 8) across ASC/DESC & all modes.
  MemoryVfs vfs;
  auto db =
      Must(BtreeDatabase::OpenWritable(vfs, "/proof12.db",
                                       WritablePagerOptions{
                                           .pager = {.empty_database_page_size = ByteCount{512}},
                                           .journal = {},
                                           .create_if_missing = true,
                                       }),
           "open db");
  MustOk(db->pager().BeginRead(), "begin read");
  MustOk(db->pager().BeginWrite(), "begin write");
  auto ws = Must(BtreeWriteSession::Open(*db), "open writer");
  MustOk(ws.InitializeDatabase(BtreeDatabaseOptions{.schema_format = DatabaseSchemaFormat::kFour}),
         "init db");

  // A1: Table B-tree with extreme rowids spanning 1, 2, 3, and 9-byte SQLite varints.
  auto tbl = Must(ws.CreateTableBtree(), "create tbl");
  const std::vector<std::int64_t> boundary_rowids{
      std::numeric_limits<std::int64_t>::min(),
      -1000000,
      -1,
      0,
      1,
      2,
      126,
      127,
      128,
      129,
      16382,
      16383,
      16384,
      16385,
      2097150,
      2097151,
      2097152,
      2097153,
      std::int64_t{1099511627776},
      std::numeric_limits<std::int64_t>::max() - 1,
      std::numeric_limits<std::int64_t>::max(),
  };
  std::map<std::int64_t, std::int64_t> tbl_model;
  for (const std::int64_t rid : boundary_rowids) {
    const auto tagged = static_cast<std::int64_t>(static_cast<std::uint64_t>(rid) ^ 0x5A5AU);
    const std::array<SqlValue, 1> fields{SqlValue::Integer(tagged)};
    const auto rec = Must(EncodeRecord(fields), "enc tbl");
    MustOk(tbl.Insert(rid, rec.view(), BtreeInsertMode::kInsertOnly), "insert boundary rowid");
    tbl_model.emplace(rid, tagged);
  }
  // Add dense interior-splitting rows to guarantee multi-level depth >= 2 on 512B pages.
  for (std::int64_t r = 1000; r < 1400; r += 3) {
    const std::array<SqlValue, 2> fields{SqlValue::Integer(r),
                                         SqlValue::Text("row_payload_0123456789")};
    const auto rec = Must(EncodeRecord(fields), "enc dense");
    MustOk(tbl.Insert(r, rec.view(), BtreeInsertMode::kInsertOnly), "insert dense");
    tbl_model.emplace(r, r);
  }

  {
    auto tcur = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open tbl cursor");
    std::vector<std::int64_t> probes = boundary_rowids;
    probes.push_back(std::numeric_limits<std::int64_t>::min() + 1);
    probes.push_back(-500000);
    probes.push_back(64);
    probes.push_back(999);
    probes.push_back(1001);
    probes.push_back(1200);
    probes.push_back(1201);
    probes.push_back(1400);
    probes.push_back(50000);
    probes.push_back(std::numeric_limits<std::int64_t>::max() - 2);

    for (const std::int64_t probe : probes) {
      const auto eq = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::kEqual), "tbl eq");
      EXPECT_EQ(tbl_model.contains(probe), eq.found) << "eq probe=" << probe;
      if (eq.found) {
        EXPECT_EQ(probe, eq.rowid);
      }

      const auto ge = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::kGreaterOrEqual), "tbl ge");
      const auto it_ge = tbl_model.lower_bound(probe);
      EXPECT_EQ(it_ge != tbl_model.end(), ge.found) << "ge probe=" << probe;
      if (ge.found) {
        EXPECT_EQ(it_ge->first, ge.rowid);
      }

      const auto gt = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::kGreater), "tbl gt");
      const auto it_gt = tbl_model.upper_bound(probe);
      EXPECT_EQ(it_gt != tbl_model.end(), gt.found) << "gt probe=" << probe;
      if (gt.found) {
        EXPECT_EQ(it_gt->first, gt.rowid);
      }

      const auto le = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::kLessOrEqual), "tbl le");
      auto it_le = tbl_model.upper_bound(probe);
      EXPECT_EQ(it_le != tbl_model.begin(), le.found) << "le probe=" << probe;
      if (le.found) {
        --it_le;
        EXPECT_EQ(it_le->first, le.rowid);
      }

      const auto lt = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::kLess), "tbl lt");
      auto it_lt = tbl_model.lower_bound(probe);
      EXPECT_EQ(it_lt != tbl_model.begin(), lt.found) << "lt probe=" << probe;
      if (lt.found) {
        --it_lt;
        EXPECT_EQ(it_lt->first, lt.rowid);
      }
    }
  }

  // A2: Index B-trees (ASC & DESC) exercising all signed integer serial types 1..6, 8, 9
  // and page-tail boundary cells where usable_size - body_offset < 8.
  const std::vector<std::int64_t> boundary_keys{
      std::numeric_limits<std::int64_t>::min(),
      std::numeric_limits<std::int64_t>::min() + 1,
      std::int64_t{-140737488355329},
      std::int64_t{-140737488355328},
      std::int64_t{-2147483649},
      std::int64_t{-2147483648},
      -8388609,
      -8388608,
      -32769,
      -32768,
      -129,
      -128,
      -1,
      0,
      1,
      127,
      128,
      32767,
      32768,
      8388607,
      8388608,
      2147483647,
      std::int64_t{2147483648},
      std::int64_t{140737488355327},
      std::int64_t{140737488355328},
      std::numeric_limits<std::int64_t>::max() - 1,
      std::numeric_limits<std::int64_t>::max(),
  };

  for (const IndexSortDirection dir :
       {IndexSortDirection::kAscending, IndexSortDirection::kDescending}) {
    const std::array<IndexColumnOrder, 2> cols{
        IndexColumnOrder{BinaryCollation(), dir, IndexNullPlacement::kFirst},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::kAscending,
                         IndexNullPlacement::kFirst},
    };
    const auto info = Must(IndexComparisonInfo::CopyOf(
                               cols, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}),
                           "idx info");
    auto idx = Must(ws.CreateIndexBtree(info), "create idx");

    std::vector<std::pair<std::int64_t, std::int64_t>> ref;
    std::int64_t rid = 1;
    // Insert boundary keys FIRST so they sit at the very high end of 512B pages (body_offset
    // within < 8 bytes of usable_size, exercising DecodeSignedInt64Slow!).
    for (const std::int64_t k : boundary_keys) {
      const std::array<SqlValue, 2> entry{SqlValue::Integer(k), SqlValue::Integer(rid)};
      MustOk(idx.Insert(entry), "idx insert boundary");
      ref.emplace_back(k, rid++);
    }
    for (int i = -120; i <= 120; ++i) {
      const std::int64_t k = static_cast<std::int64_t>(i) * 500;
      const std::array<SqlValue, 2> entry{SqlValue::Integer(k), SqlValue::Integer(rid)};
      MustOk(idx.Insert(entry), "idx insert dense");
      ref.emplace_back(k, rid++);
    }
    std::ranges::sort(ref, [dir](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return dir == IndexSortDirection::kAscending ? (a.first < b.first) : (a.first > b.first);
      }
      return a.second < b.second;
    });

    auto icur = Must(IndexBtreeCursor::Open(*db, idx.root_page(), info), "open icur");
    std::vector<std::int64_t> probes = boundary_keys;
    probes.push_back(-2);
    probes.push_back(2);
    probes.push_back(250);
    probes.push_back(-250);
    probes.push_back(59999);
    probes.push_back(60500);
    probes.push_back(-60500);

    for (const std::int64_t probe : probes) {
      const std::array<SqlValue, 1> key{SqlValue::Integer(probe)};
      for (const BtreeSeekMode mode :
           {BtreeSeekMode::kGreaterOrEqual, BtreeSeekMode::kGreater, BtreeSeekMode::kLessOrEqual,
            BtreeSeekMode::kLess, BtreeSeekMode::kEqual}) {
        const auto res = Must(icur.SeekWithLocal(key, mode), "idx seek");
        std::optional<std::pair<std::int64_t, std::int64_t>> expected;
        if (mode == BtreeSeekMode::kGreaterOrEqual || mode == BtreeSeekMode::kGreater) {
          for (const auto& p : ref) {
            const bool match =
                mode == BtreeSeekMode::kGreaterOrEqual
                    ? (dir == IndexSortDirection::kAscending ? p.first >= probe : p.first <= probe)
                    : (dir == IndexSortDirection::kAscending ? p.first > probe : p.first < probe);
            if (match) {
              expected = p;
              break;
            }
          }
        } else if (mode == BtreeSeekMode::kLessOrEqual || mode == BtreeSeekMode::kLess) {
          for (const auto& p : ref) {
            const bool match =
                mode == BtreeSeekMode::kLessOrEqual
                    ? (dir == IndexSortDirection::kAscending ? p.first <= probe : p.first >= probe)
                    : (dir == IndexSortDirection::kAscending ? p.first < probe : p.first > probe);
            if (match) {
              expected = p;
            }
          }
        } else {
          for (const auto& p : ref) {
            if (p.first == probe) {
              expected = p;
              break;
            }
          }
        }
        ASSERT_EQ(expected.has_value(), res.found)
            << "dir=" << static_cast<int>(dir) << " mode=" << static_cast<int>(mode)
            << " probe=" << probe;
        if (res.found) {
          ASSERT_TRUE(res.has_local);
          std::int64_t dk = 0;
          std::int64_t drid = 0;
          ASSERT_TRUE(TryDecodeTwoInt64Record(res.local_payload, dk, drid, true));
          EXPECT_EQ(expected->first, dk);
          if (mode != BtreeSeekMode::kEqual) {
            EXPECT_EQ(expected->second, drid);
          }
        }
      }
    }
  }

  // Part B & C: Monotonic rightmost inserts across multiple leaf splits (post-split
  // rightmost_leaf_out caching + sole-dirty borrow) + preserved HeaderHint on
  // same-size in-place UpdateExisting vs invalidation on structural mutation.
  auto mono = Must(ws.CreateTableBtree(), "create mono");
  std::map<std::int64_t, std::int64_t> mono_model;
  for (std::int64_t i = 1; i <= 400; ++i) {
    const std::array<SqlValue, 2> vals{SqlValue::Integer(10000 + i),
                                       SqlValue::Text("fixed_width_payload_00")};
    const auto rec = Must(EncodeRecord(vals), "enc mono");
    MustOk(mono.Insert(i, rec.view(), BtreeInsertMode::kInsertOnly), "mono insert");
    mono_model.emplace(i, 10000 + i);
  }
  const BtreePageGeometry geom =
      Must(BtreePageGeometry::Create(ByteCount{512}, ByteCount{512}), "g");
  // Pick a mid row, seek its leaf to populate HeaderHint, do same-size UpdateExisting,
  // and verify HeaderHint remains populated AND matches fresh BtreePageView::Parse().
  PageNumber target_leaf{};
  std::size_t target_cell = 0U;
  {
    auto cur = Must(TableBtreeCursor::Open(*db, mono.root_page()), "open mono cur");
    const auto sk = Must(cur.SeekWithLocal(200, BtreeSeekMode::kEqual), "seek 200");
    ASSERT_TRUE(sk.found);
    target_leaf = sk.leaf_page;
    target_cell = sk.cell_index;
  }
  const std::uint64_t expected_hint_key = BtreePageView::HeaderHintKey(target_leaf, geom);
  {
    const auto pin = Must(db->pager().ReadPage(target_leaf), "read target leaf before");
    EXPECT_EQ(expected_hint_key, pin.frame().header_hint().key);
  }
  {
    const std::array<SqlValue, 2> vals{SqlValue::Integer(20200),
                                       SqlValue::Text("fixed_width_payload_99")};
    const auto rec = Must(EncodeRecord(vals), "enc replace");
    const bool replaced = Must(
        mono.UpdateExisting(200, rec.view(),
                            TableLeafHint{.leaf_page = target_leaf, .cell_index = target_cell}),
        "update 200");
    ASSERT_TRUE(replaced);
    mono_model[200] = 20200;
  }
  {
    const auto pin = Must(db->pager().ReadPage(target_leaf), "read target leaf after");
    const PageFrame::HeaderHint hint = pin.frame().header_hint();
    EXPECT_EQ(expected_hint_key, hint.key);
    const auto fresh = Must(BtreePageView::Parse(pin.frame().bytes(), target_leaf, geom), "fresh");
    const auto cached = BtreePageView::FromCachedHeader(pin.frame().bytes(), target_leaf, geom,
                                                        hint.word0, hint.word1);
    EXPECT_EQ(fresh.type(), cached.type());
    EXPECT_EQ(fresh.cell_count(), cached.cell_count());
    EXPECT_EQ(fresh.cell_content_offset(), cached.cell_content_offset());
    EXPECT_EQ(fresh.first_freeblock(), cached.first_freeblock());
    EXPECT_EQ(fresh.fragmented_free_bytes(), cached.fragmented_free_bytes());
  }
  // Structural delete on the same page MUST invalidate the header hint.
  ASSERT_TRUE(Must(mono.Delete(200), "delete 200"));
  mono_model.erase(200);
  {
    const auto pin = Must(db->pager().ReadPage(target_leaf), "read after delete");
    EXPECT_EQ(0U, pin.frame().header_hint().key);
  }
  // Verify all remaining monotonic rows match model.
  {
    auto cur = Must(TableBtreeCursor::Open(*db, mono.root_page()), "verify mono");
    ASSERT_TRUE(Must(cur.First(), "first"));
    std::size_t count = 0U;
    do {
      const std::int64_t r = Must(cur.rowid(), "rowid");
      ASSERT_TRUE(mono_model.contains(r));
      ByteView local{};
      ASSERT_TRUE(cur.TryBorrowLocalPayload(local));
      const auto decoded = Must(DecodeRecord(local), "decode");
      EXPECT_EQ(mono_model.at(r), decoded[0].integer_value().value_or(0));
      ++count;
    } while (Must(cur.Next(), "next"));
    EXPECT_EQ(mono_model.size(), count);
  }

  MustOk(db->pager().Commit(), "commit db");
  MustOk(db->pager().EndRead(), "end read");

  // Part D: WriteStatement::BindInt64, SqlValue inline accessors, SqlValueAccess::CopyByteValue
  // retained-buffer reuse, and INSERT VALUES skipped default load_constant equivalence.
  {
    SqlValue slot;
    MustOk(SqlValueAccess::CopyText(slot, Utf8View{"abcdefghijklmnopqrstuvwxyz012345"}), "copy 1");
    const std::size_t cap1 = slot.owned_capacity_bytes();
    EXPECT_GE(cap1, 34U);
    MustOk(SqlValueAccess::CopyText(slot, Utf8View{"short_reuse"}), "copy 2");
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    EXPECT_EQ(slot.text_value()->bytes(), "short_reuse");
    // Self-overlapping slice copy must use memmove semantics safely.
    MustOk(SqlValueAccess::CopyText(slot, Utf8View{slot.text_value()->bytes().substr(2U, 6U)}),
           "copy overlap");
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    EXPECT_EQ(slot.text_value()->bytes(), "ort_re");
    SqlValueAccess::ClearForReuse(slot);
    EXPECT_EQ(SqlValueType::kNull, slot.type());
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    MustOk(SqlValueAccess::CopyText(slot, Utf8View{"reused_after_clear_012345"}), "copy 3");
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    EXPECT_EQ(slot.text_value()->bytes(), "reused_after_clear_012345");
    MustOk(SqlValueAccess::CopyBlob(slot, AsBytes(std::string_view{"blob_reused"})), "copy blob");
    EXPECT_EQ(SqlValueType::kBlob, slot.type());
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
  }

  auto session = Must(WriteSession::Open(":memory:"), "open session");
  ExecSql(session,
          "CREATE TABLE ins_test(id INTEGER PRIMARY KEY, a INT DEFAULT 77, b TEXT DEFAULT 'def', "
          "c INT);");
  {
    auto prep_full = Must(session.Prepare(Utf8View{
                              "INSERT INTO ins_test VALUES (?1, ?2, 'supplied_text_value', ?3);"}),
                          "prep full");
    auto& st = *prep_full.statement;
    EXPECT_FALSE(st.BindInt64(0U, 1).has_value());
    EXPECT_FALSE(st.BindInt64(4U, 1).has_value());
    const std::array<std::int64_t, 5> test_vals{
        std::numeric_limits<std::int64_t>::min(), -1, 0, 1,
        std::numeric_limits<std::int64_t>::max(),
    };
    for (std::size_t i = 0U; i < test_vals.size(); ++i) {
      MustOk(st.BindInt64(1U, static_cast<std::int64_t>(i + 1U)), "bind id");
      MustOk(st.BindInt64(2U, test_vals[i]), "bind a");
      MustOk(st.BindInt64(3U, static_cast<std::int64_t>(i) * 10), "bind c");
      EXPECT_EQ(WriteStep::kDone, Must(st.Step(), "step ins"));
      MustOk(st.Reset(), "reset ins");
    }
    MustOk(st.Finalize(), "fin full");
  }
  {
    auto prep_part = Must(session.Prepare(Utf8View{"INSERT INTO ins_test(id, c) VALUES (?1, ?2);"}),
                          "prep part");
    auto& st = *prep_part.statement;
    MustOk(st.BindInt64(1U, 100), "bind part id");
    MustOk(st.BindInt64(2U, 999), "bind part c");
    EXPECT_EQ(WriteStep::kDone, Must(st.Step(), "step part"));
    MustOk(st.Finalize(), "fin part");
  }
  {
    auto prep_sel =
        Must(session.Prepare(Utf8View{"SELECT id, a, b, c FROM ins_test ORDER BY id;"}), "sel");
    auto& st = *prep_sel.statement;
    std::vector<std::tuple<std::int64_t, std::int64_t, std::string, std::int64_t>> rows;
    while (Must(st.Step(), "step sel") == WriteStep::kRow) {
      const auto r = st.row();
      rows.emplace_back(r[0].integer_value().value_or(-1), r[1].integer_value().value_or(-1),
                        std::string{r[2].text_value().value_or(Utf8View{}).bytes()},
                        r[3].integer_value().value_or(-1));
    }
    MustOk(st.Finalize(), "fin sel");
    ASSERT_EQ(6U, rows.size());
    EXPECT_EQ(std::numeric_limits<std::int64_t>::min(), std::get<1>(rows[0]));
    EXPECT_EQ("supplied_text_value", std::get<2>(rows[0]));
    EXPECT_EQ(std::numeric_limits<std::int64_t>::max(), std::get<1>(rows[4]));
    EXPECT_EQ(100, std::get<0>(rows[5]));
    EXPECT_EQ(77, std::get<1>(rows[5]));
    EXPECT_EQ("def", std::get<2>(rows[5]));
    EXPECT_EQ(999, std::get<3>(rows[5]));
  }
}

}  // namespace
}  // namespace modern_sqlite::formal_test
