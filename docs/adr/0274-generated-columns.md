# ADR-0274: Generated Columns (`VIRTUAL` and `STORED`)

## Context

Phase 5.1 of `ROADMAP.md` requires SQLite 3.54.0-compatible generated columns (`[GENERATED ALWAYS] AS (expr) [VIRTUAL | STORED]`) across DDL, catalog loading, read queries, DML writes, constraints, indexes, triggers, `UPSERT`, `RETURNING`, `STRICT` tables, and bidirectional on-disk interoperability (`PRAGMA integrity_check` in pinned SQLite 3.54.0).

## Decisions

1. **On-disk record compatibility (`storage_index`)**
   - `STORED` generated columns are persisted in the table B-tree record alongside ordinary columns in declaration order.
   - `VIRTUAL` generated columns are omitted from the on-disk B-tree record.
   - `CatalogColumn` tracks `GeneratedColumnKind` (`kNone`, `kVirtual`, `kStored`), `generated_expression`, and a dense `std::optional<std::uint32_t> storage_index` (`std::nullopt` for `kVirtual`, `0..stored_column_count-1` for ordinary and `kStored` columns). `CatalogTable::stored_column_count` defines the on-disk record field count.
   - `WriteColumnDescriptor::is_virtual` skips virtual columns inside `BuildTableRecordInstruction`, while `CursorFieldSourceKind::kNull` and `CatalogFieldSource` keep logical column numbering aligned with `storage_index` on reads.

2. **Syntax & `CREATE TABLE` validation**
   - `ParseColumnConstraint` parses `[CONSTRAINT name] [GENERATED ALWAYS] AS (expr) [VIRTUAL | STORED]` (default `VIRTUAL`), with `ParseTypeName(stop_at_generated=true)` preserving legacy `INTEGER GENERATED ALWAYS PRIMARY KEY` type names while cleanly separating `GENERATED ALWAYS AS`.
   - `RunCreateTable` enforces SQLite rules: at least one non-generated column, no `DEFAULT` on generated columns, no generated columns in `PRIMARY KEY`, strict datatype enforcement on `STRICT` tables, and expression validation prohibiting subqueries, parameters, qualified `.` names, implicit `rowid`/`_rowid_`/`oid`, aggregates, window functions, `RAISE()`, and non-deterministic functions (`!fn->is_deterministic()` or `CURRENT_DATE`/`CURRENT_TIME`/`CURRENT_TIMESTAMP`).

3. **Read-side evaluation (`SELECT`, joins, views, subqueries, `WHERE`/`SET` RHS)**
   - `STORED` columns are read directly from `storage_index` in the table B-tree record (and participate natively in indexes and covering scans).
   - `VIRTUAL` columns are expanded in `StatementBinder::BindColumn` into their bound expression referencing the table source's columns, wrapped in `BoundAffinityExpression` (exact SQLite affinity coercion + `STRICT` type checking via `ApplyAffinityInstruction`, `RealAffinityInstruction`, and `StrictTypeCheckInstruction`), guarded against outer-join NULL extension via `CASE WHEN rowid IS NULL THEN NULL ELSE ... END`, and cycle-checked (`"generated column loop"`).
   - Optimizer skips indexes whose key terms reference `VIRTUAL` columns for index-scan matching while preserving full index maintenance on writes.

4. **Write-side computation (`INSERT`, `UPDATE`, `DELETE`, triggers, FKs, `UPSERT`, `RETURNING`)**
   - `INSERT` omits generated columns from implicit column lists and rejects explicit assignment to generated columns (`"cannot INSERT into generated column"`). `UPDATE` and `UPSERT DO UPDATE SET` reject assigning generated columns (`"cannot UPDATE generated column"`).
   - `BoundMutationTarget::generated_columns` topologically orders all generated columns (detecting dependency cycles). Lowering executes two-pass `NOT NULL` checks (ordinary columns + `ON CONFLICT REPLACE` defaults first, then affinity + generated column computation in topological order + `STRICT` checks, then `NOT NULL` checks on generated columns where `REPLACE` degrades to `ABORT`, followed by `CHECK`, `UNIQUE`, record packing, and index maintenance).
   - `UPDATE` propagates dirty column flags transitively from modified ordinary columns to dependent generated columns for index maintenance, foreign key checks, and `UPDATE OF` triggers.
   - `SnapshotMutationRow` populates virtual columns into `source_snapshot_registers_` so `DELETE` and `UPDATE` accurately delete old entries from indexes on `VIRTUAL` columns.
   - The session trigger/FK/UPSERT/RETURNING executor evaluates generated columns in topological order for `NEW.*`, `OLD.*`, `excluded.*`, `CHECK`, `STRICT`, and `RETURNING`, while passing only non-generated columns to single-row fast-path `INSERT`/`UPDATE`.

## Consequences

- Zero overhead on tables without generated columns (`storage_index == col_idx`, `generated_columns.empty()`).
- Full SQLite 3.54.0 on-disk B-tree record and index compatibility in both directions.
