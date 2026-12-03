# ADR-0270: Table Constraints, ON CONFLICT Resolution, Multi-Row INSERT / INSERT...SELECT, AUTOINCREMENT, and Non-Literal Defaults

- Status: Accepted
- Date: 2026-12-04

## Context

Modern SQLite's catalog model and catalog loader already represent table constraints (`NOT NULL`, `CHECK`, `UNIQUE`, non-rowid `PRIMARY KEY` automatic indexes, `AUTOINCREMENT`, `COLLATE`, named constraints, and non-literal `DEFAULT` expressions) with SQLite 3.54.0 on-disk compatibility. However, the writable DDL/DML compiler and execution pipeline currently restrict `CREATE TABLE` to `INTEGER PRIMARY KEY` + `NOT NULL` + constant literal defaults, restrict `INSERT` to single-row `VALUES` / `DEFAULT VALUES`, and support only `ABORT` conflict resolution.

Complete constraint enforcement, all five `ON CONFLICT` resolution algorithms (`ABORT`, `ROLLBACK`, `FAIL`, `IGNORE`, `REPLACE`), automatic index creation, `AUTOINCREMENT` (`sqlite_sequence`), non-literal defaults (`CURRENT_DATE`, `CURRENT_TIME`, `CURRENT_TIMESTAMP`, parenthesized constant expressions), and multi-row `INSERT VALUES` / `INSERT ... SELECT` are both core V1.0 production SQL requirements and the direct architectural foundation for Views, Triggers (`RAISE`), Foreign Keys, `UPSERT`, and `RETURNING`.

## Decision

1. **Syntax & Parser (`syntax`)**:
   - Extend `InsertStatement` and `UpdateStatement` with statement-level `ConflictAction` (`INSERT OR <action>`, `REPLACE INTO`, `UPDATE OR <action>`).
   - Add `InsertSelectSource { SourceSpan span; SelectQueryId query; }` to `InsertSource`. Single-row `VALUES (...)` without compound/`ORDER BY`/`LIMIT` retains `InsertValuesSource`; multi-row `VALUES (...), (...)`, compound `VALUES`, and `INSERT INTO ... SELECT ...` parse as a nested `SelectStatement` in `SyntaxTree::select_queries()`.
2. **Transaction Coordinator & VM Failure Action (`transaction`, `bytecode`, `vm`, `session`)**:
   - Add `BytecodeConflictAction` (`kAbort`, `kRollback`, `kFail`, `kIgnore`, `kReplace`) and `HaltConstraintInstruction` to verified bytecode.
   - Expose `VmFailureAction` (`kAbort`, `kRollback`, `kFail`) on `Vm` when a constraint error halts execution:
     - `kAbort`: rolls back the active statement savepoint inside an explicit transaction (or the implicit transaction in autocommit) and leaves `changes()` at `0`.
     - `kRollback`: overrides rollback mode to `StatementRollbackMode::kTransaction` via `TransactionStatement::Rollback(cause, mode_override)`, rolling back the entire transaction and returning to autocommit.
     - `kFail`: completes (`Succeed()`) the active statement transaction so prior rows persist (committed in autocommit, savepoint released in explicit transactions), publishes partial `changes()`, and returns `ErrorCode::kConstraint`.
3. **DDL Autoindexes & `sqlite_sequence` (`binder`, `lowering`, `vm`)**:
   - `BoundCreateTable` accepts named constraints, `COLLATE`, `NOT NULL` / `NULL` with conflict clauses, single/composite non-rowid `PRIMARY KEY`, column/table `UNIQUE`, `CHECK`, `AUTOINCREMENT`, and non-literal `DEFAULT` expressions.
   - Deduplicates equivalent automatic indexes identically to `CatalogLoader` and emits `CreateIndexRootInstruction` + blank-SQL (`NULL`) `sqlite_schema` entries (`sqlite_autoindex_<table>_<ordinal>`).
   - When `AUTOINCREMENT` is declared and `sqlite_sequence` does not yet exist, `CREATE TABLE` creates the `sqlite_sequence` table B-tree and `sqlite_schema` row (`CREATE TABLE sqlite_sequence(name,seq)`).
4. **Row Constraint Evaluation & `ON CONFLICT REPLACE` (`binder`, `lowering`, `vm`)**:
   - Enforces SQLite 3.54.0's exact constraint evaluation order per row:
     1. `NOT NULL` (2-pass loop supporting `ON CONFLICT REPLACE` default substitution and `ABORT` fallback when no default or NULL default exists; unchanged columns skipped on `UPDATE`).
     2. Column type affinity application.
     3. `CHECK` constraints (bound against the target table's candidate new-row registers through `StatementBinder` and emitted with `JumpCondition::kIfTrueOrNull`; `REPLACE` maps to `ABORT`; `UPDATE` skips checks referencing no updated column).
     4. Non-`REPLACE` uniqueness checks (`ABORT`/`FAIL`/`ROLLBACK`/`IGNORE`) on rowid and unique indexes before any conflict deletion occurs.
     5. `REPLACE` uniqueness checks on unique indexes and rowid, deleting each conflicting row from both the table B-tree and all table indexes via `DeleteConflictingRowInstruction` without incrementing `changes()`.
   - Multi-row `INSERT` / `INSERT ... SELECT` binds the source query as a `kMaterialized` nested query on `BoundInsert::query_owner()`, preventing read-while-write feedback loops (`INSERT INTO t SELECT * FROM t`).
   - `AUTOINCREMENT` loads/updates/stores `sqlite_sequence` via typed bytecode instructions (`LoadAutoIncrementInstruction`, `ResolveInsertRowIdInstruction` with optional `autoinc_max`, `UpdateAutoIncrementMaxInstruction`, `StoreAutoIncrementInstruction`), returning `ErrorCode::kFull` at `INT64_MAX`.
   - `CURRENT_DATE`, `CURRENT_TIME`, and `CURRENT_TIMESTAMP` bind to `BoundCurrentTimeExpression` and lower to `CurrentTimeInstruction` (UTC formatting).

## Consequences

- Preserves strict acyclic layering (`syntax` -> `catalog` -> `binder` -> `planner` -> `optimizer` -> `lowering` -> `bytecode` -> `vm` -> `session`).
- Maintains 100% SQLite 3.54.0 on-disk compatibility for `sqlite_autoindex_*`, `sqlite_sequence`, and `sqlite_schema` (`PRAGMA integrity_check` passes in pinned SQLite).
- Preserves existing single-row unindexed `INSERT` / exact-rowid `UPDATE` statement-journal fast paths.
- Directly provides the `VmFailureAction` rollback/fail/abort mechanism needed by trigger `RAISE(...)` and foreign key enforcement.
