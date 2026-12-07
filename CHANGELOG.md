# Changelog

All notable changes to Modern SQLite are documented in this file.

## [Unreleased]

### Code Quality & Ergonomics
- **Modern C++23 scoped enum naming (#407, post-`v1.2.0`):** Removed the
  legacy C / Google-style `k` prefix from all 270 scoped `enum class`
  declarations (1,681 enumerators, ~23,370 call sites), unifying all 327/327
  scoped enums on clean `PascalCase` naming across public headers,
  implementation, tests, tools, and benchmarks.
- Updated CMake project version metadata to `1.2.0` (`modern-sqlite.pc` and
  `find_package(modern_sqlite CONFIG)`) and refreshed repository documentation.

## [1.2.0] - 2026-12-07

Stage C feature and scalability release: built-in FTS5 full-text search,
cost-based query optimizer upgrades, and lock-free multi-core WAL read scaling.

### Full-Text Search (FTS5)
- **Built-in FTS5 module (#404):** `CREATE VIRTUAL TABLE ... USING fts5(...)`
  with `unicode61`, `ascii`, and `porter` tokenizers, complete query grammar
  (terms, prefix `term*`, phrases, `NEAR(...)`, column filters, `AND`/`OR`/`NOT`,
  parenthesized grouping), `MATCH` index pushdown, `bm25()`, `highlight()`,
  `snippet()`, `fts5_source_id()`, `ORDER BY rank`, `UNINDEXED` columns, special
  commands (`delete-all`, `rebuild`, `optimize`, `integrity-check`), and
  transactional `<name>_content` B-tree shadow-table persistence with automatic
  `DROP TABLE` cleanup.

### Cost-Based Query Optimizer
- **Join & access-path optimizer upgrades (#405):** Fixed `SolveWherePath`
  beam-search eviction for multi-way joins; added indexed and rowid multi-key
  seeks for `IN (...)`, `OR`-to-`IN` rewrites, and semi-join `IN (SELECT ...)`
  with `ORDER BY` elimination; added `LIKE`/`GLOB` prefix index range scans
  (preserving non-`STRICT` BLOB second-pass semantics); and propagated
  derived-table/CTE cardinality via `EstimateSubqueryRows` with refined residual
  selectivity costing (24/24 live SQLite 3.54.1 differential queries identical).

### Multi-Core WAL Read Scaling
- **Lock-free VFS SHM shared locks & read-mark spreading (#406):** Replaced
  coarse `state.mutex`-serialized shared-memory lock tracking in both
  `windows_vfs.cpp` and `posix_vfs.cpp` with 64-byte cache-line-strided
  `AtomicShmSlot` entries. Overlapping WAL `READ_LOCK` acquires (`k >= 1 -> k+1`)
  and releases (`k >= 2 -> k-1`) execute lock-free with zero mutex contention
  and zero OS `LockFileEx`/`fcntl` syscalls while preserving exact OS lock
  transitions at `0 <-> 1` for cross-process SQLite 3.54.1 WAL and
  `PRAGMA wal_checkpoint(TRUNCATE)` interoperability. Added per-connection
  round-robin `READ_LOCK(1..4)` slot preference and opportunistic slot seeding.
- **Measured Windows MSVC Release scaling:** Active WAL 4T improved from
  `178k QPS` (`0.56x` vs 1T) to **1.24M–1.61M QPS** (**7x–9x** throughput gain;
  `3.92x–6.80x` vs 1T); 8T improved from `65k QPS` (`0.20x` vs 1T) to
  **2.55M–3.61M QPS** (**39x–55x** throughput gain; `8.04x–15.22x` vs 1T
  including 1T baseline/turbo variance).

## [1.1.0] - 2026-12-07

Performance overhaul surpassing native SQLite 3.54.1, complete multi-schema and
date/time SQL, production C API thread safety, `VACUUM`/`VACUUM INTO`, shared
library packaging, interactive CLI, and CPython 3.14 `test_sqlite3` parity.

### Performance Engine Overhaul (#390–#397)
- Compact inline-union `SqlValue` (48 bytes on libc++, 56 bytes on MSVC STL /
  libstdc++), register-resident VM dispatch, leaf-batch scan kernels,
  deterministic hash aggregation, zero-pin page peek, 15-pivot Eytzinger index
  search, bottom-up bulk index builder, WAL unchanged-snapshot fast path &
  coalesced I/O, and lazy-metadata prepared read-plan cache.
- Outperforms native SQLite 3.54.1 across both the 14 core `:memory:`
  benchmarks (**0.65x geomean, 14/14 wins** on MSVC; **0.64x** on GCC 16) and
  the 17 real-world workloads (**0.64x geomean, 17/17 wins** on GCC 16;
  **0.65x, 16/17 wins** on MSVC).

### SQL Completeness & Concurrency (#398–#401)
- **Date/Time & Formatting (#398):** `date()`, `time()`, `datetime()`,
  `julianday()`, `unixepoch()`, `timediff()`, `strftime()`, and
  `printf()`/`format()`.
- **Multi-Schema & Temp Tables (#399):** `CREATE TEMP TABLE`/`INDEX`/`VIEW`/
  `TRIGGER` and `ATTACH`/`DETACH DATABASE` (ADR-0281).
- **C API Thread Safety (#400):** `sqlite3_config` (`SQLITE_CONFIG_SINGLETHREAD`,
  `SQLITE_CONFIG_MULTITHREAD`, `SQLITE_CONFIG_SERIALIZED`), `sqlite3_db_mutex()`,
  `sqlite3_mutex_*`, `SQLITE_OPEN_FULLMUTEX` / `SQLITE_OPEN_NOMUTEX`
  serialization, and lock-free atomic `sqlite3_interrupt()`.
- **Storage Compaction (#401):** Full `VACUUM [schema]` and
  `VACUUM [schema] INTO expr` with atomic page replacement and SQLite 3.54.1
  `PRAGMA integrity_check` parity.

### Packaging, CLI & Ecosystem C API Parity (#402–#403)
- **Shared C API Library & CLI (#402):** Conflict-free `modern_sqlite3` shared
  library (opt-in `-DMODERN_SQLITE_DROPIN_SQLITE3_NAME=ON`), CMake `install()`
  + `find_package(modern_sqlite CONFIG)`, `pkg-config` (`modern-sqlite.pc`),
  and interactive `modern-sqlite` REPL & batch CLI.
- **Ecosystem C APIs & CPython Validation (#403):** **169 exported `sqlite3_*`
  C symbols (87/87 CPython 3.14 `_sqlite3` imports)** including Online Backup,
  Incremental BLOB I/O, `sqlite3_serialize`/`deserialize`, `sqlite3_trace_v2`,
  `sqlite3_progress_handler`, `sqlite3_set_authorizer`, commit/rollback/update/
  WAL hooks, `sqlite3_limit`, custom window functions, and `sqlite3_sleep`
  (**484 / 496** live CPython 3.14 `test_sqlite3` tests passing).

## [1.0.0] - 2026-12-06

First complete V1.0 release of Modern SQLite — a ground-up strict standard C++23
reimplementation of SQLite with bidirectional SQLite 3.54.x file-format,
rollback-journal, and WAL compatibility.

### Storage, Transactions & Concurrency
- Full read/write SQLite 3 B-tree storage engine with interior/leaf rebalancing,
  overflow page chains, freelist management, `PRAGMA integrity_check` /
  `quick_check`, and `O(1)` dirty-recency/writeback `PageCache`.
- Rollback journal with nested `SAVEPOINT` / `ROLLBACK TO` / `RELEASE`,
  statement subjournals, hot-journal crash recovery, and fast in-memory
  journaling for `:memory:` databases.
- Full **WAL mode** with frame checksums, `-shm` shared-memory wal-index,
  snapshot read-marks, `PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`
  checkpoints, auto-checkpoint, and bidirectional SQLite 3.54.x WAL interop.
- Native POSIX (Linux/macOS), native Win32, and `:memory:` VFS backends with
  5-state locking, `busy_timeout`, `busy_handler`, and query `interrupt`.

### SQL Compiler, Planner & VM
- Acyclic layered compiler pipeline (`syntax` -> `catalog` -> `binder` ->
  `planner` -> `optimizer` -> `lowering` -> `bytecode` -> `vm`) with static
  bytecode verification (`BytecodeProgram::Build()`) and *Parse, don't validate*
  algebraic types across VM execution and lowering.
- Complete SQL query engine: `INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/
  `USING` joins, `GROUP BY`/`HAVING`, `DISTINCT` (including ordered-index
  streaming `DISTINCT`), `VALUES`, `UNION`/`UNION ALL`/`INTERSECT`/`EXCEPT`,
  `ORDER BY`/`LIMIT`/`OFFSET` + bounded top-N, correlated & uncorrelated
  subqueries, `WITH` & `WITH RECURSIVE` CTEs, and full Window functions.
- Complete DDL/DML: `CREATE`/`DROP` tables, indexes, persistent &
  `TEMP`/`TEMPORARY` views and triggers (`temp.*` shadowing,
  `sqlite_temp_schema`, transactional/savepoint temp rollback), `ALTER TABLE`,
  `CREATE TABLE AS SELECT`, `REINDEX`, `ANALYZE`, `UPSERT`, `RETURNING`,
  `FOREIGN KEY` actions & `DEFERRABLE` constraints, `CHECK`, `UNIQUE`,
  `ON CONFLICT`, `AUTOINCREMENT`, `STRICT` tables, and `VIRTUAL`/`STORED`
  generated columns.
- Built-in extensions: Virtual tables & TVFs (`generate_series`, writable
  `xUpdate`, C API `sqlite3_create_module_v2`) and JSON1/JSON5.

### APIs
- Native C++23 `ReadSession` / `WriteSession` API with explicit ownership and
  typed `Result<T>` / `Status`.
- Pure C11-compatible `sqlite3.h` C API (`modern_sqlite::c_api`), including
  prepared statements, custom functions/aggregates, collations, virtual tables,
  WAL checkpointing, `sqlite3_txn_state`, `sqlite3_expanded_sql`,
  `sqlite3_stmt_isexplain`, `sqlite3_db_config`, `sqlite3_set_last_insert_rowid`,
  `sqlite3_compileoption_used/get`, and `sqlite3_keyword_count/name/check`.

### Performance & Verification
- **Performance (V1.0 baseline):** All 14 core read, index, join, sort/group,
  and write workloads ran within **1.30x–1.92x** of native SQLite 3.54.1
  (subsequently accelerated to **0.64x–0.65x** in `v1.1.0`).
- **Official `sqllogictest`:** **621 / 622 files passed** (`210,786 / 210,786`
  statements `100%`, `5,729,089 / 5,729,093` queries, 0 unexpected failures).
- **Differential fuzzing:** 0 divergences against live SQLite 3.54.1 across
  randomized SQL suites.
- **Formal verification:** 19 formal/model/refinement proofs (`31 / 31` tests)
  in `tests/formal/`.
