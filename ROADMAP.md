# Modern SQLite V1.0 Roadmap

Goal: deliver a rock-solid, SQLite 3.54.0 format-compatible C++23 embedded
database engine covering everyday production SQL, multi-connection WAL
concurrency, and a usable `sqlite3.h` C API tested against `sqllogictest`.

## Completed Foundation (Nodes 1–43)

- [x] Core infrastructure: bytes, varints/coding, UTF-8 text, typed errors, SQL values, collations, scalar & aggregate function registry, record codec
- [x] Storage & durability: POSIX + native Win32 VFS, page cache, rollback journal + savepoints + hot-journal recovery, read/write pager, full read/write B-tree (balancing, overflow, freelist), transaction coordinator, storage diagnostics
- [x] SQL compiler & VM: lexer, immutable AST, parser, catalog & `sqlite_schema` loader, binder, logical & physical planner (table/rowid/index/covering/automatic-index access, STAT1), typed bytecode + verifier, VM, spillable external sorter & ephemeral B-tree
- [x] Core query & mutation engine: `CREATE TABLE/INDEX`, `ANALYZE`, `INSERT/UPDATE/DELETE` (one-pass scan mutations), `ORDER BY`/`LIMIT`/top-N, `DISTINCT`/`VALUES`/`UNION`/`INTERSECT`/`EXCEPT`, `GROUP BY`/`HAVING`/aggregates, full JOIN family (`INNER`/`LEFT`/`RIGHT`/`FULL`/`CROSS`/`NATURAL`/`USING`), scalar/`EXISTS`/scalar-`IN` subqueries (including correlated)
- [x] Bidirectional SQLite 3.54.0 format interop & `PRAGMA integrity_check` harnesses

## Active Path to V1.0

### Phase 0: Pragmatic Reset
- [x] Archive stalled multi-error-order PR #340 WIP and return to green `main`
- [x] Replace heavy audit-freeze governance with tiered compatibility contract (`AGENTS.md`, `docs/known-divergences.md`)
- [x] Split oversized `implement-advanced-sql` node into focused, evenly-sized DAG nodes

### Phase 1: Compiler Modularization (Pure Refactor)
- [x] Split `src/binder/bound_select.cpp` (~12k lines) into focused translation units under `src/binder/`
- [x] Split `src/lowering/plan_lowering.cpp` (~16k lines) into focused translation units under `src/lowering/`

### Phase 2: Everyday Production SQL (`implement-core-expressions`, `implement-subqueries-cte-views`, `implement-dml-ddl-pragma-constraints`)
- [x] **2.1 Core expressions & built-in functions** (`implement-core-expressions`)
  - [x] `CASE [expr] WHEN ... THEN ... [ELSE ...] END`
  - [x] `CAST(expr AS type_name)`
  - [x] `BETWEEN` / `NOT BETWEEN`
  - [x] `IS NULL` / `IS NOT NULL` (plus `ISNULL` / `NOTNULL` / `NOT NULL`)
  - [x] `LIKE` / `NOT LIKE` / `GLOB` / `NOT GLOB`
  - [x] Core scalar functions: `COALESCE`, `IFNULL`, `NULLIF`, `IIF`, `SUBSTR`/`SUBSTRING`, `TRIM`/`LTRIM`/`RTRIM`, `UPPER`/`LOWER`, `REPLACE`, `INSTR`, `ROUND`, `HEX`, `QUOTE`, `ZEROBLOB`, `UNICODE`, `CHAR`, `OCTET_LENGTH`, `LIKE`, `GLOB`, `TYPEOF`, `LIKELY`/`UNLIKELY`, `PRINTF`/`FORMAT`, and Date/Time (`DATE`, `TIME`, `DATETIME`, `JULIANDAY`, `UNIXEPOCH`, `STRFTIME`, `TIMEDIFF`)
- [x] **2.2 Subqueries, CTEs & Views** (`implement-subqueries-cte-views`)
  - [x] `IN (SELECT ...)` / `NOT IN (SELECT ...)` (uncorrelated cached & correlated, `VALUES`, compounds, DML)
  - [x] `FROM (SELECT ...)` derived tables (materialized)
  - [x] `WITH` non-recursive & `WITH RECURSIVE` CTEs
  - [x] `CREATE VIEW` / `DROP VIEW` with lazy expansion and cycle detection
- [x] **2.3 Practical DML, DDL, PRAGMA & Constraints** (`implement-dml-ddl-pragma-constraints`)
  - [x] Multi-row `INSERT VALUES (...), (...)`, `INSERT INTO ... SELECT ...`, `CREATE TABLE AS SELECT`
  - [x] `DROP TABLE` / `DROP INDEX` with freelist reclamation
  - [x] Basic `ALTER TABLE` (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`)
  - [x] Core `PRAGMA` statements (`table_info`, `table_xinfo`, `index_list`, `index_info`, `index_xinfo`, `foreign_key_list`, `table_list`, `database_list`, `integrity_check`, `quick_check`, `journal_mode`, `wal_checkpoint`, `wal_autocheckpoint`, `synchronous`, `page_size`, `cache_size`, `page_count`, `freelist_count`, `foreign_keys`, `defer_foreign_keys`, `foreign_key_check`, `recursive_triggers`, `user_version`, `schema_version`, `application_id`, `encoding`, `busy_timeout`)
  - [x] Complete `NOT NULL`, `CHECK`, `UNIQUE`, non-rowid `PRIMARY KEY`, `ON CONFLICT` (`ABORT`/`FAIL`/`IGNORE`/`REPLACE`/`ROLLBACK`), `AUTOINCREMENT` (`sqlite_sequence`), non-literal defaults (`CURRENT_TIMESTAMP`, etc.)

### Phase 3: Storage & Concurrency Graduation
- [x] **3.1 Multi-connection rollback locking** (`implement-concurrency-locking`): 5-state locking, busy handler/timeout, cross-connection schema refresh, interrupt
- [x] **3.2 WAL mode** (`implement-wal`): WAL frames/checksums, `-shm` wal-index, read-marks/snapshots, checkpoints, crash recovery, bidirectional SQLite WAL interop

### Phase 4: Ecosystem Integration & Battle Testing
- [x] **4.1 SQLite3 C API compatibility layer** (`implement-c-api-compatibility`): `sqlite3_open_v2`, `prepare_v2`/`v3`, `bind_*`, `step`, `column_*`, `reset`, `finalize`, `exec`, `get_table`, `changes`/`changes64`, `last_insert_rowid`/`set_last_insert_rowid`, `txn_state`, `expanded_sql`, `stmt_isexplain`, `db_config`, `compileoption_*`, `keyword_*`, `busy_timeout`/`busy_handler`, `wal_checkpoint_v2`, `create_function_v2`, `create_collation_v2`, `create_module_v2`, `:memory:` databases
- [x] **4.2 `sqllogictest` integration**: C++23 `sqllogictest` runner over the C API (`modern_sqlite_sqllogictest_runner`), RFC 1321 MD5 hashing, SQLite 3.54.1 differential oracle tool (`tools/sqllogictest_oracle.py`), 11 committed oracle-verified suites, and full 622-file official SQLite `sqllogictest` runner (`tools/run_official_sqllogictest.py`)

### Phase 5: Remaining Advanced SQL, Performance & V1.0 Hardening
- [x] **5.1 Advanced SQL completion** (`implement-triggers-fk-windows`): `FOREIGN KEY` constraints & actions (`REFERENCES`, `ON DELETE`/`ON UPDATE` `NO ACTION`/`RESTRICT`/`SET NULL`/`SET DEFAULT`/`CASCADE`, `DEFERRABLE`, `PRAGMA foreign_keys` / `defer_foreign_keys` / `foreign_key_check`), `CREATE/DROP [TEMP|TEMPORARY] TABLE/INDEX/VIEW/TRIGGER` (`BEFORE`/`AFTER`/`INSTEAD OF`, `OLD`/`NEW`, `RAISE`, `PRAGMA recursive_triggers`, `temp.*` shadowing, `sqlite_temp_schema`, transactional/savepoint temp rollback), `ATTACH`/`DETACH DATABASE` (file-backed & `:memory:`, cross-DB joins/DML/DDL/CTAS/ALTER/PRAGMAs, multi-DB transactions & savepoints, ADR-0281), Window functions (`OVER`, `WINDOW`, `PARTITION BY`/`ORDER BY`, `ROWS`/`RANGE`/`GROUPS`, `EXCLUDE`, `FILTER`, all 11 built-in window functions + all aggregate window functions), `UPSERT` (`ON CONFLICT ... DO NOTHING/DO UPDATE`, chained clauses, `excluded.*`), `RETURNING` (`INSERT`/`UPDATE`/`DELETE`/`UPSERT`/views), `STRICT` tables, generated columns (`VIRTUAL` / `STORED`), `printf`/`format`, and full Date/Time functions (`date`/`time`/`datetime`/`julianday`/`unixepoch`/`strftime`/`timediff`)
- [x] **5.2 Optional extensions** (`implement-extensions`): virtual table contract & table-valued functions (`generate_series`, writable `xUpdate`, C API `sqlite3_create_module_v2`, ADR-0279) and JSON1/JSON5 extension (`->`/`->>`, 18 scalar + 2 aggregate/window functions, `json_each`/`json_tree` TVFs, ADR-0280)
- [x] **5.3 Performance sprint & V1.0 release hardening** (`harden-engine`): first-principles storage, WAL, B-tree, planner, VM, and C-API optimizations across Perf-PRs 1–8 (O(1) `PageCache` direct-array lookup & dirty-recency tracking, branchless Khuong-Morin & interpolation B-tree searches, per-page 15-pivot Eytzinger INT64 and prefix-aware TEXT hints, zero-pin table/index point lookups and composite index range aggregates, integer & TEXT BINARY hash `GROUP BY`, hash join & window fast kernels, prefix-accelerated `LIKE`, zero-alloc WAL/disk I/O and direct `ReadFile`/`pread` cold-disk paths, move-created `BytecodeProgram` + 64-entry read-plan cache + lazy pooled `sqlite3_stmt` metadata, and zero-alloc `sqlite3_bind_text`/`sqlite3_column_text` — outperforming native SQLite 3.54.1 at **`0.65x` geomean (14/14 wins) on MSVC** / **`0.64x` on GCC** across the 14 core `:memory:` benchmarks and **`0.64x` (17/17 wins) on GCC** / **`0.65x` (16/17 wins) on MSVC** across the 17 real-world workloads) plus Parse-don't-validate architecture convergence and comprehensive correctness verification (official 622-file `sqllogictest` corpus: **621/622 passed**, `210,786/210,786` statements `100%`, `5,729,089/5,729,093` queries, `0` unexpected failures; SQLite 3.54.1 differential fuzzing: `0` divergences; and **19 formal/property/model/refinement proofs** in `tests/formal/`, 31/31 passing)
