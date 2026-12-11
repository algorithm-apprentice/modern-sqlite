# Changelog

All notable changes to Modern SQLite are documented in this file.

## [Unreleased]

## [1.7.0] - 2026-12-11

First-principles multi-writer MVCC concurrency, adversarial corrupt-image &
OS hard-kill crash-recovery verification, end-to-end real-workload C API
performance leadership over pinned SQLite 3.54.0, and a first-class zero-copy
C++23 embedded API (`<modern_sqlite/database.hpp>`) + `ConnectionPool` (#444–#447).

### WAL `BEGIN CONCURRENT` Page-Level Optimistic Multi-Writer MVCC (#444)
- Implemented contextual `BEGIN CONCURRENT [TRANSACTION]` (ADR-0282) allowing
  multiple WAL connections to execute concurrent write transactions in parallel
  against pinned `READ_LOCK(1..4)` snapshots.
- Added per-transaction `PageBitvec` read-set and write-set tracking, lazy
  copy-on-write in-memory savepoints for concurrent writers, and commit-time
  `-shm` `aPgno[]` SSI conflict validation returning `SQLITE_BUSY_SNAPSHOT (517)`
  on overlapping read/write pages without corrupting state.
- Demonstrated **2.82×–2.99×** 4T/8T OLTP multi-writer throughput scaling and
  verified live bidirectional `-wal` interoperability with upstream SQLite 3.54.1.

### Corrupt-Image / FTS5 / JSONB Fuzzer & Real OS Multi-Process Crash Recovery (#445)
- Added `corrupt_image_fuzz_test` covering 6 populated DB/WAL/SHM/hot-journal/
  FTS5/pointer-map/`WITHOUT ROWID` seeds under structural corruption mutations,
  direct FTS5 shadow-table corruption, 2,500-level JSON/JSONB nesting fuzzing,
  and corrupt `sqlite_stat1` records.
- Added cross-platform OS multi-process `TerminateProcess`/`SIGKILL` hard-kill
  crash-recovery tests (`crash_recovery_worker`, `multiprocess_crash_recovery_test`)
  and `tools/verify_crash_recovery_interop.py` (5/5 passing against upstream
  SQLite 3.54.1).

### Real-Workload C API Performance Dominance vs Pinned SQLite 3.54.0 (#446)
- Reduced 16-workload real-world C API geomean latency from **`1.331×`** down to
  **`0.662×–0.750×`** (**25–34% faster than pinned SQLite 3.54.0 overall**,
  winning **14/16** workloads with zero workloads above `1.43×`):
  - Zero-DOM single-pass RFC-8259 streaming `json_extract` / `->>` with full-
    document validation and JSON5 fallback (**4.18×** faster `json1_extract_agg_3k`, `0.78×`).
  - Mixed `INTEGER`+`REAL` bottom-up bulk index builder with freelist reuse
    (**4.73×** faster `create_index_20k`, `0.71×`).
  - Zero-pin `PeekOrderedIndexGroupBy` & `PeekIndexNestedLoopJoinGroupBy` kernels
    with exact SQLite 3.54 Kahan-Babushka-Neumaier summation (`groupby_text_20k`
    **4.9×** -> `0.50×`, `groupby_int_20k` -> `0.73×`, `join_agg_20k` **4.0×** -> `0.70×`).
  - Multi-aggregate covering/non-covering `PeekCompositeIndexRangeAgg`
    (`composite_idx_range_50x` **4.1×** -> `0.47×`).
  - `OP_RealAffinity`-aware `PeekTablePointLookup` (`0.87×`), cache-hit zero-pin
    multi-row `PeekIndexPointLookup` (`0.86×`), direct `?param`/constant
    `FastTablePointUpdate` (`0.93×`), multi-key/REAL adaptive `ScanTopNReject`,
    and batched `RunIncrementalVacuumPages` + `InteriorTable` ptrmap pruning.

### First-Class Zero-Copy C++23 Public API, `ConnectionPool` & `v1.7.0` Release (#447)
- Shipped `<modern_sqlite/database.hpp>` and `<modern_sqlite/connection_pool.hpp>`
  (ADR-0283): `Result<Database>`, zero-copy `std::ranges::input_range` streaming
  `Query<Cols...>` with compile-time `SqlOwningReadable` lifetime safety for
  materializing queries, reusable `Statement` with named parameters, RAII
  `Transaction` / `Savepoint`, `WithTransaction` / `WithConcurrentRetry` (automatic
  `BEGIN CONCURRENT` retry), type-safe C++23 lambda scalar UDFs (`CreateFunction`),
  and thread-safe WAL `ConnectionPool` with automatic dirty-transaction rollback
  and out-of-order destruction safety.
- Bumped project version to `1.7.0`, updated documentation, and validated
  cross-platform packaging.

## [1.6.0] - 2026-12-10

Production hardening, durability, dynamic extension loading, automated storage
maintenance, multi-driver ecosystem verification, core translation-unit
modularization, and benchmark hotspot optimization release (#437–#443).

### Real Durability, All 6 Journal Modes & Fault Injection (#437)
- Wired `PRAGMA synchronous` (`OFF`/`NORMAL`/`FULL`/`EXTRA`) into real
  `Pager`/`WalPager` `fsync`/`FlushFileBuffers` barriers and directory syncs.
- Implemented all 6 SQLite `PRAGMA journal_mode` modes (`DELETE`, `TRUNCATE`,
  `PERSIST`, `MEMORY`, `WAL`, `OFF`) with rollback and crash-recovery parity.
- Added deterministic VFS fault-injection tests covering torn writes, sync
  failures, short writes, and mid-commit power-loss recovery.

### Stage C–F Differential Fuzzing & P0 Parity Fixes (#438)
- Expanded differential fuzzing against pinned SQLite 3.54.0 across Stage C–F
  features (`WITHOUT ROWID`, JSONB, expression/partial indexes, `UPDATE ... FROM`,
  `EXPLAIN`, FTS5, and window functions) and fixed 4 P0 discrepancies.

### Dynamic C Extension Loading & `sqlite-vec` Interoperability (#439)
- Implemented `sqlite3_enable_load_extension`, `sqlite3_load_extension`,
  `sqlite3_auto_extension`, `sqlite3_cancel_auto_extension`,
  `sqlite3_reset_auto_extension`, `sqlite3_str_*` builder APIs, and pointer
  passing (`sqlite3_bind_pointer`/`sqlite3_result_pointer`/`sqlite3_value_pointer`).
- Shipped the 279-slot SQLite 3.54.0 `sqlite3_api_routines` dispatch table and
  `include/modern_sqlite/api/sqlite3ext.h`, plus `VirtualTable::Disconnect()`
  lifecycle cleanup eliminating cached-statement snapshot cycles (0 LSan leaks).
- Verified live prebuilt `sqlite-vec v0.1.9` (`vec0.dll`) loading and vector
  search (23/23 tests) with bidirectional upstream SQLite 3.54.1 interoperability.

### `PRAGMA optimize`, `PRAGMA auto_vacuum` & `PRAGMA incremental_vacuum` (#440)
- Implemented `PRAGMA optimize[(mask)]` with touched-table tracking, 10× growth/
  shrink staleness detection, and debug-mode (`0x0003` / `0x10003`) reporting.
- Implemented SQLite 3.54.0 on-disk pointer-map pages (`writer_ptrmap.{hpp,cpp}`),
  `PRAGMA auto_vacuum` (`NONE`/`FULL`/`INCREMENTAL`), `PRAGMA incremental_vacuum[(N)]`,
  `Pager::ShrinkPageCount`, and `StorageInspector` pointer-map verification with
  bidirectional upstream SQLite 3.54.1 on-disk interoperability.

### Multi-Driver Ecosystem C APIs & Live Verification Suite (#441)
- Added 51 standard SQLite 3.54.0 extended result code macros, `SQLITE_CONFIG_URI`
  (honored across `open`/`open16`/`open_v2` and propagated to custom VFS `xOpen`),
  `sqlite3_trace`, `sqlite3_profile`, `sqlite3_collation_needed`, and
  `sqlite3_collation_needed16` (expanding public exports to **265 `sqlite3_*`
  symbols**, 0 leaked symbols).
- Allowed `sqlite3_create_collation_v2` to register brand-new collations on demand
  while another statement is stepped to `SQLITE_ROW` while preserving `SQLITE_BUSY`
  when modifying or deleting existing collations.
- Added `tools/verify_ecosystem_drivers.py` and verified unmodified **Django 6.1.4**,
  **SQLAlchemy 2.1.9 + Alembic 1.20.1**, full-feature **rusqlite 0.34.0**, and
  natively compiled **better-sqlite3 13.2.0** directly against `modern_sqlite3`,
  with every generated database passing upstream SQLite 3.54.1 `PRAGMA integrity_check`.

### Core Translation Unit Modularization (#442)
- Split the 10 core `.cpp` translation units near the 2,500-line ceiling across
  `storage/btree`, `temporary_storage`, `binder`, `optimizer`, `vm`, `session`,
  and `api` into 21 focused translation units (761–1,610 lines each) with zero
  public header changes, zero C ABI changes, and hot paths co-located in the
  same translation units.

### Benchmark Audit, Hotspot Optimizations & `v1.6.0` Release (#443)
- Eliminated unnecessary FTS5/shadow virtual-table reloads on statements that do
  not access virtual tables (**>240×–5,000×** speedup for ordinary table writes
  coexisting with FTS5 tables).
- Extended `BoundedTopN` with primary numeric (`Integer` + `Real`) fast keys
  across single- and multi-column `ORDER BY ... LIMIT` queries plus in-place root
  buffer reuse and direct sift-down (**3.75×–5.5×** faster `order_topn_20k`).
- Added `FastUnfilteredTableDelete` VM write kernel routing unfiltered
  `DELETE FROM t` (without indexes/triggers/FKs/`RETURNING`/`update_hook`)
  through `TableBtreeWriter::Clear()` (**~500×** faster bulk truncate;
  `batch_insert_10k` improved **5.0×** to **0.87×** vs pinned SQLite 3.54.0).
- Bumped project version to `1.6.0`, updated release documentation, and validated
  install/packaging artifacts.

## [1.5.0] - 2026-12-10

Stage F full ecosystem and native SQLite 3.54.0 parity release completing FTS5
binary LSM inverted shadow tables, expression indexes, `UPDATE ... FROM` with
target aliases and multi-column row-value `SET`, 226 exported `sqlite3_*` C API
symbols (including column/table metadata and `sqlite3_vfs_register`),
`EXPLAIN [QUERY PLAN]`, 31 `pragma_*` table-valued functions, all 29 SQLite math
functions plus `concat`/`concat_ws`/`unhex`/`sqlite_version`/`random`,
`LIKE ... ESCAPE`, **514/514 OK** on live CPython 3.14 `test_sqlite3`, **100%**
on live SQLAlchemy 2.1.9 ORM/Core/Reflection, and automated cross-platform
release CI (#429–#435).

### FTS5 Binary Inverted LSM Shadow Tables (#429)
- Implemented SQLite 3.54.0-compatible binary FTS5 shadow tables (`*_data`,
  `*_idx`, `*_content`, `*_docsize`, `*_config`) with varint delta posting
  lists, multi-page leaf splitting, minimal `%_idx` keys, multi-level doclist
  indexes, multi-level LSM segment merging with tombstones, `detail=full|column|none`,
  `columnsize=0|1`, `prefix='...'`, contentless (`content=''`) and external-content
  modes, and `optimize`/`merge`/`automerge`/`crisismerge`/`pgsz`/`rebuild`/`integrity-check`
  commands with bidirectional SQLite 3.54.1 on-disk interoperability.

### Expression Indexes (#430)
- Implemented full `CREATE [UNIQUE] INDEX ON t(<expr>, ...)` support across DDL,
  catalog persistence, `INSERT`/`UPDATE`/`DELETE`/`UPSERT`/`ALTER TABLE`/`REINDEX`/`VACUUM`
  maintenance, optimizer expression-matching seeks and `ORDER BY` elimination,
  `PRAGMA index_info`/`index_xinfo`/`integrity_check`, and bidirectional SQLite 3.54.1
  on-disk interoperability.

### `UPDATE ... FROM`, Target Aliases & Multi-Column `SET` (#431)
- Implemented SQLite 3.33+ `UPDATE ... FROM` with target table aliases (`UPDATE t AS dst`),
  joined/derived/CTE `FROM` sources, multi-column row-value `SET (a, b) = (...)`,
  triggers, foreign keys, `RETURNING`, and `ON CONFLICT` clauses.

### Driver Metadata, Status, URI, `file_control` & Custom VFS C APIs (#432)
- Expanded the pure C11-compatible shared C API to **226 exported `sqlite3_*`
  symbols** with 0 leaked non-public symbols, adding:
  - Column & schema metadata: `sqlite3_column_{database,table,origin}_name[16]`,
    `sqlite3_table_column_metadata` (`SQLITE_ENABLE_COLUMN_METADATA`).
  - Custom VFS & file control: `sqlite3_vfs_{find,register,unregister}`,
    `sqlite3_file_control`, `sqlite3_uri_{parameter,boolean,int64,key}`,
    `sqlite3_filename_{database,journal,wal}`.
  - Diagnostics & memory control: `sqlite3_{status,status64,db_status,stmt_status}`,
    `sqlite3_{soft,hard}_heap_limit64`, `sqlite3_db_{name,cacheflush,release_memory}`,
    `sqlite3_error_offset`.

### `EXPLAIN [QUERY PLAN]`, Introspection PRAGMAs & 31 `pragma_*` TVFs (#433)
- Added top-level `EXPLAIN` (8-column bytecode disassembly) and
  `EXPLAIN QUERY PLAN` (4-column access-path plans including `INSERT ... SELECT`
  and mutation subqueries) with strictly zero side effects, exact
  `sqlite3_stmt_isexplain` / `sqlite3_stmt_readonly` / `sqlite3_error_offset`
  semantics, and automatic recompilation on `fk_config_generation` or external
  main/attached database schema changes.
- Added 5 introspection PRAGMAs (`compile_options`, `collation_list`,
  `function_list`, `module_list`, `pragma_list`), schema-qualified `PRAGMA`
  routing (including `main`-only unqualified `foreign_key_check`), and all 31
  SQLite `pragma_*` eponymous table-valued functions backed by lock-free
  `weak_ptr` session resolution and per-slot re-entrant snapshot reuse.

### Math, Modern String/Hex & Core Metadata/RNG Scalar Functions (#434)
- Added all 29 SQLite 3.54.0 `SQLITE_ENABLE_MATH_FUNCTIONS` scalar functions
  (30 overloads) with integer-preserving `ceil`/`ceiling`/`floor`/`trunc`,
  `ln`/`log`/`log10`/`log2`, `exp`/`pow`/`power`/`mod`/`sqrt`/`pi`/`radians`/`degrees`,
  and full trig/hyperbolic families.
- Added `concat`, `concat_ws`, two-pass `READ_UTF8`-exact `unhex`,
  `sqlite_version`, `sqlite_source_id`, `sqlite_compileoption_{used,get}`,
  `random`, and `randomblob`, plus unified `CompiledOptions()` advertising
  `ENABLE_MATH_FUNCTIONS`.

### Ecosystem Parity (`LIKE ... ESCAPE`, CPython 3.14, SQLAlchemy 2.1.9) & Release CI (#435)
- Implemented `LIKE ... ESCAPE` / `NOT LIKE ... ESCAPE` across queries, `CHECK`
  constraints, generated columns, partial indexes, expression indexes, and
  triggers.
- Aligned C API `sqlite3_prepare_v3` SQL compilation failures on `SQLITE_ERROR`
  and cross-connection `SQLITE_BUSY` diagnostics on `"database is locked"`,
  achieving **514/514 OK (0 failures, 0 errors; 507 passed, 7 skipped)** on live
  CPython 3.14 `test_sqlite3` and **100% pass** on live SQLAlchemy 2.1.9
  ORM/Core/Inspector/Reflection.
- Added cross-platform Release CI (`.github/workflows/release.yml`) packaging
  verified Linux x64, macOS arm64, and Windows x64 MSVC release archives with
  `SHA256SUMS.txt`.

## [1.4.0] - 2026-12-09

Stage E native SQLite parity release completing all remaining post-`v1.3.0`
roadmap features: full `WITHOUT ROWID` write support, binary JSONB and general
8-bit value subtypes (`sqlite3_value_subtype` / `sqlite3_result_subtype`),
multi-arm `WITH RECURSIVE` CTEs, read-only WAL-index heap fallback
(`WAL_SHM_RDONLY`), and `PRAGMA reverse_unordered_selects` (#423–#427).

### `WITHOUT ROWID` Full Read/Write Support
- **Complete `WITHOUT ROWID` DDL, DML, index scans & bidirectional interop (#424):**
  - Full `CREATE TABLE ... WITHOUT ROWID` persistence (rejecting `AUTOINCREMENT`,
    requiring an explicit `PRIMARY KEY`, and enforcing `NOT NULL` on all PK
    columns) alongside `DROP TABLE`, `ALTER TABLE`, `CREATE INDEX`, `REINDEX`,
    `ANALYZE`, `VACUUM`, and `PRAGMA integrity_check` / `table_info`.
  - Complete write execution (`INSERT`, `UPDATE`, `DELETE`, `UPSERT`,
    `RETURNING`, `BEFORE`/`AFTER` triggers, `FOREIGN KEY` actions/checks, and
    `ON CONFLICT` handling) over SQLite-format index B-trees
    (`BtreePageType::InteriorIndex` / `BtreePageType::LeafIndex`) with covering
    and non-covering PK and secondary-index seeks.
  - Verified full bidirectional on-disk compatibility and `PRAGMA integrity_check`
    parity against pinned SQLite 3.54.1.

### Binary JSONB & General 8-Bit Value Subtype C API
- **SQLite 3.45+ JSONB codec, functions & subtype propagation (#425):**
  - Stored `std::uint8_t subtype_` inside `SqlValue`'s existing padding with
    zero `sizeof(SqlValue)` growth and exported `sqlite3_value_subtype` and
    `sqlite3_result_subtype` (**191 exported `sqlite3_*` symbols** total),
    enforcing SQLite's `SQLITE_RESULT_SUBTYPE` flag contract and clearing
    subtypes across B-tree storage, `sqlite3_bind_*`, and coroutine boundaries.
  - Added lazy per-row subtype tracking across materialized window frames
    (`Vm::Impl::WindowRelationSubtypeState`), stripping subtypes on built-in
    navigation and `min`/`max` window functions matching SQLite.
  - Implemented 100% iterative `DecodeJsonb` and two-pass O(N) single-allocation
    `EncodeJsonb` in `src/runtime/jsonb_codec.{hpp,cpp}`, all 12 `jsonb*`
    scalar/aggregate/window functions (`jsonb`, `jsonb_array`, `jsonb_object`,
    `jsonb_extract`, `jsonb_insert`, `jsonb_replace`, `jsonb_set`,
    `jsonb_array_insert`, `jsonb_remove`, `jsonb_patch`, `jsonb_group_array`,
    `jsonb_group_object`), and transparent JSONB interoperability across
    existing JSON1 scalar functions, `json_valid(x, flags)`, `->`/`->>`, and
    `json_each`/`json_tree` TVFs, verified bidirectionally against live SQLite
    3.54.1.

### Multi-Arm `WITH RECURSIVE` CTEs
- **SQLite 3.44+ multi-arm recursive CTE support (#426):**
  - Generalized `BoundRecursiveQuery`, `LogicalRecursiveNode`, and
    `PhysicalRecursiveNode` from a single recursive term to an ordered list of
    recursive arms (`std::vector<BoundQueryId> step_queries`) supporting mixed
    `UNION` / `UNION ALL` chains across binder, planner, optimizer, and
    lowering.
  - Allocated a dedicated 1-row working relation per recursive arm in
    `PlanLowerer::EmitRecursiveMaterialization`, preserving `BytecodeProgram`'s
    strict 1-to-1 `relation_borrowers` invariant and matching SQLite 3.54.1
    execution order and rejection rules.

### Read-Only WAL-Index Fallback (`WAL_SHM_RDONLY`) & `PRAGMA reverse_unordered_selects`
- **Heap-only read-only WAL-index fallback (`WAL_SHM_RDONLY`) (#427):**
  - When `-shm` cannot be created or opened read-write (read-only directory,
    read-only `-shm` file, or read-only filesystem returning `ErrorCode::ReadOnly`
    or `ErrorCode::PermissionDenied`), `Wal::BeginReadTransaction(!use_wal)`
    acquires main-DB `DatabaseLock::Shared` and falls back to per-connection
    private 32 KiB heap WAL-index regions (`heap_shm_mode_` +
    `heap_shm_regions_`).
  - Supports multi-region uncheckpointed `-wal` recovery (> 4,062 frames), torn
    trailing uncommitted frames, cleanly checkpointed WAL databases without
    `-wal`, O(1) WAL fingerprint reuse across repeated reads, and automatic
    re-recovery on external `-wal` growth, truncation, or salt restart while
    rejecting writes, checkpoints, and sidecar deletion cleanly with
    `ErrorCode::ReadOnly`.
- **`PRAGMA reverse_unordered_selects` (#427):**
  - Added connection-level `PRAGMA reverse_unordered_selects` (plus
    `WriteSession::SetReverseUnorderedSelects` / `reverse_unordered_selects()`,
    `SQLITE_PRAGMA` authorizer reporting, `PreparedReadCache` key isolation, and
    automatic prepared-statement recompilation across `SELECT`, triggered DML,
    `CTAS`, and virtual-table DML).
  - Reverses unordered `CatalogTable`/`SchemaTable` scans, rowid range/IN
    lookups, covering/non-covering index scans, automatic covering indexes
    (reversing non-equality tail columns with `NULLS LAST`), global aggregates,
    and joins across direct and internal SQL runners while preserving explicit
    `ORDER BY`, `GROUP BY`, `DISTINCT`, indexed `MIN`/`MAX` shortcuts,
    subqueries, recursive CTEs, virtual tables, `LIKE` blob fallback, and
    forward `UPDATE`/`DELETE` target scans matching SQLite 3.54.1.

### Quality & CI
- **Full-quality `clang-tidy` cleanliness (#423):** Resolved remaining
  `clang-tidy` warnings in `src/bytecode/program.cpp` and
  `src/binder/bind_ordering_aggregates.cpp`, restoring 100% green macOS
  `Full quality` across all translation units.

## [1.3.0] - 2026-12-08

Stage D ecosystem parity and high-value SQL feature release delivering
single-connection interleaved active statements, full partial index support
(`CREATE [UNIQUE] INDEX ... WHERE`), and CPython `test_sqlite3` / UTF-16
C API parity (#419–#421).

### Single-Connection Concurrency & Re-Entrant Execution
- **Single-connection interleaved active statements (#419):** Lifted the
  single-active-statement serialization restriction per connection across
  `BtreeDatabase`, `BtreeWriterCore`, `Pager`, `Vm`, `TransactionCoordinator`,
  and `WriteSession`:
  - Multi-statement active read/write reference counting, zero-allocation
    `RemoveNewerWriteStatements`, non-LIFO savepoint release and rollback,
    `CommitCleanup` retry recovery, and WAL savepoint cursor saving.
  - External cursor invalidation tracking (`SyncExternalCursorInvalidation`)
    and SQLite 3.54.1 deleted-cursor semantics in `CheckIndexRange` and
    `SeekTableRowId` so concurrent reads and re-entrant UDF writes on the same
    table execute safely without use-after-free on pinned pages.
  - Commutative delta deferred foreign-key counters, `RETURNING` savepoint
    release, multi-DB hook propagation, and schema-lock enforcement for
    `DROP` / `VACUUM` / `ATTACH` / `DETACH` while statements are active.

### Partial Indexes (`CREATE INDEX ... WHERE`)
- **Full DDL, DML, optimizer & on-disk interop for partial indexes (#420):**
  - Completed `PartialIndex` validation in `catalog_loader` and binder
    (`TRUE`/`FALSE`, `table.col`, DQS, rejecting parameters, subqueries,
    aggregates, windows, `RAISE`, and non-deterministic functions), preserving
    exact target `TableId` across `main`, `temp`, and `ATTACH`ed schemas.
  - Lowered partial-predicate guards across `CREATE [UNIQUE] INDEX` backfill
    (including constant deterministic functions via invocation-value
    initialization), uniqueness checks, `INSERT`, `UPDATE`, `DELETE`, and
    `OR REPLACE` (`ConflictDeleteIndexEntry::{partial,has_virtual_column}`),
    with column/`rowid` dependency tracking in `UpdateAffectsIndex` and
    unconstrained non-covering index scans in global aggregates.
  - Added sound SQLite-aligned partial-index predicate implication
    (`src/optimizer/partial_index_implication.cpp`) covering `AND`/`OR`/`NOT`,
    `IS [NOT] NULL`, exact numeric-affinity range/equality strengthening,
    `BETWEEN`/`IN`, structural equivalence with strict collation and
    `likely()`/`unlikely()`/`likelihood()` operand safety, `IS [NOT] TRUE/FALSE`
    truth-test safety, outer-join `ON` vs `WHERE` safety, `sqlite_stat1`
    cardinality estimation, and `SELECT`/`UPDATE`/`DELETE` `INDEXED BY` hints.
  - Added `NOT INDEXED` partial-index count and exact key/rowid membership
    verification in `PRAGMA integrity_check`, fixed `REINDEX` with shadowed
    `_rowid_` columns and attached schemas, aligned trigger/UPSERT partial
    predicate truthiness with `EvaluateSqlTruth`, and verified full
    bidirectional on-disk compatibility against pinned SQLite 3.54.0.

### CPython `test_sqlite3` Parity & UTF-16 C API Adapters
- **`SQLITE_CANTOPEN_ISDIR`, collation errors & UTF-16 adapters (#421):**
  - Exported `SQLITE_CANTOPEN_ISDIR (526)` and `SQLITE_CONSTRAINT_*` extended
    result codes in `sqlite3.h`; updated POSIX (`EISDIR`) and Win32
    (`FILE_ATTRIBUTE_DIRECTORY` checked prior to `RetryIo`, eliminating the
    1.375s Win32 directory-open retry stall) VFS backends plus
    `sqlite3_open_v2` (honoring `SQLITE_OPEN_EXRESCODE`) and
    `sqlite3_extended_errcode` (covering `ATTACH DATABASE '<dir>'`).
  - Cleaned `BindFailure` missing-collation diagnostics to return SQLite's
    exact `"no such collation sequence: <name>"` message.
  - Implemented UB-free UTF-8 ↔ UTF-16LE/BE/Native converters
    (`Utf8ToUtf16`, `Utf16ToUtf8`, `Utf16BytesForUtf8Prefix`) in
    `text.hpp`/`text.cpp`, exported **20 new UTF-16 C API symbols**
    (**189 `sqlite3_*` symbols** total): `sqlite3_open16`, `sqlite3_errmsg16`,
    `sqlite3_prepare16`, `sqlite3_prepare16_v2`, `sqlite3_prepare16_v3` (with
    exact `pzTail`), `sqlite3_bind_text16`, `sqlite3_column_name16`,
    `sqlite3_column_decltype16`, `sqlite3_column_bytes16`,
    `sqlite3_column_text16`, `sqlite3_value_bytes16`, `sqlite3_value_text16`,
    `sqlite3_value_text16le`, `sqlite3_value_text16be`,
    `sqlite3_result_text16`, `sqlite3_result_text16le`,
    `sqlite3_result_text16be`, `sqlite3_result_error16`,
    `sqlite3_create_function16`, and `sqlite3_create_collation16`, and extended
    **5 existing C APIs** (`sqlite3_bind_text64`, `sqlite3_result_text64`,
    `sqlite3_create_function_v2`, `sqlite3_create_window_function`, and
    `sqlite3_create_collation_v2` with UTF-16 `CCollationAdapter` and exact
    SQLite 3.54.1 `eTextRep` validation) for full UTF-16 support.

## [1.2.1] - 2026-12-08

Hardening, correctness, security, and architecture maintenance release
completing the full post-`v1.2.0` 6-persona review remediation (#407–#417)
with zero P0/P1 findings remaining.

### Storage, Concurrency & Durability
- **SHM/WAL concurrency, VFS hardening & atomic `VACUUM` (#409):** Unified
  POSIX and Win32 lock-free shared-memory lock tracking onto shared
  `ShmLockTable`; hardened WAL recovery, SHM slot transitions, and VFS error
  handling; and made `VACUUM` / `VACUUM INTO` page replacement atomic.

### FTS5, Transactions & Session Architecture
- **FTS5 security, multi-connection transactions & limits (#410):** Hardened
  FTS5 query/tokenizer/vtab bounds and authorization checks, savepoint and
  multi-connection transaction handling, and `sqlite3_set_authorizer` /
  `sqlite3_limit` enforcement.
- **Session DDL scaffolding & internal SQL runner (#411):** Consolidated
  duplicated DDL step helpers and unified internal session SQL execution onto
  `session_sql_runner`.

### C11 ABI & Shared Library Exports
- **C11 ABI memory safety, hooks & symbol exports (#412):** Hardened C11 ABI
  lifetimes, `sqlite3_update_hook`, incremental BLOB I/O, and online backup
  error paths; added automated cross-platform shared-library symbol export
  verification (`tools/check_shared_exports.py`).

### Compiler, VM, `record_codec`, `printf` & CLI
- **Stage C2 optimizer/lowering & AST/opcode walkers (#413):** Fixed Stage C2
  optimizer and lowering verifier corner cases and unified duplicated AST and
  bytecode opcode traversal logic.
- **Record codec, VM fast kernels & lowering descriptors (#415):** Unified
  UB-free integer and real record codecs (`SelectRecordIntSpec`,
  `DecodeRecordSignedInt`, `EncodeRecordSignedInt`, `DecodeRecordReal`), fixed
  `RecordColumnLayout::field` varint clamping, extracted shared
  `vm_kernel_helpers.hpp`, fixed VM fast-kernel edge cases (`ADD COLUMN DEFAULT`,
  reverse range bounds, `change_count_` pre-checks, serial-type-7 `REAL`/NaN),
  and removed duplicate rowid descriptor allocations.
- **Unified `printf_core` & hardened `modern-sqlite` CLI (#416):** Unified SQL
  `printf()`/`format()` and C API `sqlite3_{v,}mprintf`/`sqlite3_{v,}snprintf`
  onto `runtime/printf_core` (0 diffs across 44 live SQLite 3.54.1 queries;
  O(1)-memory streaming, `%z` leak fixes on error/truncation, sign-before-zero
  padding, `-0.0`, `#o`, `%j`/`%t`); hardened `modern-sqlite` CLI (`shell.bail`,
  strict RFC 8259 JSON, `.dump` edge cases, trigger-aware streaming SQL
  splitter, `.read` recursion cap, `.databases`, Windows paths, UTF-8 tabular
  alignment).

### Architecture, Codebase Modernization & Tooling
- **Modern C++23 scoped enum naming (#407, #408):** Unified all 327/327 scoped
  `enum class` declarations on clean `PascalCase` enumerators (removing legacy
  `k`-prefixed enumerators across the codebase).
- **Build-time layered CMake DAG & header decoupling (#414):** Split
  `modern_sqlite` into 12 acyclic `STATIC` layer libraries with build-time
  enforcement, decoupled public `session`/`catalog`/`diagnostics` headers, and
  added normalized transitive include/I/O/CMake DAG discipline checks.
- **Base error/ASCII utilities, ordering enums & benchmark tooling dedup (#417):**
  Added `noexcept` `Error::Make` / 19 named `Error::*` factories /
  `Error::WithCleanupFailure` in `base/result.hpp` and `constexpr noexcept`
  ASCII helpers in `text/text.hpp`; consolidated `SortDirection`,
  `NullPlacement`, and `AggregateExtremumKind` in `runtime/sql_value.hpp`; and
  deduplicated Python performance benchmark harnesses (~2,057 net lines removed
  while keeping frozen `tools/write_performance.py` untouched).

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
