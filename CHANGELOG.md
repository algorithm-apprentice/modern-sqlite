# Changelog

All notable changes to Modern SQLite are documented in this file.

## [1.0.0] - 2026-12-06

First complete V1.0 release of Modern SQLite — a ground-up strict standard C++23
reimplementation of SQLite with bidirectional SQLite 3.54.x file-format,
rollback-journal, and WAL compatibility.

### Storage, Transactions & Concurrency
- Full read/write SQLite 3 B-tree storage engine with interior/leaf rebalancing,
  overflow page chains, freelist management, `PRAGMA integrity_check` /
  `quick_check`, and `O(1)` dirty-recency/writeback `PageCache`.
- Rollback journal with nested `SAVEPOINT` / `ROLLBACK TO` / `RELEASE`,
  statement subjournals, hot-journal crash recovery, and fast in-memory
  journaling for `:memory:` databases.
- Full **WAL mode** with frame checksums, `-shm` shared-memory wal-index,
  snapshot read-marks, `PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`
  checkpoints, auto-checkpoint, and bidirectional SQLite 3.54.x WAL interop.
- Native POSIX (Linux/macOS), native Win32, and `:memory:` VFS backends with
  5-state locking, `busy_timeout`, `busy_handler`, and query `interrupt`.

### SQL Compiler, Planner & VM
- Acyclic layered compiler pipeline (`syntax` -> `catalog` -> `binder` ->
  `planner` -> `optimizer` -> `lowering` -> `bytecode` -> `vm`) with static
  bytecode verification (`BytecodeProgram::Build()`) and *Parse, don't validate*
  algebraic types across VM execution and lowering.
- Complete SQL query engine: `INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/
  `USING` joins, `GROUP BY`/`HAVING`, `DISTINCT` (including ordered-index
  streaming `DISTINCT`), `VALUES`, `UNION`/`UNION ALL`/`INTERSECT`/`EXCEPT`,
  `ORDER BY`/`LIMIT`/`OFFSET` + bounded top-N, correlated & uncorrelated
  subqueries, `WITH` & `WITH RECURSIVE` CTEs, and full Window functions.
- Complete DDL/DML: `CREATE`/`DROP` tables, indexes, persistent &
  `TEMP`/`TEMPORARY` views and triggers (`temp.*` shadowing,
  `sqlite_temp_schema`, transactional/savepoint temp rollback), `ALTER TABLE`,
  `CREATE TABLE AS SELECT`, `REINDEX`, `ANALYZE`, `UPSERT`, `RETURNING`,
  `FOREIGN KEY` actions & `DEFERRABLE` constraints, `CHECK`, `UNIQUE`,
  `ON CONFLICT`, `AUTOINCREMENT`, `STRICT` tables, and `VIRTUAL`/`STORED`
  generated columns.
- Built-in extensions: Virtual tables & TVFs (`generate_series`, writable
  `xUpdate`, C API `sqlite3_create_module_v2`) and JSON1/JSON5.

### APIs
- Native C++23 `ReadSession` / `WriteSession` API with explicit ownership and
  typed `Result<T>` / `Status`.
- Pure C11-compatible `sqlite3.h` C API (`modern_sqlite::c_api`), including
  prepared statements, custom functions/aggregates, collations, virtual tables,
  WAL checkpointing, `sqlite3_txn_state`, `sqlite3_expanded_sql`,
  `sqlite3_stmt_isexplain`, `sqlite3_db_config`, `sqlite3_set_last_insert_rowid`,
  `sqlite3_compileoption_used/get`, and `sqlite3_keyword_count/name/check`.

### Performance & Verification
- **Performance:** All 14 core read, index, join, sort/group, and write
  workloads run within **1.30x–1.92x** of native SQLite 3.54.1 (MSVC `/O2`).
- **Official `sqllogictest`:** **621 / 622 files passed** (`210,786 / 210,786`
  statements `100%`, `5,729,089 / 5,729,093` queries, 0 unexpected failures).
- **Differential fuzzing:** 0 divergences against live SQLite 3.54.1 across
  randomized SQL suites.
- **Formal verification:** 19 formal/model/refinement proofs (`31 / 31` tests)
  in `tests/formal/`.
