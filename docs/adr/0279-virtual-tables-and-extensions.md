# ADR-0279: Virtual Table Contract, Table-Valued Functions, and Built-In Extensions

- **Status:** Accepted
- **Date:** 2026-12-05
- **Supersedes:** None
- **Related:** ADR-0278 (SQLite3 C API Layer, In-Memory Databases, and Custom Extensions)

## Context

Phase 5.2 (`implement-extensions`) requires an explicit virtual table and
table-valued function (TVF) extension contract that:

1. Preserves Modern SQLite's strict acyclic dependency layers (`docs/architecture.md`)
   without leaking upper-layer session/API types into `catalog`, `binder`,
   `planner`, `optimizer`, `lowering`, `bytecode`, or `vm`.
2. Supports both persistent virtual tables (`CREATE VIRTUAL TABLE name USING mod(args)`
   stored in `sqlite_schema` with `type = 'table'` and `rootpage = 0`) and
   eponymous table-valued functions (`FROM generate_series(1, 10)`).
3. Integrates natively with the query planner (`BestIndex` constraint pushdown,
   `ORDER BY` consumption, correlated join ordering for TVFs), verified bytecode
   (`CursorStorageKind::kVirtualTable` + `FilterVirtualCursorInstruction`), and
   VM execution (`RuntimeCursor` holding `std::unique_ptr<VirtualTableCursor>`).
4. Supports writable virtual tables (`INSERT`, `UPDATE`, `DELETE`) with
   transactional lifecycle callbacks (`Begin`, `Sync`, `Commit`, `Rollback`)
   and `DROP TABLE` (`Destroy`).
5. Bridges cleanly to the C compatibility API (`sqlite3_create_module_v2`,
   `sqlite3_declare_vtab`, `sqlite3_index_info`, `sqlite3_vtab_on_conflict`).

## Decision

1. **Runtime Contract (`include/modern_sqlite/runtime/virtual_table.hpp`):**
   Define pure C++23 abstract interfaces `VirtualTableModule`, `VirtualTable`,
   `VirtualTableCursor`, `VirtualTableIndexInfo`, `VirtualTableSchema`,
   `VirtualTableUpdateRequest`, and `VirtualTableRegistry` in the `runtime`
   layer (depending only on `base/result.hpp` and `runtime/sql_value.hpp`).
   `CoreVirtualTableRegistry()` registers built-in eponymous modules starting
   with `generate_series(start [, stop [, step]])`.

2. **Syntax & Catalog:**
   - Parse `CREATE VIRTUAL TABLE [IF NOT EXISTS] name USING module [(args...)]`
     into `CreateVirtualTableStatement`.
   - Parse table-valued function syntax `name(expr, ...)` in `FROM` clauses on
     `TableSource` (`is_table_function`, `function_arguments`).
   - Store `CatalogVirtualTable` entries in `CatalogSnapshot` (`type = 'table'`,
     `rootpage = 0`) without requiring module registration during raw schema load.

3. **Compiler & VM Execution:**
   - `SessionRegistrationSnapshot` owns an immutable
     `std::shared_ptr<const VirtualTableRegistry>` combining core modules,
     session-registered modules, and connected virtual table instances.
   - `BindEnvironment`, `BuildPhysicalPlan`, and `VmEnvironment` receive a
     non-owning `const VirtualTableRegistry*` (forward-declared in lower public
     headers so existing header-layering contracts remain intact).
   - `BoundSourceKind::kVirtualTable` supports `HIDDEN` columns (omitted from
     `SELECT *`, explicitly referenceable by name, bound positionally by TVF
     arguments) and correlated outer-table TVF argument dependencies.
   - `PhysicalTableScanNode` attaches `PhysicalVirtualTablePlan` (and
     `VirtualTableCandidatePlan` in `WhereLoopBuilder`) capturing `BestIndex`
     output (`idx_num`, `idx_str`, ordered `xFilter` argument expressions,
     `order_by_consumed`, `estimated_cost`, `estimated_rows`, and omitted
     predicate positions via `selected_terms`).
   - Bytecode adds `CursorStorageKind::kVirtualTable` and
     `FilterVirtualCursorInstruction` (<= 32 bytes), verified by
     `program_dataflow.cpp` with `Open -> Positioned` cursor state transitions.

4. **Session DDL, Mutations, and C API Bridge:**
   - `src/session/write_session_vtab.{hpp,cpp}` handles `CREATE VIRTUAL TABLE`
     (`Create` + `sqlite_schema` insertion), lazy `Connect` on reopened
     databases, `DROP TABLE` (`Destroy`), `PRAGMA table_info`/`table_xinfo`/
     `table_list`, transactional virtual table hooks (`Begin`/`Sync`/`Commit`/
     `Rollback`), and `INSERT`/`UPDATE`/`DELETE` via `Update`.
   - `src/api/sqlite3_c_api_vtab.cpp` bridges C `sqlite3_module` callbacks and
     `sqlite3_declare_vtab` onto `WriteSession::RegisterModule`.

## Consequences

- JSON1 table-valued functions (`json_each`, `json_tree`) and future extensions
  (FTS, CSV, R-Tree) plug directly into `VirtualTableModule` with zero changes
  to the parser, catalog, planner, bytecode verifier, or VM.
- Virtual tables participate in joins, `LEFT JOIN` null-row synthesis, CTEs,
  views, subqueries, `GROUP BY`, window functions, and `EXPLAIN QUERY PLAN`.
