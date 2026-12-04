# ADR-0271: Views, Triggers, `RAISE()`, and `PRAGMA recursive_triggers`

## Status

Accepted

## Context

Modern SQLite needs full SQLite 3.54.0-compatible persistent views and triggers
to progress toward V1.0 while preserving its strict acyclic layered architecture
(`syntax -> catalog -> binder -> planner -> optimizer -> lowering -> bytecode -> vm -> session`)
and keeping existing non-triggered query and mutation paths free of overhead.

## Decision

1. **Syntax & Parser (`include/modern_sqlite/syntax/ast.hpp`, `src/syntax/`)**:
   - Add immutable AST nodes for `CreateViewStatement`, `CreateTriggerStatement`
     (including `BEFORE`, `AFTER`, `INSTEAD OF`, `INSERT`/`DELETE`/`UPDATE [OF cols]`,
     `FOR EACH ROW`, optional `WHEN`, and parsed `BEGIN ... END` body statements),
     `DropStatement` (`DROP VIEW` / `DROP TRIGGER` with `IF EXISTS`),
     `RaiseExpression` (`RAISE(IGNORE)` and `RAISE(ROLLBACK|ABORT|FAIL, expr)`),
     and `PragmaStatement` (supporting `PRAGMA recursive_triggers`).
   - Validate all spans, expression ownership, and nested query ownership in
     `SyntaxTree::Create` with no catalog mutation.

2. **Catalog & On-Disk Persistence (`include/modern_sqlite/catalog/`, `src/catalog/`)**:
   - Extend `CatalogSnapshot` and `CatalogLoader` to load `type = 'view'` and
     `type = 'trigger'` entries from `sqlite_schema` (`rootpage = 0`), enforcing
     shared table/view namespace uniqueness and a separate trigger namespace.
   - Preserve `sqlite_schema` creation order on triggers so matching triggers fire
     in SQLite's reverse creation order (LIFO).
   - `DROP VIEW` atomically removes both the view row and all `INSTEAD OF`
     triggers targeting that view from `sqlite_schema`.

3. **View Expansion in Binder (`src/binder/`)**:
   - Expand referenced views during `StatementBinder::ResolveTableSourceDefinition`
     by binding the view's `SelectStatement` from its catalog-owned `SyntaxTree`
     into the parent `BoundSelect` as a materialized `BoundSourceKind::kSubquery`,
     guarding against circular view definitions, enforcing explicit column list
     counts, and rejecting parameters inside views.
   - Because views lower to existing derived-table subqueries, all joins,
     aggregates, window functions, CTEs, subqueries, and `INSERT ... SELECT`
     work uniformly with zero changes to planner, optimizer, or lowering.

4. **Triggers & `RAISE()` (`src/binder/`, `src/bytecode/`, `src/vm/`, `src/session/write_session_triggers.cpp`)**:
   - Add `BoundRaiseExpression`, `BytecodeConflictAction::kIgnore`,
     `RaiseInstruction`, and `VmFailureAction::kIgnore`. Reject `RAISE()` outside
     trigger binding contexts.
   - Introduce `TriggerBindContext` in `BindStatement` to bind `OLD.*` / `NEW.*`
     (with column affinity and collation) and propagate outer `ON CONFLICT`
     overrides to default-conflict statements inside triggers.
   - Keep non-triggered mutations on the unchanged fast-path bytecode. When a
     mutation targets a view with `INSTEAD OF` triggers or a table with matching
     `BEFORE`/`AFTER` triggers, `WriteSession` executes rows through
     `write_session_triggers.cpp` inside a single `TransactionStatement`
     savepoint so `ABORT`, `ROLLBACK`, `FAIL`, and `RAISE(IGNORE)` preserve exact
     SQLite 3.54.0 atomicity, `changes()`, `last_insert_rowid()`, LIFO order,
     `UPDATE OF` filtering, `ON CONFLICT REPLACE` cascade rules, and
     `PRAGMA recursive_triggers` (default `OFF`, max depth 1,000).

## Consequences

- Full bidirectional SQLite 3.54.0 interoperability for databases containing
  views and triggers (`PRAGMA integrity_check` passes in both directions).
- Zero performance or allocation regression on non-triggered queries and writes.
- Every translation unit remains modular and strictly within the layered DAG.
