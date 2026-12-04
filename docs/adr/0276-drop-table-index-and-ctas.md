# ADR-0276: `DROP TABLE`, `DROP INDEX` with Freelist Reclamation, and `CREATE TABLE AS SELECT`

## Status

Accepted

## Context

Phase 2.3 requires completing DDL lifecycle support with SQLite 3.54.0 on-disk
and semantic parity:
1. `DROP TABLE [IF EXISTS] [schema.]name` with full B-tree freelist page
   reclamation, dependent trigger/index/statistics/`sqlite_sequence` cleanup,
   and `PRAGMA foreign_keys = ON` enforcement.
2. `DROP INDEX [IF EXISTS] [schema.]name` with B-tree freelist page reclamation,
   `sqlite_stat*` cleanup, and autoindex protection.
3. `CREATE TABLE [IF NOT EXISTS] [schema.]name AS <select-stmt>` (CTAS) with
   SQLite-compatible column naming, affinity inference, schema SQL synthesis,
   bound parameter support, and atomic row population.

## Decision

1. **Storage & Transaction API**:
   - Add `BtreeWriteSession::DropBtree(PageNumber)` and
     `TransactionWriter::DropBtree(PageNumber)` to validate and reclaim an
     arbitrary table or index B-tree root (including all interior, leaf, and
     overflow pages) onto the database freelist without requiring index
     comparison metadata.

2. **Syntax**:
   - Enable `DropObjectKind::kTable` and `DropObjectKind::kIndex` in
     `Parser::ParseDrop()`.
   - Add `std::optional<SelectQueryId> as_query` to `CreateTableStatement` and
     parse `CREATE TABLE [IF NOT EXISTS] name AS <select-stmt>` in
     `Parser::ParseCreateTable()` without trailing table options.

3. **Binder, Planner & Optimizer**:
   - Add `BoundDropObject` (for `DROP TABLE` and `DROP INDEX`) and
     `BoundCreateTableAsSelect` (for CTAS) to `BoundStatement`, passing through
     `LogicalStatementPlan` and `PhysicalStatementPlan` while preserving acyclic
     layering.
   - `DROP TABLE` rejects views (even with `IF EXISTS`) and protected internal
     tables (`sqlite_*` except `sqlite_stat*` and `sqlite_parameters`), collects
     deduplicated non-zero root pages in descending order, and preserves
     `AUTOINCREMENT` cleanup rules.
   - `DROP INDEX` rejects autoindexes (`IndexOrigin != kCreateIndex`, even with
     `IF EXISTS`).
   - CTAS short-circuits `IF NOT EXISTS` on existing tables/views before binding
     the query, still rejects collisions with existing indexes, and binds the
     `SELECT` into a full `BoundSelect` (supporting CTEs, compounds, `VALUES`,
     views, subqueries, aggregates, window functions, and parameters). Column
     names and affinities follow SQLite 3.54.0 rules (`true`/`false` fallback to
     `columnN`, case-insensitive `:N` deduplication, compound affinity merging,
     and `createTableStmt` SQL synthesis).

4. **Session Execution**:
   - Execute `DROP TABLE`, `DROP INDEX`, and CTAS in a dedicated session module
     (`src/session/write_session_drop_ctas.{hpp,cpp}`) inside an atomic
     `TransactionCoordinator::BeginStatement({kWrite})`.
   - When `PRAGMA foreign_keys = ON`, `DROP TABLE` executes a foreign-key-aware
     `DELETE` via `TriggerExecutor` with target-table triggers suppressed and
     child cascade triggers enabled, propagating immediate failures, deferred
     violation counter deltas, and `changes()` (equal to deleted target rows
     when FK delete processing runs, or unchanged otherwise) without mutating
     `last_insert_rowid()`.
   - CTAS compiles its `BoundSelect` through the standard query VM (exposing
     bound parameters while reporting zero result columns), pre-inserts a
     placeholder `sqlite_schema` row, streams rows with column affinity coercion
     into the new table B-tree, updates `sqlite_schema`, and increments the
     schema cookie. Any error rolls back atomically.

## Consequences

- Dropped tables and indexes return all allocated B-tree and overflow pages to
  the SQLite freelist for reuse by subsequent writes and pass bidirectional
  `PRAGMA integrity_check` with pinned SQLite 3.54.0.
- Existing `DROP VIEW`, `DROP TRIGGER`, and regular `CREATE TABLE` paths remain
  unchanged.
