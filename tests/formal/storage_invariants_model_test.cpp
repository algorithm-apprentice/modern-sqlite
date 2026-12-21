#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/format/record_codec.hpp"
#include "modern_sqlite/pager/pager.hpp"
#include "modern_sqlite/platform/memory_vfs.hpp"
#include "modern_sqlite/runtime/collation.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/storage/btree/cursor.hpp"
#include "modern_sqlite/storage/btree/database.hpp"
#include "modern_sqlite/storage/btree/page.hpp"
#include "modern_sqlite/storage/btree/writer.hpp"
#include "modern_sqlite/storage/cache/page_cache.hpp"
#include "modern_sqlite/temporary_storage/temporary_storage.hpp"

namespace modern_sqlite::formal_test {
namespace {

template <typename T>
[[nodiscard]] T Must(Result<T> result, std::string_view context) {
  if (!result.has_value()) {
    ADD_FAILURE() << context << ": " << result.error().message();
    std::abort();
  }
  return std::move(*result);
}

void MustOk(const Status& status, std::string_view context) {
  if (!status.has_value()) {
    ADD_FAILURE() << context << ": " << status.error().message();
    std::abort();
  }
}

struct PageBytesSpec {
  std::size_t size = 0;
  std::uint32_t seed = 0;
};

[[nodiscard]] ByteBuffer MakePageBytes(PageBytesSpec spec) {
  ByteBuffer buf{ByteCount{spec.size}};
  const MutableByteView view = buf.mutable_view();
  for (std::size_t i = 0U; i < spec.size; ++i) {
    view[i] = static_cast<std::byte>((spec.seed + i) & 0xffU);
  }
  return buf;
}

// ============================================================================
// Proof 1: PageCache Transition-System Model Checking
// Verifies O(1) synced_dirty_count_ / synced_candidate_ maintenance against an
// independent O(N) naive LRU specification model across 8,000 randomized steps.
// ============================================================================

struct RefPage {
  std::uint32_t page_no = 0;
  std::size_t pin_count = 0;
  bool exclusive = false;
  bool dirty = false;
  bool needs_sync = false;
  bool dont_write = false;
};

struct PageCacheSpecModel {
  std::size_t capacity = 4;
  std::unordered_map<std::uint32_t, RefPage> pages;
  std::list<std::uint32_t> clean_lru;  // oldest at front, newest at back
  std::list<std::uint32_t> dirty_lru;  // oldest at front, newest at back

  void RemoveFrom(std::list<std::uint32_t>& lst, std::uint32_t pno) {
    const auto it = std::ranges::find(lst, pno);
    if (it != lst.end()) {
      lst.erase(it);
    }
  }

  void EnforceCapacity() {
    while (pages.size() > capacity && !clean_lru.empty()) {
      const std::uint32_t victim = clean_lru.front();
      clean_lru.pop_front();
      pages.erase(victim);
    }
  }

  void Insert(std::uint32_t pno, bool exclusive) {
    if (pages.size() >= capacity && !clean_lru.empty()) {
      const std::uint32_t victim = clean_lru.front();
      clean_lru.pop_front();
      pages.erase(victim);
    }
    pages[pno] = RefPage{
        .page_no = pno,
        .pin_count = 1U,
        .exclusive = exclusive,
        .dirty = false,
        .needs_sync = false,
        .dont_write = false,
    };
  }

  void Lookup(std::uint32_t pno, bool exclusive) {
    RefPage& p = pages.at(pno);
    if (p.pin_count == 0U && !p.dirty) {
      RemoveFrom(clean_lru, pno);
    }
    ++p.pin_count;
    if (exclusive) {
      p.exclusive = true;
    }
  }

  void MarkDirty(std::uint32_t pno) {
    RefPage& p = pages.at(pno);
    p.dont_write = false;
    if (p.dirty) {
      return;
    }
    p.dirty = true;
    dirty_lru.push_back(pno);
  }

  void MarkClean(std::uint32_t pno) {
    RefPage& p = pages.at(pno);
    if (!p.dirty) {
      p.needs_sync = false;
      p.dont_write = false;
      return;
    }
    RemoveFrom(dirty_lru, pno);
    p.dirty = false;
    p.needs_sync = false;
    p.dont_write = false;
  }

  void MarkNeedsSync(std::uint32_t pno) { pages.at(pno).needs_sync = true; }

  void ClearSyncFlags() {
    for (const std::uint32_t pno : dirty_lru) {
      pages.at(pno).needs_sync = false;
    }
  }

  void Release(std::uint32_t pno) {
    RefPage& p = pages.at(pno);
    if (p.exclusive) {
      p.exclusive = false;
    }
    --p.pin_count;
    if (p.pin_count != 0U) {
      return;
    }
    if (p.dirty) {
      RemoveFrom(dirty_lru, pno);
      dirty_lru.push_back(pno);
    } else {
      clean_lru.push_back(pno);
    }
    EnforceCapacity();
  }

  void Discard(std::uint32_t pno) {
    const auto it = pages.find(pno);
    if (it == pages.end()) {
      return;
    }
    if (it->second.dirty) {
      RemoveFrom(dirty_lru, pno);
    } else {
      RemoveFrom(clean_lru, pno);
    }
    pages.erase(it);
  }

  void ReclaimClean() {
    while (!clean_lru.empty()) {
      const std::uint32_t victim = clean_lru.front();
      clean_lru.pop_front();
      pages.erase(victim);
    }
  }

  void SetCapacity(std::size_t cap) {
    capacity = cap == 0U ? 1U : cap;
    EnforceCapacity();
  }

  [[nodiscard]] std::size_t DirtyCount() const noexcept { return dirty_lru.size(); }

  // Naive O(N) specification of writeback_candidate():
  // 1. Oldest dirty unpinned entry with !needs_sync
  // 2. Otherwise oldest dirty unpinned entry (with journal_sync_required = needs_sync)
  // 3. Otherwise nullopt
  [[nodiscard]] std::optional<PageWritebackRequest> ExpectedWriteback() const noexcept {
    for (const std::uint32_t pno : dirty_lru) {
      const RefPage& p = pages.at(pno);
      if (p.pin_count == 0U && !p.needs_sync) {
        return PageWritebackRequest{
            .page_number = PageNumber{pno},
            .journal_sync_required = false,
        };
      }
    }
    for (const std::uint32_t pno : dirty_lru) {
      const RefPage& p = pages.at(pno);
      if (p.pin_count == 0U) {
        return PageWritebackRequest{
            .page_number = PageNumber{pno},
            .journal_sync_required = p.needs_sync,
        };
      }
    }
    return std::nullopt;
  }
};

TEST(FormalStorageInvariants, PageCacheTransitionModelMatchesNaiveSpecification) {
  constexpr std::size_t kPageSize = 512;
  std::mt19937_64 rng{0x5345454400001001ULL};  // NOLINT(bugprone-random-generator-seed)

  for (const std::size_t initial_cap : {2U, 4U, 8U, 16U}) {
    SCOPED_TRACE("initial_capacity=" + std::to_string(initial_cap));
    auto cache = Must(PageCache::Create(PageCacheOptions{
                          .page_size = ByteCount{kPageSize},
                          .capacity_pages = initial_cap,
                      }),
                      "create cache");
    PageCacheSpecModel model;
    model.capacity = initial_cap;

    struct HeldPin {
      std::uint32_t page_no;
      PageCache::Pin pin;
    };
    std::vector<HeldPin> pins;

    const auto check_invariants = [&](std::size_t step) {
      ASSERT_EQ(cache->page_count(), model.pages.size()) << "step=" << step;
      ASSERT_EQ(cache->dirty_page_count(), model.DirtyCount()) << "step=" << step;
      ASSERT_EQ(cache->pin_count(), pins.size()) << "step=" << step;
      const auto actual = cache->writeback_candidate();
      const auto expected = model.ExpectedWriteback();
      ASSERT_EQ(actual.has_value(), expected.has_value()) << "step=" << step;
      if (actual.has_value() && expected.has_value()) {
        ASSERT_EQ(actual->page_number, expected->page_number) << "step=" << step;
        ASSERT_EQ(actual->journal_sync_required, expected->journal_sync_required)
            << "step=" << step;
      }
    };

    for (std::size_t step = 0U; step < 2000U; ++step) {
      const int op = static_cast<int>(rng() % 100U);
      const auto pno = static_cast<std::uint32_t>((rng() % 24U) + 1U);

      if (op < 25) {
        // Insert or Lookup page
        const bool want_excl = (rng() % 2U) == 0U;
        const auto it = model.pages.find(pno);
        if (it == model.pages.end()) {
          auto res =
              want_excl
                  ? cache->InsertExclusive(PageNumber{pno},
                                           MakePageBytes({.size = kPageSize, .seed = pno}))
                  : cache->Insert(PageNumber{pno}, MakePageBytes({.size = kPageSize, .seed = pno}));
          ASSERT_TRUE(res.has_value()) << res.error().message();
          model.Insert(pno, want_excl);
          pins.push_back(HeldPin{.page_no = pno, .pin = std::move(*res)});
        } else {
          const bool can_excl = it->second.pin_count == 0U;
          const bool can_shared = !it->second.exclusive;
          if (want_excl && can_excl) {
            auto res = cache->LookupExclusive(PageNumber{pno});
            ASSERT_TRUE(res.has_value());
            ASSERT_TRUE(res->has_value());
            model.Lookup(pno, true);
            pins.push_back(HeldPin{.page_no = pno, .pin = std::move(res->value())});
          } else if (!want_excl && can_shared) {
            auto res = cache->Lookup(PageNumber{pno});
            ASSERT_TRUE(res.has_value());
            ASSERT_TRUE(res->has_value());
            model.Lookup(pno, false);
            pins.push_back(HeldPin{.page_no = pno, .pin = std::move(res->value())});
          }
        }
      } else if (op < 45 && !pins.empty()) {
        // Release random pin
        const std::size_t idx = rng() % pins.size();
        const std::uint32_t rel_pno = pins[idx].page_no;
        pins.erase(pins.begin() + static_cast<std::ptrdiff_t>(idx));
        model.Release(rel_pno);
      } else if (op < 60 && !pins.empty()) {
        // MarkDirty on an exclusive pin (or random pin if exclusive)
        const std::size_t idx = rng() % pins.size();
        if (pins[idx].pin.exclusive()) {
          MustOk(pins[idx].pin.MarkDirty(), "MarkDirty");
          model.MarkDirty(pins[idx].page_no);
        }
      } else if (op < 72 && !pins.empty()) {
        // MarkNeedsSync on random pin
        const std::size_t idx = rng() % pins.size();
        MustOk(pins[idx].pin.MarkNeedsSync(), "MarkNeedsSync");
        model.MarkNeedsSync(pins[idx].page_no);
      } else if (op < 82 && !pins.empty()) {
        // MarkClean on exclusive pin
        const std::size_t idx = rng() % pins.size();
        if (pins[idx].pin.exclusive()) {
          MustOk(pins[idx].pin.MarkClean(), "MarkClean");
          model.MarkClean(pins[idx].page_no);
        }
      } else if (op < 88) {
        // ClearSyncFlags (simulates journal sync!)
        cache->ClearSyncFlags();
        model.ClearSyncFlags();
      } else if (op < 93) {
        // Discard unpinned page
        const auto it = model.pages.find(pno);
        if (it != model.pages.end() && it->second.pin_count == 0U) {
          MustOk(cache->Discard(PageNumber{pno}), "Discard");
          model.Discard(pno);
        }
      } else if (op < 96) {
        // ReclaimClean
        (void)cache->ReclaimClean();
        model.ReclaimClean();
      } else {
        // Dynamic capacity resize
        const auto next_cap = static_cast<std::size_t>((rng() % 16U) + 1U);
        cache->SetCapacityPages(next_cap);
        model.SetCapacity(next_cap);
      }
      check_invariants(step);
    }

    while (!pins.empty()) {
      const std::uint32_t rel_pno = pins.back().page_no;
      pins.pop_back();
      model.Release(rel_pno);
      check_invariants(9999U);
    }
  }
}

// ============================================================================
// Proof 2: EphemeralRelation Canonical Key-Hash Equivalence & Spill Refinement
// ============================================================================

[[nodiscard]] std::vector<SqlValue> BoundarySqlValues() {
  std::vector<SqlValue> values;
  values.emplace_back();  // NULL
  for (const std::int64_t iv : {
           std::numeric_limits<std::int64_t>::min(),
           std::numeric_limits<std::int64_t>::min() + 1,
           std::int64_t{-42},
           std::int64_t{-1},
           std::int64_t{0},
           std::int64_t{1},
           std::int64_t{42},
           std::int64_t{9007199254740991LL},     // 2^53 - 1
           std::int64_t{9007199254740992LL},     // 2^53
           std::int64_t{9007199254740993LL},     // 2^53 + 1
           std::int64_t{9223372036854774784LL},  // largest double < 2^63
           std::numeric_limits<std::int64_t>::max(),
       }) {
    values.push_back(SqlValue::Integer(iv));
  }
  for (const double dv : {
           -std::numeric_limits<double>::infinity(),
           -9223372036854775808.0,  // -2^63 == INT64_MIN
           -42.0,
           -1.5,
           -1.0,
           -0.0,
           0.0,
           1.0,
           1.5,
           42.0,
           9007199254740992.0,     // 2^53
           9223372036854774784.0,  // 2^63 - 1024
           9223372036854775808.0,  // 2^63 (> INT64_MAX)
           std::numeric_limits<double>::infinity(),
       }) {
    values.push_back(SqlValue::Real(dv));
  }
  for (const std::string_view sv : {
           "",
           " ",
           "   ",
           "a",
           "A",
           "a ",
           "A   ",
           "abc",
           "ABC",
           "AbC  ",
           "caf\xC3\xA9",
           "CAF\xC3\xA9",
       }) {
    values.push_back(SqlValue::Text(std::string{sv}));
  }
  values.push_back(SqlValue::Blob(ByteBuffer{}));
  values.push_back(
      SqlValue::Blob(ByteBuffer::CopyOf(ByteView{reinterpret_cast<const std::byte*>("a"), 1U})));
  values.push_back(
      SqlValue::Blob(ByteBuffer::CopyOf(ByteView{reinterpret_cast<const std::byte*>("\0\1"), 2U})));
  return values;
}

[[nodiscard]] std::vector<ByteBuffer> DrainAllRecords(EphemeralRelation& rel) {
  MustOk(rel.Rewind(), "Rewind");
  std::vector<ByteBuffer> out;
  while (rel.state() == EphemeralRelationState::Positioned) {
    const RecordView rec = Must(rel.current_record(), "current_record");
    out.push_back(ByteBuffer::CopyOf(rec.encoded()));
    if (!Must(rel.Next(), "Next")) {
      break;
    }
  }
  return out;
}

TEST(FormalStorageInvariants, EphemeralRelationHashMatchesBtreeAcrossAllSqlBoundaries) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(vfs, PagerOptions{.cache_capacity_pages = 256}),
                 "open mem db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");

  const auto factory =
      Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                           TemporaryStorageOptions{
                                               .mode = TemporaryStoreMode::Memory,
                                               .sorter_memory_threshold = ByteCount{4U << 20U},
                                           }),
           "factory");
  auto storage = Must(factory.CreateStatementStorage(), "stmt storage");

  const std::vector<SqlValue> boundary = BoundarySqlValues();
  const std::array<const Collation*, 3> collations = {
      &BinaryCollation(),
      &NoCaseCollation(),
      &RTrimCollation(),
  };

  for (const Collation* col : collations) {
    SCOPED_TRACE(std::string{col->name()});
    for (const EphemeralInsertMode mode :
         {EphemeralInsertMode::KeepExisting, EphemeralInsertMode::ReplaceExisting}) {
      const EphemeralRelationDescriptor desc_hash{
          .field_count = 2,
          .key_field_count = 1,
          .key_columns = {IndexColumnOrder{*col}},
          .purpose = EphemeralRelationPurpose::Membership,
          .prefer_in_memory_hash = true,
      };
      EphemeralRelationDescriptor desc_btree = desc_hash;
      desc_btree.prefer_in_memory_hash = false;

      auto rel_hash = Must(storage.CreateEphemeralRelation(desc_hash), "create hash rel");
      auto rel_btree = Must(storage.CreateEphemeralRelation(desc_btree), "create btree rel");

      std::int64_t seq = 1;
      for (const SqlValue& val : boundary) {
        const std::array<SqlValue, 2> row = {val.Clone(), SqlValue::Integer(seq++)};
        const ByteBuffer encoded = Must(EncodeRecord(row), "encode row");
        const auto r_hash = Must(rel_hash.InsertEncoded(encoded.view(), mode), "insert hash");
        const auto r_btree = Must(rel_btree.InsertEncoded(encoded.view(), mode), "insert btree");
        ASSERT_EQ(r_hash, r_btree);
        ASSERT_EQ(rel_hash.record_count(), rel_btree.record_count());
      }

      // Probe Contains on EVERY boundary value
      for (const SqlValue& val : boundary) {
        const std::array<SqlValue, 1> key = {val.Clone()};
        const ByteBuffer encoded_key = Must(EncodeRecord(key), "encode key");
        ASSERT_EQ(Must(rel_hash.Contains(encoded_key.view()), "contains hash"),
                  Must(rel_btree.Contains(encoded_key.view()), "contains btree"));
      }

      // Erase every 3rd boundary value and verify identical results
      for (std::size_t i = 0U; i < boundary.size(); i += 3U) {
        const std::array<SqlValue, 1> key = {boundary[i].Clone()};
        const ByteBuffer encoded_key = Must(EncodeRecord(key), "encode erase key");
        ASSERT_EQ(Must(rel_hash.Erase(encoded_key.view()), "erase hash"),
                  Must(rel_btree.Erase(encoded_key.view()), "erase btree"));
        ASSERT_EQ(rel_hash.record_count(), rel_btree.record_count());
      }

      // Drain sorted order and verify exact equivalence
      const auto drained_hash = DrainAllRecords(rel_hash);
      const auto drained_btree = DrainAllRecords(rel_btree);
      ASSERT_EQ(drained_hash.size(), drained_btree.size());
      for (std::size_t i = 0U; i < drained_hash.size(); ++i) {
        EXPECT_TRUE(std::ranges::equal(drained_hash[i].view(), drained_btree[i].view()))
            << "mismatch at sorted index " << i;
      }
    }
  }
}

TEST(FormalStorageInvariants, EphemeralRelationSpillRefinementMatchesPureBtree) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(vfs, PagerOptions{.cache_capacity_pages = 256}),
                 "open mem db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");

  std::mt19937_64 rng{0x5345454400002002ULL};  // NOLINT(bugprone-random-generator-seed)
  for (const std::size_t threshold : {512U, 2048U, 8192U}) {
    SCOPED_TRACE("threshold=" + std::to_string(threshold));
    const auto factory_hash =
        Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                             TemporaryStorageOptions{
                                                 .mode = TemporaryStoreMode::File,
                                                 .sorter_memory_threshold = ByteCount{threshold},
                                             }),
             "factory_hash");
    const auto factory_ref =
        Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                             TemporaryStorageOptions{
                                                 .mode = TemporaryStoreMode::File,
                                                 .sorter_memory_threshold = ByteCount{threshold},
                                             }),
             "factory_ref");
    auto st_hash = Must(factory_hash.CreateStatementStorage(), "st_hash");
    auto st_ref = Must(factory_ref.CreateStatementStorage(), "st_ref");

    // 1. Membership with mid-stream spill
    const EphemeralRelationDescriptor desc_h{
        .field_count = 3,
        .key_field_count = 2,
        .key_columns =
            {
                IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Ascending,
                                 IndexNullPlacement::First},
                IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                                 IndexNullPlacement::Last},
            },
        .purpose = EphemeralRelationPurpose::Membership,
        .prefer_in_memory_hash = true,
    };
    EphemeralRelationDescriptor desc_r = desc_h;
    desc_r.prefer_in_memory_hash = false;

    auto rel_h = Must(st_hash.CreateEphemeralRelation(desc_h), "rel_h");
    auto rel_r = Must(st_ref.CreateEphemeralRelation(desc_r), "rel_r");

    const std::array<std::string_view, 8> words = {"alpha", "ALPHA", "Beta", "beta",
                                                   "gamma", "GAMMA", "",     "delta"};
    for (int step = 0; step < 500; ++step) {
      const int op = static_cast<int>(rng() % 10U);
      const SqlValue k1 = (rng() % 6U == 0U)
                              ? SqlValue{}
                              : SqlValue::Text(std::string{words[rng() % words.size()]});
      const SqlValue k2 =
          (rng() % 5U == 0U)
              ? SqlValue{}
              : ((rng() % 2U == 0U) ? SqlValue::Integer(static_cast<std::int64_t>(rng() % 20U) - 5)
                                    : SqlValue::Real(static_cast<double>(rng() % 20U) - 5.0));
      if (op < 6) {
        const auto mode = (rng() % 2U == 0U) ? EphemeralInsertMode::KeepExisting
                                             : EphemeralInsertMode::ReplaceExisting;
        const std::array<SqlValue, 3> row = {k1.Clone(), k2.Clone(), SqlValue::Integer(step)};
        const ByteBuffer enc = Must(EncodeRecord(row), "enc");
        ASSERT_EQ(Must(rel_h.InsertEncoded(enc.view(), mode), "ins h"),
                  Must(rel_r.InsertEncoded(enc.view(), mode), "ins r"));
      } else if (op < 8) {
        const std::array<SqlValue, 2> key = {k1.Clone(), k2.Clone()};
        const ByteBuffer enc = Must(EncodeRecord(key), "enc k");
        ASSERT_EQ(Must(rel_h.Contains(enc.view()), "cont h"),
                  Must(rel_r.Contains(enc.view()), "cont r"));
      } else {
        const std::array<SqlValue, 2> key = {k1.Clone(), k2.Clone()};
        const ByteBuffer enc = Must(EncodeRecord(key), "enc e");
        ASSERT_EQ(Must(rel_h.Erase(enc.view()), "erase h"),
                  Must(rel_r.Erase(enc.view()), "erase r"));
      }
      ASSERT_EQ(rel_h.record_count(), rel_r.record_count());
    }
    const auto out_h = DrainAllRecords(rel_h);
    const auto out_r = DrainAllRecords(rel_r);
    ASSERT_EQ(out_h.size(), out_r.size());
    for (std::size_t i = 0U; i < out_h.size(); ++i) {
      EXPECT_TRUE(std::ranges::equal(out_h[i].view(), out_r[i].view()));
    }

    // 2. Materialized with mid-stream spill
    const EphemeralRelationDescriptor mat_h{
        .field_count = 3,
        .key_field_count = 1,
        .key_columns = {IndexColumnOrder{BinaryCollation()}},
        .purpose = EphemeralRelationPurpose::Materialized,
        .prefer_in_memory_hash = true,
    };
    EphemeralRelationDescriptor mat_r = mat_h;
    mat_r.prefer_in_memory_hash = false;
    auto mrel_h = Must(st_hash.CreateEphemeralRelation(mat_h), "mrel_h");
    auto mrel_r = Must(st_ref.CreateEphemeralRelation(mat_r), "mrel_r");

    for (int i = 0; i < 250; ++i) {
      const std::string payload(static_cast<std::size_t>((rng() % 48U) + 4U),
                                static_cast<char>('a' + (i % 26)));
      const std::array<SqlValue, 2> vals = {SqlValue::Integer(i), SqlValue::Text(payload)};
      MustOk(mrel_h.AppendRow(vals), "append h");
      MustOk(mrel_r.AppendRow(vals), "append r");
    }
    MustOk(mrel_h.SealForLookup(), "seal h");
    MustOk(mrel_r.SealForLookup(), "seal r");

    // Forward scan
    ASSERT_TRUE(Must(mrel_h.First(), "first h"));
    ASSERT_TRUE(Must(mrel_r.First(), "first r"));
    while (true) {
      const RecordView rh = Must(mrel_h.current_record(), "cur h");
      const RecordView rr = Must(mrel_r.current_record(), "cur r");
      ASSERT_TRUE(std::ranges::equal(rh.encoded(), rr.encoded()));
      const bool nh = Must(mrel_h.Advance(), "adv h");
      const bool nr = Must(mrel_r.Advance(), "adv r");
      ASSERT_EQ(nh, nr);
      if (!nh) {
        break;
      }
    }
    // Backward scan
    ASSERT_TRUE(Must(mrel_h.Last(), "last h"));
    ASSERT_TRUE(Must(mrel_r.Last(), "last r"));
    while (true) {
      const RecordView rh = Must(mrel_h.current_record(), "cur bh");
      const RecordView rr = Must(mrel_r.current_record(), "cur br");
      ASSERT_TRUE(std::ranges::equal(rh.encoded(), rr.encoded()));
      const bool ph = Must(mrel_h.Previous(), "prev h");
      const bool pr = Must(mrel_r.Previous(), "prev r");
      ASSERT_EQ(ph, pr);
      if (!ph) {
        break;
      }
    }
  }
}

// ============================================================================
// Proof 3: B-tree Table & Index Writer Refinement Against std::map
// Exercises BalanceQuick, BalanceNonroot, EditImpl (verified_cells), overflows,
// dense 5-byte index cells, and all 5 seek modes.
// ============================================================================

TEST(FormalStorageInvariants, BtreeTableAndIndexRefinementAgainstStdMap) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(
                     vfs, PagerOptions{.empty_database_page_size = ByteCount{512},
                                       .cache_capacity_pages = 512}),
                 "open 512B db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");

  std::mt19937_64 rng{0x5345454400003003ULL};  // NOLINT(bugprone-random-generator-seed)

  // Part A: Table B-tree with 512-byte pages (forces frequent splits, merges, overflows!)
  {
    auto tbl = Must(ws.CreateTableBtree(), "create table");
    std::map<std::int64_t, std::string> model;

    for (int step = 0; step < 1500; ++step) {
      const int op = static_cast<int>(rng() % 100U);
      const auto rowid = static_cast<std::int64_t>(rng() % 400U) - 200;
      if (op < 65) {
        const std::size_t len = (rng() % 10U == 0U)
                                    ? static_cast<std::size_t>((rng() % 700U) + 400U)
                                    : static_cast<std::size_t>(rng() % 40U);
        std::string payload(len, static_cast<char>('a' + (step % 26)));
        const bool replace = (rng() % 2U == 0U);
        const Status st = tbl.Insert(
            rowid, ByteView{reinterpret_cast<const std::byte*>(payload.data()), payload.size()},
            replace ? BtreeInsertMode::Replace : BtreeInsertMode::InsertOnly);
        if (model.contains(rowid) && !replace) {
          ASSERT_FALSE(st.has_value());
          ASSERT_EQ(ErrorCode::Constraint, st.error().code());
        } else {
          MustOk(st, "table insert");
          model[rowid] = std::move(payload);
        }
      } else {
        const bool existed = model.erase(rowid) > 0U;
        const bool deleted = Must(tbl.Delete(rowid), "table delete");
        ASSERT_EQ(existed, deleted);
      }
    }

    // Verify full forward scan, full backward scan, and all 5 Seek modes
    auto cur = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open table cursor");
    auto it = model.begin();
    bool ok = Must(cur.First(), "First");
    while (ok) {
      ASSERT_NE(it, model.end());
      ASSERT_EQ(it->first, Must(cur.rowid(), "rowid"));
      const ByteBuffer copy = Must(cur.CopyPayload(), "CopyPayload");
      const std::string got(reinterpret_cast<const char*>(copy.view().data()), copy.size().value());
      ASSERT_EQ(it->second, got);
      ++it;
      ok = Must(cur.Next(), "Next");
    }
    ASSERT_EQ(it, model.end());

    // Verify all 5 BtreeSeekModes across 100 targets
    for (int t = -210; t <= 210; t += 4) {
      const auto target = static_cast<std::int64_t>(t);
      const auto check_mode = [&](BtreeSeekMode mode, std::optional<std::int64_t> expected_key) {
        const bool found = Must(cur.Seek(target, mode), "Seek");
        ASSERT_EQ(expected_key.has_value(), found);
        if (found) {
          ASSERT_EQ(*expected_key, Must(cur.rowid(), "seek rowid"));
        }
      };
      const auto eq_it = model.find(target);
      check_mode(BtreeSeekMode::Equal,
                 eq_it == model.end() ? std::nullopt : std::optional{eq_it->first});
      const auto ge_it = model.lower_bound(target);
      check_mode(BtreeSeekMode::GreaterOrEqual,
                 ge_it == model.end() ? std::nullopt : std::optional{ge_it->first});
      const auto gt_it = model.upper_bound(target);
      check_mode(BtreeSeekMode::Greater,
                 gt_it == model.end() ? std::nullopt : std::optional{gt_it->first});
      check_mode(BtreeSeekMode::LessOrEqual,
                 gt_it == model.begin() ? std::nullopt : std::optional{std::prev(gt_it)->first});
      check_mode(BtreeSeekMode::Less,
                 ge_it == model.begin() ? std::nullopt : std::optional{std::prev(ge_it)->first});
    }
  }

  // Part B: Dense Index B-tree on 512-byte pages (heavily stresses BalanceNonroot + EditImpl!)
  {
    const std::array<IndexColumnOrder, 1> cols = {IndexColumnOrder{BinaryCollation()}};
    auto info = Must(IndexComparisonInfo::CopyOf(
                         cols, IndexKeyShape{.key_field_count = 1, .all_field_count = 2}),
                     "index info");
    auto idx = Must(ws.CreateIndexBtree(std::move(info)), "create index");
    std::map<std::int64_t, std::int64_t> model;

    for (int step = 0; step < 2000; ++step) {
      const auto key = static_cast<std::int64_t>(rng() % 600U) - 300;
      const int op = static_cast<int>(rng() % 100U);
      if (op < 70) {
        const std::array<SqlValue, 2> rec_vals = {SqlValue::Integer(key), SqlValue::Integer(step)};
        const ByteBuffer rec = Must(EncodeRecord(rec_vals), "enc idx");
        if (rng() % 2U == 0U) {
          const bool ins = Must(idx.InsertIfAbsentEncoded(rec.view()), "InsertIfAbsent");
          const bool exp = !model.contains(key);
          ASSERT_EQ(exp, ins);
          if (exp) {
            model[key] = step;
          }
        } else {
          const bool ins = Must(idx.InsertOrReplaceEncoded(rec.view()), "InsertOrReplace");
          const bool exp = !model.contains(key);
          ASSERT_EQ(exp, ins);
          model[key] = step;
        }
      } else {
        const std::array<SqlValue, 1> key_vals = {SqlValue::Integer(key)};
        const ByteBuffer key_enc = Must(EncodeRecord(key_vals), "enc del");
        const bool del = Must(idx.DeleteEncoded(key_enc.view()), "DeleteEncoded");
        ASSERT_EQ(model.erase(key) > 0U, del);
      }
    }

    auto cur =
        Must(IndexBtreeCursor::Open(*db, idx.root_page(), idx.comparison_info()), "open idx cur");
    auto it = model.begin();
    bool ok = Must(cur.First(), "idx First");
    while (ok) {
      ASSERT_NE(it, model.end());
      const ByteBuffer copy = Must(cur.CopyPayload(), "idx payload");
      const auto decoded = Must(DecodeRecord(copy.view()), "decode idx");
      ASSERT_EQ(2U, decoded.size());
      ASSERT_EQ(it->first, decoded[0].integer_value().value_or(0));
      ASSERT_EQ(it->second, decoded[1].integer_value().value_or(0));
      ++it;
      ok = Must(cur.Next(), "idx Next");
    }
    ASSERT_EQ(it, model.end());
  }
}

// ============================================================================
// Proof 4: BoundedTopN CheckCandidateValues vs Full-Sort Reference Refinement
// ============================================================================

TEST(FormalStorageInvariants, BoundedTopNCheckCandidateValuesMatchesFullReferenceSort) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(vfs, PagerOptions{.cache_capacity_pages = 256}),
                 "open mem db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");
  const auto factory =
      Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                           TemporaryStorageOptions{
                                               .mode = TemporaryStoreMode::Memory,
                                               .sorter_memory_threshold = ByteCount{4U << 20U},
                                           }),
           "factory");
  auto storage = Must(factory.CreateStatementStorage(), "storage");

  std::mt19937_64 rng{0x5345454400004004ULL};  // NOLINT(bugprone-random-generator-seed)
  const std::vector<SqlValue> pool = BoundarySqlValues();

  for (const std::size_t bound : {0U, 1U, 5U, 17U, 64U}) {
    for (const IndexSortDirection dir :
         {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
      for (const IndexNullPlacement np : {IndexNullPlacement::First, IndexNullPlacement::Last}) {
        RecordSorterDescriptor desc{
            .field_count = 3,
            .key_field_count = 2,
            .key_columns =
                {
                    IndexColumnOrder{NoCaseCollation(), dir, np},
                    IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                     IndexNullPlacement::First},
                },
        };
        RecordSorterDescriptor heap_desc = desc;
        heap_desc.prefer_in_memory_heap = true;
        auto top_n_fast = Must(storage.CreateTopN(desc, bound), "topn fast");
        auto top_n_heap = Must(storage.CreateTopN(heap_desc, bound), "topn heap");
        auto top_n_ref = Must(storage.CreateTopN(desc, bound), "topn ref");

        struct Item {
          std::vector<SqlValue> vals;
          std::size_t seq;
        };
        std::vector<Item> all_items;
        all_items.reserve(400U);

        for (std::size_t i = 0U; i < 400U; ++i) {
          std::vector<SqlValue> row;
          row.push_back(pool[rng() % pool.size()].Clone());
          row.push_back(SqlValue::Integer(static_cast<std::int64_t>(rng() % 12U)));
          row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));

          const std::span<const SqlValue> key_span{row.data(), 2U};
          const auto fast_res = Must(top_n_fast.CheckCandidateValues(key_span), "fast check");
          const auto heap_res = Must(top_n_heap.CheckCandidateValues(key_span), "heap check");
          const ByteBuffer key_buf = Must(EncodeRecord(key_span), "enc key");
          const auto ref_res =
              Must(top_n_ref.CheckCandidate(ByteBuffer::CopyOf(key_buf.view())), "ref check");
          ASSERT_EQ(fast_res, ref_res);
          ASSERT_EQ(heap_res, ref_res);

          if (fast_res == TopNCheckResult::Accepted) {
            const ByteBuffer rec_buf = Must(EncodeRecord(row), "enc rec");
            MustOk(top_n_fast.InsertEncoded(rec_buf.view()), "ins fast");
            MustOk(top_n_heap.InsertEncoded(rec_buf.view()), "ins heap");
            MustOk(top_n_ref.InsertEncoded(rec_buf.view()), "ins ref");
          }
          all_items.push_back(Item{.vals = std::move(row), .seq = i});
        }

        // Compare top_n_fast & top_n_heap vs top_n_ref AND vs full stable_sort
        MustOk(top_n_fast.Rewind(), "rewind fast");
        MustOk(top_n_heap.Rewind(), "rewind heap");
        MustOk(top_n_ref.Rewind(), "rewind ref");
        const std::array<RecordValueComparisonKey, 2> cmp_keys = {
            RecordValueComparisonKey{.field_index = 0, .ordering = desc.key_columns[0]},
            RecordValueComparisonKey{.field_index = 1, .ordering = desc.key_columns[1]},
        };
        std::ranges::stable_sort(all_items, [&](const Item& a, const Item& b) {
          const auto cmp = Must(CompareRecordValues(a.vals, b.vals, cmp_keys), "cmp");
          return cmp == std::weak_ordering::less;
        });

        const std::size_t expected_count = std::min(bound, all_items.size());
        for (std::size_t pos = 0U; pos < expected_count; ++pos) {
          ASSERT_EQ(BoundedTopNState::Positioned, top_n_fast.state());
          ASSERT_EQ(BoundedTopNState::Positioned, top_n_heap.state());
          ASSERT_EQ(BoundedTopNState::Positioned, top_n_ref.state());
          const RecordView rec_f = Must(top_n_fast.current_record(), "cur fast");
          const RecordView rec_h = Must(top_n_heap.current_record(), "cur heap");
          const RecordView rec_r = Must(top_n_ref.current_record(), "cur ref");
          ASSERT_TRUE(std::ranges::equal(rec_f.encoded(), rec_r.encoded()));
          ASSERT_TRUE(std::ranges::equal(rec_h.encoded(), rec_r.encoded()));

          const auto decoded = Must(DecodeRecord(rec_f.encoded()), "decode topn");
          ASSERT_EQ(3U, decoded.size());
          ASSERT_EQ(all_items[pos].vals[2].integer_value().value_or(-1),
                    decoded[2].integer_value().value_or(-2))
              << "bound=" << bound << " pos=" << pos;

          const bool nf = Must(top_n_fast.Next(), "next fast");
          const bool nh = Must(top_n_heap.Next(), "next heap");
          const bool nr = Must(top_n_ref.Next(), "next ref");
          ASSERT_EQ(nf, nr);
          ASSERT_EQ(nh, nr);
          ASSERT_EQ(pos + 1U < expected_count, nf);
        }
        EXPECT_EQ(BoundedTopNState::Exhausted, top_n_fast.state());
        EXPECT_EQ(BoundedTopNState::Exhausted, top_n_heap.state());
      }
    }
  }
}

TEST(FormalStorageInvariants, EphemeralRelationCooperativelySpillsUnderSiblingSorterPressure) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(vfs, PagerOptions{.cache_capacity_pages = 256}),
                 "open mem db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");

  // Tight 8 KiB file-spill budget shared between 2 EphemeralRelations and 2 RecordSorters
  // (mirrors wide-modifier-file with concurrent DISTINCT + ORDER BY aggregates).
  const auto factory =
      Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                           TemporaryStorageOptions{
                                               .mode = TemporaryStoreMode::File,
                                               .sorter_memory_threshold = ByteCount{8192},
                                           }),
           "factory");
  auto storage = Must(factory.CreateStatementStorage(), "storage");

  const EphemeralRelationDescriptor rel_desc{
      .field_count = 1,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation()}},
      .purpose = EphemeralRelationPurpose::Membership,
      .prefer_in_memory_hash = true,
  };
  const RecordSorterDescriptor sort_desc{
      .field_count = 2,
      .key_field_count = 1,
      .key_columns = {IndexColumnOrder{BinaryCollation()}},
  };

  auto rel1 = Must(storage.CreateEphemeralRelation(rel_desc), "rel1");
  auto rel2 = Must(storage.CreateEphemeralRelation(rel_desc), "rel2");
  auto srt1 = Must(storage.CreateRecordSorter(sort_desc), "srt1");
  auto srt2 = Must(storage.CreateRecordSorter(sort_desc), "srt2");

  for (std::int64_t i = 0; i < 400; ++i) {
    const std::string payload = "category-" + std::to_string(i % 150) + "-padding-payload";
    const std::array<SqlValue, 1> r1_vals = {SqlValue::Text(payload)};
    const ByteBuffer r1_enc = Must(EncodeRecord(r1_vals), "enc r1");
    (void)Must(rel1.InsertEncoded(r1_enc.view(), EphemeralInsertMode::KeepExisting), "ins rel1");

    const std::array<SqlValue, 1> r2_vals = {SqlValue::Integer(i % 80)};
    const ByteBuffer r2_enc = Must(EncodeRecord(r2_vals), "enc r2");
    (void)Must(rel2.InsertEncoded(r2_enc.view(), EphemeralInsertMode::KeepExisting), "ins rel2");

    const std::array<SqlValue, 2> s1_vals = {SqlValue::Integer(i), SqlValue::Text(payload)};
    MustOk(srt1.Insert(s1_vals), "ins srt1");

    const std::array<SqlValue, 2> s2_vals = {SqlValue::Integer(-i), SqlValue::Text(payload)};
    MustOk(srt2.Insert(s2_vals), "ins srt2");
  }

  EXPECT_EQ(150U, rel1.record_count());
  EXPECT_EQ(80U, rel2.record_count());
  EXPECT_EQ(400U, srt1.record_count());
  EXPECT_EQ(400U, srt2.record_count());
  EXPECT_TRUE(rel1.file_backed() || rel2.file_backed());
  EXPECT_GT(srt1.spilled_run_count() + srt2.spilled_run_count(), 0U);

  MustOk(srt1.Rewind(), "rewind srt1");
  std::size_t s1_count = 0U;
  while (srt1.state() == RecordSorterState::Positioned) {
    ++s1_count;
    if (!Must(srt1.Next(), "next srt1")) {
      break;
    }
  }
  EXPECT_EQ(400U, s1_count);

  MustOk(rel2.Rewind(), "rewind rel2");
  std::size_t r2_count = 0U;
  while (rel2.state() == EphemeralRelationState::Positioned) {
    ++r2_count;
    if (!Must(rel2.Next(), "next rel2")) {
      break;
    }
  }
  EXPECT_EQ(80U, r2_count);
}

// ============================================================================
// Proof 5: RecordSorter 64-bit Sortable Prefix Refinement Across All SQL Types
// ============================================================================

TEST(FormalStorageInvariants, RecordSorterSortablePrefixMatchesReferenceStableSortAcrossAllTypes) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenEphemeralMemory(vfs, PagerOptions{.cache_capacity_pages = 256}),
                 "open mem db");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");

  std::vector<SqlValue> boundary_pool;
  boundary_pool.emplace_back();  // NULL
  boundary_pool.push_back(SqlValue::Integer(std::numeric_limits<std::int64_t>::min()));
  constexpr auto kPow50 = static_cast<std::int64_t>(std::uint64_t{1} << 50U);
  constexpr auto kPow53 = static_cast<std::int64_t>(std::uint64_t{1} << 53U);
  boundary_pool.push_back(SqlValue::Integer(-kPow53 - 1));
  boundary_pool.push_back(SqlValue::Integer(-kPow53));
  boundary_pool.push_back(SqlValue::Integer(-kPow50));
  boundary_pool.push_back(SqlValue::Integer(-1));
  boundary_pool.push_back(SqlValue::Integer(0));
  boundary_pool.push_back(SqlValue::Integer(1));
  boundary_pool.push_back(SqlValue::Integer(kPow50));
  boundary_pool.push_back(SqlValue::Integer(kPow53 - 1));
  boundary_pool.push_back(SqlValue::Integer(kPow53));
  boundary_pool.push_back(SqlValue::Integer(kPow53 + 1));
  boundary_pool.push_back(SqlValue::Integer(std::numeric_limits<std::int64_t>::max()));
  boundary_pool.push_back(SqlValue::Real(-std::numeric_limits<double>::infinity()));
  boundary_pool.push_back(SqlValue::Real(-1e300));
  boundary_pool.push_back(SqlValue::Real(-1.5));
  boundary_pool.push_back(SqlValue::Real(-1.0));
  boundary_pool.push_back(SqlValue::Real(-std::numeric_limits<double>::denorm_min()));
  boundary_pool.push_back(SqlValue::Real(-0.0));
  boundary_pool.push_back(SqlValue::Real(0.0));
  boundary_pool.push_back(SqlValue::Real(std::numeric_limits<double>::denorm_min()));
  boundary_pool.push_back(SqlValue::Real(1.0));
  boundary_pool.push_back(SqlValue::Real(9223372036854775808.0));  // 2^63 > INT64_MAX
  boundary_pool.push_back(SqlValue::Real(std::numeric_limits<double>::infinity()));
  boundary_pool.push_back(SqlValue::Text(""));
  boundary_pool.push_back(SqlValue::Text(std::string("\0", 1)));
  boundary_pool.push_back(SqlValue::Text("a"));
  boundary_pool.push_back(SqlValue::Text(std::string("a\0", 2)));
  boundary_pool.push_back(SqlValue::Text("a "));
  boundary_pool.push_back(SqlValue::Text("A"));
  boundary_pool.push_back(SqlValue::Text("prefix7_alpha"));
  boundary_pool.push_back(SqlValue::Text("prefix7_beta"));
  boundary_pool.push_back(SqlValue::Blob(ByteBuffer::CopyOf(ByteView{})));
  {
    const std::array<std::byte, 8> b1{std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
                                      std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
                                      std::byte{0xff}, std::byte{0x00}};
    const std::array<std::byte, 8> b2{std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
                                      std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
                                      std::byte{0xff}, std::byte{0x01}};
    boundary_pool.push_back(SqlValue::Blob(ByteBuffer::CopyOf(b1)));
    boundary_pool.push_back(SqlValue::Blob(ByteBuffer::CopyOf(b2)));
  }

  std::mt19937_64 rng{0x5047'2026ULL};  // NOLINT(bugprone-random-generator-seed)
  for (const TemporaryStoreMode mode : {TemporaryStoreMode::Memory, TemporaryStoreMode::File}) {
    const auto factory =
        Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                             TemporaryStorageOptions{
                                                 .mode = mode,
                                                 .sorter_memory_threshold = ByteCount{4U << 20U},
                                             }),
             "factory");
    auto storage = Must(factory.CreateStatementStorage(), "storage");
    for (const Collation* coll : {&BinaryCollation(), &NoCaseCollation(), &RTrimCollation()}) {
      for (const IndexSortDirection dir :
           {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
        for (const IndexNullPlacement nulls :
             {IndexNullPlacement::First, IndexNullPlacement::Last}) {
          const RecordSorterDescriptor desc{
              .field_count = 3,
              .key_field_count = 2,
              .key_columns =
                  {
                      IndexColumnOrder{*coll, dir, nulls},
                      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                       IndexNullPlacement::First},
                  },
          };
          auto sorter = Must(storage.CreateRecordSorter(desc), "create sorter");
          struct Item {
            std::vector<SqlValue> row;
          };
          std::vector<Item> items;
          items.reserve(256U);
          for (std::size_t i = 0U; i < 256U; ++i) {
            std::vector<SqlValue> row;
            row.push_back(boundary_pool[rng() % boundary_pool.size()].Clone());
            row.push_back(boundary_pool[rng() % boundary_pool.size()].Clone());
            row.push_back(SqlValue::Integer(static_cast<std::int64_t>(i)));
            if ((i & 1U) == 0U) {
              MustOk(sorter.Insert(row), "insert span");
            } else {
              const ByteBuffer enc = Must(EncodeRecord(row), "enc");
              MustOk(sorter.InsertEncoded(enc.view()), "insert encoded");
            }
            items.push_back(Item{.row = std::move(row)});
          }
          const std::array<RecordValueComparisonKey, 2> cmp_keys = {
              RecordValueComparisonKey{.field_index = 0, .ordering = desc.key_columns[0]},
              RecordValueComparisonKey{.field_index = 1, .ordering = desc.key_columns[1]},
          };
          std::ranges::stable_sort(items, [&](const Item& a, const Item& b) {
            return Must(CompareRecordValues(a.row, b.row, cmp_keys), "cmp") ==
                   std::weak_ordering::less;
          });
          MustOk(sorter.Rewind(), "rewind");
          for (std::size_t pos = 0U; pos < items.size(); ++pos) {
            ASSERT_EQ(RecordSorterState::Positioned, sorter.state());
            const RecordView rec = Must(sorter.current_record(), "cur");
            const auto dec = Must(DecodeRecord(rec.encoded()), "dec");
            ASSERT_EQ(3U, dec.size());
            ASSERT_EQ(items[pos].row[2].integer_value().value_or(-1),
                      dec[2].integer_value().value_or(-2))
                << "pos=" << pos;
            const bool has_next = Must(sorter.Next(), "next");
            ASSERT_EQ(pos + 1U < items.size(), has_next);
          }
          EXPECT_EQ(RecordSorterState::Exhausted, sorter.state());
        }
      }
    }
  }
}

// ============================================================================
// Proof 6: Rightmost-Leaf Table Insert & Fast Index Append Refinement vs std::map
// ============================================================================

TEST(FormalStorageInvariants, RightmostLeafTableInsertAndFastIndexAppendRefineStdMap) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenWritable(vfs, "/rightmost_model.db",
                                             WritablePagerOptions{
                                                 .pager = PagerOptions{.cache_capacity_pages = 512},
                                                 .journal = {},
                                             }),
                 "open writable");
  MustOk(db->pager().BeginRead(), "BeginRead");
  MustOk(db->pager().BeginWrite(), "BeginWrite");
  auto ws = Must(BtreeWriteSession::Open(*db), "Open ws");
  MustOk(ws.InitializeDatabase(), "InitDb");
  auto tbl = Must(ws.CreateTableBtree(), "CreateTable");
  const auto idx_info = Must(IndexComparisonInfo::CopyOf(std::array<IndexColumnOrder, 2>{
                                 IndexColumnOrder{}, IndexColumnOrder{}}),
                             "idx info");
  auto idx = Must(ws.CreateIndexBtree(idx_info), "CreateIndex");

  std::map<std::int64_t, std::string> model;
  // Phase 1: 1,200 sequential rightmost appends spanning multiple leaf splits & tree depth growth.
  for (std::int64_t id = 1; id <= 1200; ++id) {
    const std::string payload = "row_" + std::to_string(id) + "_payload_0123456789";
    const ByteBuffer rec = Must(
        EncodeRecord(std::array<SqlValue, 2>{SqlValue::Integer(id * 7), SqlValue::Text(payload)}),
        "enc");
    MustOk(tbl.Insert(id, rec.view(), BtreeInsertMode::InsertOnly), "seq insert");
    model[id] = payload;
  }
  // Phase 2: Interleave non-rightmost delete, savepoint rollback, and more rightmost appends.
  const auto sp = Must(db->pager().CreateSavepoint(), "sp");
  for (std::int64_t id = 1201; id <= 1350; ++id) {
    const ByteBuffer rec =
        Must(EncodeRecord(std::array<SqlValue, 2>{SqlValue::Integer(id), SqlValue::Text("tmp")}),
             "enc tmp");
    MustOk(tbl.Insert(id, rec.view(), BtreeInsertMode::InsertOnly), "sp insert");
  }
  MustOk(db->RollbackToSavepoint(sp), "rollback sp");
  // Savepoint rollback advances write generation; reopen writer session and handles.
  const PageNumber tbl_root = tbl.root_page();
  const PageNumber idx_root = idx.root_page();
  ws = Must(BtreeWriteSession::Open(*db), "reopen ws");
  tbl = Must(ws.OpenTableBtree(tbl_root), "reopen tbl");
  idx = Must(ws.OpenIndexBtree(idx_root, idx_info), "reopen idx");
  for (std::int64_t id = 1201; id <= 1250; ++id) {
    const std::string payload = "post_sp_" + std::to_string(id);
    const ByteBuffer rec = Must(
        EncodeRecord(std::array<SqlValue, 2>{SqlValue::Integer(id * 7), SqlValue::Text(payload)}),
        "enc post sp");
    MustOk(tbl.Insert(id, rec.view(), BtreeInsertMode::InsertOnly), "post sp insert");
    model[id] = payload;
  }
  // Delete some rows including the max rowid, then re-append.
  ASSERT_TRUE(Must(tbl.Delete(1250), "del max"));
  model.erase(1250);
  ASSERT_TRUE(Must(tbl.Delete(500), "del mid"));
  model.erase(500);
  {
    const std::string payload = "re_1250";
    const ByteBuffer rec =
        Must(EncodeRecord(std::array<SqlValue, 2>{SqlValue::Integer(std::int64_t{1250} * 7),
                                                  SqlValue::Text(payload)}),
             "enc re");
    MustOk(tbl.Insert(1250, rec.view(), BtreeInsertMode::InsertOnly), "re insert");
    model[1250] = payload;
  }

  // Verify table B-tree matches std::map row-for-row.
  {
    auto cur = Must(TableBtreeCursor::Open(*db, tbl.root_page()), "open tbl cur");
    ASSERT_TRUE(Must(cur.First(), "first"));
    auto it = model.begin();
    while (true) {
      ASSERT_NE(it, model.end());
      EXPECT_EQ(it->first, Must(cur.rowid(), "rowid"));
      const ByteBuffer pay = Must(cur.CopyPayload(), "copy");
      const auto dec = Must(DecodeRecord(pay.view()), "dec");
      ASSERT_EQ(2U, dec.size());
      EXPECT_EQ(it->second, dec[1].text_value().value_or(Utf8View{}).bytes());
      ++it;
      if (!Must(cur.Next(), "next")) {
        break;
      }
    }
    EXPECT_EQ(it, model.end());
  }

  // Phase 3: IndexBtreeAppendCursor fast leaf append across 1,500 sorted entries (multiple splits).
  {
    auto app = Must(idx.OpenAppendCursor(), "open append");
    for (std::int64_t i = 1; i <= 1500; ++i) {
      const ByteBuffer rec = Must(
          EncodeRecord(std::array<SqlValue, 2>{SqlValue::Integer(i / 3), SqlValue::Integer(i)}),
          "enc idx");
      const RecordView view = Must(RecordView::Parse(rec.view()), "parse idx");
      MustOk(app.AppendSorted(view), "append sorted");
    }
  }
  {
    auto icur = Must(IndexBtreeCursor::Open(*db, idx.root_page(), idx_info), "open idx cur");
    ASSERT_TRUE(Must(icur.First(), "idx first"));
    std::int64_t expected_i = 1;
    while (true) {
      const ByteBuffer pay = Must(icur.CopyPayload(), "idx copy");
      const auto dec = Must(DecodeRecord(pay.view()), "idx dec");
      ASSERT_EQ(2U, dec.size());
      EXPECT_EQ(expected_i / 3, dec[0].integer_value().value_or(-1));
      EXPECT_EQ(expected_i, dec[1].integer_value().value_or(-1));
      ++expected_i;
      if (!Must(icur.Next(), "idx next")) {
        break;
      }
    }
    EXPECT_EQ(1501, expected_i);
  }
  MustOk(db->pager().Commit(), "commit");
  MustOk(db->pager().EndRead(), "end read");
}

// ============================================================================
// Proof 7: Fast Encoded Index Record Comparison & IndexBtreeCursor Seek/Reuse
// Verifies CompareEncodedIndexRecord, TrySearchIndexInt64, TryCompareIndexCellInt64,
// and CloseForReuse()/Reopen() against reference RecordView::Parse +
// CompareIndexRecord and an independent std::vector sorted oracle across all
// integer widths, NULL/REAL/NaN/TEXT/BLOB, ASC/DESC, NULLS FIRST/LAST, collations,
// schema formats 1 & 4, and malformed records.
// ============================================================================

TEST(FormalStorageInvariants, IndexSeekAndEncodedComparisonRefineReferenceModel) {
  // Part A: Exhaustive CompareEncodedIndexRecord vs RecordView::Parse + CompareIndexRecord.
  std::vector<SqlValue> boundary_values;
  boundary_values.emplace_back();
  constexpr std::array<std::int64_t, 19> kBoundaryInts{
      std::numeric_limits<std::int64_t>::min(),
      -140737488355328LL,
      -2147483648LL,
      -8388608LL,
      -32768LL,
      -128LL,
      -1LL,
      0LL,
      1LL,
      127LL,
      128LL,
      32767LL,
      32768LL,
      8388607LL,
      8388608LL,
      2147483647LL,
      2147483648LL,
      140737488355327LL,
      std::numeric_limits<std::int64_t>::max(),
  };
  for (const std::int64_t v : kBoundaryInts) {
    boundary_values.push_back(SqlValue::Integer(v));
  }
  boundary_values.push_back(SqlValue::Real(-0.0));
  boundary_values.push_back(SqlValue::Real(0.0));
  boundary_values.push_back(SqlValue::Real(1.0));
  boundary_values.push_back(SqlValue::Real(-128.5));
  boundary_values.push_back(SqlValue::Real(9007199254740992.0));
  boundary_values.push_back(SqlValue::Text(""));
  boundary_values.push_back(SqlValue::Text("A"));
  boundary_values.push_back(SqlValue::Text("a"));
  boundary_values.push_back(SqlValue::Text("a   "));
  boundary_values.push_back(SqlValue::Blob(ByteBuffer{}));
  {
    const std::array<std::byte, 2> raw{std::byte{0x00}, std::byte{0xFF}};
    boundary_values.push_back(SqlValue::Blob(ByteBuffer::CopyOf(ByteView{raw})));
  }

  const std::array<const Collation*, 3> collations{&BinaryCollation(), &NoCaseCollation(),
                                                   &RTrimCollation()};
  const std::array<EqualPrefixResult, 3> biases{
      EqualPrefixResult::Less, EqualPrefixResult::Equivalent, EqualPrefixResult::Greater};
  const std::array<DatabaseSchemaFormat, 2> formats{DatabaseSchemaFormat::Four,
                                                    DatabaseSchemaFormat::One};

  // Test 2-field records (hdr == 3 path) and 3-field records (general small-header path).
  for (const DatabaseSchemaFormat sf : formats) {
    const RecordCodecOptions opts{.schema_format = sf};
    for (std::size_t i = 0; i < boundary_values.size(); ++i) {
      const std::array<SqlValue, 2> rec2{boundary_values[i].Clone(),
                                         SqlValue::Integer(static_cast<std::int64_t>(i + 1U))};
      const ByteBuffer enc2 = Must(EncodeRecord(rec2, opts), "enc2");
      const RecordView ref_view2 = Must(RecordView::Parse(enc2.view(), opts), "parse2");

      const std::array<SqlValue, 3> rec3{
          boundary_values[i].Clone(),
          boundary_values[(i * 7U + 3U) % boundary_values.size()].Clone(),
          SqlValue::Integer(static_cast<std::int64_t>(i + 100U))};
      const ByteBuffer enc3 = Must(EncodeRecord(rec3, opts), "enc3");
      const RecordView ref_view3 = Must(RecordView::Parse(enc3.view(), opts), "parse3");

      for (std::size_t j = 0; j < boundary_values.size(); j += 3U) {
        const std::array<SqlValue, 1> key1{boundary_values[j].Clone()};
        for (const Collation* coll : collations) {
          for (const IndexSortDirection dir :
               {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
            for (const IndexNullPlacement np :
                 {IndexNullPlacement::First, IndexNullPlacement::Last}) {
              const std::array<IndexColumnOrder, 2> cols{
                  IndexColumnOrder{*coll, dir, np},
                  IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                                   IndexNullPlacement::First},
              };
              for (const EqualPrefixResult bias : biases) {
                const auto fast =
                    Must(CompareEncodedIndexRecord(enc2.view(), key1, cols, bias, opts), "fast2");
                const auto ref = Must(CompareIndexRecord(ref_view2, key1, cols, bias), "ref2");
                ASSERT_EQ(ref.ordering, fast.ordering);
                ASSERT_EQ(ref.equivalent_prefix, fast.equivalent_prefix);
              }
            }
          }
        }
        const std::array<SqlValue, 2> key2{
            boundary_values[j].Clone(), boundary_values[(j + 1U) % boundary_values.size()].Clone()};
        const std::array<IndexColumnOrder, 3> cols3{
            IndexColumnOrder{NoCaseCollation(), IndexSortDirection::Descending,
                             IndexNullPlacement::Last},
            IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                             IndexNullPlacement::First},
            IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                             IndexNullPlacement::First},
        };
        const auto fast3 = Must(
            CompareEncodedIndexRecord(enc3.view(), key2, cols3, EqualPrefixResult::Greater, opts),
            "fast3");
        const auto ref3 =
            Must(CompareIndexRecord(ref_view3, key2, cols3, EqualPrefixResult::Greater), "ref3");
        ASSERT_EQ(ref3.ordering, fast3.ordering);
        ASSERT_EQ(ref3.equivalent_prefix, fast3.equivalent_prefix);
      }
    }
  }

  // Verify manually encoded NaN (serial type 7) compares identically to NULL.
  {
    const std::array<std::byte, 12> nan_rec{
        std::byte{0x03}, std::byte{0x07}, std::byte{0x01}, std::byte{0x7F},
        std::byte{0xF8}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x2A},
    };
    const std::array<IndexColumnOrder, 2> cols{
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const std::array<SqlValue, 1> null_key{SqlValue{}};
    const std::array<SqlValue, 1> int_key{SqlValue::Integer(0)};
    const RecordView ref_view = Must(RecordView::Parse(ByteView{nan_rec}), "nan parse");
    for (const auto& k :
         {std::span<const SqlValue>{null_key}, std::span<const SqlValue>{int_key}}) {
      const auto fast = Must(CompareEncodedIndexRecord(ByteView{nan_rec}, k, cols), "nan fast");
      const auto ref = Must(CompareIndexRecord(ref_view, k, cols), "nan ref");
      EXPECT_EQ(ref.ordering, fast.ordering);
      EXPECT_EQ(ref.equivalent_prefix, fast.equivalent_prefix);
    }
  }

  // Verify malformed records produce identical error rejection.
  {
    const std::array<IndexColumnOrder, 2> cols{IndexColumnOrder{}, IndexColumnOrder{}};
    const std::array<SqlValue, 1> key{SqlValue::Integer(1)};
    const std::array<std::byte, 4> trailing{std::byte{0x03}, std::byte{0x01}, std::byte{0x01},
                                            std::byte{0x00}};
    const std::array<std::byte, 3> reserved{std::byte{0x03}, std::byte{0x0A}, std::byte{0x01}};
    const std::array<std::byte, 3> fmt1_const{std::byte{0x03}, std::byte{0x08}, std::byte{0x08}};
    EXPECT_FALSE(CompareEncodedIndexRecord(ByteView{trailing}, key, cols).has_value());
    EXPECT_FALSE(CompareEncodedIndexRecord(ByteView{reserved}, key, cols).has_value());
    EXPECT_FALSE(
        CompareEncodedIndexRecord(ByteView{fmt1_const}, key, cols, EqualPrefixResult::Equivalent,
                                  RecordCodecOptions{.schema_format = DatabaseSchemaFormat::One})
            .has_value());
  }

  // Part B: Multi-level ASC & DESC IndexBtreeCursor Seek + CompareCurrent + CloseForReuse/Reopen.
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenWritable(
                     vfs, "/formal_index_seek.db",
                     WritablePagerOptions{
                         .pager = PagerOptions{.empty_database_page_size = ByteCount{512},
                                               .cache_capacity_pages = 256},
                         .journal = {},
                     }),
                 "open idx seek db");
  MustOk(db->pager().BeginRead(), "begin read");
  MustOk(db->pager().BeginWrite(), "begin write");
  auto ws = Must(BtreeWriteSession::Open(*db), "open ws");
  MustOk(ws.InitializeDatabase(), "init");

  const std::array<IndexColumnOrder, 2> asc_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const std::array<IndexColumnOrder, 2> desc_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending, IndexNullPlacement::Last},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const auto asc_info = Must(IndexComparisonInfo::CopyOf(asc_cols), "asc info");
  const auto desc_info = Must(IndexComparisonInfo::CopyOf(desc_cols), "desc info");
  auto asc_idx = Must(ws.CreateIndexBtree(asc_info), "create asc idx");
  auto desc_idx = Must(ws.CreateIndexBtree(desc_info), "create desc idx");

  std::vector<std::pair<std::int64_t, std::int64_t>> entries;
  entries.reserve(1000);
  std::mt19937_64 rng{0x1D3C5EED2026ULL};  // NOLINT(bugprone-random-generator-seed)
  const std::array<std::int64_t, 12> specials{std::numeric_limits<std::int64_t>::min(),
                                              -32768,
                                              -128,
                                              -1,
                                              0,
                                              1,
                                              127,
                                              128,
                                              32767,
                                              8388608,
                                              140737488355327LL,
                                              std::numeric_limits<std::int64_t>::max()};
  for (std::size_t i = 0; i < specials.size(); ++i) {
    entries.emplace_back(specials[i], static_cast<std::int64_t>(i + 1U));
    entries.emplace_back(specials[i], static_cast<std::int64_t>(i + 1001U));
  }
  for (std::int64_t rid = 2000; rid < 2900; ++rid) {
    const std::int64_t k = static_cast<std::int64_t>(rng() % 300U) - 150;
    entries.emplace_back(k, rid);
  }
  for (const auto& [k, rid] : entries) {
    const std::array<SqlValue, 2> vals{SqlValue::Integer(k), SqlValue::Integer(rid)};
    MustOk(asc_idx.Insert(vals), "ins asc");
    MustOk(desc_idx.Insert(vals), "ins desc");
  }

  const auto verify_index = [&](PageNumber root, const IndexComparisonInfo& info, bool desc) {
    auto sorted = entries;
    std::ranges::sort(sorted, [desc](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return desc ? (a.first > b.first) : (a.first < b.first);
      }
      return a.second < b.second;
    });
    auto cur = Must(IndexBtreeCursor::Open(*db, root, info), "open cur");
    for (int round = 0; round < 2; ++round) {
      if (round == 1) {
        cur.CloseForReuse();
        MustOk(cur.Reopen(*db, root), "reopen preserving info");
      }
      for (int probe = 0; probe < 120; ++probe) {
        const std::int64_t q = (probe < 12) ? specials[static_cast<std::size_t>(probe)]
                                            : (static_cast<std::int64_t>(rng() % 340U) - 170);
        const std::array<SqlValue, 1> qkey{SqlValue::Integer(q)};
        for (const BtreeSeekMode mode :
             {BtreeSeekMode::Equal, BtreeSeekMode::GreaterOrEqual, BtreeSeekMode::Greater,
              BtreeSeekMode::LessOrEqual, BtreeSeekMode::Less}) {
          const bool found = Must(cur.Seek(qkey, mode), "seek");
          // Compute exact expected match in `sorted` under `desc`.
          const auto cmp_key = [desc, q](std::int64_t lv) {
            const int c = lv < q ? -1 : (lv > q ? 1 : 0);
            return desc ? -c : c;
          };
          std::optional<std::pair<std::int64_t, std::int64_t>> expected;
          if (mode == BtreeSeekMode::Equal) {
            const auto it =
                std::ranges::find_if(sorted, [&](const auto& e) { return cmp_key(e.first) == 0; });
            if (it != sorted.end()) {
              expected = *it;
            }
          } else if (mode == BtreeSeekMode::GreaterOrEqual) {
            const auto it =
                std::ranges::find_if(sorted, [&](const auto& e) { return cmp_key(e.first) >= 0; });
            if (it != sorted.end()) {
              expected = *it;
            }
          } else if (mode == BtreeSeekMode::Greater) {
            const auto it =
                std::ranges::find_if(sorted, [&](const auto& e) { return cmp_key(e.first) > 0; });
            if (it != sorted.end()) {
              expected = *it;
            }
          } else if (mode == BtreeSeekMode::LessOrEqual) {
            for (const auto& e : std::views::reverse(sorted)) {
              if (cmp_key(e.first) <= 0) {
                expected = e;
                break;
              }
            }
          } else {
            for (const auto& e : std::views::reverse(sorted)) {
              if (cmp_key(e.first) < 0) {
                expected = e;
                break;
              }
            }
          }
          ASSERT_EQ(expected.has_value(), found) << "desc=" << desc << " q=" << q;
          if (found) {
            const ByteBuffer pay = Must(cur.CopyPayload(), "copy");
            const auto dec = Must(DecodeRecord(pay.view()), "dec");
            ASSERT_EQ(2U, dec.size());
            const std::int64_t got_k = dec[0].integer_value().value_or(0);
            const std::int64_t got_rid = dec[1].integer_value().value_or(0);
            EXPECT_EQ(expected->first, got_k);
            if (mode != BtreeSeekMode::Equal) {
              EXPECT_EQ(expected->second, got_rid);
            }
            const auto cmp_cur = Must(cur.CompareCurrent(qkey), "compare current");
            const int exp_c = cmp_key(got_k);
            EXPECT_EQ(exp_c < 0 ? std::weak_ordering::less
                                : (exp_c > 0 ? std::weak_ordering::greater
                                             : std::weak_ordering::equivalent),
                      cmp_cur);
          }
        }
      }
    }
  };

  verify_index(asc_idx.root_page(), asc_info, false);
  verify_index(desc_idx.root_page(), desc_info, true);

  MustOk(db->pager().Commit(), "commit");
  MustOk(db->pager().EndRead(), "end read");
}

// ============================================================================
// Proof 8: TableBtreeWriter::UpdateExisting (Fast Same-Size In-Place Overwrite
//          + Peer Cursor Fencing + Overflow/Resize Fallback + Rollback)
//          Refines std::map<int64_t, vector<byte>>
// ============================================================================

TEST(FormalStorageInvariants, TableBtreeUpdateExistingRefinesReferenceModel) {
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenWritable(
                     vfs, "/formal_update_existing.db",
                     WritablePagerOptions{
                         .pager = PagerOptions{.empty_database_page_size = ByteCount{512},
                                               .cache_capacity_pages = 32},
                         .journal = {},
                     }),
                 "open db");
  MustOk(db->pager().BeginRead(), "begin read");
  MustOk(db->pager().BeginWrite(), "begin write");
  auto session = Must(BtreeWriteSession::Open(*db), "open session");
  MustOk(session.InitializeDatabase(), "init db");
  auto table = Must(session.CreateTableBtree(), "create table");
  const PageNumber root = table.root_page();

  const auto make_payload = [](std::size_t size, std::uint8_t seed) -> ByteBuffer {
    ByteBuffer buf{ByteCount{size}};
    for (std::size_t i = 0U; i < size; ++i) {
      buf.mutable_view()[i] = static_cast<std::byte>((seed + i * 31U) & 0xFFU);
    }
    return buf;
  };

  const auto verify_matches_model =
      [&](const std::map<std::int64_t, std::vector<std::byte>>& model) {
        auto cur = Must(TableBtreeCursor::Open(*db, root), "open verify cursor");
        bool has_row = Must(cur.First(), "first");
        for (const auto& [rid, expected] : model) {
          ASSERT_TRUE(has_row) << "missing rowid=" << rid;
          EXPECT_EQ(rid, Must(cur.rowid(), "rowid"));
          const ByteBuffer got = Must(cur.CopyPayload(), "copy payload");
          ASSERT_EQ(expected.size(), got.size().value()) << "size mismatch rowid=" << rid;
          EXPECT_TRUE(std::ranges::equal(expected, got.view())) << "bytes mismatch rowid=" << rid;
          has_row = Must(cur.Next(), "next");
        }
        EXPECT_FALSE(has_row);
      };

  // Phase 1: Empty table UpdateExisting must return false and leave table empty.
  const ByteBuffer tiny = make_payload(12U, 1U);
  EXPECT_FALSE(Must(table.UpdateExisting(1, tiny.view()), "update empty"));
  std::map<std::int64_t, std::vector<std::byte>> model;
  verify_matches_model(model);

  // Phase 2: Populate multi-level B-tree (360 rows with 512-byte pages => 3 levels).
  std::mt19937_64 rng{0xE11A5EED2026ULL};  // NOLINT(bugprone-random-generator-seed)
  for (std::int64_t rid = 1; rid <= 360; ++rid) {
    const std::size_t sz = (rid % 25 == 0) ? 700U : (20U + static_cast<std::size_t>(rid % 17));
    const ByteBuffer pay =
        make_payload(sz, static_cast<std::uint8_t>(static_cast<std::uint64_t>(rid) & 0xFFU));
    MustOk(table.Insert(rid, pay.view()), "initial insert");
    model[rid] = std::vector<std::byte>(pay.view().begin(), pay.view().end());
  }
  verify_matches_model(model);

  // Phase 3: Open a peer TableBtreeCursor while executing same-size local updates,
  // growing/shrinking local updates, overflow<->local transitions, and missing rowids.
  {
    auto peer = Must(TableBtreeCursor::Open(*db, root), "open peer");
    ASSERT_TRUE(Must(peer.Seek(180, BtreeSeekMode::Equal), "peer seek 180"));

    // Update the EXACT row the peer cursor is sitting on (same-size local in-place).
    const std::size_t peer_sz = model[180].size();
    const ByteBuffer updated_180 = make_payload(peer_sz, 0xA5U);
    ASSERT_TRUE(Must(table.UpdateExisting(180, updated_180.view()), "update peer row same size"));
    model[180] = std::vector<std::byte>(updated_180.view().begin(), updated_180.view().end());
    // Peer must transparently restore and observe the new payload!
    EXPECT_EQ(180, Must(peer.rowid(), "peer rowid after update"));
    const ByteBuffer peer_got = Must(peer.CopyPayload(), "peer payload after update");
    EXPECT_TRUE(std::ranges::equal(model[180], peer_got.view()));

    // Missing rowid must return false and preserve peer position.
    EXPECT_FALSE(Must(table.UpdateExisting(9999, tiny.view()), "update missing with peer"));
    EXPECT_FALSE(Must(table.UpdateExisting(-42, tiny.view()), "update negative missing"));
    EXPECT_EQ(180, Must(peer.rowid(), "peer rowid after miss"));
  }

  // Phase 4: Randomized mixed operations: same-size local, different-size local,
  // overflow-to-same-size-overflow, overflow-to-local, local-to-overflow, and rightmost inserts.
  std::int64_t next_append_rid = 361;
  for (std::uint32_t step = 0U; step < 300U; ++step) {
    const std::uint64_t op = rng() % 10U;
    if (op < 4U) {
      // Same-size overwrite (exercises TryFastTableReplaceInPlace on local cells,
      // and clean fallback on overflow cells).
      const auto rid = static_cast<std::int64_t>((rng() % 360U) + 1U);
      const std::size_t sz = model[rid].size();
      const ByteBuffer pay = make_payload(sz, static_cast<std::uint8_t>((step + 17U) & 0xFFU));
      ASSERT_TRUE(Must(table.UpdateExisting(rid, pay.view()), "same-size update"));
      model[rid] = std::vector<std::byte>(pay.view().begin(), pay.view().end());
    } else if (op < 7U) {
      // Resize local <-> local or local <-> overflow.
      const auto rid = static_cast<std::int64_t>((rng() % 360U) + 1U);
      const std::array<std::size_t, 6> sizes{0U, 1U, 15U, 48U, 620U, 1100U};
      const std::size_t sz = sizes[static_cast<std::size_t>(rng() % sizes.size())];
      const ByteBuffer pay = make_payload(sz, static_cast<std::uint8_t>((step + 53U) & 0xFFU));
      ASSERT_TRUE(Must(table.UpdateExisting(rid, pay.view()), "resize update"));
      model[rid] = std::vector<std::byte>(pay.view().begin(), pay.view().end());
    } else if (op < 9U) {
      // Rightmost append interleaved with UpdateExisting to prove hint soundness.
      const ByteBuffer pay = make_payload(24U, static_cast<std::uint8_t>(step & 0xFFU));
      MustOk(table.Insert(next_append_rid, pay.view()), "interleaved append");
      model[next_append_rid] = std::vector<std::byte>(pay.view().begin(), pay.view().end());
      ++next_append_rid;
    } else {
      // Missing rowid probe.
      const std::int64_t missing_rid = next_append_rid + 500 + static_cast<std::int64_t>(step);
      EXPECT_FALSE(Must(table.UpdateExisting(missing_rid, tiny.view()), "missing probe"));
    }
  }
  verify_matches_model(model);

  // Phase 5: Savepoint rollback after fast same-size in-place overwrites must restore
  // the exact pre-savepoint bytes via pager journaling.
  const auto saved_model = model;
  const JournalSavepointId sp = Must(db->pager().CreateSavepoint(), "create sp");
  for (std::int64_t rid = 1; rid <= 360; rid += 7) {
    const std::size_t sz = model[rid].size();
    const ByteBuffer pay = make_payload(sz, 0xEEU);
    ASSERT_TRUE(Must(table.UpdateExisting(rid, pay.view()), "sp update"));
  }
  MustOk(db->RollbackToSavepoint(sp), "rollback sp");
  MustOk(db->pager().ReleaseSavepoint(sp), "release sp");
  verify_matches_model(saved_model);

  MustOk(db->pager().Commit(), "commit");
  MustOk(db->pager().EndRead(), "end read");

  // Reopen cleanly from persisted VFS bytes and verify exact final image.
  auto reopened_db = Must(BtreeDatabase::Open(vfs, "/formal_update_existing.db",
                                              PagerOptions{.cache_capacity_pages = 32}),
                          "reopen db");
  MustOk(reopened_db->pager().BeginRead(), "reopen begin read");
  {
    auto cur = Must(TableBtreeCursor::Open(*reopened_db, root), "reopen cursor");
    bool has_row = Must(cur.First(), "reopen first");
    for (const auto& [rid, expected] : saved_model) {
      ASSERT_TRUE(has_row);
      EXPECT_EQ(rid, Must(cur.rowid(), "reopen rowid"));
      const ByteBuffer got = Must(cur.CopyPayload(), "reopen payload");
      EXPECT_TRUE(std::ranges::equal(expected, got.view()));
      has_row = Must(cur.Next(), "reopen next");
    }
    EXPECT_FALSE(has_row);
  }
  MustOk(reopened_db->pager().EndRead(), "reopen end read");
}

// ============================================================================
// Proof 9: RecordSorter Zero-Alloc Stack LSD Radix Sort + Inline Local
//          TEXT/BLOB Record Decoding Refine Reference Stable Sort & RecordView
// ============================================================================

TEST(FormalStorageInvariants, RecordSorterRadixAndInlineFieldDecodeRefineReferenceModel) {
  // Part A: Exhaustive TryReadLocalScalar & TryReadInlineRecordField vs RecordView::Parse.
  std::vector<SqlValue> fields;
  fields.emplace_back();  // NULL
  fields.push_back(SqlValue::Integer(0));
  fields.push_back(SqlValue::Integer(1));
  fields.push_back(SqlValue::Integer(-128));
  fields.push_back(SqlValue::Integer(32767));
  fields.push_back(SqlValue::Integer(-8388608));
  fields.push_back(SqlValue::Integer(2147483647));
  fields.push_back(SqlValue::Integer(std::int64_t{140737488355327LL}));
  fields.push_back(SqlValue::Integer(std::numeric_limits<std::int64_t>::min()));
  fields.push_back(SqlValue::Real(-3.25));
  fields.push_back(SqlValue::Text(""));
  fields.push_back(SqlValue::Text("hello_world_0123456789"));
  fields.push_back(SqlValue::Text(std::string(57U, 'T')));  // max 1-byte serial type (127)
  fields.push_back(SqlValue::Text(std::string(58U, 'L')));  // 2-byte serial type -> kFallback
  fields.push_back(SqlValue::Blob(ByteBuffer{}));
  const std::array<std::byte, 4> blob_raw{std::byte{0x00}, std::byte{0xde}, std::byte{0xad},
                                          std::byte{0xff}};
  fields.push_back(SqlValue::Blob(ByteBuffer::CopyOf(ByteView{blob_raw})));
  fields.push_back(SqlValue::Blob(ByteBuffer{ByteCount{57}}));
  fields.push_back(SqlValue::Blob(ByteBuffer{ByteCount{58}}));

  for (const DatabaseSchemaFormat fmt : {DatabaseSchemaFormat::One, DatabaseSchemaFormat::Four}) {
    const RecordCodecOptions opts{.schema_format = fmt};
    const bool allow_fmt4 = fmt >= DatabaseSchemaFormat::Four;
    // Test 1-byte header records (all fields <= 57 bytes).
    std::vector<SqlValue> small_row;
    for (std::size_t i = 0U; i < fields.size(); ++i) {
      if (i != 13U && i != 17U) {
        small_row.push_back(fields[i].Clone());
      }
    }
    const ByteBuffer encoded = Must(EncodeRecord(small_row, opts), "enc small");
    const RecordView ref_view = Must(RecordView::Parse(encoded.view(), opts), "ref parse");
    RecordColumnLayout layout;
    MustOk(layout.Prepare(small_row.size()), "prepare layout");
    for (std::size_t i = 0U; i < small_row.size(); ++i) {
      const RecordFieldView ref_field = Must(ref_view.field(i), "ref field");
      const FastRecordScalar s1 = layout.TryReadLocalScalar(encoded.view(), i, i > 0U, allow_fmt4);
      const FastRecordScalar s2 = TryReadInlineRecordField(encoded.view(), i, allow_fmt4);
      ASSERT_EQ(s1.kind, s2.kind) << "field=" << i;
      ASSERT_NE(FastRecordScalarKind::Fallback, s1.kind) << "field=" << i;
      switch (ref_field.type()) {
        case SqlValueType::Null:
          EXPECT_EQ(FastRecordScalarKind::Null, s1.kind);
          break;
        case SqlValueType::Integer:
          EXPECT_EQ(FastRecordScalarKind::Integer, s1.kind);
          EXPECT_EQ(ref_field.integer_value(), s1.integer_value);
          EXPECT_EQ(ref_field.integer_value(), s2.integer_value);
          break;
        case SqlValueType::Real:
          EXPECT_EQ(FastRecordScalarKind::Real, s1.kind);
          EXPECT_EQ(ref_field.real_value(), s1.real_value);
          EXPECT_EQ(ref_field.real_value(), s2.real_value);
          break;
        case SqlValueType::Text: {
          EXPECT_EQ(FastRecordScalarKind::Text, s1.kind);
          const auto tv = ref_field.text_value();
          ASSERT_TRUE(tv.has_value());
          EXPECT_EQ(tv->bytes(), AsStringView(s1.bytes_value));
          EXPECT_EQ(tv->bytes(), AsStringView(s2.bytes_value));
          break;
        }
        case SqlValueType::Blob: {
          EXPECT_EQ(FastRecordScalarKind::Blob, s1.kind);
          const auto bv = ref_field.blob_value();
          ASSERT_TRUE(bv.has_value());
          EXPECT_TRUE(std::ranges::equal(*bv, s1.bytes_value));
          EXPECT_TRUE(std::ranges::equal(*bv, s2.bytes_value));
          break;
        }
      }
    }
    // 58-byte text / blob (2-byte serial type varint) now decodes directly on the fast path,
    // while 8186-byte text (3-byte varint) cleanly returns Fallback.
    const ByteBuffer wide_enc =
        Must(EncodeRecord(std::array<SqlValue, 2>{fields[13].Clone(), fields[17].Clone()}, opts),
             "enc wide");
    const FastRecordScalar w0 = TryReadInlineRecordField(wide_enc.view(), 0U, allow_fmt4);
    const FastRecordScalar w1 = TryReadInlineRecordField(wide_enc.view(), 1U, allow_fmt4);
    EXPECT_EQ(FastRecordScalarKind::Text, w0.kind);
    EXPECT_EQ(fields[13].text_value()->bytes(), AsStringView(w0.bytes_value));
    EXPECT_EQ(FastRecordScalarKind::Blob, w1.kind);
    EXPECT_TRUE(std::ranges::equal(*fields[17].blob_value(), w1.bytes_value));
    const ByteBuffer huge_enc =
        Must(EncodeRecord(std::array<SqlValue, 1>{SqlValue::Text(std::string(8186U, 'x'))}, opts),
             "enc huge");
    EXPECT_EQ(FastRecordScalarKind::Fallback,
              TryReadInlineRecordField(huge_enc.view(), 0U, allow_fmt4).kind);
  }

  // Part B: LSD Radix Sort (1-key, 2-key nondecreasing key1, 2-key scrambled key1,
  //         all-equal keys, fallback on non-exact boundary, and multi-run spill reset).
  MemoryVfs vfs;
  auto db = Must(BtreeDatabase::OpenWritable(
                     vfs, "/formal_radix_sorter.db",
                     WritablePagerOptions{
                         .pager = PagerOptions{.empty_database_page_size = ByteCount{4096},
                                               .cache_capacity_pages = 32},
                         .journal = {},
                     }),
                 "open radix db");
  std::mt19937_64 rng{0xFAD1C502026ULL};  // NOLINT(bugprone-random-generator-seed)
  constexpr auto kMaxExact = static_cast<std::int64_t>((std::uint64_t{1} << 50U) - 1U);
  const std::array<std::int64_t, 11> edge_ints{-kMaxExact, -1000000, -128,  -1,      0,        1,
                                               127,        255,      65536, 1000000, kMaxExact};

  const auto factory =
      Must(TemporaryStorageFactory::Create(vfs, db->pager(),
                                           TemporaryStorageOptions{
                                               .mode = TemporaryStoreMode::Memory,
                                               .sorter_memory_threshold = ByteCount{4U << 20U},
                                           }),
           "factory");
  auto storage = Must(factory.CreateStatementStorage(), "storage");

  const auto run_radix_case = [&](std::size_t key_count, bool nondecreasing_k1,
                                  bool include_exact_only, IndexSortDirection dir0,
                                  IndexNullPlacement nulls0, IndexSortDirection dir1) {
    RecordSorterDescriptor desc{
        .field_count = 3U,
        .key_field_count = key_count,
        .key_columns = {IndexColumnOrder{BinaryCollation(), dir0, nulls0}},
    };
    if (key_count == 2U) {
      desc.key_columns.emplace_back(BinaryCollation(), dir1, IndexNullPlacement::First);
    }
    auto sorter = Must(storage.CreateRecordSorter(desc), "create sorter");
    struct RowItem {
      std::array<SqlValue, 3> row;
      std::int64_t seq = 0;
    };
    std::vector<RowItem> expected;
    constexpr std::size_t kRows = 220U;
    expected.reserve(kRows);
    for (std::size_t i = 0U; i < kRows; ++i) {
      SqlValue c0;
      if (i % 19U == 0U) {
        c0 = SqlValue{};
      } else if (i < edge_ints.size()) {
        c0 = SqlValue::Integer(edge_ints[i]);
      } else if (!include_exact_only && i == 150U) {
        c0 =
            SqlValue::Integer(kMaxExact + 2);  // outside exact radix range -> forces merge fallback
      } else if (!include_exact_only && i == 151U) {
        c0 = SqlValue::Real(1.5);
      } else {
        c0 = SqlValue::Integer(static_cast<std::int64_t>(rng() % 32U) - 8);
      }
      SqlValue c1;
      if (nondecreasing_k1) {
        c1 = SqlValue::Integer(static_cast<std::int64_t>(i));
      } else if (i % 23U == 0U) {
        c1 = SqlValue{};
      } else {
        c1 = SqlValue::Integer(static_cast<std::int64_t>(rng() % 40U) - 20);
      }
      const auto seq = static_cast<std::int64_t>(i);
      const std::array<SqlValue, 3> vals{c0.Clone(), c1.Clone(), SqlValue::Integer(seq)};
      if ((i & 3U) == 0U) {
        const ByteBuffer enc = Must(EncodeRecord(vals), "enc radix row");
        MustOk(sorter.InsertEncoded(enc.view()), "insert encoded");
      } else {
        MustOk(sorter.Insert(vals), "insert values");
      }
      expected.push_back(
          RowItem{.row = {std::move(c0), std::move(c1), SqlValue::Integer(seq)}, .seq = seq});
    }
    std::vector<RecordValueComparisonKey> cmp_keys;
    cmp_keys.push_back(RecordValueComparisonKey{.field_index = 0, .ordering = desc.key_columns[0]});
    if (key_count == 2U) {
      cmp_keys.push_back(
          RecordValueComparisonKey{.field_index = 1, .ordering = desc.key_columns[1]});
    }
    std::ranges::stable_sort(expected, [&](const RowItem& a, const RowItem& b) {
      return Must(CompareRecordValues(a.row, b.row, cmp_keys), "cmp radix") ==
             std::weak_ordering::less;
    });

    MustOk(sorter.Rewind(), "rewind");
    for (std::size_t i = 0U; i < expected.size(); ++i) {
      ASSERT_EQ(RecordSorterState::Positioned, sorter.state()) << "row=" << i;
      ByteView raw{};
      ASSERT_TRUE(sorter.TryBorrowCurrentBytes(raw));
      const FastRecordScalar seq_scalar = TryReadInlineRecordField(raw, 2U, true);
      ASSERT_EQ(FastRecordScalarKind::Integer, seq_scalar.kind);
      EXPECT_EQ(expected[i].seq, seq_scalar.integer_value)
          << "mismatch key_count=" << key_count << " nondec=" << nondecreasing_k1
          << " exact=" << include_exact_only << " row=" << i;
      bool advanced = false;
      ASSERT_TRUE(sorter.TryNextInMemory(advanced));
      EXPECT_EQ(i + 1U < expected.size(), advanced);
    }
    EXPECT_EQ(RecordSorterState::Exhausted, sorter.state());
  };

  for (const IndexSortDirection d0 :
       {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
    for (const IndexNullPlacement n0 : {IndexNullPlacement::First, IndexNullPlacement::Last}) {
      run_radix_case(1U, true, true, d0, n0, IndexSortDirection::Ascending);
      run_radix_case(1U, true, false, d0, n0, IndexSortDirection::Ascending);
      run_radix_case(2U, true, true, d0, n0, IndexSortDirection::Ascending);
      run_radix_case(2U, false, true, d0, n0, IndexSortDirection::Descending);
      run_radix_case(2U, false, false, d0, n0, IndexSortDirection::Ascending);
    }
  }
}

// ============================================================================
// Proof 10: B-Tree ContainsRowId / MaxRowId / Leaf-Hint UpdateExisting /
//           TryReadInteriorChild / Interior Index TryBorrowLocalPayload /
//           TryDecodeTwoInt64Record + AppendSortedEncoded Refine Reference Model
// ============================================================================

TEST(FormalStorageInvariants, BtreeFastLookupsHintsAndAppendEncodedRefineReferenceModel) {
  // Part A: Exhaustive TryDecodeTwoInt64Record across all signed integer widths + format 1 & 4.
  const auto kInt48Half = static_cast<std::int64_t>(std::uint64_t{1} << 47U);
  const std::array<std::int64_t, 19> kEdgeInts{
      std::numeric_limits<std::int64_t>::min(),
      -kInt48Half - 1,
      -kInt48Half,
      static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()),
      std::int64_t{-8388608},
      std::int64_t{-32768},
      std::int64_t{-128},
      std::int64_t{-1},
      std::int64_t{0},
      std::int64_t{1},
      std::int64_t{127},
      std::int64_t{128},
      std::int64_t{32767},
      std::int64_t{32768},
      std::int64_t{8388607},
      static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()),
      kInt48Half - 1,
      kInt48Half,
      std::numeric_limits<std::int64_t>::max(),
  };
  for (const DatabaseSchemaFormat fmt : {DatabaseSchemaFormat::One, DatabaseSchemaFormat::Four}) {
    const RecordCodecOptions opts{.schema_format = fmt};
    const bool allow_fmt4 = fmt >= DatabaseSchemaFormat::Four;
    for (std::size_t i = 0U; i < kEdgeInts.size(); ++i) {
      const std::int64_t a = kEdgeInts[i];
      const std::int64_t b = kEdgeInts[(i * 7U + 3U) % kEdgeInts.size()];
      const std::array<SqlValue, 2> pair{SqlValue::Integer(a), SqlValue::Integer(b)};
      const ByteBuffer enc = Must(EncodeRecord(pair, opts), "enc pair");
      std::int64_t da = 0;
      std::int64_t db = 0;
      ASSERT_TRUE(TryDecodeTwoInt64Record(enc.view(), da, db, allow_fmt4));
      EXPECT_EQ(a, da);
      EXPECT_EQ(b, db);
      // Truncating 1 byte must be rejected (except 3-byte 0/1 format-4 records which have no body).
      if (enc.size().value() > 3U) {
        EXPECT_FALSE(
            TryDecodeTwoInt64Record(enc.view().first(enc.size().value() - 1U), da, db, allow_fmt4));
      }
    }
    // Non-integer or wrong-arity records must return false.
    const std::array<SqlValue, 2> non_int{SqlValue::Text("abc"), SqlValue::Integer(1)};
    const ByteBuffer non_int_enc = Must(EncodeRecord(non_int, opts), "enc non_int");
    std::int64_t da = 0;
    std::int64_t db = 0;
    EXPECT_FALSE(TryDecodeTwoInt64Record(non_int_enc.view(), da, db, allow_fmt4));
    const std::array<SqlValue, 3> triple{SqlValue::Integer(1), SqlValue::Integer(2),
                                         SqlValue::Integer(3)};
    const ByteBuffer triple_enc = Must(EncodeRecord(triple, opts), "enc triple");
    EXPECT_FALSE(TryDecodeTwoInt64Record(triple_enc.view(), da, db, allow_fmt4));
  }
  // Format-4 constant serial types (8/9) must be rejected when allow_format4_ints == false.
  {
    const std::array<SqlValue, 2> zeros{SqlValue::Integer(0), SqlValue::Integer(1)};
    const ByteBuffer enc4 =
        Must(EncodeRecord(zeros, RecordCodecOptions{.schema_format = DatabaseSchemaFormat::Four}),
             "enc4 zeros");
    std::int64_t da = 0;
    std::int64_t db = 0;
    EXPECT_TRUE(TryDecodeTwoInt64Record(enc4.view(), da, db, true));
    EXPECT_FALSE(TryDecodeTwoInt64Record(enc4.view(), da, db, false));
  }

  // Part B & C: TableBtreeWriter ContainsRowId / MaxRowId / Leaf-Hint UpdateExisting refinement.
  MemoryVfs vfs;
  WritablePagerOptions prg_options{};
  prg_options.pager.empty_database_page_size = ByteCount{512};
  prg_options.pager.cache_capacity_pages = 64;
  auto db = Must(BtreeDatabase::OpenWritable(vfs, "/formal_prg.db", prg_options), "open prg db");
  MustOk(db->pager().BeginRead(), "begin read");
  MustOk(db->pager().BeginWrite(), "begin write");
  auto writer = Must(BtreeWriteSession::Open(*db), "open writer");
  MustOk(writer.InitializeDatabase(), "init db");
  auto tbl = Must(writer.CreateTableBtree(), "create tbl");
  const PageNumber root = tbl.root_page();

  std::map<std::int64_t, std::vector<std::byte>> model;
  const auto make_payload = [](std::int64_t tag, std::size_t pad_len) {
    const std::array<SqlValue, 3> cols{SqlValue{}, SqlValue::Integer(tag),
                                       SqlValue::Text(std::string(pad_len, 'A'))};
    const ByteBuffer encoded = Must(EncodeRecord(cols), "encode row");
    return std::vector<std::byte>(encoded.view().begin(), encoded.view().end());
  };
  const auto check_contains_and_max = [&]() {
    const auto got_max = Must(tbl.MaxRowId(), "MaxRowId");
    if (model.empty()) {
      ASSERT_FALSE(got_max.has_value());
    } else {
      ASSERT_TRUE(got_max.has_value());
      EXPECT_EQ(model.rbegin()->first, *got_max);
    }
    const std::array<std::int64_t, 8> probes{
        std::int64_t{-5},
        std::int64_t{0},
        std::int64_t{1},
        std::int64_t{50},
        std::int64_t{150},
        std::int64_t{250},
        model.empty() ? std::int64_t{10} : model.rbegin()->first,
        model.empty() ? std::int64_t{11} : model.rbegin()->first + 1,
    };
    for (const std::int64_t p : probes) {
      EXPECT_EQ(model.contains(p), Must(tbl.ContainsRowId(p), "ContainsRowId")) << "probe=" << p;
    }
  };

  check_contains_and_max();

  // 1. Sequential inserts (exercises rightmost hint in both Insert and ContainsRowId/MaxRowId).
  for (std::int64_t rid = 1; rid <= 200; ++rid) {
    ASSERT_FALSE(Must(tbl.ContainsRowId(rid), "pre-insert contains"));
    const auto bytes = make_payload(rid * 3, 12U);
    MustOk(tbl.Insert(rid, ByteView{bytes}), "seq insert");
    model[rid] = bytes;
    if (rid % 25 == 0) {
      check_contains_and_max();
    }
  }
  check_contains_and_max();

  // 2. Verify TryReadInteriorChild matches page.cell()->left_child() / rightmost_child() on root.
  {
    const auto geom = Must(
        BtreePageGeometry::Create(db->pager().page_size(), db->pager().header()->usable_size()),
        "geom");
    const auto root_pin = Must(db->pager().ReadPage(root), "read root");
    const auto root_view = Must(BtreePageView::Parse(root_pin.frame().bytes(), root, geom), "view");
    ASSERT_FALSE(root_view.is_leaf());
    for (std::size_t slot = 0U; slot <= root_view.cell_count(); ++slot) {
      PageNumber fast_child{};
      ASSERT_TRUE(root_view.TryReadInteriorChild(slot, fast_child));
      const PageNumber ref_child = slot == root_view.cell_count()
                                       ? *root_view.rightmost_child()
                                       : *Must(root_view.cell(slot), "ref cell").left_child();
      EXPECT_EQ(ref_child, fast_child) << "slot=" << slot;
    }
    PageNumber oob{};
    EXPECT_FALSE(root_view.TryReadInteriorChild(root_view.cell_count() + 1U, oob));
  }

  // 3. Leaf-hint UpdateExisting: valid hint (same size & resized), wrong cell index, stale hint.
  for (std::int64_t rid :
       {std::int64_t{1}, std::int64_t{77}, std::int64_t{150}, std::int64_t{200}}) {
    TableLeafHint valid_hint{};
    {
      auto cur = Must(TableBtreeCursor::Open(*db, root), "open cur");
      const auto sk = Must(cur.SeekWithLocal(rid, BtreeSeekMode::Equal), "seek with local");
      ASSERT_TRUE(sk.found && sk.has_local);
      EXPECT_EQ(rid, sk.rowid);
      PageNumber lp{};
      std::size_t ci = 0;
      ASSERT_TRUE(cur.TryCurrentLeafPosition(lp, ci));
      EXPECT_EQ(sk.leaf_page, lp);
      EXPECT_EQ(sk.cell_index, ci);
      valid_hint = TableLeafHint{.leaf_page = lp, .cell_index = ci};
    }
    // Same-size update using valid hint -> fast in-place hit.
    const auto same_bytes = make_payload(rid * 3 + 1, 12U);
    ASSERT_TRUE(Must(tbl.UpdateExisting(rid, ByteView{same_bytes}, valid_hint), "hint same"));
    model[rid] = same_bytes;

    // Wrong cell_index hint -> must cleanly fall back and still succeed!
    const TableLeafHint wrong_cell{.leaf_page = valid_hint.leaf_page,
                                   .cell_index = valid_hint.cell_index + 500U};
    const auto same_bytes2 = make_payload(rid * 3 + 2, 12U);
    ASSERT_TRUE(Must(tbl.UpdateExisting(rid, ByteView{same_bytes2}, wrong_cell), "wrong cell"));
    model[rid] = same_bytes2;

    // Different-size update using valid hint -> must fall back to full B-tree replace!
    const auto resized = make_payload(rid * 3 + 3, 28U);
    ASSERT_TRUE(Must(tbl.UpdateExisting(rid, ByteView{resized}, valid_hint), "hint resize"));
    model[rid] = resized;
  }

  // 4. Delete max rowid + savepoint rollback + Clear() must never return stale
  // ContainsRowId/MaxRowId!
  const auto sp = Must(db->pager().CreateSavepoint(), "create sp");
  const auto saved_model = model;
  ASSERT_TRUE(Must(tbl.Delete(200), "delete max"));
  model.erase(200);
  check_contains_and_max();

  const auto p250 = make_payload(9, 10U);
  MustOk(tbl.Insert(250, ByteView{p250}), "ins 250");
  model[250] = p250;
  check_contains_and_max();

  MustOk(db->RollbackToSavepoint(sp), "rollback sp");
  MustOk(db->pager().ReleaseSavepoint(sp), "release sp");
  // Old writer handle must reject operations after savepoint rollback.
  EXPECT_FALSE(tbl.ContainsRowId(1).has_value());
  EXPECT_FALSE(tbl.MaxRowId().has_value());
  writer = Must(BtreeWriteSession::Open(*db), "reopen writer after sp rollback");
  tbl = Must(writer.OpenTableBtree(root), "reopen tbl after sp rollback");
  model = saved_model;
  check_contains_and_max();

  // Verify Clear() invalidates rightmost hint!
  {
    auto tmp_tbl = Must(writer.CreateTableBtree(), "create tmp_tbl");
    for (std::int64_t r = 1; r <= 10; ++r) {
      const auto p = make_payload(r, 8U);
      MustOk(tmp_tbl.Insert(r, ByteView{p}), "tmp ins");
    }
    EXPECT_EQ(std::int64_t{10}, Must(tmp_tbl.MaxRowId(), "tmp max").value_or(-1));
    EXPECT_FALSE(Must(tmp_tbl.ContainsRowId(11), "tmp >max"));
    (void)Must(tmp_tbl.Clear(), "tmp clear");
    EXPECT_FALSE(Must(tmp_tbl.MaxRowId(), "tmp cleared max").has_value());
    EXPECT_FALSE(Must(tmp_tbl.ContainsRowId(1), "tmp cleared 1"));
    EXPECT_FALSE(Must(tmp_tbl.ContainsRowId(10), "tmp cleared 10"));
  }

  // Part D: AppendSortedEncoded + Interior Index TryBorrowLocalPayload + SeekWithLocal refinement.
  const std::array<IndexColumnOrder, 2> idx_cols{
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
      IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending, IndexNullPlacement::First},
  };
  const auto idx_info = Must(IndexComparisonInfo::CopyOf(idx_cols), "idx info");
  auto idx_writer = Must(writer.CreateIndexBtree(idx_info), "create idx");
  const PageNumber idx_root = idx_writer.root_page();
  std::vector<std::pair<std::int64_t, std::int64_t>> idx_entries;
  {
    auto app = Must(idx_writer.OpenAppendCursor(), "open append");
    for (std::int64_t k = 0; k < 400; ++k) {
      const std::int64_t rowid = k + 1;
      const std::array<SqlValue, 2> vals{SqlValue::Integer(k * 1000 - 200000),
                                         SqlValue::Integer(rowid)};
      const ByteBuffer enc = Must(EncodeRecord(vals), "enc idx");
      MustOk(app.AppendSortedEncoded(enc.view(), 2U), "append encoded");
      idx_entries.emplace_back(k * 1000 - 200000, rowid);
    }
  }
  MustOk(db->pager().Commit(), "commit");

  // Verify every entry via IndexBtreeCursor::SeekWithLocal & TryBorrowLocalPayload (including
  // interior!).
  {
    const auto geom = Must(
        BtreePageGeometry::Create(db->pager().page_size(), db->pager().header()->usable_size()),
        "idx geom");
    const auto iroot_pin = Must(db->pager().ReadPage(idx_root), "read idx root");
    const auto iroot_view =
        Must(BtreePageView::Parse(iroot_pin.frame().bytes(), idx_root, geom), "idx root view");
    ASSERT_FALSE(iroot_view.is_leaf());
    ASSERT_GT(iroot_view.cell_count(), 0U);
    for (std::size_t slot = 0U; slot <= iroot_view.cell_count(); ++slot) {
      PageNumber fast_child{};
      ASSERT_TRUE(iroot_view.TryReadInteriorChild(slot, fast_child));
      const PageNumber ref_child = slot == iroot_view.cell_count()
                                       ? *iroot_view.rightmost_child()
                                       : *Must(iroot_view.cell(slot), "idx ref cell").left_child();
      EXPECT_EQ(ref_child, fast_child);
    }
  }
  {
    auto icur = Must(IndexBtreeCursor::Open(*db, idx_root, idx_info), "open idx cur");
    for (const auto& [k, rid] : idx_entries) {
      const std::array<SqlValue, 1> probe{SqlValue::Integer(k)};
      const auto sk = Must(icur.SeekWithLocal(probe, BtreeSeekMode::Equal), "idx seek local");
      ASSERT_TRUE(sk.found);
      ASSERT_TRUE(sk.has_local);
      ByteView borrowed{};
      ASSERT_TRUE(icur.TryBorrowLocalPayload(borrowed));
      const ByteBuffer copied = Must(icur.CopyPayload(), "idx copy payload");
      EXPECT_TRUE(std::ranges::equal(copied.view(), sk.local_payload));
      EXPECT_TRUE(std::ranges::equal(copied.view(), borrowed));
      std::int64_t dk = 0;
      std::int64_t drid = 0;
      ASSERT_TRUE(TryDecodeTwoInt64Record(borrowed, dk, drid, true));
      EXPECT_EQ(k, dk);
      EXPECT_EQ(rid, drid);
    }
  }
  MustOk(db->pager().EndRead(), "end read");
}

// ============================================================================
// Proof 11: PageFrame Header Hint Cache + Pager Sole-Dirty Writable Borrow +
//           RecordSorter 1-Pass Small Bulk Insert + TrySearchIndexTwoInt64 /
//           Leaf Seek Shortcuts Refine Reference Models
// ============================================================================

TEST(FormalStorageInvariants, PageFrameHeaderCacheWritableBorrowAndTwoInt64IndexRefineModel) {
  MemoryVfs vfs;
  WritablePagerOptions opts{};
  opts.pager.empty_database_page_size = ByteCount{512};
  opts.pager.cache_capacity_pages = 32;
  auto db = Must(BtreeDatabase::OpenWritable(vfs, "/formal_prh.db", opts), "open prh db");
  MustOk(db->pager().BeginRead(), "begin read");
  MustOk(db->pager().BeginWrite(), "begin write");
  auto writer = Must(BtreeWriteSession::Open(*db), "open writer");
  MustOk(writer.InitializeDatabase(), "init db");
  auto tbl = Must(writer.CreateTableBtree(), "create tbl");
  const PageNumber t_root = tbl.root_page();

  for (std::int64_t r = 1; r <= 120; ++r) {
    const std::array<SqlValue, 2> vals{SqlValue{}, SqlValue::Integer(r * 7)};
    const ByteBuffer enc = Must(EncodeRecord(vals), "enc tbl");
    MustOk(tbl.Insert(r, enc.view()), "ins tbl");
  }
  MustOk(db->pager().Commit(), "commit initial");

  // Part A & B: PageFrame header hint round-trip & invalidation + TryBorrowAlreadyWritableBytes.
  const auto geom =
      Must(BtreePageGeometry::Create(db->pager().page_size(), db->pager().header()->usable_size()),
           "geom");
  {
    const auto rpin = Must(db->pager().ReadPage(t_root), "read root");
    const auto ref_view = Must(BtreePageView::Parse(rpin.frame().bytes(), t_root, geom), "parse");
    std::uint64_t w0 = 0U;
    std::uint64_t w1 = 0U;
    ref_view.EncodeHeaderHint(w0, w1);
    const BtreePageView cached =
        BtreePageView::FromCachedHeader(rpin.frame().bytes(), t_root, geom, w0, w1);
    EXPECT_EQ(ref_view.type(), cached.type());
    EXPECT_EQ(ref_view.cell_count(), cached.cell_count());
    EXPECT_EQ(ref_view.cell_content_offset(), cached.cell_content_offset());
    EXPECT_EQ(ref_view.first_freeblock(), cached.first_freeblock());
    EXPECT_EQ(ref_view.fragmented_free_bytes(), cached.fragmented_free_bytes());
    EXPECT_EQ(ref_view.rightmost_child(), cached.rightmost_child());
    // Clean read transaction: TryBorrowAlreadyWritableBytes MUST refuse.
    EXPECT_TRUE(db->pager().TryBorrowAlreadyWritableBytes(rpin).empty());
  }

  MustOk(db->pager().BeginWrite(), "begin write 2");
  {
    // Clean page inside write transaction: TryBorrowAlreadyWritableBytes MUST refuse before
    // capture.
    const auto rpin_clean = Must(db->pager().ReadPage(t_root), "read clean in write tx");
    EXPECT_TRUE(db->pager().TryBorrowAlreadyWritableBytes(rpin_clean).empty());
  }
  {
    // Promote & dirty a page once so it is journal-captured; demote back to ReadPagePin.
    auto wpin = Must(db->pager().WritePage(t_root), "promote root");
    const auto mb = Must(wpin.mutable_bytes(), "mutable root");
    EXPECT_EQ(512U, mb.size());
    EXPECT_EQ(0U, wpin.frame().header_hint().key);
    const auto rpin = Must(db->pager().ReadPage(std::move(wpin)), "demote root");
    const std::uint64_t key = BtreePageView::HeaderHintKey(t_root, geom);
    rpin.frame().SetHeaderHint(PageFrame::HeaderHint{.key = key, .word0 = 1U, .word1 = 2U});
    // While another pin exists on the same page, sole() is false -> MUST refuse!
    {
      const auto rpin2 = Must(db->pager().ReadPage(t_root), "second pin");
      EXPECT_TRUE(db->pager().TryBorrowAlreadyWritableBytes(rpin).empty());
      EXPECT_EQ(key, rpin.frame().header_hint().key);
    }
    // Sole dirty capture-clear ReadPagePin -> MUST succeed, clear header hint, keep 0 exclusive
    // pins.
    const MutableByteView borrowed = db->pager().TryBorrowAlreadyWritableBytes(rpin);
    EXPECT_EQ(512U, borrowed.size());
    EXPECT_EQ(0U, rpin.frame().header_hint().key);
  }
  // Savepoint rollback must restore page bytes and clear cached header hints cleanly.
  {
    const auto sp = Must(db->pager().CreateSavepoint(), "sp");
    auto w2 = Must(BtreeWriteSession::Open(*db), "w2");
    auto t2 = Must(w2.OpenTableBtree(t_root), "t2");
    const std::array<SqlValue, 2> vals{SqlValue{}, SqlValue::Integer(999999)};
    const ByteBuffer enc = Must(EncodeRecord(vals), "enc upd");
    ASSERT_TRUE(Must(t2.UpdateExisting(10, enc.view()), "upd 10"));
    MustOk(db->RollbackToSavepoint(sp), "rollback sp");
    MustOk(db->pager().ReleaseSavepoint(sp), "release sp");
    auto cur = Must(TableBtreeCursor::Open(*db, t_root), "cur verify");
    const auto sk = Must(cur.SeekWithLocal(10, BtreeSeekMode::Equal), "seek 10");
    ASSERT_TRUE(sk.found && sk.has_local);
    const FastRecordScalar f1 = TryReadInlineRecordField(sk.local_payload, 1U, true);
    ASSERT_EQ(FastRecordScalarKind::Integer, f1.kind);
    EXPECT_EQ(70, f1.integer_value);
  }

  // Part C: RecordSorter 1-pass small bulk insert matches InsertEncoded across formats 1 & 4.
  {
    const auto temp_factory =
        Must(TemporaryStorageFactory::Create(
                 vfs, db->pager(), TemporaryStorageOptions{.mode = TemporaryStoreMode::Memory}),
             "temp factory");
    auto stmt_temp = Must(temp_factory.CreateStatementStorage(), "stmt temp");
    for (const DatabaseSchemaFormat fmt : {DatabaseSchemaFormat::One, DatabaseSchemaFormat::Four}) {
      RecordSorterDescriptor desc{};
      desc.field_count = 3;
      desc.key_field_count = 2;
      desc.record_options = RecordCodecOptions{.schema_format = fmt};
      desc.key_columns = {
          IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                           IndexNullPlacement::First},
          IndexColumnOrder{BinaryCollation(), IndexSortDirection::Descending,
                           IndexNullPlacement::Last},
      };
      auto s_fast = Must(stmt_temp.CreateRecordSorter(desc), "s_fast");
      auto s_ref = Must(stmt_temp.CreateRecordSorter(desc), "s_ref");
      const auto kInt48Half = static_cast<std::int64_t>(std::uint64_t{1} << 47U);
      const std::array<std::int64_t, 12> kVals{std::numeric_limits<std::int64_t>::min(),
                                               -kInt48Half,
                                               std::int64_t{-32769},
                                               std::int64_t{-128},
                                               std::int64_t{0},
                                               std::int64_t{1},
                                               std::int64_t{127},
                                               std::int64_t{32768},
                                               std::int64_t{8388608},
                                               kInt48Half - 1,
                                               std::numeric_limits<std::int64_t>::max(),
                                               std::int64_t{-1}};
      for (std::size_t i = 0U; i < 120U; ++i) {
        std::array<SqlValue, 3> row{
            SqlValue::Integer(kVals[i % kVals.size()]),
            SqlValue::Integer(static_cast<std::int64_t>(120U - i)),
            (i % 5U == 0U)
                ? SqlValue{}
                : ((i % 5U == 1U)
                       ? SqlValue::Real(static_cast<double>(i) * 0.5)
                       : ((i % 5U == 2U) ? SqlValue::Text(std::string(i % 60U, 'x'))
                                         : SqlValue::Blob(ByteBuffer{ByteCount{i % 60U}}))),
        };
        MustOk(s_fast.Insert(row), "s_fast insert");
        const ByteBuffer enc = Must(EncodeRecord(row, desc.record_options), "enc ref row");
        MustOk(s_ref.InsertEncoded(enc.view()), "s_ref insert");
      }
      MustOk(s_fast.Rewind(), "s_fast rewind");
      MustOk(s_ref.Rewind(), "s_ref rewind");
      for (std::size_t i = 0U; i < 120U; ++i) {
        ByteView b_fast{};
        ByteView b_ref{};
        ASSERT_TRUE(s_fast.TryBorrowCurrentBytes(b_fast));
        ASSERT_TRUE(s_ref.TryBorrowCurrentBytes(b_ref));
        EXPECT_TRUE(std::ranges::equal(b_ref, b_fast)) << "row=" << i;
        bool adv_fast = false;
        bool adv_ref = false;
        ASSERT_TRUE(s_fast.TryNextInMemory(adv_fast));
        ASSERT_TRUE(s_ref.TryNextInMemory(adv_ref));
        EXPECT_EQ(adv_ref, adv_fast);
      }
    }
  }

  // Part D: TrySearchIndexTwoInt64 + IndexBtreeWriter::Insert (stack-encoded) + leaf seek
  // shortcuts.
  auto w3 = Must(BtreeWriteSession::Open(*db), "w3");
  for (const IndexSortDirection dir0 :
       {IndexSortDirection::Ascending, IndexSortDirection::Descending}) {
    const std::array<IndexColumnOrder, 2> cols{
        IndexColumnOrder{BinaryCollation(), dir0, IndexNullPlacement::First},
        IndexColumnOrder{BinaryCollation(), IndexSortDirection::Ascending,
                         IndexNullPlacement::First},
    };
    const auto info = Must(IndexComparisonInfo::CopyOf(cols), "info");
    auto idx_w = Must(w3.CreateIndexBtree(info), "create idx_w");
    const PageNumber idx_root = idx_w.root_page();

    std::vector<std::pair<std::int64_t, std::int64_t>> ref_rows;
    std::mt19937_64 rng(dir0 == IndexSortDirection::Ascending ? 101U : 202U);
    for (std::int64_t rid = 1; rid <= 350; ++rid) {
      const auto k = static_cast<std::int64_t>((rng() % 180U)) - 90;
      const std::array<SqlValue, 2> vals{SqlValue::Integer(k), SqlValue::Integer(rid)};
      MustOk(idx_w.Insert(vals), "idx insert");
      ref_rows.emplace_back(k, rid);
    }
    std::ranges::sort(ref_rows, [dir0](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return dir0 == IndexSortDirection::Ascending ? (a.first < b.first) : (a.first > b.first);
      }
      return a.second < b.second;
    });

    // Verify full scan matches reference order.
    {
      auto cur = Must(IndexBtreeCursor::Open(*db, idx_root, info), "scan idx");
      bool has = Must(cur.First(), "first");
      for (const auto& [ek, erid] : ref_rows) {
        ASSERT_TRUE(has);
        ByteView loc{};
        ASSERT_TRUE(cur.TryBorrowLocalPayload(loc));
        std::int64_t dk = 0;
        std::int64_t drid = 0;
        ASSERT_TRUE(TryDecodeTwoInt64Record(loc, dk, drid, true));
        EXPECT_EQ(ek, dk);
        EXPECT_EQ(erid, drid);
        has = Must(cur.Next(), "next");
      }
      EXPECT_FALSE(has);
    }

    // Verify kGreaterOrEqual & kLessOrEqual leaf shortcuts across present, missing, and boundary
    // keys.
    {
      auto cur = Must(IndexBtreeCursor::Open(*db, idx_root, info), "seek idx");
      for (std::int64_t probe = -95; probe <= 95; probe += 3) {
        const std::array<SqlValue, 1> key{SqlValue::Integer(probe)};
        const auto sk_ge = Must(cur.SeekWithLocal(key, BtreeSeekMode::GreaterOrEqual), "ge");
        const auto it_ge = std::ranges::find_if(ref_rows, [probe, dir0](const auto& p) {
          return dir0 == IndexSortDirection::Ascending ? (p.first >= probe) : (p.first <= probe);
        });
        ASSERT_EQ(it_ge != ref_rows.end(), sk_ge.found) << "ge probe=" << probe;
        if (sk_ge.found) {
          ASSERT_TRUE(sk_ge.has_local);
          std::int64_t dk = 0;
          std::int64_t drid = 0;
          ASSERT_TRUE(TryDecodeTwoInt64Record(sk_ge.local_payload, dk, drid, true));
          EXPECT_EQ(it_ge->first, dk);
          EXPECT_EQ(it_ge->second, drid);
        }

        const auto sk_le = Must(cur.SeekWithLocal(key, BtreeSeekMode::LessOrEqual), "le");
        std::optional<std::pair<std::int64_t, std::int64_t>> expected_le;
        for (const auto& p : ref_rows) {
          const bool ok =
              dir0 == IndexSortDirection::Ascending ? (p.first <= probe) : (p.first >= probe);
          if (ok) {
            expected_le = p;
          }
        }
        ASSERT_EQ(expected_le.has_value(), sk_le.found) << "le probe=" << probe;
        if (sk_le.found) {
          ASSERT_TRUE(sk_le.has_local);
          std::int64_t dk = 0;
          std::int64_t drid = 0;
          ASSERT_TRUE(TryDecodeTwoInt64Record(sk_le.local_payload, dk, drid, true));
          EXPECT_EQ(expected_le->first, dk);
          EXPECT_EQ(expected_le->second, drid);
        }
      }
    }
  }

  MustOk(db->pager().Commit(), "commit final");
  MustOk(db->pager().EndRead(), "end read final");
}

}  // namespace
}  // namespace modern_sqlite::formal_test
