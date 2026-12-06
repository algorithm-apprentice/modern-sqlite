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
  - The V1.0 performance sprint (PRs A–R) implemented direct hot-opcode dispatch in `Vm::Impl::Step`, ordered-index streaming `DISTINCT`, zero-`std::expected` B-tree seeks and frame reuse, branchless index integer search, inline record decoding, `FastStatementToken` statement lifecycle, in-memory rollback journaling for `:memory:` databases, rightmost `INSERT` / in-place `UPDATE` fast paths, `EphemeralRelation::InsertValues` direct register probing, and zero-overhead single-source-of-truth `WriteStatement::ExpandedSql` — bringing all 14 core read, index, join, sort/group, and write benchmarks to `1.30x–1.92x` native SQLite 3.54.1.
  - Remaining post-V1.0 tuning opportunities include SIMD/vectorized record comparison, JIT/threaded-code VM dispatch, and cross-statement retained B-tree write cursors.
- **Deferred SQLite quirks & long-tail features**:
  - `CREATE TEMP TABLE` / `CREATE TEMPORARY TABLE` and `ATTACH DATABASE` (`CREATE TEMP/TEMPORARY VIEW`, `CREATE TEMP/TEMPORARY TRIGGER`, `temp.*` resolution, `sqlite_temp_schema`, and transactional/savepoint temp schema rollback are implemented).
  - Multi-arm `WITH RECURSIVE` CTEs (SQLite 3.44+ extension with more than one recursive `UNION`/`UNION ALL` step).
  - `WITHOUT ROWID` write support and `reverse_unordered_selects`.
  - Connection-local UTF-16 collation/function adapters and value subtypes.
  - Read-only filesystem WAL-index fallback (`WAL_SHM_RDONLY` / heap-only read-only WAL on non-writable directories).
  - `NTH_VALUE(x, 0)` on an empty frame with explicit `EXCLUDE NO OTHERS`: SQLite routes explicit `EXCLUDE NO OTHERS` through its full-scan path (returning `NULL` on empty frames), whereas Modern SQLite treats explicit and implicit `EXCLUDE NO OTHERS` identically and raises `"second argument to nth_value must be a positive integer"`.
  - Multi-row `UPDATE` on a triggerless/constraintless `STRICT` table inside an explicit `BEGIN` transaction: upstream SQLite 3.54.0 omits `sqlite3MayAbort()` inside `sqlite3TableAffinity()` (`OP_TypeCheck`), leaving earlier rows mutated when a later row aborts on a datatype error (whereas adding any `CHECK`/`UNIQUE` constraint causes SQLite to roll back the statement). Modern SQLite always marks `StrictTypeCheckInstruction` as may-abort to preserve statement atomicity consistently.
  - Secondary `PRAGMA` storage modes: `PRAGMA journal_mode` supports `delete` and `wal` (legacy `truncate`/`persist`/`memory`/`off` modes return the active mode unchanged), and `PRAGMA synchronous` stores/reports the exact SQLite safety level while preserving safe pager `SyncMode::kNormal` durability flushes.
  - JSON1 binary JSONB (`jsonb*`) and JSON subtype `'J'` across materialized window frames / sorted or `DISTINCT` aggregate spills / scalar subqueries: text JSON1 + JSON5 functions, `->`/`->>`, aggregates, and `json_each`/`json_tree` preserve subtype `'J'` in direct expressions and clear it across B-tree record encoding and coroutine subqueries, while binary JSONB functions and subtype transport across B-tree-spilled window/sorter buffers remain deferred.
