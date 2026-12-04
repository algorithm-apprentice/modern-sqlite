# ADR-0273: STRICT Tables, UPSERT (ON CONFLICT), and RETURNING

- **Status:** Accepted
- **Date:** 2026-12-04
- **Scope:** `syntax`, `binder`, `bytecode`, `lowering`, `vm`, `session`

## Context

Three core modern SQLite table and DML features remain in Phase 5.1 before
generated columns and DDL/PRAGMA completion: `STRICT` tables (SQLite 3.37+),
`UPSERT` (`INSERT ... ON CONFLICT ... DO NOTHING | DO UPDATE`, SQLite 3.24+ /
chained 3.35+), and `RETURNING` on `INSERT`/`UPDATE`/`DELETE` (SQLite 3.35+).

## Decision

### 1. STRICT Tables

- Allow `STRICT` in `CREATE TABLE` (`RunCreateTable`) and table DML
  (`ResolveMutationTarget` and triggered/FK paths).
- At `CREATE TABLE` time, require every column on a `STRICT` table to specify
  one of SQLite's six strict types (`INT`, `INTEGER`, `REAL`, `TEXT`, `BLOB`,
  `ANY`) via `DetermineColumnAffinity(declared_type, /*strict=*/true)`, and mark
  non-rowid `PRIMARY KEY` columns implicitly `NOT NULL`.
- Add `StrictColumnType` (`kInt`, `kReal`, `kText`, `kBlob`, `kAny`) and
  `StrictTypeCheckInstruction` (8 bytes, preserving `sizeof(Instruction) <= 32`
  on all platforms) to bytecode/VM.
- Lowering emits `StrictTypeCheckInstruction` right after affinity coercion and
  before `NOT NULL`/`CHECK`/`UNIQUE` checks on `STRICT` tables only (zero
  overhead on non-STRICT tables). Mismatches fail with `ErrorCode::kConstraint`
  and `VmFailureAction::kAbort` (matching SQLite's `OP_TypeCheck` /
  `SQLITE_CONSTRAINT_DATATYPE` semantics, which are not suppressed by
  `OR IGNORE`).

### 2. UPSERT (`ON CONFLICT`)

- Extend `InsertStatement` in `syntax/ast.hpp` with optional `AS <alias>` and
  `std::vector<UpsertClause>` supporting chained `ON CONFLICT [(target) [WHERE
  pred]] DO NOTHING | DO UPDATE SET ... [WHERE pred]`.
- Add `const TriggerRowValues* excluded_row = nullptr` to `TriggerBindContext`
  and resolve `excluded.<col>` in `StatementBinder::ResolveTriggerColumn` with
  column affinity and collation (converting integer-valued `REAL` columns to
  real per SQLite `sqlite3UpsertDoUpdate`).
- Route `INSERT` statements containing `ON CONFLICT` clauses through the
  explicit heap-frame `TriggerExecutor` (zero overhead on ordinary inserts):
  - Validate every conflict target against the table's `INTEGER PRIMARY KEY` or
    `UNIQUE`/`PRIMARY KEY` indexes (including partial predicates and column
    collations) at `Prepare()` time.
  - Per row: fire `BEFORE INSERT` triggers, enforce `STRICT`/`NOT NULL`/`CHECK`,
    probe uniqueness conflicts in constraint order, match the first applicable
    `UpsertClause` (target match or catch-all), skip on `DO NOTHING` or false
    `DO UPDATE WHERE`, or push a single-row `TableUpdateFrame` on the
    conflicting rowid with `ON CONFLICT ABORT` so `DO UPDATE` natively enforces
    triggers, `STRICT`, `CHECK`, `UNIQUE`, Foreign Keys, and `RETURNING`.

### 3. RETURNING

- Add `std::vector<ResultColumn> returning` to `InsertStatement`,
  `UpdateStatement`, and `DeleteStatement`. Reject `RETURNING` inside trigger
  bodies (`cannot use RETURNING in a trigger`), qualified `TABLE.*` wildcards,
  aggregates, and window functions.
- Route DML statements containing `RETURNING` through `TriggerExecutor`:
  - At `Prepare()` time, probe `SELECT <returning> FROM main.<table> WHERE 0`
    (or view columns for `INSTEAD OF` views) to populate
    `WriteStatement::result_columns()` immediately before stepping.
  - Evaluate and buffer each returned row into
    `TriggeredExecutionOutcome::returning_rows` after row insertion/update (and
    on `UPSERT DO UPDATE`, `DELETE`, and `INSTEAD OF` view rows) before `AFTER`
    triggers, then commit the statement and yield buffered rows one per
    `WriteStatement::Step()`.
