# ADR-0281: Temporary Tables and Attached Databases

- **Status:** Accepted
- **Date:** 2026-12-07

## Context

Modern SQLite previously supported `main` schema tables/indexes plus session-local
`TEMP`/`TEMPORARY` views and triggers, while deferring `CREATE TEMP TABLE`,
`CREATE TEMPORARY TABLE`, `ATTACH DATABASE`, and `DETACH DATABASE`. Completing
multi-database execution is required for V1.0 SQLite ecosystem parity while
preserving Modern SQLite's strict acyclic layered architecture and zero-overhead
single-database (`main`) fast paths.

## Decision

1. **Compact database identity across compiler, bytecode, and VM:**
   - Every table, index, cursor descriptor, and DDL instruction carries a
     `std::uint16_t database_index`: `kMainDatabaseIndex = 0` (`main`),
     `kTempDatabaseIndex = 1` (`temp`), and `>= 2` for attached databases
     (up to 62 attached databases, matching SQLite's default limit).
   - `CatalogSnapshot` stores `CatalogAttachedSchema` metadata and provides
     both SQLite-ordered unqualified lookup (`temp` -> `main` -> attached in
     attach order) and explicit schema-scoped lookup (`FindTable(name, db_idx)`,
     `FindIndex(name, db_idx)`).
   - `CatalogLoader` loads `sqlite_schema` from `main`, the optional lazy
     `temp` database, and all attached databases into a single immutable
     `CatalogSnapshot`.

2. **Zero-overhead `main` fast paths:**
   - `BytecodeProgram::uses_extra_databases()` detects whether any cursor
     descriptor targets `database_index != 0`.
   - `Vm::Impl::AnalyzeFastKernels()`, `Vm::Impl::TryAttachExecutionContextFast()`,
     and `WriteStatement::Impl::RefreshFastStepEligible()` bypass multi-database
     dispatch completely for `main`-only programs, keeping all single-database
     benchmarks untouched.
   - For multi-database programs, `VmExecutionContext::WithExtraDatabases(...)`
     supplies borrowed `(database_index, BtreeDatabase*, Pager*, TransactionWriter*)`
     views resolved through `DatabaseFor`/`PagerFor`/`WriterFor`.

3. **Session-scoped `AttachedDatabaseManager` (`src/session/write_session_attached.*`):**
   - `temp` is instantiated lazily on the first `CREATE TEMP TABLE` /
     `CREATE TEMP TABLE ... AS SELECT` as an exclusive in-memory `BtreeDatabase`
     and `TransactionCoordinator`, synchronized with any active explicit
     transaction and savepoint stack.
   - `ATTACH [DATABASE] <expr> AS <schema>` evaluates string literals,
     expressions, or bound parameters (treating `NULL`/empty/`':memory:'` as
     in-memory), opens writable (falling back to read-only) file-backed or
     in-memory slots, rejects duplicate/reserved aliases (`main`/`temp`) and
     in-transaction calls, and validates the attached file's schema immediately.
   - `DETACH [DATABASE] <schema>` rejects `main`/`temp`, unknown aliases,
     active transactions, and active statements (`ErrorCode::kLocked`).
   - Explicit `BEGIN`/`COMMIT`/`ROLLBACK` and `SAVEPOINT`/`RELEASE`/`ROLLBACK TO`
     coordinate across `main`, `temp`, and all attached databases, invalidating
     the catalog snapshot on rollback so transactional temp/attached DDL reverts
     cleanly.

4. **Schema introspection and PRAGMAs:**
   - `SELECT * FROM sqlite_temp_schema` / `temp.sqlite_schema` and
     `<aux>.sqlite_schema` materialize tables, indexes, and temp views/triggers.
   - `PRAGMA database_list`, `PRAGMA [schema.]table_list`,
     `PRAGMA [schema.]table_info`/`table_xinfo`, `PRAGMA [schema.]index_list`/
     `index_info`/`index_xinfo`, `PRAGMA [schema.]foreign_key_list`, and
     `PRAGMA [schema.]integrity_check`/`quick_check` dispatch to the resolved
     database.

## Consequences

- Full `CREATE TEMP TABLE`, `ATTACH DATABASE`, and `DETACH DATABASE` workflows
  (including cross-DB `JOIN`, `INSERT ... SELECT`, `CTAS`, `ALTER TABLE`,
  `DROP`, indexes, transactional DDL/DML, and read-only `main` with writable
  `temp`/attached memory databases) work through both the C++23 `WriteSession`
  API and the `sqlite3.h` C API.
- All persistent-format, parser, planner, and VM layer boundaries remain intact,
  with zero added overhead on `main`-only workloads.
