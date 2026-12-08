# Known Non-Blocking Divergences

This file tracks P1 (deferred polish/performance) and P2 (explicitly out-of-scope
internal quirk) differences relative to pinned SQLite 3.54.0. Entries here do
**not** block feature delivery. P0 correctness, durability, format, or memory
safety defects must be fixed directly rather than parked here.

## P2 — Explicit Non-Goals (Do Not Patch)

- **Multi-error invalid SQL error precedence and schema-check counts**
  - Examples: `SELECT 0x10000000000000000, missing_result;`,
    `SELECT missing_left UNION ALL SELECT absent_right();`,
    `SELECT missing_left UNION ALL SELECT 2,3 EXCEPT SELECT 4;`.
  - Both Modern SQLite and SQLite reject these invalid queries with typed errors.
    Matching SQLite's exact right-to-left / two-pass error precedence across
    simultaneous errors requires double-pass binding and invasive state machines
    for zero user value. Historical WIP is preserved on branch
    `archive/pr340-adr0268-wip`.
- **Internal failure-path construction and register allocation order**
  - Order of internal expression construction, temporary storage allocation, or
    schema-validation callbacks prior to returning a typed syntax/bind error.

## P1 — Deferred Improvements (Post-Feature / Hardening Pass)

- **Remaining performance optimization headroom (post-V1.0):**
  - The post-V1.0 performance campaigns (`v1.1.0`, Perf-PRs 1–8) surpassed native SQLite 3.54.1 across both the 14 core `:memory:` benchmarks (**`0.65x` geomean, 14/14 wins** on MSVC `/O2`; **`0.64x`** on GCC 16 `-O3`) and the 17 real-world workloads (**`0.64x` geomean, 17/17 wins** on GCC 16 `-O3`; **`0.65x`, 16/17 wins** on MSVC `/O2`).
  - Optional future tuning opportunities include SIMD/vectorized multi-column record comparison, JIT/threaded-code VM dispatch for arbitrary expressions, and cross-statement retained B-tree write cursors.
- **Deferred SQLite quirks & long-tail features**:
  - Multi-arm `WITH RECURSIVE` CTEs (SQLite 3.44+ extension with more than one recursive `UNION`/`UNION ALL` step).
  - `PRAGMA reverse_unordered_selects` (note: `WITHOUT ROWID` full read/write support, DDL/DML/UPSERT/RETURNING/triggers/FKs/VACUUM/covering & non-covering PK/secondary index seeks, and bidirectional SQLite 3.54.0 interop are implemented).
  - Unqualified `PRAGMA foreign_key_check` currently checks loaded tables across all attached schemas rather than scoping solely to `main`.
  - Value subtypes across non-JSON custom C functions.
  - Read-only filesystem WAL-index fallback (`WAL_SHM_RDONLY` / heap-only read-only WAL on non-writable directories).
  - `NTH_VALUE(x, 0)` on an empty frame with explicit `EXCLUDE NO OTHERS`: SQLite routes explicit `EXCLUDE NO OTHERS` through its full-scan path (returning `NULL` on empty frames), whereas Modern SQLite treats explicit and implicit `EXCLUDE NO OTHERS` identically and raises `"second argument to nth_value must be a positive integer"`.
  - Multi-row `UPDATE` on a triggerless/constraintless `STRICT` table inside an explicit `BEGIN` transaction: upstream SQLite 3.54.0 omits `sqlite3MayAbort()` inside `sqlite3TableAffinity()` (`OP_TypeCheck`), leaving earlier rows mutated when a later row aborts on a datatype error (whereas adding any `CHECK`/`UNIQUE` constraint causes SQLite to roll back the statement). Modern SQLite always marks `StrictTypeCheckInstruction` as may-abort to preserve statement atomicity consistently.
  - Secondary `PRAGMA` storage modes: `PRAGMA journal_mode` supports `delete` and `wal` (legacy `truncate`/`persist`/`memory`/`off` modes return the active mode unchanged), and `PRAGMA synchronous` stores/reports the exact SQLite safety level while preserving safe pager `SyncMode::Normal` durability flushes.
  - JSON1 binary JSONB (`jsonb*`) and JSON subtype `'J'` across materialized window frames / sorted or `DISTINCT` aggregate spills / scalar subqueries: text JSON1 + JSON5 functions, `->`/`->>`, aggregates, and `json_each`/`json_tree` preserve subtype `'J'` in direct expressions and clear it across B-tree record encoding and coroutine subqueries, while binary JSONB functions and subtype transport across B-tree-spilled window/sorter buffers remain deferred.
  - CPython 3.14 `test_sqlite3` validation: Stage D (`v1.3.0`) closed single-connection interleaved active statements (#419), partial indexes (`CREATE INDEX ... WHERE`, #420), `SQLITE_CANTOPEN_ISDIR (526)`, clean missing-collation diagnostics, and connection-local UTF-16 adapters; dynamic C extension loading (`sqlite3_load_extension` enforces authorization and returns a clean error) remains deferred P1.
  - FTS5 binary inverted-index shadow tables (`*_data`, `*_idx`, `*_docsize`, `*_config`): Modern SQLite persists FTS5 document contents transactionally in the standard `<name>_content` B-tree shadow table (surviving close/reopen, rollback, `DROP TABLE`, and readable directly via `SELECT * FROM <name>_content` in live SQLite 3.54.1) and rebuilds its inverted index on reopen, while SQLite's internal binary LSM segment encoding in `*_data`/`*_idx` remains deferred P1.
