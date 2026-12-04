# ADR-0275: ALTER TABLE (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`)

## Status

Accepted

## Context

Phase 2.3 of `ROADMAP.md` requires SQLite 3.54.0-compatible `ALTER TABLE` schema
evolution (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, and `DROP COLUMN`) with
full transaction atomicity, rollback/WAL durability, and bidirectional on-disk
interoperability (`PRAGMA integrity_check` clean in pinned SQLite 3.54.0).

## Decision

1. **Syntax (`syntax`)**:
   - Add `AlterTableStatement` with `AlterTableAction` (`AlterTableRenameTable`,
     `AlterTableRenameColumn`, `AlterTableAddColumn`, `AlterTableDropColumn`)
     matching SQLite 3.54.0's exact grammar (including optional `COLUMN`
     keyword).
   - Split DDL statement parsing into `src/syntax/parser_ddl.cpp` to keep
     `src/syntax/parser_statements.cpp` under the 2,500-line translation unit
     limit.
2. **Binding & Planning (`binder`, `planner`, `optimizer`)**:
   - Add `BoundAlterTable` to `BoundStatement`, `LogicalStatementPlan`, and
     `PhysicalStatementPlan` (following the `BoundPragma` / transaction DDL
     pattern, preserving strict acyclic layering).
   - Validate schema ownership (`main`), table existence (rejecting views and
     `sqlite_*` tables), reserved names, rowid-alias restrictions, `STRICT`
     column datatypes, `PRIMARY KEY`/`UNIQUE` restrictions, and `ADD COLUMN`
     empty-table rules matching SQLite 3.54.0 (`sqlite3ErrorIfNotEmpty`).
3. **AST-Driven Schema Rewriting & Atomic Execution (`session`)**:
   - Implement `src/session/write_session_alter.cpp` executing every `ALTER
     TABLE` inside a single write statement transaction
     (`TransactionCoordinator::BeginStatement({kWrite})`), updating
     `sqlite_schema`, `sqlite_sequence`, `sqlite_stat1`, and incrementing the
     schema cookie atomically.
   - Perform all `RENAME TO` and `RENAME COLUMN` SQL rewrites by parsing stored
     `sqlite_schema.sql` with the real SQL parser and splicing exact
     `SourceSpan` replacements (preserving comments, literals, whitespace, and
     quoting).
   - For `ADD COLUMN`, splice `, <col_def>` at `columns.back().span.end()`
     (immediately before any table constraints or closing `)`), verify existing
     rows on non-empty tables when `CHECK`, `STRICT`, or generated `NOT NULL`
     applies, and leave existing records unmodified (SQLite short-record
     default semantics).
   - For `DROP COLUMN`, remove the column span and adjacent comma, validate the
     reloaded schema, and rewrite on-disk records only for non-`VIRTUAL`
     columns (omitting the dropped `storage_index` field).
   - After `RENAME TO`, `RENAME COLUMN`, and `DROP COLUMN`, reload the catalog
     snapshot and re-bind all views and triggers (`enable_double_quoted_strings
     = false`) to enforce SQLite's `legacy_alter_table=OFF` consistency
     contract, rolling back atomically on any failure.

## Consequences

- `ALTER TABLE` produces byte-accurate SQLite 3.54.0 `sqlite_schema` entries
  and on-disk table records while preserving atomic rollback, savepoints,
  triggers, views, foreign keys, `STRICT`, and generated columns.
- Zero runtime overhead is added to non-DDL queries or mutations.
