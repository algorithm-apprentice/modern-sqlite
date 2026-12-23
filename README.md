# Modern SQLite

Modern SQLite is a clean-room, **strict standard C++23** reimplementation of
SQLite (`v1.7.0+`). It delivers bidirectional **SQLite 3.54.x** on-disk file,
rollback-journal, and WAL compatibility on top of a build-time-enforced
**14-layer acyclic CMake architecture** with explicit ownership, typed
`Result`/`Status` error handling, *Parse, don't validate* boundaries, and a
single canonical owner for shared rules.

## Capabilities

- **On-disk, durability & multi-core concurrency (SQLite 3.54.x):**
  - Full read/write SQLite 3 B-tree engine (interior/leaf balancing, overflow
    chains, freelist reclamation, pointer-map `auto_vacuum` /
    `incremental_vacuum`, `PRAGMA optimize`, bottom-up bulk index construction,
    `VACUUM [INTO]`, `PRAGMA integrity_check` / `quick_check`, bidirectional
    interoperability with upstream SQLite).
  - Real `PRAGMA synchronous` (`OFF`/`NORMAL`/`FULL`/`EXTRA`), all 6
    `PRAGMA journal_mode` modes (`DELETE`/`TRUNCATE`/`PERSIST`/`MEMORY`/`WAL`/
    `OFF`), rollback journal with nested `SAVEPOINT` / `ROLLBACK TO` / `RELEASE`,
    single-connection interleaved active read/write statements, hot-journal
    crash recovery, and deterministic VFS fault injection.
  - Multi-connection **WAL mode** (`-wal` frames/checksums, `-shm` wal-index,
    snapshot read-marks, all checkpoint modes, crash recovery, read-only
    `WAL_SHM_RDONLY` fallback), **lock-free per-slot SHM read locks**
    (64-byte cache-line stride), and **`BEGIN CONCURRENT`** optimistic
    page-level multi-writer MVCC with Leader-Follower group commit.
  - Native POSIX (Linux/macOS), native Win32, and `:memory:` VFS backends with
    5-state locking, `busy_timeout`, `busy_handler`, and lock-free `interrupt`.
- **SQL engine & cost-based optimizer:**
  - Full SQL-92 queries, all join forms including parenthesized `USING` /
    `NATURAL`, `GROUP BY`/`HAVING` (with first-class `HashGroup`), `DISTINCT`,
    `VALUES`, `UNION`/`UNION ALL`/`INTERSECT`/`EXCEPT`, `ORDER BY` +
    `LIMIT`/`OFFSET` + bounded top-N, correlated & uncorrelated subqueries
    (with automatic `HashJoin` decorrelation), `WITH` & multi-arm
    `WITH RECURSIVE` CTEs, and `PRAGMA reverse_unordered_selects`.
  - Cost-based optimizer (`SolveWherePath`, `sqlite_stat1`, expression indexes,
    partial indexes with predicate implication, `IN` / `OR`-to-`IN` / semi-join
    seeks, `LIKE [ESCAPE]` / `GLOB` prefix scans, `EXPLAIN` /
    `EXPLAIN QUERY PLAN`).
  - Window functions (`OVER`, `WINDOW`, `ROWS`/`RANGE`/`GROUPS`, `EXCLUDE`,
    `FILTER`, all 11 built-in + aggregate window functions).
  - Persistent & `TEMP` tables (rowid & `WITHOUT ROWID`), indexes, views,
    triggers (`BEFORE`/`AFTER`/`INSTEAD OF`, `OLD`/`NEW`, `RAISE`),
    `ATTACH`/`DETACH DATABASE`, `ALTER TABLE` (`RENAME TO`, `ADD/RENAME/DROP COLUMN`),
    `CREATE TABLE AS SELECT`, `REINDEX`, `ANALYZE`, `NOT NULL`/`CHECK`/`UNIQUE`/
    `PRIMARY KEY`/`FOREIGN KEY` (`DEFERRABLE`, actions), `ON CONFLICT`, native
    bytecode `UPSERT`, `RETURNING`, `UPDATE ... FROM`, `AUTOINCREMENT`,
    `STRICT`, `VIRTUAL`/`STORED` generated columns, introspection PRAGMAs, and
    all **31 `pragma_*` TVFs**.
- **Built-in functions & extensions:**
  - Core scalar/aggregate library, all **29 SQLite 3.54.0 math functions**,
    modern string/hex/RNG/info functions (`concat`, `concat_ws`, `unhex`,
    `printf`/`format`, etc.), and full Date/Time functions.
  - **FTS5 full-text search** with SQLite 3.54.x binary LSM shadow tables
    (`unicode61`/`ascii`/`porter`, varint delta postings, multi-level doclist
    indexes, tombstones, `bm25()`/`highlight()`/`snippet()`, `ORDER BY rank`,
    contentless & external-content modes, bidirectional upstream interop).
  - **JSON1 / JSON5 / binary JSONB** (16 scalar + `->`/`->>`, 2 aggregate/window,
    12 `jsonb*` functions, 8-bit value subtypes, `json_each`/`json_tree`) and
    general virtual tables / TVFs (`generate_series`, writable `xUpdate`,
    `sqlite3_create_module_v2`).
- **Dual APIs, packaging & interactive CLI:**
  - Zero-copy C++23 embedded API (`<modern_sqlite/database.hpp>`,
    `<modern_sqlite/connection_pool.hpp>`) plus lower-level `WriteSession` /
    `ReadSession` with `std::expected`-based `Result<T>` / `Status`.
  - Thread-safe ISO C11 `sqlite3.h` + `sqlite3ext.h` C API exporting
    **265 `sqlite3_*` symbols** (covering all CPython 3.13/3.14 `_sqlite3`
    imports, dynamic C extension loading via `sqlite3_load_extension` /
    279-slot `sqlite3_api_routines` verified with `sqlite-vec`, driver metadata,
    custom VFS registration, UTF-16 adapters, `FULLMUTEX`/`NOMUTEX`, Online
    Backup, Incremental BLOB I/O, `serialize`/`deserialize`, hooks, authorizer,
    and custom UDFs/collations/vtabs).
  - Conflict-free shared library (`modern_sqlite3.dll` / `libmodern_sqlite3.so`
    / `libmodern_sqlite3.dylib`, opt-in `-DMODERN_SQLITE_DROPIN_SQLITE3_NAME=ON`),
    CMake `find_package(modern_sqlite CONFIG)`, `pkg-config` (`modern-sqlite.pc`),
    cross-platform release packaging, and the interactive `modern-sqlite` CLI.

See [docs/known-divergences.md](docs/known-divergences.md) for active P1/P2
boundaries and [CHANGELOG.md](CHANGELOG.md) for detailed release history.

## Verification & Performance

| Gate | Result |
|---|---|
| Official 622-file SQLite `sqllogictest` corpus | **621 / 622 passed** (`210,786 / 210,786` statements `100%`, `5,729,089 / 5,729,093` queries, 0 unexpected failures; 1 documented 2008 harness quirk) |
| Live CPython 3.14 `test_sqlite3` | **514 / 514 OK — 0 failures, 0 errors** (`507 passed, 7 skipped`) |
| Live ecosystem drivers (`tools/verify_ecosystem_drivers.py`) | **100% passed** across unmodified **Django 6.1.4**, **SQLAlchemy 2.1.9 + Alembic 1.20.1**, **rusqlite 0.34.0**, **better-sqlite3 13.2.0**, and prebuilt **sqlite-vec v0.1.9**, with all DBs passing upstream SQLite 3.54.1 `PRAGMA integrity_check` |
| Differential fuzzing & crash recovery | **0 divergences** against SQLite 3.54.x; multi-process `TerminateProcess`/`SIGKILL` crash-recovery interop (5/5) + 7 `libFuzzer` targets |
| Formal proofs, unit, sanitizer & CI suites | **19 formal proofs** (`tests/formal/`), **2,511+ unit tests**, 265-symbol export check, deterministic VFS fault injection, ASan/UBSan/TSan, and cross-platform CI (Linux, macOS ARM64, Native Windows MSVC) |
| Performance vs native SQLite 3.54.x | Core `:memory:` 14 workloads: **`0.64x–0.65x` geomean (14/14 wins)** · Real-world C API 16–17 workloads: **`0.64x–0.75x` geomean** · Multi-core WAL reads: **1.24M–3.61M QPS (4T–8T)** · `BEGIN CONCURRENT` writes: **2.82x–2.99x** 4T/8T scaling |

## Quick Start

### Build & Test (Linux / macOS)

Requires CMake 3.25+, Ninja, Python 3.10+, and a C++23 compiler (GCC 14+ / Clang 19+):

```sh
cmake --preset dev-debug
cmake --build --preset dev-debug
ctest --preset dev-debug
```

For Release builds, discipline checks, and optional LTO / two-pass PGO:

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release
python3 tools/check_engineering_discipline.py
python3 tools/project_graph.py validate

# Optional LTO (release-lto) or two-pass PGO (release-pgo-generate -> trainer -> release-pgo-use):
cmake --preset release-lto && cmake --build --preset release-lto && ctest --preset release-lto
cmake --preset release-pgo-generate && cmake --build --preset release-pgo-generate
./build/release-pgo/modern_sqlite_pgo_trainer
# On Clang: llvm-profdata merge -output=build/release-pgo/pgo-profiles/default.profdata build/release-pgo/pgo-profiles/*.profraw
cmake --preset release-pgo-use && cmake --build --preset release-pgo-use && ctest --preset release-pgo-use
```

### Build & Test (Native Windows MSVC)

Open an x64 Visual Studio 2026 developer shell and run:

```powershell
cmake --preset windows-debug
cmake --build --preset windows-debug --parallel
ctest --preset windows-debug
```

### Install & Interactive CLI

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local

# Launch the interactive shell or run one-shot SQL:
modern-sqlite -box :memory: "SELECT 'hello' AS greeting, 40 + 2 AS answer;"
```

### Minimal C++23 Example (`<modern_sqlite/database.hpp>`)

```cpp
#include <modern_sqlite/database.hpp>
#include <cmath>

auto db = modern_sqlite::Database::OpenInMemory({.foreign_keys = true});
if (db.has_value()) {
  (void)db->Execute("CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, score REAL);");
  (void)db->Execute("INSERT INTO items VALUES (?1, ?2, ?3);", 1, "neon", 42.5);
  (void)db->CreateFunction("hypot2", [](double a, double b) { return std::hypot(a, b); });

  if (auto query = db->Query<std::int64_t, std::string_view, double>(
          "SELECT id, name, hypot2(score, 1.0) FROM items ORDER BY id;")) {
    for (auto&& row : *query) {
      if (row.has_value()) {
        const auto& [id, name, metric] = *row;  // name is zero-copy std::string_view
      }
    }
  }
}
```

### Minimal C11 Example (`modern_sqlite::c_api`)

```c
#include "sqlite3.h"

sqlite3* db = NULL;
if (sqlite3_open(":memory:", &db) == SQLITE_OK) {
  sqlite3_exec(db, "CREATE TABLE kv(k TEXT PRIMARY KEY, v INT);", NULL, NULL, NULL);
  sqlite3_exec(db, "INSERT INTO kv VALUES ('answer', 42);", NULL, NULL, NULL);
  sqlite3_close(db);
}
```

## Documentation

- [Codebase Map & 14-Layer Architecture](docs/codebase-map.md)
- [Architecture & Design Rules](docs/architecture.md)
- [Agent Contract](AGENTS.md)
- [Repository Tools Catalog](tools/README.md)
- [Verification Domains & Commands](docs/verification.md)
- [Known Non-Blocking Divergences](docs/known-divergences.md)
- [Architecture Decision Records](docs/adr/README.md)
- [Roadmap](ROADMAP.md) & [Changelog](CHANGELOG.md)
- [Standalone Consumer Examples](examples/README.md) & [Security Policy](SECURITY.md)
