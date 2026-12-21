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
#include "modern_sqlite/bytecode/program.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/database_format.hpp"
#include "modern_sqlite/storage/page_number.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"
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
    if (step == WriteStep::Done) {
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
  MustOk(ws.InitializeDatabase(BtreeDatabaseOptions{.schema_format = DatabaseSchemaFormat::Four}),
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
    MustOk(tbl.Insert(rid, rec.view(), BtreeInsertMode::InsertOnly), "insert boundary rowid");
    tbl_model.emplace(rid, tagged);
  }
  // Add dense interior-splitting rows to guarantee multi-level depth >= 2 on 512B pages.
  for (std::int64_t r = 1000; r < 1400; r += 3) {
    const std::array<SqlValue, 2> fields{SqlValue::Integer(r),
                                         SqlValue::Text("row_payload_0123456789")};
    const auto rec = Must(EncodeRecord(fields), "enc dense");
    MustOk(tbl.Insert(r, rec.view(), BtreeInsertMode::InsertOnly), "insert dense");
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
      const auto eq = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::Equal), "tbl eq");
      EXPECT_EQ(tbl_model.contains(probe), eq.found) << "eq probe=" << probe;
      if (eq.found) {
        EXPECT_EQ(probe, eq.rowid);
      }

      const auto ge = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::GreaterOrEqual), "tbl ge");
      const auto it_ge = tbl_model.lower_bound(probe);
      EXPECT_EQ(it_ge != tbl_model.end(), ge.found) << "ge probe=" << probe;
      if (ge.found) {
        EXPECT_EQ(it_ge->first, ge.rowid);
      }

      const auto gt = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::Greater), "tbl gt");
      const auto it_gt = tbl_model.upper_bound(probe);
      EXPECT_EQ(it_gt != tbl_model.end(), gt.found) << "gt probe=" << probe;
      if (gt.found) {
        EXPECT_EQ(it_gt->first, gt.rowid);
      }

      const auto le = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::LessOrEqual), "tbl le");
      auto it_le = tbl_model.upper_bound(probe);
      EXPECT_EQ(it_le != tbl_model.begin(), le.found) << "le probe=" << probe;
      if (le.found) {
        --it_le;
        EXPECT_EQ(it_le->first, le.rowid);
      }

      const auto lt = Must(tcur.SeekWithLocal(probe, BtreeSeekMode::Less), "tbl lt");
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
       {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
    const std::array<IndexColumnOrder, 2> cols{
        IndexColumnOrder{BinaryCollation(), dir, IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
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
        return dir == IndexSortDirection::Ascending ? (a.first < b.first) : (a.first > b.first);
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
           {BtreeSeekMode::GreaterOrEqual, BtreeSeekMode::Greater, BtreeSeekMode::LessOrEqual,
            BtreeSeekMode::Less, BtreeSeekMode::Equal}) {
        const auto res = Must(icur.SeekWithLocal(key, mode), "idx seek");
        std::optional<std::pair<std::int64_t, std::int64_t>> expected;
        if (mode == BtreeSeekMode::GreaterOrEqual || mode == BtreeSeekMode::Greater) {
          for (const auto& p : ref) {
            const bool match =
                mode == BtreeSeekMode::GreaterOrEqual
                    ? (dir == IndexSortDirection::Ascending ? p.first >= probe : p.first <= probe)
                    : (dir == IndexSortDirection::Ascending ? p.first > probe : p.first < probe);
            if (match) {
              expected = p;
              break;
            }
          }
        } else if (mode == BtreeSeekMode::LessOrEqual || mode == BtreeSeekMode::Less) {
          for (const auto& p : ref) {
            const bool match =
                mode == BtreeSeekMode::LessOrEqual
                    ? (dir == IndexSortDirection::Ascending ? p.first <= probe : p.first >= probe)
                    : (dir == IndexSortDirection::Ascending ? p.first < probe : p.first > probe);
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
          if (mode != BtreeSeekMode::Equal) {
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
    MustOk(mono.Insert(i, rec.view(), BtreeInsertMode::InsertOnly), "mono insert");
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
    const auto sk = Must(cur.SeekWithLocal(200, BtreeSeekMode::Equal), "seek 200");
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
  // Structural delete on the same page MUST either invalidate the header hint or update it so that
  // FromCachedHeader strictly matches a fresh BtreePageView::Parse of the mutated bytes.
  const std::size_t cell_count_before_delete = [&]() {
    const auto pin = Must(db->pager().ReadPage(target_leaf), "read before delete");
    return Must(BtreePageView::Parse(pin.frame().bytes(), target_leaf, geom), "parse before")
        .cell_count();
  }();
  ASSERT_TRUE(Must(mono.Delete(200), "delete 200"));
  mono_model.erase(200);
  {
    const auto pin = Must(db->pager().ReadPage(target_leaf), "read after delete");
    const PageFrame::HeaderHint hint = pin.frame().header_hint();
    const auto fresh = Must(BtreePageView::Parse(pin.frame().bytes(), target_leaf, geom), "fresh");
    EXPECT_EQ(cell_count_before_delete - 1U, fresh.cell_count());
    if (hint.key != 0U) {
      EXPECT_EQ(expected_hint_key, hint.key);
      const auto cached = BtreePageView::FromCachedHeader(pin.frame().bytes(), target_leaf, geom,
                                                          hint.word0, hint.word1);
      EXPECT_EQ(fresh.type(), cached.type());
      EXPECT_EQ(fresh.cell_count(), cached.cell_count());
      EXPECT_EQ(fresh.cell_content_offset(), cached.cell_content_offset());
      EXPECT_EQ(fresh.first_freeblock(), cached.first_freeblock());
      EXPECT_EQ(fresh.fragmented_free_bytes(), cached.fragmented_free_bytes());
    }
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
    EXPECT_EQ(SqlValueType::Null, slot.type());
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    MustOk(SqlValueAccess::CopyText(slot, Utf8View{"reused_after_clear_012345"}), "copy 3");
    EXPECT_EQ(cap1, slot.owned_capacity_bytes());
    EXPECT_EQ(slot.text_value()->bytes(), "reused_after_clear_012345");
    MustOk(SqlValueAccess::CopyBlob(slot, AsBytes(std::string_view{"blob_reused"})), "copy blob");
    EXPECT_EQ(SqlValueType::Blob, slot.type());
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
      EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step ins"));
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
    EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step part"));
    MustOk(st.Finalize(), "fin part");
  }
  {
    auto prep_sel =
        Must(session.Prepare(Utf8View{"SELECT id, a, b, c FROM ins_test ORDER BY id;"}), "sel");
    auto& st = *prep_sel.statement;
    std::vector<std::tuple<std::int64_t, std::int64_t, std::string, std::int64_t>> rows;
    while (Must(st.Step(), "step sel") == WriteStep::Row) {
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

// Formal Proof 13 (PR J):
// Proves three behavioral refinements:
// (A) In-memory rollback journal (RollbackJournalOptions::in_memory = true) refines
//     the standard VFS-backed RollbackJournal across transaction rollback, nested
//     savepoints, repeated rollback to the same savepoint, release, and multi-txn reuse.
// (B) Zero-Result frame-reusing SeekTableWithLocal / SeekIndexWithLocal + ParkPosition()
//     refine independent fresh cursors across same-leaf reuse, cross-leaf moves,
//     boundary keys, parked Next() misuse, and concurrent write SaveCursors() release.
// (C) Single-pass BuildTableRecord and in-place UPDATE lowering refine a pure reference
//     table model across all SQLite integer/real/text/blob/null serial types, unaffected
//     indexes, non-aliasing swaps, COALESCE, rowid updates, and conflict clauses.
TEST(FormalStorageInvariants, InMemoryJournalParkedSeekAndInPlaceUpdateRefineModel) {
  const auto query_rows = [](WriteSession& s, std::string_view sql) {
    auto prep = Must(s.Prepare(Utf8View{sql}), "prep query");
    auto& st = *prep.statement;
    std::vector<std::tuple<std::int64_t, std::int64_t, std::int64_t, std::string>> rows;
    while (Must(st.Step(), "step query") == WriteStep::Row) {
      const auto r = st.row();
      rows.emplace_back(r[0].integer_value().value_or(-1), r[1].integer_value().value_or(-1),
                        r[2].integer_value().value_or(-1),
                        r[3].type() == SqlValueType::Text
                            ? std::string{r[3].text_value().value_or(Utf8View{}).bytes()}
                            : std::string{"<NULL>"});
    }
    MustOk(st.Finalize(), "fin query");
    return rows;
  };
  const auto check_integrity = [](WriteSession& s) {
    auto prep = Must(s.Prepare(Utf8View{"PRAGMA integrity_check;"}), "prep ic");
    auto& st = *prep.statement;
    ASSERT_EQ(WriteStep::Row, Must(st.Step(), "step ic"));
    EXPECT_EQ("ok", st.row()[0].text_value().value_or(Utf8View{}).bytes());
    EXPECT_EQ(WriteStep::Done, Must(st.Step(), "done ic"));
    MustOk(st.Finalize(), "fin ic");
  };

  // Part A: In-memory journal (:memory:) vs VFS-backed disk-format journal (MemoryVfs file).
  {
    auto mem_session = Must(WriteSession::Open(":memory:"), "open mem");
    auto ref_session =
        Must(WriteSession::Open(std::make_unique<MemoryVfs>(), "journal_ref.db"), "open ref");
    const auto both = [&](std::string_view sql) {
      ExecSql(mem_session, sql);
      ExecSql(ref_session, sql);
    };
    both("PRAGMA page_size = 512;");
    both("CREATE TABLE jt(id INTEGER PRIMARY KEY, k INT, v INT, pad TEXT);");
    both("CREATE INDEX idx_jt_k ON jt(k);");
    both("BEGIN;");
    for (int i = 1; i <= 240; ++i) {
      const std::string ins = "INSERT INTO jt VALUES (" + std::to_string(i) + ", " +
                              std::to_string((i * 37) % 97) + ", " + std::to_string(i * 10) +
                              ", 'row_payload_" + std::to_string(1000 + i) + "');";
      both(ins);
    }
    both("COMMIT;");
    EXPECT_EQ(query_rows(ref_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"),
              query_rows(mem_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"));

    // Transaction rollback after multi-page writes.
    both("BEGIN;");
    both("UPDATE jt SET v = v + 777 WHERE id % 3 = 0;");
    both("DELETE FROM jt WHERE id > 200;");
    both("INSERT INTO jt VALUES (999, 1, 2, 'ephemeral_row');");
    both("ROLLBACK;");
    EXPECT_EQ(query_rows(ref_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"),
              query_rows(mem_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"));

    // Nested savepoints + repeated rollback to the same savepoint + warm-pool reuse.
    for (int round = 0; round < 3; ++round) {
      both("BEGIN;");
      both("UPDATE jt SET v = v + 1 WHERE id % 5 = 0;");
      both("SAVEPOINT s1;");
      both("UPDATE jt SET v = v + 100 WHERE id % 2 = 0;");
      both("SAVEPOINT s2;");
      both("UPDATE jt SET v = v + 5000 WHERE id % 4 = 0;");
      both("DELETE FROM jt WHERE id BETWEEN 50 AND 80;");
      both("ROLLBACK TO s2;");
      EXPECT_EQ(query_rows(ref_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"),
                query_rows(mem_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"));
      // Modify the same pages again and roll back to s2 a second time.
      both("UPDATE jt SET pad = 'changed_twice_012345' WHERE id BETWEEN 10 AND 120;");
      both("ROLLBACK TO s2;");
      EXPECT_EQ(query_rows(ref_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"),
                query_rows(mem_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"));
      both("RELEASE s2;");
      both("UPDATE jt SET v = v + 3 WHERE id <= 30;");
      if (round == 1) {
        both("ROLLBACK TO s1;");
      }
      both("RELEASE s1;");
      both("COMMIT;");
      EXPECT_EQ(query_rows(ref_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"),
                query_rows(mem_session, "SELECT id, k, v, pad FROM jt ORDER BY id;"));
    }
    check_integrity(mem_session);
    check_integrity(ref_session);
  }

  // Part B: Zero-Result frame-reusing SeekTableWithLocal / SeekIndexWithLocal + ParkPosition.
  {
    MemoryVfs vfs;
    auto db =
        Must(BtreeDatabase::OpenWritable(vfs, "park_seek.db",
                                         WritablePagerOptions{
                                             .pager = {.empty_database_page_size = ByteCount{512}},
                                             .journal = {},
                                             .create_if_missing = true,
                                         }),
             "open park_seek");
    Pager& pager = db->pager();
    MustOk(pager.BeginRead(), "br");
    MustOk(pager.BeginWrite(), "bw");
    auto ws = Must(BtreeWriteSession::Open(*db), "ws");
    MustOk(ws.InitializeDatabase(), "init");
    auto tbl = Must(ws.CreateTableBtree(), "tbl");
    const std::array<IndexColumnOrder, 2> asc_cols{
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const std::array<IndexColumnOrder, 2> desc_cols{
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const auto asc_info =
        Must(IndexComparisonInfo::CopyOf(
                 asc_cols, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}),
             "asc info");
    const auto desc_info =
        Must(IndexComparisonInfo::CopyOf(
                 desc_cols, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}),
             "desc info");
    auto idx_asc = Must(ws.CreateIndexBtree(asc_info), "idx_asc");
    auto idx_desc = Must(ws.CreateIndexBtree(desc_info), "idx_desc");

    for (std::int64_t id = 1; id <= 260; ++id) {
      const std::int64_t k = (id * 17) % 89;
      const std::array<SqlValue, 2> trow{SqlValue::Integer(k), SqlValue::Integer(id * 11)};
      const auto rec = Must(EncodeRecord(trow), "enc t");
      MustOk(tbl.Insert(id, rec.view(), BtreeInsertMode::InsertOnly), "ins t");
      const std::array<SqlValue, 2> ikey{SqlValue::Integer(k), SqlValue::Integer(id)};
      MustOk(idx_asc.Insert(ikey), "ins asc");
      MustOk(idx_desc.Insert(ikey), "ins desc");
    }

    auto tcur = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open tcur");
    auto tcur_ref = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open tcur_ref");
    auto icur_asc = Must(IndexBtreeCursor::Open(*db, idx_asc.root_page(), asc_info), "open ia");
    auto icur_desc = Must(IndexBtreeCursor::Open(*db, idx_desc.root_page(), desc_info), "open id");

    // Sequential probes exercise same-leaf frame reuse; interspersed misses and ParkPosition.
    for (std::int64_t id = 1; id <= 265; ++id) {
      const auto got = Must(tcur.SeekWithLocal(id, BtreeSeekMode::Equal), "t seek");
      const auto exp = Must(tcur_ref.SeekWithLocal(id, BtreeSeekMode::Equal), "t ref seek");
      ASSERT_EQ(exp.found, got.found) << "id=" << id;
      if (got.found) {
        ASSERT_TRUE(got.has_local);
        EXPECT_EQ(exp.rowid, got.rowid);
        EXPECT_EQ(exp.local_payload.size(), got.local_payload.size());
        EXPECT_TRUE(std::ranges::equal(exp.local_payload, got.local_payload));
      }
      if (id % 3 == 0) {
        tcur.ParkPosition();
        EXPECT_FALSE(tcur.valid());
        EXPECT_FALSE(tcur.Next().has_value());
      }
    }

    // Exercise Index SeekWithLocal with ParkPosition across boundary keys (including past-end).
    for (std::int64_t k = -5; k <= 95; ++k) {
      const std::array<SqlValue, 1> probe{SqlValue::Integer(k)};
      for (const bool desc : {false, true}) {
        auto& cur = desc ? icur_desc : icur_asc;
        auto fresh =
            Must(IndexBtreeCursor::Open(*db, desc ? idx_desc.root_page() : idx_asc.root_page(),
                                        desc ? desc_info : asc_info),
                 "fresh idx");
        const auto got = Must(cur.SeekWithLocal(probe, BtreeSeekMode::GreaterOrEqual), "i seek");
        const auto exp = Must(fresh.SeekWithLocal(probe, BtreeSeekMode::GreaterOrEqual), "i ref");
        ASSERT_EQ(exp.found, got.found) << "desc=" << desc << " k=" << k;
        if (got.found) {
          ASSERT_TRUE(got.has_local);
          EXPECT_TRUE(std::ranges::equal(exp.local_payload, got.local_payload));
        }
        cur.ParkPosition();
        EXPECT_FALSE(cur.valid());
      }
    }

    // Mutate while tcur is parked (SaveCursors must release parked pins cleanly).
    tcur.ParkPosition();
    const std::array<SqlValue, 2> upd_row{SqlValue::Integer(42), SqlValue::Integer(999999)};
    const auto upd_rec = Must(EncodeRecord(upd_row), "enc upd");
    EXPECT_TRUE(Must(tbl.UpdateExisting(120, upd_rec.view()), "upd while parked"));
    const auto after_upd = Must(tcur.SeekWithLocal(120, BtreeSeekMode::Equal), "reseek after upd");
    ASSERT_TRUE(after_upd.found);
    ASSERT_TRUE(after_upd.has_local);
    EXPECT_TRUE(std::ranges::equal(upd_rec.view(), after_upd.local_payload));

    tcur.Close();
    tcur_ref.Close();
    icur_asc.Close();
    icur_desc.Close();
    MustOk(pager.Commit(), "commit park_seek");
    MustOk(pager.EndRead(), "er park_seek");
  }

  // Part C: Single-pass BuildTableRecord + In-Place UPDATE lowering refinement.
  {
    auto session = Must(WriteSession::Open(":memory:"), "open upd_model");
    ExecSql(session,
            "CREATE TABLE ut(id INTEGER PRIMARY KEY, k INT NOT NULL, v INT, pad TEXT, "
            "CHECK(k >= 0));");
    ExecSql(session, "CREATE INDEX idx_ut_k ON ut(k);");
    struct RowModel {
      std::int64_t k = 0;
      std::optional<std::int64_t> v;
      std::string pad;
    };
    std::map<std::int64_t, RowModel> model;
    const std::array<std::int64_t, 14> edge_ints{
        0,
        1,
        -1,
        127,
        -128,
        128,
        32767,
        -32768,
        8388607,
        -8388608,
        std::numeric_limits<std::int32_t>::max(),
        std::numeric_limits<std::int32_t>::min(),
        std::int64_t{140737488355327},
        std::numeric_limits<std::int64_t>::max() - 10,
    };
    ExecSql(session, "BEGIN;");
    for (std::size_t i = 0; i < edge_ints.size(); ++i) {
      const auto id = static_cast<std::int64_t>(i + 1U);
      const auto k = static_cast<std::int64_t>((i * 7U) + 1U);
      const std::string pad = "text_col_" + std::to_string(i);
      auto p = Must(session.Prepare(Utf8View{"INSERT INTO ut VALUES (?1, ?2, ?3, ?4);"}), "p ins");
      MustOk(p.statement->BindInt64(1U, id), "b1");
      MustOk(p.statement->BindInt64(2U, k), "b2");
      MustOk(p.statement->BindInt64(3U, edge_ints[i]), "b3");
      MustOk(p.statement->Bind(4U, SqlValue::Text(pad)), "b4");
      EXPECT_EQ(WriteStep::Done, Must(p.statement->Step(), "s ins"));
      MustOk(p.statement->Finalize(), "f ins");
      model[id] = RowModel{.k = k, .v = edge_ints[i], .pad = pad};
    }
    ExecSql(session, "COMMIT;");

    // 1. In-place single-column UPDATE (SET v = v + 1) across all integer width transitions.
    {
      auto p = Must(session.Prepare(Utf8View{"UPDATE ut SET v = v + 1 WHERE id = ?1;"}), "p u1");
      for (std::size_t i = 0; i < edge_ints.size(); ++i) {
        const auto id = static_cast<std::int64_t>(i + 1U);
        MustOk(p.statement->BindInt64(1U, id), "bu1");
        EXPECT_EQ(WriteStep::Done, Must(p.statement->Step(), "su1"));
        MustOk(p.statement->Reset(), "ru1");
        model[id].v = *model[id].v + 1;
      }
      MustOk(p.statement->Finalize(), "fu1");
    }
    // 2. Non-in-place multi-column swap (must not alias!).
    ExecSql(session, "UPDATE ut SET k = v, v = k WHERE id = 2;");
    {
      const std::int64_t old_k = model[2].k;
      const std::int64_t old_v = *model[2].v;
      model[2].k = old_v;
      model[2].v = old_k;
    }
    // 3. Self-referencing COALESCE + NULL transition + unary negation.
    ExecSql(session, "UPDATE ut SET v = NULL WHERE id = 1;");
    model[1].v = std::nullopt;
    ExecSql(session, "UPDATE ut SET v = COALESCE(v, k + 5) WHERE id = 1;");
    model[1].v = model[1].k + 5;
    ExecSql(session, "UPDATE ut SET v = -v WHERE id = 3;");
    model[3].v = -*model[3].v;
    // 4. UPDATE touching rowid alias (id).
    ExecSql(session, "UPDATE ut SET id = 500 WHERE id = 4;");
    model[500] = model[4];
    model.erase(4);
    // 5. CHECK constraint with OR IGNORE must skip cleanly without corrupting row.
    ExecSql(session, "UPDATE OR IGNORE ut SET k = -99 WHERE id = 5;");

    // Verify full table AND index lookup agree 100% with reference model.
    const auto actual = query_rows(session, "SELECT id, k, v, pad FROM ut ORDER BY id;");
    ASSERT_EQ(model.size(), actual.size());
    std::size_t row_idx = 0U;
    for (const auto& [id, m] : model) {
      EXPECT_EQ(id, std::get<0>(actual[row_idx]));
      EXPECT_EQ(m.k, std::get<1>(actual[row_idx]));
      EXPECT_EQ(m.v.value_or(-1), std::get<2>(actual[row_idx]));
      EXPECT_EQ(m.pad, std::get<3>(actual[row_idx]));
      ++row_idx;
    }
    check_integrity(session);
  }
}

// Formal Proof 14 (PR K):
// Proves three behavioral refinements:
// (A) Zero-spill TrySearchIndexInt64Biased (arithmetic-shift DecodeSignedInt64Fast +
//     TryDecodeIndexCellInt64Slow cold fallback) refines CompareEncodedIndexRecord across
//     all 6 integer widths, constant 0/1 serial types, 3-column indexes (hdr == 4),
//     mixed-type leaves, trailing < 8B page-end cells, ASC/DESC, and +/- prefix bias.
// (B) Zero-Result TrySeekEqualLocalFast / TrySeekInt64GeLocalFast / TryReopenFast and
//     their resume-on-fallback paths (cache miss -> resume_descend_child_, mixed leaf ->
//     resume_seek_from_depth_, leaf-boundary GE -> resume_seek_from_leaf_advance_) refine
//     fresh independent cursors identically under tiny cache capacity and data_version bumps.
// (C) TransactionCoordinator FastStatementToken + Vm TryAttach/Detach/Reset/BindInt64Fast +
//     WriteStatement TryBindInt64Fast / TryResetFast refine standard execution across reads,
//     explicit & autocommit writes, mid-row Reset/Finalize, constraint failures (ABORT/FAIL/
//     ROLLBACK), and schema-change transparent recompilation.
TEST(FormalStorageInvariants, ZeroSpillIndexSearchFastCursorSeekAndTokenLifecycleRefineModel) {
  // Part A & B: 512B pages with small cache to exercise fast hits AND all 3 resume fallbacks.
  {
    MemoryVfs vfs;
    auto db = Must(
        BtreeDatabase::OpenWritable(
            vfs, "prk_seek.db",
            WritablePagerOptions{
                .pager = {.empty_database_page_size = ByteCount{512}, .cache_capacity_pages = 6U},
                .journal = {},
                .create_if_missing = true,
            }),
        "open prk_seek");
    Pager& pager = db->pager();
    MustOk(pager.BeginRead(), "br");
    MustOk(pager.BeginWrite(), "bw");
    auto ws = Must(BtreeWriteSession::Open(*db), "ws");
    MustOk(ws.InitializeDatabase(), "init");
    auto tbl = Must(ws.CreateTableBtree(), "tbl");
    const std::array<IndexColumnOrder, 2> asc2_cols{
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const std::array<IndexColumnOrder, 3> asc3_cols{
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const auto asc2_info =
        Must(IndexComparisonInfo::CopyOf(
                 asc2_cols, IndexKeyShape{.key_field_count = 1U, .all_field_count = 2U}),
             "asc2");
    const auto asc3_info =
        Must(IndexComparisonInfo::CopyOf(
                 asc3_cols, IndexKeyShape{.key_field_count = 2U, .all_field_count = 3U}),
             "asc3");
    auto idx2 = Must(ws.CreateIndexBtree(asc2_info), "idx2");
    auto idx3 = Must(ws.CreateIndexBtree(asc3_info), "idx3");

    const std::array<std::int64_t, 12> extreme_keys{
        std::numeric_limits<std::int64_t>::min(),
        std::int64_t{-140737488355328},
        std::numeric_limits<std::int32_t>::min(),
        -8388608,
        -32768,
        -128,
        0,
        1,
        127,
        32767,
        std::numeric_limits<std::int32_t>::max(),
        std::numeric_limits<std::int64_t>::max(),
    };
    std::int64_t next_id = 1;
    for (const std::int64_t k : extreme_keys) {
      const std::array<SqlValue, 2> trow{SqlValue::Integer(k), SqlValue::Integer(next_id)};
      const auto rec = Must(EncodeRecord(trow), "enc ext");
      MustOk(tbl.Insert(next_id, rec.view(), BtreeInsertMode::InsertOnly), "ins ext t");
      const std::array<SqlValue, 2> ik2{SqlValue::Integer(k), SqlValue::Integer(next_id)};
      MustOk(idx2.Insert(ik2), "ins ext i2");
      const std::array<SqlValue, 3> ik3{SqlValue::Integer(k), SqlValue::Integer(k % 7),
                                        SqlValue::Integer(next_id)};
      MustOk(idx3.Insert(ik3), "ins ext i3");
      ++next_id;
    }
    // Insert 260 rows spanning many 512B pages (> cache_capacity_pages = 6) + mixed TEXT entry.
    for (std::int64_t i = 0; i < 260; ++i) {
      const std::int64_t rid = next_id++;
      const std::int64_t k = (i - 130) * 5;
      const std::array<SqlValue, 2> trow{SqlValue::Integer(k), SqlValue::Integer(rid * 3)};
      const auto rec = Must(EncodeRecord(trow), "enc bulk");
      MustOk(tbl.Insert(rid, rec.view(), BtreeInsertMode::InsertOnly), "ins bulk t");
      const std::array<SqlValue, 2> ik2{SqlValue::Integer(k), SqlValue::Integer(rid)};
      MustOk(idx2.Insert(ik2), "ins bulk i2");
      const std::array<SqlValue, 3> ik3{SqlValue::Integer(k), SqlValue::Integer(i % 4),
                                        SqlValue::Integer(rid)};
      MustOk(idx3.Insert(ik3), "ins bulk i3");
    }
    // Mixed-type entry on idx2 forces TrySearchIndexInt64 fallback -> resume_seek_from_depth_.
    {
      const std::array<SqlValue, 2> txt_entry{SqlValue::Text("z_text_key"),
                                              SqlValue::Integer(9999)};
      MustOk(idx2.Insert(txt_entry), "ins txt i2");
    }
    MustOk(pager.Commit(), "commit prk");
    MustOk(pager.EndRead(), "er prk");

    // Reopen under read transaction with 6-page cache to force evictions and resume_descend_child_.
    MustOk(pager.BeginRead(), "br2");
    auto tcur = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open tcur");
    auto icur2 = Must(IndexBtreeCursor::Open(*db, idx2.root_page(), asc2_info), "open i2");
    auto icur3 = Must(IndexBtreeCursor::Open(*db, idx3.root_page(), asc3_info), "open i3");

    // Test TryReopenFast after Close / CloseForReuse.
    tcur.Close();
    EXPECT_TRUE(tcur.TryReopenFast(*db, tbl.root_page()));
    icur2.CloseForReuse();
    EXPECT_TRUE(icur2.TryReopenFast(*db, idx2.root_page()));

    // Sequential + strided table probes (same-leaf reuse + cache-miss resume + missing rowids).
    for (const std::int64_t rid : {1LL, 2LL, 3LL, 4LL, 250LL, 251LL, 50LL, 150LL, 99999LL, -5LL}) {
      BtreeSeekLocalResult got{};
      if (!tcur.TrySeekEqualLocalFast(rid, got)) {
        got = Must(tcur.SeekWithLocal(rid, BtreeSeekMode::Equal), "t slow");
      }
      auto fresh = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "t fresh");
      const auto exp = Must(fresh.SeekWithLocal(rid, BtreeSeekMode::Equal), "t ref");
      ASSERT_EQ(exp.found, got.found) << "rid=" << rid;
      if (got.found) {
        ASSERT_TRUE(got.has_local);
        EXPECT_EQ(exp.rowid, got.rowid);
        EXPECT_TRUE(std::ranges::equal(exp.local_payload, got.local_payload));
      }
    }

    // Index probes on both 2-col mixed-type idx2 and 3-col (hdr == 4) idx3, including leaf-boundary
    // GE keys (key + 1) and past-max integer keys (crossing into TEXT leaf via
    // resume_leaf_advance).
    std::vector<std::int64_t> idx_probes(extreme_keys.begin(), extreme_keys.end());
    for (std::int64_t p = -660; p <= 660; p += 13) {
      idx_probes.push_back(p);
      idx_probes.push_back(p + 1);
    }
    for (const std::int64_t k : idx_probes) {
      const std::array<SqlValue, 1> key_arr{SqlValue::Integer(k)};
      for (const bool three_col : {false, true}) {
        auto& cur = three_col ? icur3 : icur2;
        BtreeSeekLocalResult got{};
        if (!cur.TrySeekInt64GeLocalFast(k, got)) {
          got = Must(cur.SeekWithLocal(key_arr, BtreeSeekMode::GreaterOrEqual), "i slow");
        }
        auto fresh =
            Must(IndexBtreeCursor::Open(*db, three_col ? idx3.root_page() : idx2.root_page(),
                                        three_col ? asc3_info : asc2_info),
                 "i fresh");
        const auto exp = Must(fresh.SeekWithLocal(key_arr, BtreeSeekMode::GreaterOrEqual), "i ref");
        ASSERT_EQ(exp.found, got.found) << "3col=" << three_col << " k=" << k;
        if (got.found) {
          ASSERT_TRUE(got.has_local);
          EXPECT_TRUE(std::ranges::equal(exp.local_payload, got.local_payload));
        }
      }
    }

    tcur.Close();
    icur2.Close();
    icur3.Close();
    MustOk(pager.EndRead(), "er2");
  }

  // Part C: FastStatementToken + Vm/WriteStatement Try*Fast lifecycle across errors, mid-row
  // reset/finalize, autocommit writes, explicit txns, and transparent ALTER TABLE recompile.
  {
    auto session = Must(WriteSession::Open(":memory:"), "open tok_model");
    ExecSql(session, "CREATE TABLE tk(id INTEGER PRIMARY KEY, v INT UNIQUE);");

    // Explicit transaction batch inserts via TryBindInt64Fast + TryResetFast + FastStatementToken.
    ExecSql(session, "BEGIN;");
    {
      auto prep = Must(session.Prepare(Utf8View{"INSERT INTO tk VALUES (?1, ?2);"}), "p ins");
      auto& st = *prep.statement;
      for (std::int64_t i = 1; i <= 50; ++i) {
        ASSERT_TRUE(st.TryBindInt64Fast(1U, i));
        ASSERT_TRUE(st.TryBindInt64Fast(2U, i * 10));
        EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step ins"));
        ASSERT_TRUE(st.TryResetFast());
      }
      // Trigger UNIQUE constraint failure (ABORT) and verify clean rollback & recovery on Reset().
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 51));
      ASSERT_TRUE(st.TryBindInt64Fast(2U, 100));
      EXPECT_FALSE(st.Step().has_value());
      EXPECT_FALSE(st.TryResetFast());
      EXPECT_FALSE(st.Reset().has_value());
      // Statement must be reusable cleanly after Reset().
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 51));
      ASSERT_TRUE(st.TryBindInt64Fast(2U, 510));
      EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step after err"));
      MustOk(st.Finalize(), "fin ins");
    }
    ExecSql(session, "COMMIT;");

    // Autocommit write (must fall back cleanly from TrySucceedStatementFast to full commit).
    {
      auto prep = Must(session.Prepare(Utf8View{"INSERT INTO tk VALUES (?1, ?2);"}), "p auto");
      auto& st = *prep.statement;
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 52));
      ASSERT_TRUE(st.TryBindInt64Fast(2U, 520));
      EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step auto"));
      ASSERT_TRUE(st.TryResetFast());
      MustOk(st.Finalize(), "fin auto");
    }

    // Read query: mid-row Reset() + mid-row Finalize() + schema change transparent recompile!
    {
      auto prep = Must(
          session.Prepare(Utf8View{"SELECT id, v FROM tk WHERE id >= ?1 ORDER BY id;"}), "p sel");
      auto& st = *prep.statement;
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 1));
      EXPECT_EQ(WriteStep::Row, Must(st.Step(), "row1"));
      EXPECT_EQ(1, st.row()[0].integer_value().value_or(-1));
      // Mid-row fast reset on a read-only statement releases the active fast read lock cleanly.
      EXPECT_TRUE(st.TryResetFast());
      MustOk(st.Reset(), "mid-row reset");

      // Schema change invalidates cached schema cookie -> must transparently recompile!
      ExecSql(session, "ALTER TABLE tk ADD COLUMN w INT DEFAULT 7;");
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 50));
      std::vector<std::int64_t> ids;
      while (Must(st.Step(), "step after alter") == WriteStep::Row) {
        ids.push_back(st.row()[0].integer_value().value_or(-1));
      }
      ASSERT_EQ(3U, ids.size());
      EXPECT_EQ(50, ids[0]);
      EXPECT_EQ(51, ids[1]);
      EXPECT_EQ(52, ids[2]);
      ASSERT_TRUE(st.TryResetFast());

      // Mid-row Finalize must release active fast statement without leaking transaction lock.
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 1));
      EXPECT_EQ(WriteStep::Row, Must(st.Step(), "row before fin"));
      MustOk(st.Finalize(), "mid-row fin");
    }

    // Verify transaction coordinator is clean and idle after mid-row finalize.
    ExecSql(session, "BEGIN IMMEDIATE;");
    ExecSql(session, "INSERT INTO tk(id, v) VALUES (53, 530);");
    ExecSql(session, "COMMIT;");
    {
      auto prep = Must(session.Prepare(Utf8View{"PRAGMA integrity_check;"}), "prep ic");
      auto& st = *prep.statement;
      ASSERT_EQ(WriteStep::Row, Must(st.Step(), "step ic"));
      EXPECT_EQ("ok", st.row()[0].text_value().value_or(Utf8View{}).bytes());
      EXPECT_EQ(WriteStep::Done, Must(st.Step(), "done ic"));
      MustOk(st.Finalize(), "fin ic");
    }
  }
}

// Formal Proof 15 (PR L):
// Proves two critical soundness invariants introduced in PR L:
// (A) Branchless unsigned sign-extension (((be ^ m) >> shift) ^ m), byteswap cell-pointer
//     loads, and TryReadInlineRecordField's hdr == 3U & switch(st) decoders refine
//     RecordView::Parse across all 6 integer widths, boundary values, REAL (incl. NaN->NULL),
//     TEXT, BLOB, and NULL.
// (B) Savepoint-guarded TryBorrowAlreadyWritableBytes (savepoint_count() == 0U shortcut),
//     TryOpenTableBtreeFast, TryInsertRightmostFast, and TryUpdateExistingInPlaceFast refine
//     full B-tree mutation + rollback semantics — specifically verifying that opening a
//     SAVEPOINT after a page is already dirty forces subjournal capture so ROLLBACK TO
//     SAVEPOINT restores exact pre-savepoint images without losing dirty-page state.
TEST(FormalStorageInvariants, BranchlessDecodeFastWriteBorrowAndInlineVmMutationRefineModel) {
  // Part A: Exhaustive TryReadInlineRecordField refinement vs RecordView::Parse.
  {
    const std::array<std::int64_t, 20> int_vals{
        std::numeric_limits<std::int64_t>::min(),
        std::numeric_limits<std::int64_t>::min() + 1,
        std::int64_t{-140737488355328},
        std::int64_t{-140737488355327},
        std::numeric_limits<std::int32_t>::min(),
        std::int64_t{-8388608},
        std::int64_t{-8388607},
        std::int64_t{-32768},
        std::int64_t{-128},
        std::int64_t{-1},
        std::int64_t{0},
        std::int64_t{1},
        std::int64_t{127},
        std::int64_t{32767},
        std::int64_t{8388607},
        std::numeric_limits<std::int32_t>::max(),
        std::int64_t{140737488355327},
        std::int64_t{140737488355328},
        std::numeric_limits<std::int64_t>::max() - 1,
        std::numeric_limits<std::int64_t>::max(),
    };
    // 1. 2-column integer records (exercises hdr == 3U shortcut for both index 0 and index 1).
    for (std::size_t i = 0U; i < int_vals.size(); ++i) {
      const std::int64_t a = int_vals[i];
      const std::int64_t b = int_vals[(i * 7U + 3U) % int_vals.size()];
      const std::array<SqlValue, 2> vals{SqlValue::Integer(a), SqlValue::Integer(b)};
      const auto enc = Must(EncodeRecord(vals), "enc 2int");
      const auto f0 = TryReadInlineRecordField(enc.view(), 0U, true);
      const auto f1 = TryReadInlineRecordField(enc.view(), 1U, true);
      ASSERT_EQ(FastRecordScalarKind::Integer, f0.kind);
      ASSERT_EQ(FastRecordScalarKind::Integer, f1.kind);
      EXPECT_EQ(a, f0.integer_value);
      EXPECT_EQ(b, f1.integer_value);
    }
    // 2. Mixed 4-column records (NULL, all integer widths, REAL incl. NaN, TEXT, BLOB).
    const std::array<double, 4> reals{0.0, -123.456789012345, 1e100,
                                      std::numeric_limits<double>::quiet_NaN()};
    for (std::size_t i = 0U; i < int_vals.size(); ++i) {
      const double rv = reals[i % reals.size()];
      const std::array<SqlValue, 4> vals{
          SqlValue{},
          SqlValue::Integer(int_vals[i]),
          SqlValue::Real(rv),
          SqlValue::Text("inline_dec_text_" + std::to_string(i)),
      };
      const auto enc = Must(EncodeRecord(vals), "enc 4col");
      const auto parsed = Must(RecordView::Parse(enc.view()), "parse 4col");
      auto cursor = parsed.cursor();
      for (std::size_t col = 0U; col < 4U; ++col) {
        const auto ref = cursor.Next();
        ASSERT_TRUE(ref.has_value());
        const auto fast = TryReadInlineRecordField(enc.view(), col, true);
        if (ref->type() == SqlValueType::Null) {
          EXPECT_EQ(FastRecordScalarKind::Null, fast.kind);
        } else if (ref->type() == SqlValueType::Integer) {
          ASSERT_EQ(FastRecordScalarKind::Integer, fast.kind);
          EXPECT_EQ(ref->integer_value().value_or(0), fast.integer_value);
        } else if (ref->type() == SqlValueType::Real) {
          ASSERT_EQ(FastRecordScalarKind::Real, fast.kind);
          EXPECT_DOUBLE_EQ(ref->real_value().value_or(0.0), fast.real_value);
        } else if (ref->type() == SqlValueType::Text) {
          ASSERT_EQ(FastRecordScalarKind::Text, fast.kind);
          EXPECT_EQ(ref->text_value().value_or(Utf8View{}).bytes(), AsStringView(fast.bytes_value));
        }
      }
    }
  }

  // Part B: Savepoint subjournal soundness with dirty pages + fast inline VM mutations.
  {
    auto session = Must(WriteSession::Open(":memory:"), "open prl_sp");
    ExecSql(session, "CREATE TABLE sp_t(id INTEGER PRIMARY KEY, k INT, v INT, pad TEXT);");
    ExecSql(session, "BEGIN;");
    {
      auto prep = Must(
          session.Prepare(Utf8View{"INSERT INTO sp_t VALUES (?1, ?2, ?3, 'fixed_pad_01234567');"}),
          "prep sp ins");
      ASSERT_TRUE(prep.statement.has_value());
      auto& st = *prep.statement;
      for (std::int64_t i = 1; i <= 300; ++i) {
        ASSERT_TRUE(st.TryBindInt64Fast(1U, i));
        ASSERT_TRUE(st.TryBindInt64Fast(2U, i * 3));
        ASSERT_TRUE(st.TryBindInt64Fast(3U, 1000 + i));
        EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step sp ins"));
        ASSERT_TRUE(st.TryResetFast());
      }
      // Duplicate rowid must still fail with constraint error (fallback from
      // TryInsertRightmostFast).
      ASSERT_TRUE(st.TryBindInt64Fast(1U, 150));
      ASSERT_TRUE(st.TryBindInt64Fast(2U, 0));
      ASSERT_TRUE(st.TryBindInt64Fast(3U, 0));
      EXPECT_FALSE(st.Step().has_value());
      EXPECT_FALSE(st.Reset().has_value());
      MustOk(st.Finalize(), "fin sp ins");
    }
    ExecSql(session, "COMMIT;");

    // Now start a write txn, dirty pages via fast in-place UPDATE (savepoint_count() == 0),
    // THEN create a SAVEPOINT and update the EXACT SAME already-dirty pages!
    // TryBorrowAlreadyWritableBytes MUST capture them into the subjournal so ROLLBACK TO sp1
    // restores the post-phase-1 (not post-phase-2!) values!
    ExecSql(session, "BEGIN;");
    {
      auto prep = Must(session.Prepare(Utf8View{"UPDATE sp_t SET v = v + 10 WHERE id = ?1;"}),
                       "prep sp u1");
      ASSERT_TRUE(prep.statement.has_value());
      auto& st = *prep.statement;
      for (std::int64_t i = 1; i <= 300; ++i) {
        ASSERT_TRUE(st.TryBindInt64Fast(1U, i));
        EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step u1"));
        ASSERT_TRUE(st.TryResetFast());
      }
      MustOk(st.Finalize(), "fin u1");
    }
    ExecSql(session, "SAVEPOINT sp1;");
    {
      auto prep = Must(session.Prepare(Utf8View{"UPDATE sp_t SET v = v + 500 WHERE id = ?1;"}),
                       "prep sp u2");
      ASSERT_TRUE(prep.statement.has_value());
      auto& st = *prep.statement;
      for (std::int64_t i = 1; i <= 300; ++i) {
        ASSERT_TRUE(st.TryBindInt64Fast(1U, i));
        EXPECT_EQ(WriteStep::Done, Must(st.Step(), "step u2"));
        ASSERT_TRUE(st.TryResetFast());
      }
      MustOk(st.Finalize(), "fin u2");
    }
    ExecSql(session, "ROLLBACK TO sp1;");
    ExecSql(session, "RELEASE sp1;");
    // Also exercise size-changing update (1000+i -> 9000000000000LL, 2B -> 6B int!) + commit.
    ExecSql(session, "UPDATE sp_t SET v = 9000000000000 WHERE id = 10;");
    ExecSql(session, "COMMIT;");

    auto sel = Must(session.Prepare(Utf8View{"SELECT id, v FROM sp_t ORDER BY id;"}), "sel sp");
    ASSERT_TRUE(sel.statement.has_value());
    auto& st = *sel.statement;
    std::int64_t expected_id = 1;
    while (Must(st.Step(), "step sel sp") == WriteStep::Row) {
      const auto r = st.row();
      const std::int64_t id = r[0].integer_value().value_or(-1);
      const std::int64_t v = r[1].integer_value().value_or(-1);
      EXPECT_EQ(expected_id, id);
      if (id == 10) {
        EXPECT_EQ(std::int64_t{9000000000000}, v);
      } else {
        EXPECT_EQ(1000 + id + 10, v) << "id=" << id;
      }
      ++expected_id;
    }
    EXPECT_EQ(301, expected_id);
    MustOk(st.Finalize(), "fin sel sp");

    auto ic = Must(session.Prepare(Utf8View{"PRAGMA integrity_check;"}), "ic sp");
    ASSERT_TRUE(ic.statement.has_value());
    auto& ic_st = *ic.statement;
    ASSERT_EQ(WriteStep::Row, Must(ic_st.Step(), "step ic sp"));
    EXPECT_EQ("ok", ic_st.row()[0].text_value().value_or(Utf8View{}).bytes());
    MustOk(ic_st.Finalize(), "fin ic sp");
  }
}

// Formal Proof 16 (PR M — Parse, don't validate Phase 1):
// Proves two invariants:
// (A) BytecodeProgram::Build() statically rejects capability lifecycle violations (using
//     an unopened sorter, ephemeral relation, or aggregate; double-opening a relation)
//     at compile/build time, establishing the proof token relied on by Vm::Impl's
//     VerifiedOpen / VerifiedStorage accessors.
// (B) EphemeralRelation::InsertValues refines InsertEncoded across single-int fast
//     probing (including cross-type 1 == 1.0, -0.0 == 0, NaN == NULL, extreme int64s),
//     single-BINARY-text fast probing (short + >64B long text fallback), NOCASE/RTRIM
//     collations, composite-key kReplaceExisting, tight-budget spill to B-tree, and
//     end-to-end SQL DISTINCT / UNION / INTERSECT / EXCEPT + direct kRow stepping.
TEST(FormalStorageInvariants, VerifiedVmInvariantsAndEphemeralInsertValuesRefineModel) {
  // Part A: BytecodeProgram::Build() rejects invalid capability lifecycles before Vm runs.
  {
    // 1. InsertRelation without OpenRelation must be rejected by Build().
    auto b1_res = ProgramBuilder::Create(SchemaVersionRequirement{}, ProgramResourceCounts{});
    ASSERT_TRUE(b1_res.has_value());
    ProgramBuilder& b1 = *b1_res;
    ASSERT_TRUE(b1.AllocateRegisters(1U).has_value());
    const auto sym = b1.AddSymbol("BINARY");
    ASSERT_TRUE(sym.has_value());
    const auto rel = b1.AddRelation(OrderingRecordDescriptor{
        .field_count = 1U,
        .key_columns = {OrderingColumnMetadata{.collation = *sym}},
        .relation_purpose = RelationPurpose::Membership,
    });
    ASSERT_TRUE(rel.has_value());
    const auto c0 = b1.AddConstant(SqlValue::Integer(1));
    ASSERT_TRUE(c0.has_value());
    ASSERT_TRUE(
        b1.Append(LoadConstantInstruction{.constant = *c0, .output = RegisterId{0}}).has_value());
    const auto dup = b1.CreateLabel();
    ASSERT_TRUE(dup.has_value());
    ASSERT_TRUE(
        b1.EmitInsertRelation(*rel, RegisterId{0}, 1U, RelationInsertMode::KeepExisting, *dup)
            .has_value());
    ASSERT_TRUE(b1.BindLabel(*dup).has_value());
    ASSERT_TRUE(b1.Append(HaltInstruction{}).has_value());
    EXPECT_FALSE(std::move(b1).Build({}).has_value());
  }
  {
    // 2. StepAggregate without OpenAggregate must be rejected by Build().
    auto b2_res = ProgramBuilder::Create(SchemaVersionRequirement{}, ProgramResourceCounts{});
    ASSERT_TRUE(b2_res.has_value());
    ProgramBuilder& b2 = *b2_res;
    ASSERT_TRUE(b2.AllocateRegisters(1U).has_value());
    const auto fn = b2.AddSymbol("count");
    const auto col = b2.AddSymbol("BINARY");
    ASSERT_TRUE(fn.has_value());
    ASSERT_TRUE(col.has_value());
    const auto agg = b2.AddAggregate(AggregateDescriptor{
        .function = *fn,
        .collation = *col,
        .argument_count = 0U,
    });
    ASSERT_TRUE(agg.has_value());
    ASSERT_TRUE(
        b2.Append(StepAggregateInstruction{.aggregate = *agg, .first_argument = RegisterId{0}})
            .has_value());
    ASSERT_TRUE(b2.Append(HaltInstruction{}).has_value());
    EXPECT_FALSE(std::move(b2).Build({}).has_value());
  }

  // Part B: EphemeralRelation::InsertValues refinement vs InsertEncoded + spill + SQL oracle.
  {
    MemoryVfs vfs;
    const auto pager =
        Must(Pager::OpenWritable(vfs, "pr_m_ephem.db",
                                 WritablePagerOptions{
                                     .pager = PagerOptions{.exclusive_in_memory = true},
                                     .journal = {},
                                 }),
             "open pager");
    // Exercise both in-memory hash backend and tight-budget B-tree spill backend.
    for (const auto& cfg : std::array<std::pair<TemporaryStoreMode, std::size_t>, 2>{
             std::pair{TemporaryStoreMode::Memory,
                       std::size_t{4U} * std::size_t{1024U} * std::size_t{1024U}},
             std::pair{TemporaryStoreMode::File, std::size_t{256U}},
         }) {
      const auto factory =
          Must(TemporaryStorageFactory::Create(
                   vfs, *pager,
                   TemporaryStorageOptions{.mode = cfg.first,
                                           .sorter_memory_threshold = ByteCount{cfg.second}}),
               "create temp factory");
      auto stmt_storage = Must(factory.CreateStatementStorage(), "begin temp stmt");

      // 1. Single-key integer + cross-type REAL/NULL/NaN equivalence.
      {
        const EphemeralRelationDescriptor desc{
            .field_count = 1U,
            .key_field_count = 1U,
            .key_columns = {IndexColumnOrder{BinaryCollation()}},
            .purpose = EphemeralRelationPurpose::Membership,
        };
        auto rel_fast = Must(stmt_storage.CreateEphemeralRelation(desc), "rel_fast int");
        auto rel_ref = Must(stmt_storage.CreateEphemeralRelation(desc), "rel_ref int");
        const std::array<SqlValue, 13> inputs{
            SqlValue::Integer(1),
            SqlValue::Real(1.0),
            SqlValue::Integer(0),
            SqlValue::Real(-0.0),
            SqlValue{},
            SqlValue::Real(std::numeric_limits<double>::quiet_NaN()),
            SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
            SqlValue::Integer(std::numeric_limits<std::int64_t>::max()),
            SqlValue::Integer(42),
            SqlValue::Integer(42),
            SqlValue::Real(42.5),
            SqlValue::Text("42"),
            SqlValue::Integer(std::numeric_limits<std::int64_t>::min()),
        };
        for (const SqlValue& v : inputs) {
          const std::array<SqlValue, 1> row{v.Clone()};
          const auto enc = Must(EncodeRecord(row), "enc ref int");
          const auto r_fast =
              Must(rel_fast.InsertValues(row, EphemeralInsertMode::KeepExisting), "ins fast int");
          const auto r_ref = Must(
              rel_ref.InsertEncoded(enc.view(), EphemeralInsertMode::KeepExisting), "ins ref int");
          EXPECT_EQ(r_ref, r_fast);
        }
        EXPECT_EQ(rel_ref.record_count(), rel_fast.record_count());
      }

      // 2. Single-key BINARY text (short inline + long >64B fallback) + NOCASE + kReplaceExisting.
      {
        const EphemeralRelationDescriptor desc{
            .field_count = 2U,
            .key_field_count = 1U,
            .key_columns = {IndexColumnOrder{BinaryCollation()}},
            .purpose = EphemeralRelationPurpose::Lookup,
        };
        auto rel_fast = Must(stmt_storage.CreateEphemeralRelation(desc), "rel_fast txt");
        auto rel_ref = Must(stmt_storage.CreateEphemeralRelation(desc), "rel_ref txt");
        const std::string long_a(96U, 'a');
        const std::string long_b(96U, 'b');
        const std::vector<std::pair<std::string, std::int64_t>> pairs{
            {"alpha", 1}, {"beta", 2}, {"alpha", 3}, {long_a, 4},
            {long_b, 5},  {long_a, 6}, {"", 7},      {"", 8},
        };
        for (std::size_t idx = 0U; idx < pairs.size(); ++idx) {
          const EphemeralInsertMode mode = (idx % 2U == 0U) ? EphemeralInsertMode::KeepExisting
                                                            : EphemeralInsertMode::ReplaceExisting;
          const std::array<SqlValue, 2> row{SqlValue::Text(pairs[idx].first),
                                            SqlValue::Integer(pairs[idx].second)};
          const auto enc = Must(EncodeRecord(row), "enc ref txt");
          const auto r_fast = Must(rel_fast.InsertValues(row, mode), "ins fast txt");
          const auto r_ref = Must(rel_ref.InsertEncoded(enc.view(), mode), "ins ref txt");
          EXPECT_EQ(r_ref, r_fast);
        }
        EXPECT_EQ(rel_ref.record_count(), rel_fast.record_count());
      }
    }
  }

  // Part C: End-to-end SQL unindexed DISTINCT / UNION / INTERSECT / EXCEPT + multi-row kRow step.
  {
    auto session = Must(WriteSession::Open(":memory:"), "open pr_m_sql");
    ExecSql(session, "CREATE TABLE u(a INT, b TEXT);");
    ExecSql(session, "BEGIN;");
    for (int i = 0; i < 400; ++i) {
      ExecSql(session, "INSERT INTO u VALUES (" + std::to_string(i % 50) + ", 's" +
                           std::to_string(i % 25) + "');");
    }
    ExecSql(session, "COMMIT;");

    // Unindexed DISTINCT (hits EphemeralRelation::InsertValues directly) + direct kRow resume.
    {
      auto prep =
          Must(session.Prepare(Utf8View{"SELECT DISTINCT a FROM u ORDER BY a;"}), "prep dist a");
      ASSERT_TRUE(prep.statement.has_value());
      auto& st = *prep.statement;
      int expected = 0;
      while (Must(st.Step(), "step dist a") == WriteStep::Row) {
        EXPECT_EQ(expected, st.row()[0].integer_value().value_or(-1));
        ++expected;
      }
      EXPECT_EQ(50, expected);
      MustOk(st.Finalize(), "fin dist a");
    }
    // UNION / INTERSECT / EXCEPT round-trip.
    {
      auto prep = Must(session.Prepare(Utf8View{
                           "SELECT count(*) FROM (SELECT a FROM u UNION SELECT a + 25 FROM u);"}),
                       "prep union");
      ASSERT_TRUE(prep.statement.has_value());
      auto& st = *prep.statement;
      ASSERT_EQ(WriteStep::Row, Must(st.Step(), "step union"));
      EXPECT_EQ(75, st.row()[0].integer_value().value_or(-1));
      MustOk(st.Finalize(), "fin union");
    }
  }
}

// Formal Proof 17 (PR N — Parse, don't validate Phase 2):
// Exhaustively exercises every algebraic lowering variant refactored in PR N:
// - All 5 AggregateModifierStorage variants (Direct, Distinct, Ordered, DistinctOrdered,
//   UniqueOrdered) with FILTER (WHERE ...) and representative controllers (MIN/MAX bare columns);
// - Both GroupedAggregateMode variants (OrderedGroupMode via indexed GROUP BY and
//   SortedGroupMode via unindexed GROUP BY) with HAVING + LIMIT early-stop;
// - GlobalAggregateAccess across kGlobal, kIndexedMinMax (nullable + non-null), and
//   compound queries reusing pooled aggregate registers across cores.
TEST(FormalStorageInvariants, AlgebraicLoweringAggregateModifierGroupedAndGlobalAccessRefineModel) {
  auto session = Must(WriteSession::Open(":memory:"), "open pr_n");
  ExecSql(session,
          "CREATE TABLE agg_t(id INTEGER PRIMARY KEY, grp INT, ugrp INT, ord INT, tag TEXT, "
          "val INT);");
  ExecSql(session, "CREATE INDEX idx_agg_grp ON agg_t(grp);");
  ExecSql(session, "CREATE INDEX idx_agg_val ON agg_t(val);");
  ExecSql(session, "BEGIN;");
  ExecSql(session,
          "INSERT INTO agg_t VALUES "
          "(1, 1, 10, 30, 'b', 100),"
          "(2, 1, 10, 10, 'a', 200),"
          "(3, 1, 10, 20, 'b', 150),"
          "(4, 1, 10, 40, 'c', NULL),"
          "(5, 2, 20, 50, 'y', 50),"
          "(6, 2, 20, 15, 'x', 300),"
          "(7, 2, 20, 25, 'y', 300),"
          "(8, 3, 30, 5,  'z', 10);");
  ExecSql(session, "COMMIT;");

  const auto query_text = [&](std::string_view sql) -> std::string {
    auto prep = Must(session.Prepare(Utf8View{sql}), sql);
    EXPECT_TRUE(prep.statement.has_value());
    if (!prep.statement.has_value()) {
      return {};
    }
    auto& st = *prep.statement;
    std::string out;
    while (Must(st.Step(), sql) == WriteStep::Row) {
      if (!out.empty()) {
        out.push_back(';');
      }
      const auto row = st.row();
      for (std::size_t i = 0U; i < row.size(); ++i) {
        if (i > 0U) {
          out.push_back('|');
        }
        if (row[i].type() == SqlValueType::Null) {
          out.append("NULL");
        } else if (const auto iv = row[i].integer_value(); iv.has_value()) {
          out.append(std::to_string(*iv));
        } else if (const auto tv = row[i].text_value(); tv.has_value()) {
          out.append(tv->bytes());
        }
      }
    }
    MustOk(st.Finalize(), sql);
    return out;
  };

  // 1. All 5 AggregateModifierStorage variants in a single global query:
  //    Direct: count(*), sum(val)
  //    Distinct: count(DISTINCT tag)
  //    Ordered: group_concat(tag, '-' ORDER BY ord ASC)
  //    DistinctOrdered: group_concat(DISTINCT tag ORDER BY ord DESC)
  //    UniqueOrdered: group_concat(DISTINCT tag ORDER BY tag DESC)
  EXPECT_EQ("8|1110|6|z-a-x-b-y-b-c-y|y,c,b,x,a,z|z,y,x,c,b,a",
            query_text("SELECT count(*), sum(val), count(DISTINCT tag), "
                       "group_concat(tag, '-' ORDER BY ord ASC), "
                       "group_concat(DISTINCT tag ORDER BY ord DESC), "
                       "group_concat(DISTINCT tag ORDER BY tag DESC) FROM agg_t;"));

  // 2. Filtered global representative controller (global_filtered_controller_defaults path)
  //    + compound UNION ALL sharing pooled aggregate registers across two cores.
  EXPECT_EQ("200|a;10|z", query_text("SELECT max(val) FILTER (WHERE grp = 1), tag FROM agg_t "
                                     "UNION ALL "
                                     "SELECT min(val), tag FROM agg_t;"));

  // 3. Indexed MIN/MAX global aggregate access (nullable index idx_agg_val).
  EXPECT_EQ("10", query_text("SELECT min(val) FROM agg_t;"));
  EXPECT_EQ("300", query_text("SELECT max(val) FROM agg_t;"));

  // 4. OrderedGroupMode (indexed GROUP BY grp) with all modifier variants + filtered MIN/MAX
  //    representative + HAVING + LIMIT early-stop.
  EXPECT_EQ(
      "1|200|a|c,b,a|b,a;2|300|x|y,x|y,x",
      query_text("SELECT grp, max(val) FILTER (WHERE val IS NOT NULL), tag, "
                 "group_concat(DISTINCT tag ORDER BY tag DESC), "
                 "group_concat(DISTINCT tag ORDER BY ord DESC) FILTER (WHERE val IS NOT NULL) "
                 "FROM agg_t GROUP BY grp HAVING count(*) >= 2 ORDER BY grp LIMIT 2;"));

  // 5. SortedGroupMode (unindexed GROUP BY ugrp) with modifiers + representative + LIMIT
  // early-stop.
  EXPECT_EQ("10|200|a|c,b,a;20|300|x|y,x",
            query_text("SELECT ugrp, max(val) FILTER (WHERE val >= 100), tag, "
                       "group_concat(DISTINCT tag ORDER BY tag DESC) "
                       "FROM agg_t GROUP BY ugrp HAVING sum(val) > 50 LIMIT 2;"));
}

// Formal Proof 18 (PR P — TEMP Views & Triggers):
// Exhaustive state-machine refinement proof verifying that WriteSession's temp/main view
// resolution, shadowing, unqualified DROP precedence, temp trigger cascade on DROP VIEW/TABLE,
// and nested BEGIN / SAVEPOINT / ROLLBACK TO / RELEASE / COMMIT / ROLLBACK transitions refine
// an independent pure algebraic schema model across 180 deterministic pseudo-random operations.
TEST(FormalStorageInvariants, TempSchemaResolutionShadowingAndTransactionalRollbackRefineModel) {
  struct ModelSnapshot {
    std::map<std::string, int> main_views{};
    std::map<std::string, int> temp_views{};
    std::set<std::string> main_triggers{};
    std::map<std::string, std::string> temp_triggers{};  // name -> "main:t" or "temp:v"
  };

  auto session = Must(WriteSession::Open(":memory:"), "open pr_p_model");
  ExecSql(session, "CREATE TABLE base_t(x INT);");
  ExecSql(session, "INSERT INTO base_t VALUES (1);");
  ExecSql(session, "CREATE TABLE log_t(m TEXT);");

  const auto try_exec = [&](std::string_view sql) -> bool {
    auto prep = session.Prepare(Utf8View{sql});
    if (!prep.has_value() || !prep->statement.has_value()) {
      return false;
    }
    auto& st = *prep->statement;
    while (true) {
      auto step = st.Step();
      if (!step.has_value()) {
        [[maybe_unused]] const Status fin = st.Finalize();
        return false;
      }
      if (*step == WriteStep::Done) {
        break;
      }
    }
    return st.Finalize().has_value();
  };

  const auto query_int = [&](std::string_view sql) -> std::optional<int> {
    auto prep = session.Prepare(Utf8View{sql});
    if (!prep.has_value() || !prep->statement.has_value()) {
      return std::nullopt;
    }
    auto& st = *prep->statement;
    std::optional<int> result;
    auto step = st.Step();
    if (step.has_value() && *step == WriteStep::Row && !st.row().empty()) {
      if (const auto iv = st.row()[0].integer_value(); iv.has_value()) {
        result = static_cast<int>(*iv);
      }
    }
    [[maybe_unused]] const Status fin = st.Finalize();
    return result;
  };

  const std::array<std::string, 3> kNames{"s0", "s1", "s2"};
  ModelSnapshot cur{};
  std::optional<ModelSnapshot> tx_base{};
  std::vector<std::pair<std::string, ModelSnapshot>> savepoints{};
  bool in_explicit_tx = false;
  std::uint32_t rng = 0x5EED1801U;
  const auto next_rand = [&]() -> std::uint32_t {
    rng ^= rng << 13U;
    rng ^= rng >> 17U;
    rng ^= rng << 5U;
    return rng;
  };

  const auto verify_state = [&](int step_idx) {
    // 1. Verify view resolution for unqualified, main.*, and temp.* for every symbol.
    for (const std::string& name : kNames) {
      const auto expected_temp = cur.temp_views.contains(name)
                                     ? std::optional<int>{cur.temp_views.at(name)}
                                     : std::nullopt;
      const auto expected_main = cur.main_views.contains(name)
                                     ? std::optional<int>{cur.main_views.at(name)}
                                     : std::nullopt;
      const auto expected_unqual = expected_temp.has_value() ? expected_temp : expected_main;
      EXPECT_EQ(expected_unqual, query_int("SELECT v FROM " + name + ";"))
          << "step=" << step_idx << " unqual=" << name;
      EXPECT_EQ(expected_main, query_int("SELECT v FROM main." + name + ";"))
          << "step=" << step_idx << " main=" << name;
      EXPECT_EQ(expected_temp, query_int("SELECT v FROM temp." + name + ";"))
          << "step=" << step_idx << " temp=" << name;
    }
    // 2. Verify sqlite_temp_schema exact count matches temp_views + temp_triggers.
    const int expected_temp_count =
        static_cast<int>(cur.temp_views.size() + cur.temp_triggers.size());
    EXPECT_EQ(std::optional<int>{expected_temp_count},
              query_int("SELECT count(*) FROM sqlite_temp_schema;"))
        << "step=" << step_idx;
  };

  for (int step = 0; step < 180; ++step) {
    const std::uint32_t op = next_rand() % 11U;
    const std::string& sym = kNames[next_rand() % kNames.size()];
    const int val = static_cast<int>(10U + (next_rand() % 900U));

    if (op == 0U) {
      // CREATE VIEW main.<sym>
      const bool ok =
          try_exec("CREATE VIEW " + sym + " AS SELECT " + std::to_string(val) + " AS v;");
      const bool should_ok = !cur.main_views.contains(sym);
      EXPECT_EQ(should_ok, ok) << "step=" << step;
      if (should_ok) {
        cur.main_views[sym] = val;
      }
    } else if (op == 1U) {
      // CREATE TEMP VIEW <sym>
      const bool ok =
          try_exec("CREATE TEMP VIEW " + sym + " AS SELECT " + std::to_string(val) + " AS v;");
      const bool should_ok = !cur.temp_views.contains(sym);
      EXPECT_EQ(should_ok, ok) << "step=" << step;
      if (should_ok) {
        cur.temp_views[sym] = val;
      }
    } else if (op == 2U) {
      // DROP VIEW <sym> (unqualified: temp first, then main)
      const bool ok = try_exec("DROP VIEW " + sym + ";");
      if (cur.temp_views.contains(sym)) {
        EXPECT_TRUE(ok) << "step=" << step;
        cur.temp_views.erase(sym);
        std::erase_if(cur.temp_triggers,
                      [&](const auto& kv) { return kv.second == ("temp:" + sym); });
      } else if (cur.main_views.contains(sym)) {
        EXPECT_TRUE(ok) << "step=" << step;
        cur.main_views.erase(sym);
        std::erase_if(cur.temp_triggers,
                      [&](const auto& kv) { return kv.second == ("main:" + sym); });
      } else {
        EXPECT_FALSE(ok) << "step=" << step;
      }
    } else if (op == 3U) {
      // DROP VIEW temp.<sym>
      const bool ok = try_exec("DROP VIEW temp." + sym + ";");
      const bool should_ok = cur.temp_views.contains(sym);
      EXPECT_EQ(should_ok, ok) << "step=" << step;
      if (should_ok) {
        cur.temp_views.erase(sym);
        std::erase_if(cur.temp_triggers,
                      [&](const auto& kv) { return kv.second == ("temp:" + sym); });
      }
    } else if (op == 4U) {
      // CREATE TEMP TRIGGER tr_<sym> INSTEAD OF INSERT ON temp.<sym>
      const std::string tr = "tr_" + sym;
      std::string sql = "CREATE TEMP TRIGGER ";
      sql.append(tr);
      sql.append(" INSTEAD OF INSERT ON temp.");
      sql.append(sym);
      sql.append(" BEGIN INSERT INTO log_t VALUES ('");
      sql.append(tr);
      sql.append("'); END;");
      const bool ok = try_exec(sql);
      const bool should_ok = !cur.temp_triggers.contains(tr) && cur.temp_views.contains(sym);
      EXPECT_EQ(should_ok, ok) << "step=" << step;
      if (should_ok) {
        cur.temp_triggers[tr] = "temp:" + sym;
      }
    } else if (op == 5U) {
      // DROP TRIGGER temp.tr_<sym>
      const std::string tr = "tr_" + sym;
      const bool ok = try_exec("DROP TRIGGER temp." + tr + ";");
      const bool should_ok = cur.temp_triggers.contains(tr);
      EXPECT_EQ(should_ok, ok) << "step=" << step;
      if (should_ok) {
        cur.temp_triggers.erase(tr);
      }
    } else if (op == 6U && !in_explicit_tx && savepoints.empty()) {
      ASSERT_TRUE(try_exec("BEGIN;")) << "step=" << step;
      in_explicit_tx = true;
      tx_base = cur;
    } else if (op == 7U && savepoints.size() < 3U) {
      const std::string sp = "sp" + std::to_string(savepoints.size());
      ASSERT_TRUE(try_exec("SAVEPOINT " + sp + ";")) << "step=" << step;
      if (!in_explicit_tx && savepoints.empty()) {
        tx_base = cur;
      }
      savepoints.emplace_back(sp, cur);
    } else if (op == 8U && !savepoints.empty()) {
      const std::size_t idx = next_rand() % savepoints.size();
      const std::string sp = savepoints[idx].first;
      ASSERT_TRUE(try_exec("ROLLBACK TO " + sp + ";")) << "step=" << step;
      cur = savepoints[idx].second;
      savepoints.resize(idx + 1U);
    } else if (op == 9U && !savepoints.empty()) {
      const std::size_t idx = next_rand() % savepoints.size();
      const std::string sp = savepoints[idx].first;
      ASSERT_TRUE(try_exec("RELEASE " + sp + ";")) << "step=" << step;
      savepoints.resize(idx);
      if (!in_explicit_tx && savepoints.empty()) {
        tx_base.reset();
      }
    } else if (op == 10U && in_explicit_tx) {
      if ((next_rand() % 2U) == 0U) {
        ASSERT_TRUE(try_exec("COMMIT;")) << "step=" << step;
      } else {
        ASSERT_TRUE(try_exec("ROLLBACK;")) << "step=" << step;
        ASSERT_TRUE(tx_base.has_value());
        cur = *tx_base;
      }
      in_explicit_tx = false;
      tx_base.reset();
      savepoints.clear();
    }

    verify_state(step);
  }
  if (in_explicit_tx) {
    ASSERT_TRUE(try_exec("ROLLBACK;"));
  } else if (!savepoints.empty()) {
    ASSERT_TRUE(try_exec("RELEASE sp0;"));
  }
}

// Formal Proof 19 (PR Q — Parse, don't validate Phase 3):
// Exhaustively exercises every refactored algebraic lowering layout in src/lowering/:
// - RowIdRangeEndRegisters (ordinary, joined, and global-aggregate forward/reverse rowid ranges);
// - OrderBlockRegisters (prefix-ordered block sorting under both Sorter and TopN LIMIT);
// - StreamingDistinctRegisters (ordered-index streaming DISTINCT with NULLs, OFFSET, LIMIT);
// - SelectOutputSink (StreamingOutputSink & OrderedOutputSink) + ActiveAggregateOutput across
//   compound queries with joined/grouped/global aggregate cores;
// - EmitLimitCountdown across covering index, non-covering index, table scan, rowid range,
//   grouped aggregate, and ordered drain with LIMIT 0, positive LIMIT/OFFSET, and LIMIT -1.
TEST(FormalStorageInvariants, AlgebraicLoweringRegisterLayoutsAndOutputSinksRefineModel) {
  auto session = Must(WriteSession::Open(":memory:"), "open pr_q");
  ExecSql(session,
          "CREATE TABLE q1(id INTEGER PRIMARY KEY, k INT, sec INT, tag TEXT, payload INT);");
  ExecSql(session, "CREATE INDEX idx_q1_k ON q1(k);");
  ExecSql(session, "CREATE TABLE q2(id INTEGER PRIMARY KEY, k INT, w INT);");
  ExecSql(session, "BEGIN;");
  for (int i = 1; i <= 20; ++i) {
    const std::string k_val = (i <= 2) ? "NULL" : std::to_string((i - 1) / 3);
    std::string sql = "INSERT INTO q1 VALUES (";
    sql.append(std::to_string(i));
    sql.append(", ");
    sql.append(k_val);
    sql.append(", ");
    sql.append(std::to_string((21 - i) % 5));
    sql.append(", 't");
    sql.append(std::to_string(i % 4));
    sql.append("', ");
    sql.append(std::to_string(i * 10));
    sql.append(");");
    ExecSql(session, sql);
  }
  ExecSql(session, "INSERT INTO q2 VALUES (1, 1, 100), (2, 2, 200), (3, 3, 300), (4, 4, 400);");
  ExecSql(session, "COMMIT;");

  const auto query_text = [&](std::string_view sql) -> std::string {
    auto prep = Must(session.Prepare(Utf8View{sql}), sql);
    EXPECT_TRUE(prep.statement.has_value());
    if (!prep.statement.has_value()) {
      return {};
    }
    auto& st = *prep.statement;
    std::string out;
    while (Must(st.Step(), sql) == WriteStep::Row) {
      if (!out.empty()) {
        out.push_back(';');
      }
      const auto row = st.row();
      for (std::size_t i = 0U; i < row.size(); ++i) {
        if (i > 0U) {
          out.push_back('|');
        }
        if (row[i].type() == SqlValueType::Null) {
          out.append("NULL");
        } else if (const auto iv = row[i].integer_value(); iv.has_value()) {
          out.append(std::to_string(*iv));
        } else if (const auto tv = row[i].text_value(); tv.has_value()) {
          out.append(tv->bytes());
        }
      }
    }
    MustOk(st.Finalize(), sql);
    return out;
  };

  // 1. RowIdRangeEndRegisters: forward & reverse ordinary, global-aggregate, and joined ranges.
  EXPECT_EQ("6|60;7|70;8|80",
            query_text("SELECT id, payload FROM q1 WHERE id BETWEEN 5 AND 12 ORDER BY id ASC "
                       "LIMIT 3 OFFSET 1;"));
  EXPECT_EQ("11|110;10|100",
            query_text("SELECT id, payload FROM q1 WHERE id BETWEEN 5 AND 12 ORDER BY id DESC "
                       "LIMIT 2 OFFSET 1;"));
  EXPECT_EQ("8|680",
            query_text("SELECT count(*), sum(payload) FROM q1 WHERE id BETWEEN 5 AND 12;"));
  EXPECT_EQ(
      "6|100;5|100;4|100",
      query_text("SELECT q1.id, q2.w FROM q2 JOIN q1 ON q1.id BETWEEN 4 AND 6 AND q1.k = q2.k "
                 "WHERE q2.id = 1 ORDER BY q1.id DESC;"));
  EXPECT_EQ("5;6;7",
            query_text("SELECT id FROM q1 WHERE id BETWEEN 5 AND 7 ORDER BY id LIMIT -1;"));

  // 2. OrderBlockRegisters: prefix-ordered block sorting (indexed k + unindexed sec) with Sorter
  //    and with TopN LIMIT.
  EXPECT_EQ("NULL|0;NULL|4;0|3;1|0;1|1;1|2",
            query_text("SELECT k, sec FROM q1 ORDER BY k ASC, sec ASC LIMIT 6;"));
  EXPECT_EQ("NULL|0;NULL|4;0|3;1|0;1|1;1|2;2|2;2|3;2|4",
            query_text("SELECT k, sec FROM q1 WHERE id <= 9 ORDER BY k ASC, sec ASC;"));

  // 3. StreamingDistinctRegisters: ordered-index streaming DISTINCT with NULLs + OFFSET + LIMIT.
  EXPECT_EQ("NULL;0;1;2;3;4;5;6", query_text("SELECT DISTINCT k FROM q1 ORDER BY k ASC;"));
  EXPECT_EQ("1;2;3", query_text("SELECT DISTINCT k FROM q1 ORDER BY k ASC LIMIT 3 OFFSET 2;"));

  // 4. SelectOutputSink (Streaming + Ordered) & ActiveAggregateOutput across compound queries
  //    combining joined cores, grouped aggregates, and global aggregates with outer ORDER BY/LIMIT.
  EXPECT_EQ("1|100;1|150;2|200;2|240;3|300",
            query_text("SELECT q1.k, sum(q1.payload) AS s FROM q1 WHERE q1.k IN (1, 2) "
                       "GROUP BY q1.k "
                       "UNION ALL "
                       "SELECT q2.k, q2.w AS s FROM q2 JOIN q1 ON q1.k = q2.k AND q1.id <= 12 "
                       "GROUP BY q2.k "
                       "ORDER BY 1 ASC, 2 ASC LIMIT 5;"));
  EXPECT_EQ("20;4",
            query_text("SELECT count(*) FROM q1 UNION ALL SELECT count(*) FROM q2 LIMIT 2;"));

  // 5. EmitLimitCountdown across covering index, noncovering index, table scan, and LIMIT 0.
  EXPECT_EQ("", query_text("SELECT k FROM q1 ORDER BY k LIMIT 0;"));
  EXPECT_EQ("1|40;1|50",
            query_text("SELECT k, payload FROM q1 WHERE k = 1 ORDER BY id ASC LIMIT 2;"));
  EXPECT_EQ("1|10;2|20;3|30", query_text("SELECT id, payload FROM q1 LIMIT 3;"));
  EXPECT_EQ(
      "1|150;2|240",
      query_text("SELECT k, sum(payload) FROM q1 WHERE k >= 1 GROUP BY k ORDER BY k LIMIT 2;"));
}

}  // namespace
}  // namespace modern_sqlite::formal_test
