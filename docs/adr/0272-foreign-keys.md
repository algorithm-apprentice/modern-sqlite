# ADR-0272: SQLite Foreign Key Constraints, Referential Actions, and Deferred Enforcement

- **Status:** Accepted
- **Date:** 2026-12-04
- **Scope:** `syntax`, `catalog`, `binder`, `session`

## Context

SQLite supports table-level (`FOREIGN KEY (...) REFERENCES ...`) and column-level
(`REFERENCES ...`) foreign key constraints with referential actions
(`NO ACTION`, `RESTRICT`, `SET NULL`, `SET DEFAULT`, `CASCADE`), deferrability
(`DEFERRABLE INITIALLY DEFERRED`, `DEFERRABLE INITIALLY IMMEDIATE`,
`NOT DEFERRABLE`), and connection pragmas (`PRAGMA foreign_keys`,
`PRAGMA defer_foreign_keys`, `PRAGMA foreign_key_check[(table)]`). Enforcement
is disabled by default (`PRAGMA foreign_keys = OFF`), and toggling
`foreign_keys` inside an open transaction is a no-op.

## Decision

### 1. Syntax & AST

- Add `ForeignKeyAction` (`kNoAction`, `kRestrict`, `kSetNull`, `kSetDefault`,
  `kCascade`), `ForeignKeyDeferrable` (`kNone`, `kDeferrableInitiallyImmediate`,
  `kDeferrableInitiallyDeferred`), and `ForeignKeyClause` to `syntax/ast.hpp`.
- Add `ForeignKeyColumnConstraint` to `ColumnConstraintPayload` and
  `ForeignKeyTableConstraint` to `TableConstraintPayload`, supporting `MATCH`,
  `ON DELETE`, `ON UPDATE`, `ON INSERT` (parsed as no-op per SQLite), and
  `[NOT] DEFERRABLE [INITIALLY DEFERRED | INITIALLY IMMEDIATE]` (including
  standalone column-level deferrability modifying the preceding `REFERENCES`).

### 2. Catalog & Validation Split

- Store `std::vector<CatalogForeignKey>` on `CatalogTable` with SQLite's exact
  `fkid` numbering (reverse declaration order, matching `PRAGMA foreign_key_check`).
- Enforce SQLite's validation split:
  - At `CREATE TABLE` time: verify child columns exist and explicit parent column
    count matches child column count. Parent tables and parent columns need not
    exist yet (allowing forward, circular, and self-references).
  - At DML / `PRAGMA foreign_key_check` time: locate the parent table and a
    matching parent key (`INTEGER PRIMARY KEY` or non-partial `UNIQUE`/`PRIMARY KEY`
    index using default column collations, no expression terms). Missing parent
    table or unsuitable parent key raises `no such table` or
    `foreign key mismatch - "<child>" referencing "<parent>"`.

### 3. Execution & Zero Overhead on Non-FK Paths

- When `PRAGMA foreign_keys = OFF`, or when a mutated table neither owns any
  foreign key nor is referenced by any table's foreign key, statements continue
  on the existing bytecode fast path with zero overhead.
- When `PRAGMA foreign_keys = ON` and the mutated table participates in any FK
  (as child or parent), `MaybePrepareTriggeredMutation` routes the statement
  through the explicit heap-frame `TriggerExecutor` (ADR-0271), keeping C++
  stack usage O(1) under deep `CASCADE` / `SET NULL` / `SET DEFAULT` chains.
- Enforce SQLite's exact immediate/deferred counter model:
  - Before removing/updating an `OLD` row: decrement violations resolved on child
    FKs; increment violations introduced for existing child rows referencing the
    `OLD` parent key (excluding `OLD` itself on self-referencing FKs).
  - After inserting/updating a `NEW` row: increment violations for missing parent
    on child FKs; decrement violations resolved for existing child rows matching
    the `NEW` parent key (excluding `NEW` itself on self-referencing FKs).
  - Child keys containing any `NULL` are exempt (`MATCH SIMPLE`). Lookups apply
    parent column affinity and parent column collation.
  - Execute `ON DELETE` / `ON UPDATE` actions immediately after mutating the
    parent row and before user `AFTER` triggers (`RESTRICT` aborts unless
    `defer_foreign_keys` is ON; `CASCADE`/`SET NULL`/`SET DEFAULT` run with
    `ON CONFLICT ABORT` and fire child triggers and recursive FK actions).
  - `ON CONFLICT REPLACE` runs FK checks and `ON DELETE` actions on replaced rows
    whenever `foreign_keys = ON`, independent of `PRAGMA recursive_triggers`.
  - Check immediate violations at top-level statement completion (`ABORT` on
    non-zero); track deferred violations (and immediate violations when
    `PRAGMA defer_foreign_keys = ON`) in `WriteSession::State` with savepoint
    snapshots so `ROLLBACK TO` restores counters and `COMMIT` / outer `RELEASE`
    enforces zero violations while leaving the transaction open on failure.
  - `COMMIT` and `ROLLBACK` reset `defer_foreign_keys = false`. Changing
    `PRAGMA foreign_keys` or `PRAGMA defer_foreign_keys` expires prepared
    statements via `expired_catalog_generation`.
  - `PRAGMA foreign_key_check[(table)]` scans child tables and emits 4 columns
    (`table`, `rowid`, `parent`, `fkid`) regardless of `PRAGMA foreign_keys`.
