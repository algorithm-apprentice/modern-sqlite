# Known Non-Blocking Divergences

This file is the single source of truth for active P1 (deferred polish or
long-tail features) and P2 (explicitly out-of-scope internal quirks) relative
to pinned SQLite 3.54.0. Entries here do **not** block feature delivery. P0
correctness, durability, format, or memory-safety defects must be fixed
directly rather than parked here.

## P2 — Explicit Non-Goals (Do Not Patch)

- **Multi-error invalid SQL error precedence and schema-check counts**
  - Examples: `SELECT 0x10000000000000000, missing_result;`,
    `SELECT missing_left UNION ALL SELECT absent_right();`,
    `SELECT missing_left UNION ALL SELECT 2,3 EXCEPT SELECT 4;`.
  - Both Modern SQLite and SQLite reject these invalid queries with typed
    errors. Matching SQLite's exact right-to-left / two-pass error precedence
    across simultaneous errors requires double-pass binding and invasive state
    machines for zero user value.
- **Internal failure-path construction and register allocation order**
  - Order of internal expression construction, temporary storage allocation, or
    schema-validation callbacks prior to returning a typed syntax/bind error.

## P1 — Deferred Quirks & Long-Tail Features

- **`NTH_VALUE(x, 0)` on an empty frame with explicit `EXCLUDE NO OTHERS`:**
  SQLite routes explicit `EXCLUDE NO OTHERS` through its full-scan path
  (returning `NULL` on empty frames), whereas Modern SQLite treats explicit and
  implicit `EXCLUDE NO OTHERS` identically and raises
  `"second argument to nth_value must be a positive integer"`.
- **Multi-row `UPDATE` atomicity on constraintless `STRICT` tables:**
  Inside an explicit `BEGIN` transaction, upstream SQLite 3.54.0 omits
  `sqlite3MayAbort()` inside `sqlite3TableAffinity()` (`OP_TypeCheck`) when no
  trigger/constraint is present, leaving earlier rows mutated when a later row
  fails type checking. Modern SQLite always marks `StrictTypeCheckInstruction`
  as may-abort to preserve statement atomicity consistently.
- **Value subtypes across B-tree-spilled `DISTINCT` / sorted aggregate sorters:**
  8-bit value subtypes (`sqlite3_value_subtype` / `sqlite3_result_subtype`,
  JSON1/JSON5/JSONB, `->`/`->>`, `json_each`/`json_tree`, and materialized
  window frames) match SQLite 3.54.1; subtype propagation across B-tree-spilled
  `DISTINCT` / sorted aggregate buffers remains deferred P1.
- **Optional FTS5 extension flags:**
  `contentless_delete=1` (rejected with a typed error), `version=5`
  (`secure-delete` on-disk format), and `tokendata=1`/`locale=1` remain
  deferred P1. Core FTS5 binary LSM shadow tables, query grammar, tokenizers,
  and bidirectional SQLite 3.54.1 interop are implemented.
- **Same-schema duplicate qualifier collision in `UPDATE ... FROM`:**
  When an `UPDATE ... FROM` target and a `FROM` source share the exact same
  schema and alias while colliding on `_rowid_`/PK on a non-IPK rowid table
  (e.g., `UPDATE main.t SET b = t.v FROM main.s AS t WHERE t.a = t.k`), Pass 1
  reports `ambiguous column name`. Cross-schema qualifiers (`main.t` vs
  `temp.t`) and distinct aliases work cleanly.
- **Optional future performance tuning:**
  SIMD multi-column record comparison, compact single-representation bytecode
  unifying `Instruction` and `FastOp`, and cross-statement retained B-tree
  write cursors.
