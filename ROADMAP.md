# Modern SQLite Roadmap

Goal: deliver a rock-solid, SQLite 3.54.x format-compatible C++23 embedded
database engine covering everyday production SQL, FTS5 full-text search,
multi-core WAL concurrency, interactive CLI tooling, and a thread-safe
`sqlite3.h` C API validated against `sqllogictest` and CPython `test_sqlite3`.

## Completed Foundation (Nodes 1–43)

- [x] Core infrastructure: bytes, varints/coding, UTF-8 text, typed errors, SQL values, collations, scalar & aggregate function registry, record codec
- [x] Storage & durability: POSIX + native Win32 VFS, page cache, rollback journal + savepoints + hot-journal recovery, read/write pager, full read/write B-tree (balancing, overflow, freelist), transaction coordinator, storage diagnostics
- [x] SQL compiler & VM: lexer, immutable AST, parser, catalog & `sqlite_schema` loader, binder, logical & physical planner (table/rowid/index/covering/automatic-index access, STAT1), typed bytecode + verifier, VM, spillable external sorter & ephemeral B-tree
- [x] Core query & mutation engine: `CREATE TABLE/INDEX`, `ANALYZE`, `INSERT/UPDATE/DELETE` (one-pass scan mutations), `ORDER BY`/`LIMIT`/top-N, `DISTINCT`/`VALUES`/`UNION`/`INTERSECT`/`EXCEPT`, `GROUP BY`/`HAVING`/aggregates, full JOIN family (`INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/`USING`), scalar/`EXISTS`/scalar-`IN` subqueries (including correlated)
- [x] Bidirectional SQLite 3.54.0 format interop & `PRAGMA integrity_check` harnesses

## Completed V1.0 Path (Nodes 44–52)

### Phase 0: Pragmatic Reset
- [x] Archive stalled multi-error-order PR #340 WIP and return to green `main`
- [x] Replace heavy audit-freeze governance with tiered compatibility contract (`AGENTS.md`, `docs/known-divergences.md`)
- [x] Split oversized `implement-advanced-sql` node into focused, evenly-sized DAG nodes

### Phase 1: Compiler Modularization (Pure Refactor)
- [x] Split `src/binder/bound_select.cpp` (~12k lines) into focused translation units under `src/binder/`
- [x] Split `src/lowering/plan_lowering.cpp` (~16k lines) into focused translation units under `src/lowering/`

### Phase 2: Everyday Production SQL (`implement-core-expressions`, `implement-subqueries-cte-views`, `implement-dml-ddl-pragma-constraints`)
- [x] **2.1 Core expressions & built-in functions** (`implement-core-expressions`)
  - [x] `CASE [expr] WHEN ... THEN ... [ELSE ...] END`
  - [x] `CAST(expr AS type_name)`
  - [x] `BETWEEN` / `NOT BETWEEN`
  - [x] `IS NULL` / `IS NOT NULL` (plus `ISNULL` / `NOTNULL` / `NOT NULL`)
  - [x] `LIKE` / `NOT LIKE` / `GLOB` / `NOT GLOB`
  - [x] Core scalar functions: `COALESCE`, `IFNULL`, `NULLIF`, `IIF`, `SUBSTR`/`SUBSTRING`, `TRIM`/`LTRIM`/`RTRIM`, `UPPER`/`LOWER`, `REPLACE`, `INSTR`, `ROUND`, `HEX`, `QUOTE`, `ZEROBLOB`, `UNICODE`, `CHAR`, `OCTET_LENGTH`, `LIKE`, `GLOB`, `TYPEOF`, `LIKELY`/`UNLIKELY`, `PRINTF`/`FORMAT`, and Date/Time (`DATE`, `TIME`, `DATETIME`, `JULIANDAY`, `UNIXEPOCH`, `STRFTIME`, `TIMEDIFF`)
- [x] **2.2 Subqueries, CTEs & Views** (`implement-subqueries-cte-views`)
  - [x] `IN (SELECT ...)` / `NOT IN (SELECT ...)` (uncorrelated cached & correlated, `VALUES`, compounds, DML)
  - [x] `FROM (SELECT ...)` derived tables (materialized)
  - [x] `WITH` non-recursive & `WITH RECURSIVE` CTEs
  - [x] `CREATE VIEW` / `DROP VIEW` with lazy expansion and cycle detection
- [x] **2.3 Practical DML, DDL, PRAGMA & Constraints** (`implement-dml-ddl-pragma-constraints`)
  - [x] Multi-row `INSERT VALUES (...), (...)`, `INSERT INTO ... SELECT ...`, `CREATE TABLE AS SELECT`
  - [x] `DROP TABLE` / `DROP INDEX` with freelist reclamation
  - [x] Basic `ALTER TABLE` (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`)
  - [x] Core `PRAGMA` statements (`table_info`, `table_xinfo`, `index_list`, `index_info`, `index_xinfo`, `foreign_key_list`, `table_list`, `database_list`, `integrity_check`, `quick_check`, `journal_mode`, `wal_checkpoint`, `wal_autocheckpoint`, `synchronous`, `page_size`, `cache_size`, `page_count`, `freelist_count`, `foreign_keys`, `defer_foreign_keys`, `foreign_key_check`, `recursive_triggers`, `user_version`, `schema_version`, `application_id`, `encoding`, `busy_timeout`)
  - [x] Complete `NOT NULL`, `CHECK`, `UNIQUE`, non-rowid `PRIMARY KEY`, `ON CONFLICT` (`ABORT`/`FAIL`/`IGNORE`/`REPLACE`/`ROLLBACK`), `AUTOINCREMENT` (`sqlite_sequence`), non-literal defaults (`CURRENT_TIMESTAMP`, etc.)

### Phase 3: Storage & Concurrency Graduation
- [x] **3.1 Multi-connection rollback locking** (`implement-concurrency-locking`): 5-state locking, busy handler/timeout, cross-connection schema refresh, interrupt
- [x] **3.2 WAL mode** (`implement-wal`): WAL frames/checksums, `-shm` wal-index, read-marks/snapshots, checkpoints, crash recovery, bidirectional SQLite WAL interop

### Phase 4: Ecosystem Integration & Battle Testing
- [x] **4.1 SQLite3 C API compatibility layer** (`implement-c-api-compatibility`): `sqlite3_open_v2`, `prepare_v2`/`v3`, `bind_*`, `step`, `column_*`, `reset`, `finalize`, `exec`, `get_table`, `changes`/`changes64`, `last_insert_rowid`/`set_last_insert_rowid`, `txn_state`, `expanded_sql`, `stmt_isexplain`, `db_config`, `compileoption_*`, `keyword_*`, `busy_timeout`/`busy_handler`, `wal_checkpoint_v2`, `create_function_v2`, `create_collation_v2`, `create_module_v2`, `:memory:` databases
- [x] **4.2 `sqllogictest` integration**: C++23 `sqllogictest` runner over the C API (`modern_sqlite_sqllogictest_runner`), RFC 1321 MD5 hashing, SQLite 3.54.1 differential oracle tool (`tools/sqllogictest_oracle.py`), 13 committed oracle-verified suites, and full 622-file official SQLite `sqllogictest` runner (`tools/run_official_sqllogictest.py`)

### Phase 5: Remaining Advanced SQL, Performance & V1.0 Hardening
- [x] **5.1 Advanced SQL completion** (`implement-triggers-fk-windows`): `FOREIGN KEY` constraints & actions (`REFERENCES`, `ON DELETE`/`ON UPDATE` `NO ACTION`/`RESTRICT`/`SET NULL`/`SET DEFAULT`/`CASCADE`, `DEFERRABLE`, `PRAGMA foreign_keys` / `defer_foreign_keys` / `foreign_key_check`), `CREATE/DROP [TEMP|TEMPORARY] TABLE/INDEX/VIEW/TRIGGER` (`BEFORE`/`AFTER`/`INSTEAD OF`, `OLD`/`NEW`, `RAISE`, `PRAGMA recursive_triggers`, `temp.*` shadowing, `sqlite_temp_schema`, transactional/savepoint temp rollback), `ATTACH`/`DETACH DATABASE` (file-backed & `:memory:`, cross-DB joins/DML/DDL/CTAS/ALTER/PRAGMAs, multi-DB transactions & savepoints, ADR-0281), Window functions (`OVER`, `WINDOW`, `PARTITION BY`/`ORDER BY`, `ROWS`/`RANGE`/`GROUPS`, `EXCLUDE`, `FILTER`, all 11 built-in window functions + all aggregate window functions), `UPSERT` (`ON CONFLICT ... DO NOTHING/DO UPDATE`, chained clauses, `excluded.*`), `RETURNING` (`INSERT`/`UPDATE`/`DELETE`/`UPSERT`/views), `STRICT` tables, generated columns (`VIRTUAL` / `STORED`), `printf`/`format`, and full Date/Time functions (`date`/`time`/`datetime`/`julianday`/`unixepoch`/`strftime`/`timediff`)
- [x] **5.2 Optional extensions** (`implement-extensions`): virtual table contract & table-valued functions (`generate_series`, writable `xUpdate`, C API `sqlite3_create_module_v2`, ADR-0279) and JSON1/JSON5 extension (16 named scalar functions plus `->`/`->>`, 2 aggregate/window functions, `json_each`/`json_tree` TVFs, ADR-0280)
- [x] **5.3 Performance sprint & V1.0 release hardening** (`harden-engine`): first-principles storage, WAL, B-tree, planner, VM, and C-API optimizations across Perf-PRs 1–8 (O(1) `PageCache` direct-array lookup & dirty-recency tracking, branchless Khuong-Morin & interpolation B-tree searches, per-page 15-pivot Eytzinger INT64 and prefix-aware TEXT hints, zero-pin table/index point lookups and composite index range aggregates, integer & TEXT BINARY hash `GROUP BY`, hash join & window fast kernels, prefix-accelerated `LIKE`, zero-alloc WAL/disk I/O and direct `ReadFile`/`pread` cold-disk paths, move-created `BytecodeProgram` + 64-entry read-plan cache + lazy pooled `sqlite3_stmt` metadata, and zero-alloc `sqlite3_bind_text`/`sqlite3_column_text` — outperforming native SQLite 3.54.1 at **`0.65x` geomean (14/14 wins) on MSVC** / **`0.64x` on GCC** across the 14 core `:memory:` benchmarks and **`0.64x` (17/17 wins) on GCC** / **`0.65x` (16/17 wins) on MSVC** across the 17 real-world workloads) plus Parse-don't-validate architecture convergence and comprehensive correctness verification (official 622-file `sqllogictest` corpus: **621/622 passed**, `210,786/210,786` statements `100%`, `5,729,089/5,729,093` queries, `0` unexpected failures; SQLite 3.54.1 differential fuzzing: `0` divergences; and **19 formal/property/model/refinement proofs** in `tests/formal/`, 31/31 passing)

## Completed Post-V1.0 Roadmap (`v1.1.0`–`v1.7.0`)

### Performance Sprint & Extended SQL (`v1.1.0`, #390–#399)
- [x] **Perf-PRs 1–8 (#390–#397):** Engine-wide optimizations surpassing native SQLite 3.54.1 at **`0.65x` geomean (14/14 wins) on MSVC** / **`0.64x` on GCC** across the 14 core `:memory:` benchmarks and **`0.64x` (17/17 wins) on GCC** / **`0.65x` (16/17 wins) on MSVC** across the 17 real-world workloads.
- [x] **Date/Time, Formatting & Multi-Schema (#398–#399):** `date`/`time`/`datetime`/`julianday`/`unixepoch`/`strftime`/`timediff`, `printf`/`format`, `CREATE TEMP TABLE`/`INDEX`/`VIEW`/`TRIGGER`, and `ATTACH`/`DETACH DATABASE` (ADR-0281).

### Stage A: Production Concurrency Safety & Storage Maintenance (`v1.1.0`)
- [x] **A1 C API thread safety (#400):** `SQLITE_OPEN_FULLMUTEX`/`SQLITE_OPEN_NOMUTEX` connection serialization, `sqlite3_config` (`SQLITE_CONFIG_SINGLETHREAD`, `SQLITE_CONFIG_MULTITHREAD`, `SQLITE_CONFIG_SERIALIZED`), `sqlite3_db_mutex()`, `sqlite3_mutex_*` primitives, and lock-free atomic `sqlite3_interrupt()`.
- [x] **A2 Storage compaction (#401):** Full `VACUUM [schema]` and `VACUUM [schema] INTO expr` with atomic page replacement, WAL/rollback compatibility, and SQLite 3.54.1 `PRAGMA integrity_check` parity.

### Stage B: Distribution, Interactive CLI & Ecosystem C API Parity (`v1.1.0`)
- [x] **B1 Shared C API packaging & interactive CLI (#402):** Conflict-free `modern_sqlite3` shared library (opt-in `-DMODERN_SQLITE_DROPIN_SQLITE3_NAME=ON`), CMake `install()` + `find_package(modern_sqlite CONFIG)`, `pkg-config` (`modern-sqlite.pc`), and interactive `modern-sqlite` REPL & batch CLI.
- [x] **B2 Ecosystem C API completeness & CPython validation (#403):** Exported **169 `sqlite3_*` C symbols** covering **87/87** CPython 3.14 `_sqlite3` imports (Online Backup, Incremental BLOB I/O, `serialize`/`deserialize`, `trace_v2`, `progress_handler`, `set_authorizer`, commit/rollback/update/WAL hooks, `sqlite3_limit`, custom window functions, `sqlite3_sleep`), achieving **484 / 496** passing in live CPython 3.14 `test_sqlite3`.

### Stage C: Full-Text Search, Cost-Based Optimizer & Multi-Core WAL Scaling (`v1.2.0`)
- [x] **C1 Built-in FTS5 full-text search (#404):** `unicode61`/`ascii`/`porter` tokenizers, complete FTS5 query grammar, `MATCH` index pushdown, `bm25()`/`highlight()`/`snippet()`/`fts5_source_id()`, `ORDER BY rank`, `UNINDEXED`, special commands, and transactional `<name>_content` B-tree persistence.
- [x] **C2 Cost-based join & query optimizer enhancements (#405):** `SolveWherePath` beam-eviction fix, `IN (...)` / `OR`-to-`IN` / semi-join `IN (SELECT ...)` indexed & rowid seeks with `ORDER BY` elimination, `LIKE`/`GLOB` prefix index range scans, derived-table/CTE cardinality propagation (`EstimateSubqueryRows`), and residual selectivity costing (24/24 live SQLite 3.54.1 differential queries identical).
- [x] **C3 Multi-core WAL concurrent read scaling (#406):** Lock-free per-slot cache-line-strided `AtomicShmSlot` shared-memory read locks in both `windows_vfs.cpp` and `posix_vfs.cpp` (preserving exact OS byte-range locks on `0 <-> 1` transitions for cross-process SQLite 3.54.1 compatibility) plus round-robin `READ_LOCK(1..4)` read-mark spreading (**1.24M–1.61M QPS** at 4T / **2.55M–3.61M QPS** at 8T active WAL reads, **7x–55x** vs pre-optimization baseline).

### Hardening, Modernization & Architecture Remediation (`v1.2.1`, #407–#417)
- [x] **Modern C++23 scoped enum naming (#407):** Unified all 327/327 `enum class` types on clean `PascalCase` enumerators (removing legacy `k`-prefixed enumerators across the codebase).
- [x] **Concurrency, FTS5, Session & C11 ABI hardening (#409–#412):** Unified `ShmLockTable` and atomic `VACUUM` (#409), hardened FTS5/authorizer/limits/multi-connection transactions (#410), unified `session_sql_runner` and DDL steps (#411), and hardened C11 ABI lifetimes, hooks, and automated shared-library export verification (#412).
- [x] **Optimizer, 12-layer CMake DAG, VM/codec, `printf_core`, CLI & base-utility unification (#413–#417):** Fixed Stage C2 optimizer/lowering verifier defects and unified AST/opcode walkers (#413), split `modern_sqlite` into 12 build-time-enforced acyclic `STATIC` layer libraries with header/I/O DAG checks (#414), unified UB-free `record_codec` primitives and VM fast-kernel helpers (#415), unified SQL/C-API `printf_core` and hardened `modern-sqlite` CLI (#416), and unified `noexcept` `Error` factories, ASCII utilities, ordering enums, and Python benchmark harnesses (#417).

### Stage D: Ecosystem Parity & High-Value SQL Features (`v1.3.0`, #419–#421)
- [x] **Single-connection interleaved active statements (#419):** Allow concurrent active read/write `sqlite3_stmt` / session statements on the same connection (multi-statement `TransactionCoordinator` refcounts, non-LIFO savepoints, external cursor invalidation, and re-entrant UDF writes).
- [x] **Partial indexes (`CREATE INDEX ... WHERE <expr>`) (#420):** Full DDL/DML maintenance, catalog persistence, SQLite-aligned predicate implication with outer-join safety and `stat1` cardinality awareness, `PRAGMA integrity_check` membership verification, and bidirectional on-disk interoperability.
- [x] **CPython `test_sqlite3` parity polish (#421):** `SQLITE_CANTOPEN_ISDIR (526)` (eliminating Win32 directory-open retry stall), clean missing-collation diagnostics, and connection-local UTF-16 C API / collation / function adapters (**189 exported `sqlite3_*` symbols**).

### Stage E: Native SQLite Parity Completion (`v1.4.0`, #424–#427)
- [x] **E1 `WITHOUT ROWID` full read/write support (#424):** Complete `WITHOUT ROWID` DDL, DML (`INSERT`/`UPDATE`/`DELETE`/`UPSERT`/`RETURNING`/triggers/FKs), covering & non-covering PK/secondary index seeks, `VACUUM`, `PRAGMA integrity_check`, and bidirectional SQLite 3.54.1 interop.
- [x] **E2 Binary JSONB & general 8-bit value subtype C API (#425):** Zero-overhead `SqlValue` 8-bit subtype storage, `sqlite3_value_subtype`/`sqlite3_result_subtype` (**191 exported `sqlite3_*` symbols**), lazy materialized window-frame subtype tracking, iterative/two-pass O(N) JSONB codec, all 12 `jsonb*` scalar/aggregate/window functions, and bidirectional SQLite 3.54.1 JSONB interop.
- [x] **E3 Multi-arm `WITH RECURSIVE` CTEs (#426):** Generalized binder, planner, optimizer, and lowering (`std::vector<BoundQueryId> step_queries` with per-arm 1-row working relations) for SQLite 3.44+ multi-arm `UNION`/`UNION ALL` recursive CTEs.
- [x] **E4 `WAL_SHM_RDONLY` heap fallback & `PRAGMA reverse_unordered_selects` (#427):** Per-connection heap-only read-only WAL-index recovery/refresh under main-DB `DatabaseLock::Shared` for read-only directories and read-only `-shm` files, plus `PRAGMA reverse_unordered_selects` across optimizer, lowering, automatic covering indexes, internal SQL runners, prepared-statement cache, and authorizer.

### Stage F: Full Ecosystem & Native SQLite 3.54.0 Parity (`v1.5.0`, #429–#435)
- [x] **F1 FTS5 binary LSM inverted shadow tables (#429):** SQLite 3.54.0-compatible `*_data`/`*_idx`/`*_content`/`*_docsize`/`*_config` shadow tables with varint delta postings, multi-page leaf splitting, multi-level doclist indexes, LSM merging with tombstones, `detail=full|column|none`, `columnsize`, `prefix`, contentless & external-content tables, `optimize`/`merge`/`rebuild`/`integrity-check`, and bidirectional SQLite 3.54.1 interop.
- [x] **F2 Expression indexes (`CREATE [UNIQUE] INDEX ON t(<expr>)`) (#430):** Full DDL/DML maintenance (including `INSERT`/`UPDATE`/`DELETE`/`UPSERT`/`ALTER TABLE`/`REINDEX`/`VACUUM`), optimizer expression-matching seeks and `ORDER BY` elimination, `PRAGMA index_info`/`index_xinfo`/`integrity_check`, and bidirectional SQLite 3.54.1 on-disk interop.
- [x] **F3 `UPDATE ... FROM`, target aliases & multi-column `SET (a, b) = (...)` (#431):** Complete SQLite 3.33+ `UPDATE ... FROM` with target table aliases, joined/derived/CTE `FROM` sources, row-value multi-column `SET`, triggers, foreign keys, `RETURNING`, and `ON CONFLICT`.
- [x] **F4 Driver metadata, status, URI, `file_control` & `sqlite3_vfs_register` C APIs (#432):** Exported **226 `sqlite3_*` C symbols** including `sqlite3_column_{database,table,origin}_name`, `sqlite3_table_column_metadata`, `sqlite3_vfs_{find,register,unregister}` (custom C VFS bridges), `sqlite3_file_control`, `sqlite3_uri_*` / `sqlite3_filename_*`, `sqlite3_{status,status64,db_status,stmt_status}`, `sqlite3_{soft,hard}_heap_limit64`, `sqlite3_db_{name,cacheflush,release_memory}`, and `sqlite3_error_offset`.
- [x] **F5 `EXPLAIN [QUERY PLAN]`, introspection PRAGMAs & 31 `pragma_*` TVFs (#433):** Side-effect-free 8-column `EXPLAIN` bytecode disassembly and 4-column `EXPLAIN QUERY PLAN` (including `INSERT ... SELECT`, mutation subqueries, automatic reprepare on external schema changes), 5 introspection PRAGMAs (`compile_options`, `collation_list`, `function_list`, `module_list`, `pragma_list`), schema-qualified `PRAGMA`/`pragma_*` routing (including `main`-only unqualified `foreign_key_check`), and all 31 SQLite `pragma_*` eponymous table-valued functions.
- [x] **F6 SQLite math functions, `concat`/`concat_ws`/`unhex` & core info/RNG scalars (#434):** All 29 `SQLITE_ENABLE_MATH_FUNCTIONS` scalar functions (30 overloads), `concat`, `concat_ws`, two-pass `READ_UTF8`-exact `unhex`, `sqlite_version`, `sqlite_source_id`, `sqlite_compileoption_{used,get}`, `random`, `randomblob`, and unified `CompiledOptions()` advertising `ENABLE_MATH_FUNCTIONS`.
- [x] **F7 CPython 3.14 & SQLAlchemy 2.1.9 parity + cross-platform Release CI (#435):** `LIKE ... ESCAPE` / `NOT LIKE ... ESCAPE` across queries, CHECK, generated columns, partial & expression indexes; C API `SQLITE_ERROR` / `"database is locked"` parity achieving **514/514 OK (0 failures, 0 errors)** on live CPython 3.14 `test_sqlite3` and **100%** pass on live SQLAlchemy 2.1.9 ORM/Core/Inspector/Reflection; plus automated multi-platform release packaging (`.github/workflows/release.yml`).

### Production Hardening & Ecosystem Expansion (`v1.6.0`, #437–#443)
- [x] **Real durability, all 6 `journal_mode` modes & deterministic fault injection (#437):** Real `PRAGMA synchronous` (`OFF`/`NORMAL`/`FULL`/`EXTRA`) sync barriers, all 6 `journal_mode` modes (`DELETE`/`TRUNCATE`/`PERSIST`/`MEMORY`/`WAL`/`OFF`), and deterministic VFS fault-injection crash-recovery suite.
- [x] **Stage C–F differential fuzzing (#438):** Differential fuzzing harness across Stage C–F features against pinned SQLite 3.54.0 plus 4 P0 compatibility fixes.
- [x] **Dynamic C extension loading & `sqlite-vec` interoperability (#439):** `sqlite3_load_extension`, 279-slot `sqlite3_api_routines` + `sqlite3ext.h`, `sqlite3_auto_extension`, `sqlite3_str_*`, pointer passing, `VirtualTable::Disconnect()` leak-free lifecycle, and live prebuilt `sqlite-vec v0.1.9` (`vec0.dll`) 23/23 + upstream SQLite 3.54.1 interop.
- [x] **`PRAGMA optimize`, `PRAGMA auto_vacuum` & `PRAGMA incremental_vacuum` (#440):** Full `PRAGMA optimize[(mask)]` heuristic analyzer, SQLite 3.54.0 on-disk pointer-map pages (`writer_ptrmap`), `auto_vacuum` (`NONE`/`FULL`/`INCREMENTAL`), `incremental_vacuum[(N)]`, `Pager::ShrinkPageCount`, `StorageInspector` ptrmap verification, and bidirectional upstream SQLite 3.54.1 interop.
- [x] **Multi-driver ecosystem C APIs & verification suite (#441):** 51 extended result code macros, `SQLITE_CONFIG_URI`, `sqlite3_trace`/`profile`/`collation_needed[16]` (**265 exported `sqlite3_*` symbols**), `tools/verify_ecosystem_drivers.py`, and live passing verification across **Django 6.1.4**, **SQLAlchemy 2.1.9 + Alembic 1.20.1**, full-feature **rusqlite 0.34.0**, and natively compiled **better-sqlite3 13.2.0**.
- [x] **Core translation-unit modularization (#442):** Split all 10 near-2,500-line core `.cpp` files into 21 focused translation units (761–1,610 lines) with zero public API changes and preserved hot-path co-location.
- [x] **Benchmark audit, hotspot optimizations & `v1.6.0` release (#443):** Eliminated FTS5 shadow-table reloads on non-vtab statements, added numeric primary-key fast paths + in-place root sift-down to `BoundedTopN`, added `FastUnfilteredTableDelete` VM truncate kernel, bumped to `v1.6.0`, and verified cross-platform packaging.

### Multi-Writer MVCC, Reliability, Performance Dominance & C++23 API (`v1.7.0`, #444–#447)
- [x] **WAL `BEGIN CONCURRENT` optimistic multi-writer MVCC (#444):** Contextual `BEGIN CONCURRENT`, `READ_LOCK(1..4)` snapshot pinning, `PageBitvec` read/write tracking, lazy COW savepoints, `-shm` `aPgno[]` SSI conflict detection (`SQLITE_BUSY_SNAPSHOT`), **2.82×–2.99×** 4T/8T OLTP scaling, and upstream SQLite 3.54.1 live `-wal` interop (ADR-0282).
- [x] **Corrupt-image / FTS5 / JSONB fuzzer & OS multi-process hard-kill crash recovery (#445):** Structural corruption fuzzer across 6 populated DB/WAL/SHM/hot-journal/FTS5/ptrmap/`WITHOUT ROWID` seeds, 2,500-level JSON/JSONB fuzzing, real `TerminateProcess`/`SIGKILL` multi-process recovery suite, and 5/5 upstream SQLite 3.54.1 crash-recovery interop (`tools/verify_crash_recovery_interop.py`).
- [x] **Real-workload C API performance dominance (#446):** Zero-DOM streaming `json_extract`/`->>`, mixed INT+REAL bulk index builder with freelist reuse, zero-pin `PeekOrderedIndexGroupBy` & `PeekIndexNestedLoopJoinGroupBy` with KBN precision, multi-agg covering `PeekCompositeIndexRangeAgg`, `REAL`-affinity & multi-row point lookups, direct `?param` point updates, and batched `incremental_vacuum` — achieving **`0.662×–0.750×` geomean (14/16 wins)** vs pinned SQLite 3.54.0.
- [x] **First-class zero-copy C++23 embedded API, `ConnectionPool` & `v1.7.0` release (#447):** `<modern_sqlite/database.hpp>` and `<modern_sqlite/connection_pool.hpp>` (ADR-0283) with `std::ranges::input_range` streaming, compile-time owning safety, RAII `Transaction`/`Savepoint`, `WithConcurrentRetry`, lambda UDFs, thread-safe WAL `ConnectionPool`, and `v1.7.0` release packaging.

### Standard SQL Completion & Engineering Quality Hardening (Post-`v1.7.0`, #448–#453)
- [x] **Full standard SQL parenthesized `USING` & `NATURAL` joins (#448):** Three-state parenthesized column visibility, inner-over-outer qualifier precedence, outer `USING` equivalence linking, `UPDATE ... FROM` outer merged/joined column propagation, and outlined recursive helpers for MSVC Debug stack headroom — closing the final standard-SQL gap in `docs/known-divergences.md`.
- [x] **Concurrency TSan CI, MSVC 14.52 warning cleanliness & Node 24 Actions (#449):** Dedicated `ThreadSanitizer (concurrency)` CI job, `MODERN_SQLITE_TSAN_ENABLED=1` atomic RMW shared-memory barrier, MSVC 14.52 Debug `/Od /WX` `C4702` cleanup, and full GitHub Actions upgrade to Node 24-native pinned SHAs.
- [x] **Execution-time OOM sweeps & 3 binary-format `libFuzzer` targets (#450):** `Step()`-phase OOM fault-injection suites for JSONB, FTS5 binary LSM, WAL `BEGIN CONCURRENT`/SSI, `incremental_vacuum`/`VACUUM`/`VACUUM INTO`, parenthesized `USING` `UPDATE ... FROM`, and `<modern_sqlite/database.hpp>` + `ConnectionPool`; plus `modern_sqlite_wal_frame_fuzz`, `modern_sqlite_jsonb_fuzz`, `modern_sqlite_fts5_deserialize_fuzz`, and cross-platform CTest smoke suite.
- [x] **Relocated install-tree consumer verification, standalone headers, `examples/`, `linux-arm64` & SLSA provenance (#451):** Fixed CMake `EXPORT_NAME` (`c_api`/`c_api_shared`/`instrumentation`) and `${pcfiledir}` relocatable `modern-sqlite.pc`; added `examples/` (strict C++23 + ISO C11), `SECURITY.md`, `tools/verify_install_consumer.py` (54 standalone header checks + `find_package` + pure C-only + `pkg-config` wired into Linux/macOS/Windows CI & Release), `linux-arm64` release builds, and SLSA v1 build provenance attestations.
- [x] **Stack-frame compiler guards, oversized header/TU modularization & `.hpp` line ceiling (#452):** Config-aware `-Wframe-larger-than=` hard errors on `syntax`/`planner`/`lowering`, modularized all 3 oversized internal headers (`plan_lowerer_internal.hpp`, `statement_binder_internal.hpp`, `write_session_ddl_steps.hpp`) and 6 near-limit `.cpp` files, and enforced `MAX_PRODUCTION_HPP_LINES = 2200` in `tools/check_engineering_discipline.py`.
- [x] **Source-based coverage (`llvm-cov`) & scheduled continuous quality pipeline (#453):** Added `MODERN_SQLITE_ENABLE_COVERAGE` + `coverage` preset + per-layer `tools/report_coverage.py` reporter, and `.github/workflows/nightly-quality.yml` running all 7 `libFuzzer` targets, `SIGKILL` crash recovery, live SQLite differential fuzzing, 622-file official `sqllogictest`, real ecosystem drivers (`SQLAlchemy`/`Alembic`/`Django`, `rusqlite`, `better-sqlite3`), per-layer coverage, and performance trend baselines.

## Planned Next (Post-`v1.7.0`)

Remaining optional P1 polish items tracked in [docs/known-divergences.md](docs/known-divergences.md):
- Optional future performance tuning (SIMD multi-column record comparison, threaded/JIT VM expression dispatch, cross-statement retained B-tree write cursors).
- Long-tail SQLite extensions (`FTS5` `contentless_delete=1` / `version=5` / `tokendata=1`, B-tree-spilled `DISTINCT` subtype transport).
