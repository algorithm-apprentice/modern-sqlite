# Modern SQLite

Modern SQLite is a ground-up **strict standard C++23** reimplementation of
SQLite (`v1.0.0`). It delivers bidirectional **SQLite 3.54.x** on-disk file,
rollback-journal, and WAL compatibility on top of an acyclic layered
architecture with explicit ownership, typed `Result`/`Status` error handling,
and *Parse, don't validate* invariants enforced across compiler and VM
boundaries.

All **52/52** roadmap DAG nodes are complete.

## Capabilities

- **On-disk & durability parity (SQLite 3.54.x):**
  - Full read/write SQLite 3 B-tree storage engine (interior/leaf balancing,
    overflow chains, freelist reclamation, `PRAGMA integrity_check` /
    `quick_check`, bidirectional interop with upstream SQLite).
  - Rollback journal with nested `SAVEPOINT` / `ROLLBACK TO` / `RELEASE` and
    hot-journal crash recovery.
  - Multi-connection **WAL mode** (`-wal` frames/checksums, `-shm` wal-index,
    snapshot read-marks, `PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`
    checkpoints, crash recovery, bidirectional WAL interop).
  - Native POSIX (Linux/macOS), native Win32, and `:memory:` VFS backends with
    5-state locking, `busy_timeout`, `busy_handler`, and `interrupt`.
- **SQL engine:**
  - Full SQL-92 queries, `INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/`USING`
    joins, `GROUP BY`/`HAVING`, `DISTINCT`, `VALUES`, `UNION`/`UNION ALL`/
    `INTERSECT`/`EXCEPT`, `ORDER BY` + `LIMIT`/`OFFSET` + bounded top-N,
    correlated & uncorrelated subqueries, `WITH` & `WITH RECURSIVE` CTEs.
  - Window functions (`OVER`, `WINDOW`, `PARTITION BY`, `ORDER BY`,
    `ROWS`/`RANGE`/`GROUPS`, `EXCLUDE`, `FILTER`, all 11 built-in window
    functions plus aggregate window functions).
  - `CREATE`/`DROP` persistent & `TEMP`/`TEMPORARY` tables, indexes, views, and
    triggers (`BEFORE`/`AFTER`/`INSTEAD OF`, `OLD`/`NEW`, `RAISE`,
    `temp.*` shadowing, `sqlite_temp_schema`, transactional/savepoint rollback),
    `ATTACH`/`DETACH DATABASE` (file-backed & `:memory:`, cross-DB `JOIN` /
    `INSERT ... SELECT` / `CTAS` / `ALTER` / `DROP` / multi-DB transactions),
    `ALTER TABLE` (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`),
    `CREATE TABLE AS SELECT`, `VACUUM` / `VACUUM INTO`, `REINDEX`, `ANALYZE`
    (`sqlite_stat1`).
  - Complete constraints & DML: `NOT NULL`, `CHECK`, `UNIQUE`, composite
    `PRIMARY KEY`, `FOREIGN KEY` (`CASCADE`/`SET NULL`/`SET DEFAULT`/
    `RESTRICT`/`DEFERRABLE`), `ON CONFLICT` clauses, `UPSERT`, `RETURNING`,
    `AUTOINCREMENT`, `STRICT` tables, `VIRTUAL`/`STORED` generated columns.
  - Built-in functions & extensions: full core scalar & aggregate library
    (including `printf`/`format`, Date/Time functions `date`/`time`/`datetime`/
    `julianday`/`unixepoch`/`strftime`/`timediff`), virtual tables & TVFs
    (`generate_series`, writable `xUpdate`, C API `sqlite3_create_module_v2`),
    and JSON1/JSON5 (`->`/`->>`, 20 functions, `json_each`/`json_tree`).
- **Dual APIs:**
  - Native C++23 `ReadSession` / `WriteSession` API with explicit ownership and
    `std::expected`-based `Result<T>` / `Status`.
  - Pure C11-compatible `sqlite3.h` C API (`modern_sqlite::c_api`) supporting
    prepared statements, custom functions/aggregates, collations, virtual
    tables, WAL checkpointing, `sqlite3_txn_state`, `sqlite3_expanded_sql`,
    `sqlite3_stmt_isexplain`, `sqlite3_db_config`, `sqlite3_compileoption_*`,
    and `sqlite3_keyword_*`.

See [docs/known-divergences.md](docs/known-divergences.md) for the explicit,
tracked list of deferred long-tail features (such as `WITHOUT ROWID` writes,
binary JSONB, and UTF-16).

## Verification & Performance

| Verification Gate | Result |
|---|---|
| Official 622-file SQLite `sqllogictest` corpus | **621 / 622 files passed** (`210,786 / 210,786` statements `100%`, `5,729,089 / 5,729,093` queries, 0 unexpected failures; only 1 documented 2008 harness quirk) |
| Live SQLite 3.54.1 differential fuzzing (`tools/differential_sql_fuzz.py`) | **0 divergences** across randomized windows, mixed-type expressions, and stateful DML/savepoint/trigger suites |
| Formal & model proofs (`tests/formal/`) | **19 formal proofs** (`31 / 31` tests) covering B-tree balancing, WAL/rollback crash recovery, VM static proofs, algebraic lowering, and temp/main schema transactions |
| Core unit & C API tests | **2,400+ unit tests**, C++ & C11 C API tests, ASan/UBSan sanitizer runs, libFuzzer harnesses, and cross-platform CI (Linux, macOS, Native Windows MSVC) |
| Core `:memory:` benchmarks vs native SQLite 3.54.1 (14 workloads) | **MSVC `/O2`: 14 / 14 wins (`0.65x` geomean)** · **GCC 16 `-O3`: `0.64x` geomean** across point lookups, scans, indexes, joins, `DISTINCT`, `UNION`, top-N, `GROUP BY`, batch `INSERT`, `CREATE INDEX`, and `UPDATE` |
| Real-world benchmarks vs native SQLite 3.54.1 (17 workloads) | **GCC 16 `-O3`: 17 / 17 wins (`0.64x` geomean)** · **MSVC `/O2`: 16 / 17 wins (`0.65x` geomean)** across `sqlite3_prepare_v2`, ad-hoc queries, TEXT point/index/`GROUP BY`, `LIKE`, filtered scans, unindexed hash joins, composite indexes, window functions, WAL commits/checkpoints, and cold disk reads |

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

### Minimal C++23 Example

```cpp
#include "modern_sqlite/session/write_session.hpp"

auto session = modern_sqlite::WriteSession::Open(":memory:");
if (session.has_value()) {
  auto prepared = session->Prepare(modern_sqlite::Utf8View{"SELECT 40 + 2;"});
  if (prepared.has_value() && prepared->statement.has_value()) {
    auto step = prepared->statement->Step();
    if (step.has_value() && *step == modern_sqlite::WriteStep::kRow) {
      auto answer = prepared->statement->row()[0].integer_value();  // 42
    }
    [[maybe_unused]] auto done = prepared->statement->Finalize();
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

- [V1.0 Roadmap](ROADMAP.md)
- [Changelog](CHANGELOG.md)
- [Architecture & Acyclic Layering](docs/architecture.md)
- [Known Non-Blocking Divergences](docs/known-divergences.md)
- [Architecture Decision Records](docs/adr/README.md)
- [Verification Domains & Commands](docs/verification.md)
- [Agent Contract](AGENTS.md)
- [Project Manifest](project/manifest.json) & [Module Graph](project/module-graph.json)
