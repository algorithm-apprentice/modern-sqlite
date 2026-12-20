# Modern SQLite

Modern SQLite is a clean-room, **strict standard C++23** reimplementation of
SQLite (`v1.7.0`). It delivers bidirectional
**SQLite 3.54.x** on-disk file, rollback-journal, and WAL compatibility on top
of a build-time-enforced **12-layer acyclic CMake architecture** with explicit
ownership, typed `Result`/`Status` error handling, and *Parse, don't validate*
invariants enforced across compiler and VM boundaries.

All **52/52** V1.0 roadmap DAG nodes, all post-V1.0 **Stage A / B / C / D / E / F**
milestones (`v1.1.0`–`v1.5.0`), the `v1.2.1` hardening pass, the `v1.6.0`
production hardening & ecosystem release, and the `v1.7.0` multi-writer WAL MVCC,
crash-recovery fuzzing, end-to-end performance dominance (**`0.66×–0.75×` geomean,
14/16 wins vs SQLite 3.54.0**), and zero-copy C++23 embedded API milestone are
complete.

## Capabilities

- **On-disk, durability & multi-core concurrency (SQLite 3.54.x):**
  - Full read/write SQLite 3 B-tree storage engine (interior/leaf balancing,
    overflow chains, freelist reclamation, pointer-map pages with SQLite 3.54.0
    on-disk **`PRAGMA auto_vacuum`** (`NONE`/`FULL`/`INCREMENTAL`) and
    **`PRAGMA incremental_vacuum[(N)]`**, **`PRAGMA optimize[(mask)]`**,
    bottom-up bulk index construction, `VACUUM` / `VACUUM INTO`,
    `PRAGMA integrity_check` / `quick_check`, bidirectional interop with
    upstream SQLite).
  - Real `PRAGMA synchronous` (`OFF`/`NORMAL`/`FULL`/`EXTRA`) durability
    barriers, all 6 `PRAGMA journal_mode` modes (`DELETE`/`TRUNCATE`/`PERSIST`/
    `MEMORY`/`WAL`/`OFF`), rollback journal with nested `SAVEPOINT` /
    `ROLLBACK TO` / `RELEASE`, single-connection **interleaved concurrent active
    read/write statements** (including non-LIFO savepoints and re-entrant UDF
    writes), hot-journal crash recovery, and deterministic VFS fault-injection
    verification.
  - Multi-connection **WAL mode** (`-wal` frames/checksums, `-shm` wal-index,
    snapshot read-marks, `PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`
    checkpoints, crash recovery, read-only directory / read-only `-shm`
    heap-only **`WAL_SHM_RDONLY`** fallback, bidirectional WAL interop) with
    **lock-free per-slot shared-memory read locks** (64-byte cache-line stride,
    zero mutex and zero OS syscalls on overlapping reads) and `READ_LOCK(1..4)`
    read-mark spreading for multi-core read scaling.
  - Native POSIX (Linux/macOS), native Win32, and `:memory:` VFS backends with
    5-state locking, `busy_timeout`, `busy_handler`, and lock-free `interrupt`.
- **SQL engine & cost-based optimizer:**
  - Full SQL-92 queries, `INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/`USING`
    joins, `GROUP BY`/`HAVING`, `DISTINCT`, `VALUES`, `UNION`/`UNION ALL`/
    `INTERSECT`/`EXCEPT`, `ORDER BY` + `LIMIT`/`OFFSET` + bounded top-N,
    correlated & uncorrelated subqueries, `WITH` & multi-arm `WITH RECURSIVE`
    CTEs, and `PRAGMA reverse_unordered_selects`.
  - Cost-based join & access-path optimizer (`SolveWherePath`, `sqlite_stat1`
    statistics, **expression indexes** `CREATE [UNIQUE] INDEX ON t(<expr>)`,
    **partial indexes** `CREATE [UNIQUE] INDEX ... WHERE` with
    sound predicate implication and outer-join safety, `IN (...)` / `OR`-to-`IN`
    / semi-join `IN (SELECT ...)` indexed and rowid seeks with `ORDER BY`
    elimination, `LIKE [ESCAPE]` / `GLOB` prefix index range scans, derived-table/CTE
    cardinality propagation, and `EXPLAIN` / `EXPLAIN QUERY PLAN` disassembly).
  - Window functions (`OVER`, `WINDOW`, `PARTITION BY`, `ORDER BY`,
    `ROWS`/`RANGE`/`GROUPS`, `EXCLUDE`, `FILTER`, all 11 built-in window
    functions plus aggregate window functions).
  - `CREATE`/`DROP` persistent & `TEMP`/`TEMPORARY` tables (both rowid and
    **`WITHOUT ROWID`** tables with full read/write/index/trigger/FK/VACUUM
    support), indexes, views, and
    triggers (`BEFORE`/`AFTER`/`INSTEAD OF`, `OLD`/`NEW`, `RAISE`,
    `temp.*` shadowing, `sqlite_temp_schema`, transactional/savepoint rollback),
    `ATTACH`/`DETACH DATABASE` (file-backed & `:memory:`, cross-DB `JOIN` /
    `INSERT ... SELECT` / `CTAS` / `ALTER` / `DROP` / multi-DB transactions),
    `ALTER TABLE` (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`),
    `CREATE TABLE AS SELECT`, `REINDEX`, `ANALYZE` (`sqlite_stat1`).
  - Complete constraints & DML: `NOT NULL`, `CHECK`, `UNIQUE`, composite
    `PRIMARY KEY`, `FOREIGN KEY` (`CASCADE`/`SET NULL`/`SET DEFAULT`/
    `RESTRICT`/`DEFERRABLE`), `ON CONFLICT` clauses, `UPSERT`, `RETURNING`,
    **`UPDATE ... FROM`** with target aliases and multi-column row-value
    `SET (a, b) = (...)`, `AUTOINCREMENT`, `STRICT` tables, `VIRTUAL`/`STORED`
    generated columns, and **31 `pragma_*` table-valued functions** plus
    introspection PRAGMAs (`compile_options`, `collation_list`, `function_list`,
    `module_list`, `pragma_list`).
- **Built-in functions & extensions:**
  - Full core scalar & aggregate library including all **29 SQLite 3.54.0 math
    functions** (`SQLITE_ENABLE_MATH_FUNCTIONS`: `ceil`/`ceiling`/`floor`/`trunc`,
    `ln`/`log`/`log10`/`log2`, `exp`/`pow`/`power`/`mod`/`sqrt`/`pi`/`radians`/
    `degrees`, and trig/hyperbolic families), modern string/hex/RNG/info
    functions (`concat`, `concat_ws`, `unhex`, `octet_length`, `printf`/`format`,
    `random`, `randomblob`, `sqlite_version`, `sqlite_source_id`,
    `sqlite_compileoption_used`/`get`), and Date/Time functions (`date`/`time`/
    `datetime`/`julianday`/`unixepoch`/`strftime`/`timediff`).
  - **FTS5 full-text search with SQLite 3.54.x binary LSM shadow tables**
    (`CREATE VIRTUAL TABLE ... USING fts5(...)` with `unicode61`/`ascii`/`porter`
    tokenizers, binary `*_data`/`*_idx`/`*_content`/`*_docsize`/`*_config`
    inverted index segments with varint delta postings, multi-level doclist
    indexes, LSM merging with tombstones, `detail=full|column|none`,
    `columnsize`, `prefix`, contentless & external-content modes, full query
    grammar, `MATCH` pushdown, `bm25()`/`highlight()`/`snippet()`,
    `ORDER BY rank`, `UNINDEXED`, `optimize`/`merge`/`rebuild`/`integrity-check`,
    and bidirectional SQLite 3.54.1 on-disk interoperability).
  - **JSON1 / JSON5 / binary JSONB** (16 named JSON1 scalar functions plus
    `->`/`->>`, 2 text JSON1 aggregate/window functions, all 12 `jsonb*` binary
    JSONB scalar/aggregate/window functions, general 8-bit value subtypes
    including across materialized window frames, and `json_each`/`json_tree`
    TVFs) and general virtual tables & TVFs (`generate_series`, writable
    `xUpdate`, C API `sqlite3_create_module_v2`).
- **Dual APIs, shared library packaging & interactive CLI:**
  - Native C++23 `ReadSession` / `WriteSession` API with explicit ownership,
    `std::expected`-based `Result<T>` / `Status`, `noexcept` named error
    factories, and clean modern `PascalCase` scoped `enum class` types across
    all 327 enums.
  - Thread-safe, pure C11-compatible `sqlite3.h` + `sqlite3ext.h` C API
    (`modern_sqlite::c_api`) exporting **265 `sqlite3_*` symbols** (covering
    **89/89** CPython 3.13/3.14 `_sqlite3` imports, **dynamic C extension
    loading** via `sqlite3_load_extension` / 279-slot `sqlite3_api_routines` /
    `sqlite3_auto_extension` / `sqlite3_str_*` / pointer passing verified with
    prebuilt `sqlite-vec v0.1.9`, driver column/table metadata APIs
    `sqlite3_column_{database,table,origin}_name` & `sqlite3_table_column_metadata`,
    custom VFS registration `sqlite3_vfs_{find,register,unregister}`,
    `sqlite3_file_control`, `sqlite3_uri_*` / `sqlite3_filename_*`,
    `SQLITE_CONFIG_URI`, `sqlite3_{status,status64,db_status,stmt_status}`,
    `sqlite3_{soft,hard}_heap_limit64`, `sqlite3_db_{name,cacheflush,release_memory}`,
    `sqlite3_error_offset`, full connection-local **UTF-16 adapters**,
    `sqlite3_value_subtype` / `sqlite3_result_subtype`, `FULLMUTEX`/`NOMUTEX`
    serialization, `sqlite3_config`, `sqlite3_mutex_*`, Online Backup,
    Incremental BLOB I/O, `serialize`/`deserialize`, `trace` / `profile` /
    `trace_v2`, `collation_needed[16]`, `progress_handler`, `set_authorizer`,
    commit/rollback/update/WAL hooks, `sqlite3_limit`, custom
    window/scalar/aggregate functions, collations, and virtual tables).
  - Conflict-free shared library (`modern_sqlite3.dll` / `libmodern_sqlite3.so`
    / `libmodern_sqlite3.dylib`, opt-in `-DMODERN_SQLITE_DROPIN_SQLITE3_NAME=ON`),
    CMake `install()` / `find_package(modern_sqlite CONFIG)`, `pkg-config`
    (`modern-sqlite.pc`), cross-platform release packaging workflow
    (`.github/workflows/release.yml`), and the interactive `modern-sqlite` CLI shell.

See [docs/known-divergences.md](docs/known-divergences.md) for the explicit,
tracked list of remaining P1/P2 deferred items.

## Verification & Performance

| Verification Gate | Result |
|---|---|
| Official 622-file SQLite `sqllogictest` corpus | **621 / 622 files passed** (`210,786 / 210,786` statements `100%`, `5,729,089 / 5,729,093` queries, 0 unexpected failures; only 1 documented 2008 harness quirk) |
| Live CPython 3.14 `test_sqlite3` ecosystem suite | **514 / 514 OK — 0 failures, 0 errors** (**507 passed, 7 skipped** in `0.65s`; **87 / 87** `_sqlite3` symbols exported; 100% pass across DB-API, backup, incremental BLOB, serialize/deserialize, window functions, progress, trace, authorizer, factory, types, hooks, multiprocess locking, and dump) |
| Live multi-driver ecosystem verification (`tools/verify_ecosystem_drivers.py`) | **100% passed** across unmodified **Django 6.1.4** (built-in `auth`/`contenttypes`/`sessions` migrations + ORM + atomic savepoints), **SQLAlchemy 2.1.9 + Alembic 1.20.1** (`batch_alter_table`, ORM, reflection), full-feature **rusqlite 0.34.0** (`trace`/`profile`/`collation_needed`/UDF/FTS5/Backup), natively compiled **better-sqlite3 13.2.0** (WAL, BigInt, JS UDF/aggregate/virtual table, async backup, serialize/deserialize), and prebuilt **sqlite-vec v0.1.9** (`vec0.dll`, 23/23), with every generated database passing upstream SQLite 3.54.1 `PRAGMA integrity_check` |
| Live SQLite 3.54.1 differential fuzzing & feature parity | **0 divergences** across Stage C–F randomized windows, mixed-type expressions, stateful DML/savepoint/trigger suites, Stage C2 optimizer queries, `WITHOUT ROWID`, JSONB, multi-arm `WITH RECURSIVE`, `WAL_SHM_RDONLY`, `PRAGMA reverse_unordered_selects`, FTS5 binary LSM interop, expression indexes, `UPDATE ... FROM`, `EXPLAIN [QUERY PLAN]`, `pragma_*` TVFs, `auto_vacuum`/`incremental_vacuum`, and 101 math/string/hex scalar expressions |
| Formal & model proofs (`tests/formal/`) | **19 formal proofs** (`31 / 31` tests) covering B-tree balancing, WAL/rollback crash recovery, VM static proofs, algebraic lowering, and temp/main schema transactions |
| Core unit, VFS, C API & sanitizer suites | **2,511+ unit tests**, 40 C++ C API tests + C11 static/shared smoke & **265-symbol** export checks, deterministic VFS fault-injection suite, 44 bidirectional pinned-SQLite compatibility cases, handle/OOM conservation harnesses, ASan/UBSan/LSan sanitizer runs, libFuzzer harnesses, and 12/12 cross-platform CI (Linux, macOS ARM64, Native Windows MSVC) |
| Core `:memory:` benchmarks vs native SQLite 3.54.1 (14 workloads) | **MSVC `/O2`: 14 / 14 wins (`0.65x` geomean)** · **GCC 16 `-O3`: `0.64x` geomean** across point lookups, scans, indexes, joins, `DISTINCT`, `UNION`, top-N, `GROUP BY`, batch `INSERT`, `CREATE INDEX`, and `UPDATE` |
| Real-world benchmarks vs native SQLite 3.54.1 (17 workloads) | **GCC 16 `-O3`: 17 / 17 wins (`0.64x` geomean)** · **MSVC `/O2`: 16 / 17 wins (`0.65x` geomean)** across `sqlite3_prepare_v2`, ad-hoc queries, TEXT point/index/`GROUP BY`, `LIKE`, filtered scans, unindexed hash joins, composite indexes, window functions, WAL commits/checkpoints, and cold disk reads |
| Multi-core WAL concurrent read scaling (Windows MSVC Release) | Active WAL: **1.24M–1.61M QPS** at 4T (vs `178k` baseline, **7x–9x** throughput gain) and **2.55M–3.61M QPS** at 8T (vs `65k` baseline, **39x–55x** throughput gain; `3.92x–6.80x` at 4T / `8.04x–15.22x` at 8T vs 1T depending on 1T baseline/turbo variance) |

## Quick Start

### Build & Test (Linux / macOS)

Requires CMake 3.25+, Ninja, Python 3.10+, and a C++23 compiler (GCC 14+ / Clang 19+):

```sh
cmake --preset dev-debug
cmake --build --preset dev-debug
ctest --preset dev-debug
```

For Release builds and project metadata verification:

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release
python3 tools/project_graph.py validate
```

### Optional LTO & Profile-Guided Optimization (Release)

All optimization flags default to `OFF`. For peak runtime throughput and code layout (L1I/iTLB locality), enable Link-Time Optimization (`release-lto`) or two-pass Profile-Guided Optimization (`release-pgo-generate` → `modern_sqlite_pgo_trainer` → `release-pgo-use`) with GCC, Clang, or MSVC:

```sh
# 1. Link-Time Optimization only (MSVC /GL+/LTCG, Linux/macOS GCC -flto=auto, Clang ThinLTO)
cmake --preset release-lto
cmake --build --preset release-lto
ctest --preset release-lto

# 2. Two-pass PGO (same build/release-pgo directory across both passes;
#    MSVC automatically enables /GL+/LTCG; on Linux/macOS optionally add -DMODERN_SQLITE_ENABLE_LTO=ON)
cmake --preset release-pgo-generate
cmake --build --preset release-pgo-generate
./build/release-pgo/modern_sqlite_pgo_trainer
# MSVC with shared modern_sqlite3.dll: also build & run modern_sqlite_pgo_shared_trainer
#   cmake --build build/release-pgo --target modern_sqlite_pgo_shared_trainer
#   ./build/release-pgo/modern_sqlite_pgo_shared_trainer
# MSVC with custom MODERN_SQLITE_PGO_PROFILE_DIR: set VCPROFILE_PATH to that directory before running trainers.
# Clang only: merge raw profiles before Pass 2:
#   llvm-profdata merge -output=build/release-pgo/pgo-profiles/default.profdata build/release-pgo/pgo-profiles/*.profraw
cmake --preset release-pgo-use
cmake --build --preset release-pgo-use
ctest --preset release-pgo-use
```

### Build & Test (Native Windows MSVC)

Open an x64 Visual Studio 2026 developer shell and run:

```powershell
cmake --preset windows-debug
cmake --build --preset windows-debug --parallel
ctest --preset windows-debug
```

### Install, Shared C API Library, and Interactive CLI

Build and install the C++23 static library, shared C API library (`modern_sqlite3.dll` / `libmodern_sqlite3.so` / `libmodern_sqlite3.dylib` — conflict-free alongside system `libsqlite3`), `find_package(modern_sqlite CONFIG)` metadata, `pkg-config` (`modern-sqlite.pc`), and interactive `modern-sqlite` CLI shell:

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local

# Optional: build with -DMODERN_SQLITE_DROPIN_SQLITE3_NAME=ON into an isolated
# prefix when you explicitly want sqlite3.dll / libsqlite3.so drop-in naming.

# Launch the interactive shell or run one-shot SQL / JSON / box output:
modern-sqlite -box :memory: "SELECT 'hello' AS greeting, 40 + 2 AS answer;"
```

### Minimal C++23 Example (`v1.7.0` — `<modern_sqlite/database.hpp>`)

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

For multi-core WAL workloads, `<modern_sqlite/database.hpp>` also ships RAII
`Transaction` / `Savepoint`, `db.WithConcurrentRetry(retries, fn)` over
`BEGIN CONCURRENT` optimistic page-level MVCC, and thread-safe `ConnectionPool`.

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

- [Standalone Consumer Examples (`find_package` & `pkg-config`)](examples/README.md)
- [Security Policy](SECURITY.md)
- [Roadmap (V1.0 & Post-V1.0)](ROADMAP.md)
- [Changelog](CHANGELOG.md)
- [Architecture & Acyclic Layering](docs/architecture.md)
- [Known Non-Blocking Divergences](docs/known-divergences.md)
- [Architecture Decision Records](docs/adr/README.md)
- [Verification Domains & Commands](docs/verification.md)
- [Agent Contract](AGENTS.md)
- [Project Manifest](project/manifest.json) & [Module Graph](project/module-graph.json)
