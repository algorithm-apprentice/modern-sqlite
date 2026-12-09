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
  - Unqualified `PRAGMA foreign_key_check` currently checks loaded tables across all attached schemas rather than scoping solely to `main`.
  - `NTH_VALUE(x, 0)` on an empty frame with explicit `EXCLUDE NO OTHERS`: SQLite routes explicit `EXCLUDE NO OTHERS` through its full-scan path (returning `NULL` on empty frames), whereas Modern SQLite treats explicit and implicit `EXCLUDE NO OTHERS` identically and raises `"second argument to nth_value must be a positive integer"`.
  - Multi-row `UPDATE` on a triggerless/constraintless `STRICT` table inside an explicit `BEGIN` transaction: upstream SQLite 3.54.0 omits `sqlite3MayAbort()` inside `sqlite3TableAffinity()` (`OP_TypeCheck`), leaving earlier rows mutated when a later row aborts on a datatype error (whereas adding any `CHECK`/`UNIQUE` constraint causes SQLite to roll back the statement). Modern SQLite always marks `StrictTypeCheckInstruction` as may-abort to preserve statement atomicity consistently.
  - Secondary `PRAGMA` storage modes: `PRAGMA journal_mode` supports `delete` and `wal` (legacy `truncate`/`persist`/`memory`/`off` modes return the active mode unchanged), and `PRAGMA synchronous` stores/reports the exact SQLite safety level while preserving safe pager `SyncMode::Normal` durability flushes.
  - Value subtypes across B-tree-spilled `DISTINCT` / sorted aggregate sorters: binary JSONB (`jsonb*`) is implemented (consuming subtype `'J'` on inputs and returning plain BLOBs), and `sqlite3_value_subtype` / `sqlite3_result_subtype`, text JSON1/JSON5, `->`/`->>`, `json_each`/`json_tree`, and materialized window frames preserve 8-bit subtypes matching SQLite 3.54.1 (while clearing them across B-tree record storage, `sqlite3_bind_*`, and coroutine subqueries); subtype transport across B-tree-spilled `DISTINCT`/sorted aggregate buffers remains deferred P1.
  - CPython 3.14 `test_sqlite3` validation: Stage D (`v1.3.0`) closed single-connection interleaved active statements (#419), partial indexes (`CREATE INDEX ... WHERE`, #420), `SQLITE_CANTOPEN_ISDIR (526)`, clean missing-collation diagnostics, and connection-local UTF-16 adapters; dynamic C extension loading (`sqlite3_load_extension` enforces authorization and returns a clean error) remains deferred P1.
  - FTS5 binary inverted-index shadow tables (`*_data`, `*_idx`, `*_content`, `*_docsize`, `*_config`): Modern SQLite implements SQLite 3.54.0-compatible binary FTS5 shadow tables (varint delta postings, multi-page leaf splitting, minimal `%_idx` keys, multi-level doclist indexes, multi-level LSM segment merging with tombstones, `optimize`/`merge`/`automerge`/`crisismerge`/`pgsz`/`rebuild`/`integrity-check`, `detail=full|column|none`, `columnsize=0|1`, `prefix='...'`, `content=''`, and external `content='...'`/`content_rowid='...'`) with bidirectional SQLite 3.54.1 interoperability; optional `contentless_delete=1` (rejected with a typed error), `version=5` (`secure-delete` on-disk format), and `tokendata=1`/`locale=1` extensions remain deferred P1.
  - Qualified right-hand `USING` column visibility outside nested parenthesized joins (e.g., `SELECT s2.k FROM s0 JOIN (s1 RIGHT JOIN s2 USING(k)) ON s0.m = s2.k`, and correspondingly inside `UPDATE ... FROM` with a nested parenthesized `USING` join): because the parser lowers parenthesized joins into a synthetic `SELECT *` derived subquery, merged right-side `USING` columns are omitted outside the parenthesized join (top-level `RIGHT`/`FULL JOIN USING(k)` works in both `SELECT` and `UPDATE ... FROM`).
  - Same-schema duplicate qualifier between `UPDATE ... FROM` target and a `FROM` source that also shares the target's rowid/PK column (e.g., `UPDATE main.t SET b = t.v FROM main.s AS t WHERE t.a = t.k` on a non-IPK rowid table): because Pass 1 projects the target rowid/PK via SQL rather than direct cursor `OP_Rowid`, sharing the exact same schema and qualifier while colliding on `_rowid_`/PK reports `ambiguous column name` (cross-schema `main.t` vs `temp.t` and distinct aliases work cleanly).
