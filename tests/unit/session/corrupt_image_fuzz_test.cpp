#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "modern_sqlite/diagnostics/storage_inspector.hpp"
#include "modern_sqlite/platform/native_vfs.hpp"
#include "modern_sqlite/session/read_session.hpp"
#include "modern_sqlite/session/write_session.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace modern_sqlite {
namespace {

std::optional<std::string> ReadEnvVar(const char* name) {
#if defined(_WIN32)
  std::array<char, 256> buf{};
  const DWORD len = GetEnvironmentVariableA(name, buf.data(), static_cast<DWORD>(buf.size()));
  if (len == 0U || len >= buf.size()) {
    return std::nullopt;
  }
  return std::string{buf.data(), len};
#else
  const char* val = std::getenv(name);
  if (val == nullptr || val[0] == '\0') {
    return std::nullopt;
  }
  return std::string{val};
#endif
}

class FuzzTempDir final {
 public:
  explicit FuzzTempDir(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0U};
    const std::uint64_t id = counter.fetch_add(1U, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    dir_ = std::filesystem::temp_directory_path() /
           ("modern_sqlite_corrupt_fuzz_" + std::string{tag} + "_" + std::to_string(now) + "_" +
            std::to_string(id));
    std::filesystem::create_directories(dir_);
  }

  ~FuzzTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  FuzzTempDir(const FuzzTempDir&) = delete;
  FuzzTempDir& operator=(const FuzzTempDir&) = delete;

  [[nodiscard]] std::filesystem::path file(std::string_view name) const {
    return dir_ / std::string{name};
  }

 private:
  std::filesystem::path dir_;
};

struct SplitMix64 {
  std::uint64_t state;

  [[nodiscard]] std::uint64_t Next() noexcept {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  [[nodiscard]] std::size_t Range(std::size_t upper) noexcept {
    return upper == 0U ? 0U : static_cast<std::size_t>(Next() % upper);
  }
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void WriteBe16(std::vector<std::uint8_t>& buf, std::size_t off, std::uint16_t v) {
  if (off + 2U <= buf.size()) {
    const auto u = static_cast<unsigned>(v);
    buf[off] = static_cast<std::uint8_t>((u >> 8U) & 0xFFU);
    buf[off + 1U] = static_cast<std::uint8_t>(u & 0xFFU);
  }
}

void WriteBe32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
  if (off + 4U <= buf.size()) {
    buf[off] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
    buf[off + 1U] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    buf[off + 2U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    buf[off + 3U] = static_cast<std::uint8_t>(v & 0xFFU);
  }
}

std::vector<std::uint8_t> ReadBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return {};
  }
  const std::streamoff sz = in.tellg();
  if (sz <= 0) {
    return {};
  }
  std::vector<std::uint8_t> out(static_cast<std::size_t>(sz));
  in.seekg(0);
  in.read(reinterpret_cast<char*>(out.data()), sz);
  return out;
}

void WriteBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!data.empty()) {
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
  }
}

void ExecStrict(WriteSession& s, std::string_view sql) {
  std::size_t pos = 0U;
  while (pos < sql.size()) {
    auto prep = s.Prepare(Utf8View{sql.substr(pos)});
    ASSERT_TRUE(prep.has_value()) << sql << " -> " << prep.error().message();
    const std::size_t adv = prep->next_offset.value();
    if (prep->statement.has_value()) {
      WriteStatement stmt = std::move(*prep->statement);
      while (true) {
        auto st = stmt.Step();
        ASSERT_TRUE(st.has_value()) << sql << " -> " << st.error().message();
        if (*st == WriteStep::Done) {
          break;
        }
      }
      ASSERT_TRUE(stmt.Finalize().has_value());
    }
    if (adv == 0U) {
      break;
    }
    pos += adv;
  }
}

void ExecTolerant(WriteSession& s, std::string_view sql, std::size_t max_rows = 64U) {
  std::size_t pos = 0U;
  while (pos < sql.size()) {
    auto prep = s.Prepare(Utf8View{sql.substr(pos)});
    if (!prep.has_value()) {
      return;
    }
    const std::size_t adv = prep->next_offset.value();
    if (prep->statement.has_value()) {
      WriteStatement stmt = std::move(*prep->statement);
      for (std::size_t r = 0U; r < max_rows; ++r) {
        const auto st = stmt.Step();
        if (!st.has_value() || *st == WriteStep::Done) {
          break;
        }
      }
      [[maybe_unused]] const Status fin = stmt.Finalize();
    }
    if (adv == 0U) {
      break;
    }
    pos += adv;
  }
}

struct SeedImage {
  std::string name;
  std::vector<std::uint8_t> db_bytes;
  std::vector<std::uint8_t> wal_bytes;
  std::vector<std::uint8_t> shm_bytes;
  std::vector<std::uint8_t> journal_bytes;
  std::vector<std::string> probe_sqls;
};

// Generates 6 rich populated database seeds covering every persistent format subsystem.
std::vector<SeedImage> BuildRichSeedCorpus(const FuzzTempDir& dir) {
  std::vector<SeedImage> seeds;

  // Seed 1: Multi-page B-tree + overflow chains + freelist + expression/partial indexes.
  {
    const auto path = dir.file("seed_btree.db");
    auto opened = WriteSession::Open(path.string());
    EXPECT_TRUE(opened.has_value());
    if (opened.has_value()) {
      WriteSession& s = *opened;
      ExecStrict(s, "PRAGMA page_size = 1024;");
      ExecStrict(s,
                 "CREATE TABLE t(id INTEGER PRIMARY KEY, k INTEGER, txt TEXT, blob_col BLOB);"
                 "CREATE INDEX idx_k_txt ON t(k DESC, txt COLLATE NOCASE);"
                 "CREATE INDEX idx_expr ON t(lower(txt)) WHERE k > 5;");
      ExecStrict(s, "BEGIN;");
      const std::string big(1800, 'A');
      for (int i = 1; i <= 45; ++i) {
        ExecStrict(s, "INSERT INTO t VALUES(" + std::to_string(i) + ", " +
                          std::to_string((i * 13) % 30) + ", 'row_" + std::to_string(i) + "_" +
                          (i % 7 == 0 ? big : "short") + "', zeroblob(" +
                          std::to_string(i % 5 == 0 ? 1500 : 16) + "));");
      }
      ExecStrict(s, "COMMIT;");
      // Create freelist pages.
      ExecStrict(s, "DELETE FROM t WHERE id BETWEEN 10 AND 28;");
    }
    seeds.push_back(SeedImage{
        .name = "btree_overflow_freelist",
        .db_bytes = ReadBytes(path),
        .wal_bytes = {},
        .shm_bytes = {},
        .journal_bytes = {},
        .probe_sqls =
            {
                "PRAGMA quick_check;",
                "PRAGMA integrity_check;",
                "SELECT id, length(txt), length(blob_col) FROM t ORDER BY k DESC LIMIT 10;",
                "SELECT id FROM t WHERE lower(txt) LIKE 'row_%' AND k > 5 LIMIT 10;",
                "INSERT INTO t VALUES(999, 10, 'fuzz', X'0102');",
                "UPDATE t SET txt = 'mutated' WHERE id = 1;",
                "DELETE FROM t WHERE id = 2;",
                "VACUUM;",
            },
    });
  }

  // Seed 2: auto_vacuum = INCREMENTAL with pointer-map pages + overflow + freelist.
  {
    const auto path = dir.file("seed_autovacuum.db");
    auto opened = WriteSession::Open(path.string());
    EXPECT_TRUE(opened.has_value());
    if (opened.has_value()) {
      WriteSession& s = *opened;
      ExecStrict(s, "PRAGMA page_size = 1024;");
      ExecStrict(s, "PRAGMA auto_vacuum = INCREMENTAL;");
      ExecStrict(s, "CREATE TABLE av(id INTEGER PRIMARY KEY, body TEXT);");
      ExecStrict(s, "CREATE INDEX av_idx ON av(body);");
      const std::string big(1400, 'V');
      ExecStrict(s, "BEGIN;");
      for (int i = 1; i <= 35; ++i) {
        ExecStrict(s, "INSERT INTO av VALUES(" + std::to_string(i) + ", '" + big +
                          std::to_string(i) + "');");
      }
      ExecStrict(s, "COMMIT;");
      ExecStrict(s, "DELETE FROM av WHERE id > 10;");
    }
    seeds.push_back(SeedImage{
        .name = "auto_vacuum_ptrmap",
        .db_bytes = ReadBytes(path),
        .wal_bytes = {},
        .shm_bytes = {},
        .journal_bytes = {},
        .probe_sqls =
            {
                "PRAGMA integrity_check;",
                "SELECT count(*) FROM av;",
                "PRAGMA incremental_vacuum(3);",
                "PRAGMA incremental_vacuum;",
                "INSERT INTO av VALUES(100, 'after_inc');",
                "DELETE FROM av WHERE id <= 5;",
            },
    });
  }

  // Seed 3: WITHOUT ROWID + JSONB + secondary indexes.
  {
    const auto path = dir.file("seed_without_rowid.db");
    auto opened = WriteSession::Open(path.string());
    EXPECT_TRUE(opened.has_value());
    if (opened.has_value()) {
      WriteSession& s = *opened;
      ExecStrict(s, "PRAGMA page_size = 1024;");
      ExecStrict(s,
                 "CREATE TABLE kv(k TEXT PRIMARY KEY, grp INTEGER, jb BLOB) WITHOUT ROWID;"
                 "CREATE INDEX kv_grp ON kv(grp);");
      ExecStrict(s, "BEGIN;");
      for (int i = 1; i <= 40; ++i) {
        ExecStrict(s, "INSERT INTO kv VALUES('key_" + std::to_string(1000 + i) + "', " +
                          std::to_string(i % 7) + R"(, jsonb('{"i":)" + std::to_string(i) +
                          R"(,"s":"hello"}'));)");
      }
      ExecStrict(s, "COMMIT;");
    }
    seeds.push_back(SeedImage{
        .name = "without_rowid_jsonb",
        .db_bytes = ReadBytes(path),
        .wal_bytes = {},
        .shm_bytes = {},
        .journal_bytes = {},
        .probe_sqls =
            {
                "PRAGMA integrity_check;",
                "SELECT k, json_extract(jb, '$.i') FROM kv WHERE grp = 2 ORDER BY k;",
                "UPDATE kv SET grp = 9 WHERE k = 'key_1001';",
                "DELETE FROM kv WHERE k = 'key_1002';",
                "INSERT OR REPLACE INTO kv VALUES('key_1003', 4, jsonb('[1,2,3]'));",
            },
    });
  }

  // Seed 4: FTS5 binary LSM inverted shadow tables (multi-segment + prefix + tombstones).
  {
    const auto path = dir.file("seed_fts5.db");
    auto opened = WriteSession::Open(path.string());
    EXPECT_TRUE(opened.has_value());
    if (opened.has_value()) {
      WriteSession& s = *opened;
      ExecStrict(s, "PRAGMA page_size = 1024;");
      ExecStrict(s, "CREATE VIRTUAL TABLE docs USING fts5(title, body, prefix='2 3');");
      ExecStrict(s, "BEGIN;");
      for (int i = 1; i <= 30; ++i) {
        ExecStrict(s, "INSERT INTO docs(rowid, title, body) VALUES(" + std::to_string(i) +
                          ", 'doc_" + std::to_string(i) +
                          "', 'alpha beta gamma storage wal btree token_" + std::to_string(i % 9) +
                          "');");
      }
      ExecStrict(s, "COMMIT;");
      ExecStrict(s, "DELETE FROM docs WHERE rowid IN (3, 7, 15);");
      ExecStrict(s, "INSERT INTO docs(rowid, title, body) VALUES(40, 'extra', 'alpha delta');");
    }
    seeds.push_back(SeedImage{
        .name = "fts5_lsm_shadow",
        .db_bytes = ReadBytes(path),
        .wal_bytes = {},
        .shm_bytes = {},
        .journal_bytes = {},
        .probe_sqls =
            {
                "PRAGMA integrity_check;",
                std::string{"SELECT rowid, bm25(docs), snippet(docs, 1, '[', ']', '...', 4) "} +
                    "FROM docs WHERE docs MATCH 'alpha AND tok*' ORDER BY rank LIMIT 10;",
                "INSERT INTO docs(docs) VALUES('integrity-check');",
                "INSERT INTO docs(docs) VALUES('optimize');",
                "INSERT INTO docs(docs) VALUES('rebuild');",
                "INSERT INTO docs(title, body) VALUES('new', 'beta gamma');",
            },
    });
  }

  // Seed 5: Live uncheckpointed WAL + SHM pair.
  {
    const auto path = dir.file("seed_wal.db");
    {
      auto w_res = WriteSession::Open(path.string());
      auto hold_res = WriteSession::Open(path.string());
      EXPECT_TRUE(w_res.has_value() && hold_res.has_value());
      if (w_res.has_value() && hold_res.has_value()) {
        ExecStrict(*w_res,
                   "PRAGMA page_size = 1024;"
                   "PRAGMA journal_mode = WAL;"
                   "PRAGMA wal_autocheckpoint = 0;"
                   "CREATE TABLE wt(id INTEGER PRIMARY KEY, v TEXT);"
                   "INSERT INTO wt VALUES(1, 'base1'), (2, 'base2');"
                   "PRAGMA wal_checkpoint(TRUNCATE);");
        // Hold a reader open so frames stay uncheckpointed in -wal while copying bytes.
        ExecStrict(*hold_res, "BEGIN;");
        ExecTolerant(*hold_res, "SELECT count(*) FROM wt;");
        ExecStrict(*w_res,
                   "BEGIN;"
                   "INSERT INTO wt VALUES(3, 'wal3'), (4, 'wal4');"
                   "UPDATE wt SET v = 'updated1' WHERE id = 1;"
                   "COMMIT;");
        const auto wal_path = std::filesystem::path{path.string() + "-wal"};
        const auto shm_path = std::filesystem::path{path.string() + "-shm"};
        seeds.push_back(SeedImage{
            .name = "wal_and_shm",
            .db_bytes = ReadBytes(path),
            .wal_bytes = ReadBytes(wal_path),
            .shm_bytes = ReadBytes(shm_path),
            .journal_bytes = {},
            .probe_sqls =
                {
                    "PRAGMA integrity_check;",
                    "SELECT id, v FROM wt ORDER BY id;",
                    "BEGIN CONCURRENT; UPDATE wt SET v = 'conc' WHERE id = 2; COMMIT;",
                    "PRAGMA wal_checkpoint(PASSIVE);",
                },
        });
        ExecStrict(*hold_res, "COMMIT;");
      }
    }
  }

  // Seed 6: Hot rollback journal (-journal) paired with modified main DB.
  {
    const auto path = dir.file("seed_journal.db");
    {
      auto opened = WriteSession::Open(path.string());
      EXPECT_TRUE(opened.has_value());
      if (opened.has_value()) {
        ExecStrict(*opened,
                   "PRAGMA page_size = 1024;"
                   "PRAGMA journal_mode = PERSIST;"
                   "PRAGMA cache_size = 4;"
                   "CREATE TABLE jt(id INTEGER PRIMARY KEY, v TEXT);"
                   "INSERT INTO jt VALUES(1, 'j1'), (2, 'j2');");
        // With cache_size = 4, inserting 20 large rows spills dirty pages to the main DB file
        // after syncing a real valid-checksum hot rollback journal.
        ExecStrict(*opened, "BEGIN;");
        ExecStrict(*opened, "UPDATE jt SET v = 'dirty_uncommitted' WHERE id = 1;");
        ExecStrict(*opened, "SAVEPOINT sp;");
        const std::string big(900, 'J');
        for (int i = 3; i <= 20; ++i) {
          ExecStrict(*opened, "INSERT INTO jt VALUES(" + std::to_string(i) + ", '" + big + "');");
        }
        const auto j_path = std::filesystem::path{path.string() + "-journal"};
        std::vector<std::uint8_t> db_snap = ReadBytes(path);
        std::vector<std::uint8_t> j_snap = ReadBytes(j_path);
        ExecStrict(*opened, "ROLLBACK;");
        EXPECT_GE(j_snap.size(), 512U);
        seeds.push_back(SeedImage{
            .name = "hot_rollback_journal",
            .db_bytes = std::move(db_snap),
            .wal_bytes = {},
            .shm_bytes = {},
            .journal_bytes = std::move(j_snap),
            .probe_sqls =
                {
                    "PRAGMA integrity_check;",
                    "SELECT id, v FROM jt ORDER BY id;",
                    "INSERT INTO jt VALUES(50, 'after_recovery');",
                },
        });
      }
    }
  }

  return seeds;
}

void ExerciseMutatedImage(const FuzzTempDir& work_dir, std::size_t case_id,
                          const std::vector<std::uint8_t>& db_bytes,
                          const std::vector<std::uint8_t>& wal_bytes,
                          const std::vector<std::uint8_t>& shm_bytes,
                          const std::vector<std::uint8_t>& journal_bytes,
                          const std::vector<std::string>& probe_sqls) {
  const auto db_path = work_dir.file("case_" + std::to_string(case_id) + ".db");
  const auto wal_path = std::filesystem::path{db_path.string() + "-wal"};
  const auto shm_path = std::filesystem::path{db_path.string() + "-shm"};
  const auto j_path = std::filesystem::path{db_path.string() + "-journal"};

  WriteBytes(db_path, db_bytes);
  if (!wal_bytes.empty()) {
    WriteBytes(wal_path, wal_bytes);
  }
  if (!shm_bytes.empty()) {
    WriteBytes(shm_path, shm_bytes);
  }
  if (!journal_bytes.empty()) {
    WriteBytes(j_path, journal_bytes);
  }

  const auto start = std::chrono::steady_clock::now();

  // 1. StorageInspector structural inspection (must never crash/hang on corrupt input).
  if (wal_bytes.empty() && journal_bytes.empty()) {
    NativeVfs vfs;
    [[maybe_unused]] const auto inspected = InspectDatabase(vfs, db_path.string());
  }

  // 2. ReadSession probe.
  {
    auto ro = ReadSession::Open(db_path.string());
    if (ro.has_value()) {
      auto prep = ro->Prepare(Utf8View{"SELECT type, name, rootpage FROM sqlite_schema;"});
      if (prep.has_value() && prep->statement.has_value()) {
        ReadStatement st = std::move(*prep->statement);
        for (std::size_t i = 0U; i < 64U; ++i) {
          const auto step = st.Step();
          if (!step.has_value() || *step == ReadStep::Done) {
            break;
          }
        }
        [[maybe_unused]] const Status fin = st.Finalize();
      }
    }
  }

  // 3. WriteSession probes (integrity_check, queries, FTS5, DML, VACUUM, incremental_vacuum).
  // Use PRAGMA synchronous = OFF so mutation fuzzing stays fast and deterministic across
  // filesystems (e.g. macOS F_FULLFSYNC).
  {
    auto rw = WriteSession::Open(db_path.string());
    if (rw.has_value()) {
      WriteSession& s = *rw;
      ExecTolerant(s, "PRAGMA synchronous = OFF;");
      for (const std::string& sql : probe_sqls) {
        ExecTolerant(s, sql);
      }
      if (!s.autocommit()) {
        ExecTolerant(s, "ROLLBACK;");
      }
    }
  }

  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  EXPECT_LT(elapsed_ms, 5000) << "Mutated image case " << case_id
                              << " exceeded 5s latency bound (potential infinite loop!)";

  std::error_code ec;
  std::filesystem::remove(db_path, ec);
  std::filesystem::remove(wal_path, ec);
  std::filesystem::remove(shm_path, ec);
  std::filesystem::remove(j_path, ec);
}

TEST(CorruptImageFuzzTest, TargetedStructuralCorruptionsNeverCrashOrHang) {
  const FuzzTempDir dir{"targeted"};
  const std::vector<SeedImage> seeds = BuildRichSeedCorpus(dir);
  ASSERT_EQ(seeds.size(), 6U);

  std::size_t case_id = 0U;

  // 1. Header extremes on seed 0 (page_size, reserved_bytes, freelist, largest_root_page,
  //    schema_format, encoding, page_count).
  {
    const SeedImage& base = seeds[0];
    ASSERT_GE(base.db_bytes.size(), 2048U);

    const auto run_hdr_mut = [&](auto&& mutator) {
      std::vector<std::uint8_t> img = base.db_bytes;
      mutator(img);
      ExerciseMutatedImage(dir, case_id++, img, {}, {}, {}, base.probe_sqls);
    };

    // Invalid page sizes & huge reserved_bytes making usable_size < 480.
    run_hdr_mut([](auto& img) { WriteBe16(img, 16U, 0U); });
    run_hdr_mut([](auto& img) { WriteBe16(img, 16U, 1000U); });
    run_hdr_mut([](auto& img) { img[20U] = 255U; });
    run_hdr_mut([](auto& img) {
      WriteBe16(img, 16U, 512U);
      img[20U] = 100U;  // usable_size = 412 < 480
    });
    // Huge page_count / freelist_page_count / OOB freelist trunk / self-loop freelist trunk.
    run_hdr_mut([](auto& img) { WriteBe32(img, 28U, 0xFFFFFFFFU); });
    run_hdr_mut([](auto& img) { WriteBe32(img, 36U, 0xFFFFFFFFU); });
    run_hdr_mut([](auto& img) {
      WriteBe32(img, 32U, 2U);  // trunk = page 2
      WriteBe32(img, 36U, 10U);
      WriteBe32(img, 1024U, 2U);  // page 2 next_trunk = 2 (self-cycle!)
      WriteBe32(img, 1028U, 5U);
    });
    // Invalid text encoding / schema format / largest_root_page.
    run_hdr_mut([](auto& img) { WriteBe32(img, 56U, 99U); });
    run_hdr_mut([](auto& img) { WriteBe32(img, 44U, 99U); });
    run_hdr_mut([](auto& img) { WriteBe32(img, 52U, 0xFFFFFFFFU); });

    // 2. B-tree page cycles & corrupt cells on page 2 (1024-byte page size).
    run_hdr_mut([](auto& img) {
      // Turn page 2 into interior table pointing right_child to itself (page 2).
      img[1024U] = 0x05U;
      WriteBe16(img, 1025U, 0U);
      WriteBe16(img, 1027U, 1U);
      WriteBe16(img, 1029U, 1000U);
      WriteBe32(img, 1032U, 2U);          // right_child = 2 (cycle!)
      WriteBe16(img, 1036U, 1000U);       // cell ptr
      WriteBe32(img, 1024U + 1000U, 2U);  // left_child = 2 (cycle!)
      img[1024U + 1004U] = 1U;
    });
    run_hdr_mut([](auto& img) {
      // Freeblock cycle on page 2.
      WriteBe16(img, 1025U, 200U);
      WriteBe16(img, 1024U + 200U, 200U);  // self-cycle freeblock!
      WriteBe16(img, 1024U + 202U, 16U);
    });
    run_hdr_mut([](auto& img) {
      // Huge cell count + overlapping cell pointers pointing into header.
      WriteBe16(img, 1027U, 500U);
      WriteBe16(img, 1032U, 2U);
      WriteBe16(img, 1034U, 1023U);
    });
    run_hdr_mut([](auto& img) {
      // All-0xFF varints in cell content area of page 2.
      std::fill(img.begin() + 1024 + 512, img.begin() + 2048, static_cast<std::uint8_t>(0xFF));
    });
    // Truncations across header and mid-page boundaries.
    for (const std::size_t cut : {std::size_t{0}, std::size_t{16}, std::size_t{99},
                                  std::size_t{100}, std::size_t{512}, std::size_t{1500}}) {
      if (cut < base.db_bytes.size()) {
        const std::vector<std::uint8_t> trunc(
            base.db_bytes.begin(), base.db_bytes.begin() + static_cast<std::ptrdiff_t>(cut));
        ExerciseMutatedImage(dir, case_id++, trunc, {}, {}, {}, base.probe_sqls);
      }
    }
  }

  // 3. Pointer-map cycles & corrupt ptrmap entries on auto_vacuum seed (seed 1).
  {
    const SeedImage& av = seeds[1];
    ASSERT_GE(av.db_bytes.size(), 3072U);
    // Page 2 is ptrmap page (offset 1024..2048); fill with self-referencing parent cycles.
    std::vector<std::uint8_t> img = av.db_bytes;
    for (std::size_t entry = 0U; entry < 20U; ++entry) {
      const std::size_t off = 1024U + entry * 5U;
      img[off] = 5U;                                                     // BtreeInteriorChild
      WriteBe32(img, off + 1U, static_cast<std::uint32_t>(3U + entry));  // self-parent cycle!
    }
    ExerciseMutatedImage(dir, case_id++, img, {}, {}, {}, av.probe_sqls);

    // Invalid ptrmap entry type codes (0, 6, 255) + OOB parent page numbers.
    img = av.db_bytes;
    for (std::size_t entry = 0U; entry < 20U; ++entry) {
      const std::size_t off = 1024U + entry * 5U;
      img[off] = static_cast<std::uint8_t>(entry % 2 == 0 ? 255U : 0U);
      WriteBe32(img, off + 1U, 0xFFFFFFFEU);
    }
    ExerciseMutatedImage(dir, case_id++, img, {}, {}, {}, av.probe_sqls);
  }

  // 4. Corrupt FTS5 binary shadow tables (%_data / %_idx / %_docsize) on seed 3.
  {
    const SeedImage& fts = seeds[3];
    for (std::size_t page_idx = 2U; page_idx * 1024U < fts.db_bytes.size() && page_idx < 12U;
         ++page_idx) {
      std::vector<std::uint8_t> img = fts.db_bytes;
      // Flip bytes inside leaf payload area of FTS5 shadow pages (varints & doclist offsets).
      const std::size_t base_off = page_idx * 1024U;
      for (std::size_t off = base_off + 700U; off < base_off + 980U && off < img.size();
           off += 17U) {
        img[off] ^= 0xFFU;
      }
      ExerciseMutatedImage(dir, case_id++, img, {}, {}, {}, fts.probe_sqls);
    }
  }

  // 5. Corrupt WAL & SHM headers / frames / hash tables on seed 4.
  {
    const SeedImage& wal_seed = seeds[4];
    if (!wal_seed.wal_bytes.empty()) {
      // Truncated WAL mid-frame, bad pgno=0, huge db_size, flipped salt, corrupted SHM hash table.
      const std::vector<std::uint8_t> w1(
          wal_seed.wal_bytes.begin(),
          wal_seed.wal_bytes.begin() +
              static_cast<std::ptrdiff_t>(std::min<std::size_t>(wal_seed.wal_bytes.size(), 64U)));
      ExerciseMutatedImage(dir, case_id++, wal_seed.db_bytes, w1, {}, {}, wal_seed.probe_sqls);

      std::vector<std::uint8_t> w2 = wal_seed.wal_bytes;
      WriteBe32(w2, 32U, 0U);           // frame 1 pgno = 0
      WriteBe32(w2, 36U, 0xFFFFFFFFU);  // frame 1 db_size = huge
      ExerciseMutatedImage(dir, case_id++, wal_seed.db_bytes, w2, {}, {}, wal_seed.probe_sqls);

      if (wal_seed.shm_bytes.size() >= 32768U) {
        std::vector<std::uint8_t> bad_shm = wal_seed.shm_bytes;
        // Fill hash table region (offset 16384..32768) with non-zero slots (no empty terminator!).
        std::fill(bad_shm.begin() + 16384, bad_shm.begin() + 32768, static_cast<std::uint8_t>(1));
        ExerciseMutatedImage(dir, case_id++, wal_seed.db_bytes, wal_seed.wal_bytes, bad_shm, {},
                             wal_seed.probe_sqls);
      }
    }
  }

  // 6. Corrupt hot rollback journal headers & records on seed 5.
  {
    const SeedImage& j_seed = seeds[5];
    if (j_seed.journal_bytes.size() >= 520U) {
      std::vector<std::uint8_t> j1 = j_seed.journal_bytes;
      WriteBe32(j1, 8U, 0xFFFFFFFFU);  // bogus page count
      WriteBe32(j1, 20U, 0U);          // zero sector size
      WriteBe32(j1, 24U, 12345U);      // invalid page size
      ExerciseMutatedImage(dir, case_id++, j_seed.db_bytes, {}, {}, j1, j_seed.probe_sqls);

      std::vector<std::uint8_t> j2 = j_seed.journal_bytes;
      WriteBe32(j2, 512U, 0U);  // page number 0 record
      ExerciseMutatedImage(dir, case_id++, j_seed.db_bytes, {}, {}, j2, j_seed.probe_sqls);

      const std::vector<std::uint8_t> j3(j_seed.journal_bytes.begin(),
                                         j_seed.journal_bytes.begin() + 520);
      ExerciseMutatedImage(dir, case_id++, j_seed.db_bytes, {}, {}, j3, j_seed.probe_sqls);
    }
  }
}

TEST(CorruptImageFuzzTest, SeededMultiByteMutationCampaign) {
  const FuzzTempDir dir{"campaign"};
  const std::vector<SeedImage> seeds = BuildRichSeedCorpus(dir);
  ASSERT_EQ(seeds.size(), 6U);

  // Default 120 deterministic mutations across all 6 rich seeds keeps CI/ASan fast (~1-4s);
  // set MODERN_SQLITE_DEEP_FUZZ_ITERS=3000 locally for deep hunting campaigns.
  std::size_t iterations = 120U;
  if (const auto env = ReadEnvVar("MODERN_SQLITE_DEEP_FUZZ_ITERS"); env.has_value()) {
    const unsigned long parsed = std::strtoul(env->c_str(), nullptr, 10);
    if (parsed > 0UL && parsed <= 100000UL) {
      iterations = static_cast<std::size_t>(parsed);
    }
  }

  SplitMix64 rng{0x5A17C0FFEE2026ULL};
  static constexpr std::array<std::uint8_t, 8> kInterestingBytes = {0x00U, 0x01U, 0x02U, 0x05U,
                                                                    0x0AU, 0x0DU, 0x7FU, 0xFFU};

  for (std::size_t iter = 0U; iter < iterations; ++iter) {
    const SeedImage& seed = seeds[iter % seeds.size()];
    std::vector<std::uint8_t> db = seed.db_bytes;
    std::vector<std::uint8_t> wal = seed.wal_bytes;
    std::vector<std::uint8_t> shm = seed.shm_bytes;
    std::vector<std::uint8_t> journal = seed.journal_bytes;

    const auto mutate_buf = [&](std::vector<std::uint8_t>& buf) {
      if (buf.empty()) {
        return;
      }
      const std::size_t ops = 1U + rng.Range(6U);
      for (std::size_t k = 0U; k < ops; ++k) {
        const std::size_t kind = rng.Range(5U);
        const std::size_t pos = rng.Range(buf.size());
        if (kind == 0U) {
          buf[pos] ^= static_cast<std::uint8_t>(1U << rng.Range(8U));
        } else if (kind == 1U) {
          buf[pos] = kInterestingBytes[rng.Range(kInterestingBytes.size())];
        } else if (kind == 2U && pos + 4U <= buf.size()) {
          WriteBe32(buf, pos, static_cast<std::uint32_t>(rng.Next()));
        } else if (kind == 3U && pos + 2U <= buf.size()) {
          WriteBe16(buf, pos, static_cast<std::uint16_t>(rng.Next()));
        } else if (kind == 4U && buf.size() > 32U) {
          const std::size_t new_len = 16U + rng.Range(buf.size() - 16U);
          buf.resize(new_len);
        }
      }
    };

    const std::size_t target = rng.Range(3U);
    if (!wal.empty() && target == 1U) {
      mutate_buf(wal);
    } else if (!shm.empty() && target == 2U) {
      mutate_buf(shm);
    } else if (!journal.empty() && target >= 1U) {
      mutate_buf(journal);
    } else {
      mutate_buf(db);
    }

    ExerciseMutatedImage(dir, iter, db, wal, shm, journal, seed.probe_sqls);
  }
}

TEST(CorruptImageFuzzTest, DirectFts5ShadowJsonbAndStat1AdversarialFuzz) {
  const FuzzTempDir dir{"semantic-corrupt"};

  // 1. Direct SQL-level corruption of FTS5 binary shadow tables (%_data, %_idx, %_docsize,
  //    %_config): every FTS5 query and command must return cleanly without crashing/hanging.
  {
    const auto path = dir.file("fts5_shadow_corrupt.db");
    auto opened = WriteSession::Open(path.string());
    ASSERT_TRUE(opened.has_value());
    WriteSession& s = *opened;
    ExecStrict(s, "CREATE VIRTUAL TABLE docs USING fts5(title, body, prefix='2');");
    ExecStrict(s,
               "INSERT INTO docs(rowid, title, body) VALUES "
               "(1, 'one', 'alpha beta gamma'), "
               "(2, 'two', 'beta delta epsilon'), "
               "(3, 'three', 'alpha epsilon zeta');");

    const std::vector<std::string> corrupt_mutations = {
        "UPDATE docs_data SET block = X'' WHERE id = 10;",
        "UPDATE docs_data SET block = X'80' WHERE id = 10;",
        "UPDATE docs_data SET block = X'FFFFFFFFFFFFFFFFFFFF' WHERE id = 10;",
        "UPDATE docs_data SET block = X'0000000100000001FFFFFFFF' WHERE id = 1;",
        "UPDATE docs_data SET block = zeroblob(4096) WHERE id > 10;",
        "DELETE FROM docs_data WHERE id = 1;",
        "UPDATE docs_idx SET pgno = X'FFFFFFFFFFFF' WHERE segid IS NOT NULL;",
        "UPDATE docs_docsize SET sz = X'FFFFFFFFFFFFFFFFFF' WHERE id = 1;",
        "UPDATE docs_docsize SET sz = NULL WHERE id = 2;",
        "UPDATE docs_config SET v = 0 WHERE k = 'pgsz';",
        "UPDATE docs_config SET v = 999 WHERE k = 'version';",
        "INSERT OR REPLACE INTO docs_config(k, v) VALUES('detail', 'bogus');",
    };
    const std::vector<std::string> fts_probes = {
        std::string{"SELECT rowid, bm25(docs), snippet(docs, 1, '[', ']', '...', 3) "} +
            "FROM docs WHERE docs MATCH 'alpha OR bet*' ORDER BY rank;",
        "SELECT highlight(docs, 0, '<', '>') FROM docs WHERE docs MATCH 'beta';",
        "INSERT INTO docs(docs) VALUES('integrity-check');",
        "INSERT INTO docs(docs) VALUES('optimize');",
        "INSERT INTO docs(docs) VALUES('merge=2');",
        "INSERT INTO docs(title, body) VALUES('four', 'alpha gamma');",
        "DELETE FROM docs WHERE rowid = 1;",
        "INSERT INTO docs(docs) VALUES('rebuild');",
    };

    for (const std::string& mut : corrupt_mutations) {
      // Reload clean copy for each targeted corruption mutation.
      const auto work = dir.file("fts5_case.db");
      std::error_code ec;
      std::filesystem::copy_file(path, work, std::filesystem::copy_options::overwrite_existing, ec);
      ASSERT_FALSE(ec);
      auto rw = WriteSession::Open(work.string());
      ASSERT_TRUE(rw.has_value());
      ExecTolerant(*rw, "PRAGMA synchronous = OFF;");
      ExecTolerant(*rw, mut);
      for (const std::string& probe : fts_probes) {
        ExecTolerant(*rw, probe);
      }
      if (!rw->autocommit()) {
        ExecTolerant(*rw, "ROLLBACK;");
      }
    }
  }

  // 2. Adversarial JSONB binary fuzzing + 2,500-level deep nesting (JSON text & JSONB binary).
  {
    auto opened = WriteSession::Open(":memory:");
    ASSERT_TRUE(opened.has_value());
    WriteSession& s = *opened;

    // Deeply nested JSON text (2500 nested arrays) must cleanly reject depth without stack
    // overflow.
    const std::string deep_json = std::string(2500U, '[') + "1" + std::string(2500U, ']');
    {
      auto prep = s.Prepare(Utf8View{"SELECT json_valid(?1), json_extract(?1, '$[0]');"});
      ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
      WriteStatement st = std::move(*prep->statement);
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text(deep_json)).has_value());
      [[maybe_unused]] const auto step = st.Step();
      [[maybe_unused]] const Status fin = st.Finalize();
    }

    // Mutate valid JSONB payloads + construct a valid-length 2500-level nested JSONB array.
    std::vector<ByteBuffer> seed_blobs;
    const std::vector<std::string> json_seeds = {
        R"({"a":[1,2.5,true,false,null,"hi\n"],"b":{"c":42}})",
        R"([0,-1,9223372036854775807,"long_string_0123456789abcdef"])",
    };
    for (const std::string& js : json_seeds) {
      auto prep = s.Prepare(Utf8View{"SELECT jsonb(?1);"});
      ASSERT_TRUE(prep.has_value() && prep->statement.has_value());
      WriteStatement st = std::move(*prep->statement);
      ASSERT_TRUE(st.Bind(1U, SqlValue::Text(js)).has_value());
      const auto step = st.Step();
      ASSERT_TRUE(step.has_value() && *step == WriteStep::Row);
      if (const auto blob = st.row()[0].blob_value(); blob.has_value()) {
        seed_blobs.push_back(ByteBuffer::CopyOf(*blob));
      }
      ASSERT_TRUE(st.Finalize().has_value());
    }
    ASSERT_FALSE(seed_blobs.empty());

    // Build a length-accurate 2500-level nested JSONB array inside-out:
    // JSONB element type 0x0B = Array, size nibble: 0..11 inline, 12=1B, 13=2B BE, 14=4B BE.
    std::vector<std::uint8_t> deep_jsonb = {0x00U};  // innermost JSONB null (0 bytes payload)
    for (std::size_t depth = 0U; depth < 2500U; ++depth) {
      const std::size_t payload_len = deep_jsonb.size();
      std::vector<std::uint8_t> next;
      if (payload_len <= 11U) {
        next.reserve(1U + payload_len);
        next.push_back(static_cast<std::uint8_t>((payload_len << 4U) | 0x0BU));
      } else if (payload_len <= 255U) {
        next.reserve(2U + payload_len);
        next.push_back(0xCBU);
        next.push_back(static_cast<std::uint8_t>(payload_len));
      } else if (payload_len <= 65535U) {
        next.reserve(3U + payload_len);
        next.push_back(0xDBU);
        next.push_back(static_cast<std::uint8_t>((payload_len >> 8U) & 0xFFU));
        next.push_back(static_cast<std::uint8_t>(payload_len & 0xFFU));
      } else {
        next.reserve(5U + payload_len);
        next.push_back(0xEBU);
        next.push_back(static_cast<std::uint8_t>((payload_len >> 24U) & 0xFFU));
        next.push_back(static_cast<std::uint8_t>((payload_len >> 16U) & 0xFFU));
        next.push_back(static_cast<std::uint8_t>((payload_len >> 8U) & 0xFFU));
        next.push_back(static_cast<std::uint8_t>(payload_len & 0xFFU));
      }
      next.insert(next.end(), deep_jsonb.begin(), deep_jsonb.end());
      deep_jsonb = std::move(next);
    }

    const auto run_jsonb_probes = [&](const std::vector<std::uint8_t>& raw) {
      const SqlValue blob_val = SqlValue::Blob(
          ByteBuffer::CopyOf(ByteView{reinterpret_cast<const std::byte*>(raw.data()), raw.size()}));
      const std::array<std::string_view, 5> queries = {
          "SELECT json_valid(?1, 8), json_type(?1);",
          "SELECT json(?1);",
          "SELECT json_extract(?1, '$.a[0]');",
          "SELECT json_set(?1, '$.x', 1);",
          "SELECT key, type FROM json_tree(?1) LIMIT 32;",
      };
      for (const std::string_view q : queries) {
        auto prep = s.Prepare(Utf8View{q});
        if (!prep.has_value() || !prep->statement.has_value()) {
          continue;
        }
        WriteStatement st = std::move(*prep->statement);
        if (st.Bind(1U, blob_val).has_value()) {
          for (std::size_t r = 0U; r < 32U; ++r) {
            auto step = st.Step();
            if (!step.has_value() || *step == WriteStep::Done) {
              break;
            }
          }
        }
        [[maybe_unused]] const Status fin = st.Finalize();
      }
    };

    run_jsonb_probes(deep_jsonb);
    run_jsonb_probes({});
    run_jsonb_probes({0xFFU});
    run_jsonb_probes({0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU});

    SplitMix64 rng{0x9876543210ABCDEFULL};
    for (std::size_t iter = 0U; iter < 200U; ++iter) {
      const ByteBuffer& base = seed_blobs[iter % seed_blobs.size()];
      std::vector<std::uint8_t> raw(base.size().value());
      if (!raw.empty()) {
        std::memcpy(raw.data(), base.view().data(), raw.size());
      }
      const std::size_t ops = 1U + rng.Range(4U);
      for (std::size_t k = 0U; k < ops && !raw.empty(); ++k) {
        const std::size_t pos = rng.Range(raw.size());
        if (rng.Range(3U) == 0U && raw.size() > 1U) {
          raw.resize(1U + rng.Range(raw.size() - 1U));
        } else {
          raw[pos] ^= static_cast<std::uint8_t>(rng.Next() & 0xFFU);
        }
      }
      run_jsonb_probes(raw);
    }
  }

  // 3. Adversarial corrupt sqlite_stat1 values must never crash/overflow the cost-based optimizer.
  {
    auto opened = WriteSession::Open(":memory:");
    ASSERT_TRUE(opened.has_value());
    WriteSession& s = *opened;
    ExecStrict(s,
               "CREATE TABLE p(id INTEGER PRIMARY KEY, k INTEGER, tag TEXT);"
               "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER, v INTEGER);"
               "CREATE INDEX idx_p_k_tag ON p(k, tag);"
               "CREATE INDEX idx_c_pid ON c(pid);"
               "INSERT INTO p VALUES (1, 10, 'a'), (2, 20, 'b'), (3, 10, 'c');"
               "INSERT INTO c VALUES (1, 1, 100), (2, 2, 200);"
               "ANALYZE;");
    const std::vector<std::string> bad_stats = {
        "UPDATE sqlite_stat1 SET stat = NULL;",
        "UPDATE sqlite_stat1 SET stat = '';",
        "UPDATE sqlite_stat1 SET stat = '0 0 0';",
        "UPDATE sqlite_stat1 SET stat = '-999999999999999999999 -1';",
        std::string{"UPDATE sqlite_stat1 SET stat = '99999999999999999999999999999999999 "} +
            "99999999999999999999';",
        "UPDATE sqlite_stat1 SET stat = 'not_a_number bogus sz=9999999999999999';",
        "INSERT INTO sqlite_stat1 VALUES('nonexistent_tbl', 'nonexistent_idx', '100 10 1');",
    };
    for (const std::string& st_sql : bad_stats) {
      ExecTolerant(s, st_sql);
      ExecTolerant(s,
                   "EXPLAIN QUERY PLAN SELECT p.id, c.v FROM p JOIN c ON p.id = c.pid "
                   "WHERE p.k IN (10, 20) ORDER BY p.k, p.tag;");
      ExecTolerant(s,
                   "SELECT p.id, c.v FROM p JOIN c ON p.id = c.pid "
                   "WHERE p.k IN (10, 20) ORDER BY p.k, p.tag;");
      ExecTolerant(s, "PRAGMA optimize;");
    }
    ExecStrict(s, "ANALYZE;");
    ExecStrict(s, "PRAGMA integrity_check;");
  }
}

}  // namespace
}  // namespace modern_sqlite
