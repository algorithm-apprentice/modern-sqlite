# Architecture Decision Records

Concise design records for Modern SQLite's major subsystems, persistent
formats, public contracts, and verification harnesses.

Start with [docs/codebase-map.md](../codebase-map.md) for the current
14-layer layout and [AGENTS.md](../../AGENTS.md) for engineering rules.
Per `AGENTS.md`, ADRs are written only for major subsystems, persistent
format changes, or public contract changes—not for bugfixes, refactors, or
CI adjustments. Superseded pre-V1.0 PR-level records remain in git history.

## Core Principles, Foundation & Build

- [ADR-0001: Ground-Up C++23 Reimplementation](0001-ground-up-cpp23-reimplementation.md)
- [ADR-0002: SQLite Compatibility Contract](0002-sqlite-compatibility-contract.md)
- [ADR-0003: Layered Dependency Architecture](0003-layered-dependency-architecture.md)
- [ADR-0004: Errors, Ownership, and Runtime Boundaries](0004-errors-ownership-and-runtime.md)
- [ADR-0005: Test-Driven Development](0005-test-driven-development.md)
- [ADR-0007: Rollback Journal Before WAL](0007-rollback-journal-before-wal.md)
- [ADR-0008: SQLite Performance Parity Strategy](0008-sqlite-performance-parity-strategy.md)
- [ADR-0009: Build and Toolchain Baseline](0009-build-and-toolchain-baseline.md)
- [ADR-0010: Byte and Buffer Primitives](0010-byte-and-buffer-primitives.md)
- [ADR-0011: Typed Errors and Results](0011-typed-errors-and-results.md)
- [ADR-0012: Optional Instrumentation](0012-optional-instrumentation.md)
- [ADR-0013: Binary Coding Primitives](0013-binary-coding-primitives.md)
- [ADR-0014: Text and UTF-8 Primitives](0014-text-and-utf8-primitives.md)
- [ADR-0015: SQL Values, Affinity, and Comparison](0015-sql-values-affinity-and-comparison.md)
- [ADR-0016: Collation Contracts and Built-ins](0016-collation-contracts-and-builtins.md)
- [ADR-0017: Scalar Function Registry](0017-scalar-function-registry.md)
- [ADR-0018: SQLite Record Codec](0018-record-codec.md)

## Storage, Pager, Journal, WAL & B-Tree

- [ADR-0019: Virtual File System Contracts](0019-vfs-contracts.md)
- [ADR-0020: POSIX Virtual File System](0020-posix-vfs.md)
- [ADR-0021: Page Cache](0021-page-cache.md)
- [ADR-0022: Read-Only Pager](0022-read-pager.md)
- [ADR-0023: B-Tree Page Decoding](0023-btree-page-decoding.md)
- [ADR-0024: Read-Only B-Tree Cursors](0024-read-only-btree-cursors.md)
- [ADR-0025: Read-Only Storage Diagnostics](0025-storage-diagnostics.md)
- [ADR-0040: Journal Contracts and Durable Ordering](0040-journal-contracts.md)
- [ADR-0041: SQLite-Compatible DELETE-Mode Rollback Journal](0041-sqlite-compatible-rollback-journal.md)
- [ADR-0042: Rollback-Mode Writable Pager](0042-rollback-mode-writable-pager.md)
- [ADR-0044: Reference-Faithful SQLite B-Tree Mutation](0044-reference-faithful-btree-mutation.md)
- [ADR-0045: Existing-Module SQLite Reference Alignment](0045-existing-module-reference-alignment.md)
- [ADR-0047: Reference-Faithful Single-Database Transaction Coordination](0047-single-database-transaction-coordinator.md)
- [ADR-0048: Writable SQL DML and CREATE TABLE Execution](0048-writable-sql-dml-ddl.md)
- [ADR-0049: Writable MVP Verification Harness](0049-writable-mvp-verification-harness.md)
- [ADR-0050: Pinned Write Performance Baseline](0050-pinned-write-performance-baseline.md)
- [ADR-0051: SQLite-Aligned One-Pass Scan Mutation](0051-one-pass-scan-mutation-optimization.md)
- [ADR-0112: SQLite Page-Cache Hash, Recycling, and Sync Eligibility](0112-sqlite-page-cache-hash-recycling-and-sync-eligibility.md)
- [ADR-0113: SQLite In-Memory Statement Journal and Spill](0113-sqlite-memory-statement-journal.md)
- [ADR-0114: SQLite Pager Sync Eligibility and DONT_WRITE](0114-sqlite-pager-sync-eligibility-and-dont-write.md)
- [ADR-0117: SQLite Ephemeral Relation B-Tree](0117-sqlite-ephemeral-relation-btree.md)
- [ADR-0118: SQLite Top-N Ephemeral B-Tree](0118-sqlite-top-n-ephemeral-btree.md)
- [ADR-0153: Native Windows Platform Prerequisite](0153-native-windows-platform.md)
- [ADR-0267: Multi-Connection Rollback-Mode Locking, Busy Handling, and Interruption](0267-multi-connection-rollback-locking.md)
- [ADR-0268: Write-Ahead Logging (WAL) Mode](0268-wal-mode.md)
- [ADR-0282: WAL Page-Level Optimistic Concurrency (`BEGIN CONCURRENT`)](0282-wal-begin-concurrent.md)

## SQL Compiler, Optimizer, Lowering, Bytecode & VM

- [ADR-0026: SQLite-Compatible SQL Lexer](0026-sql-lexer.md)
- [ADR-0027: Immutable Source-Preserving Syntax Trees](0027-immutable-syntax-trees.md)
- [ADR-0028: Pure SQLite-Compatible SQL Parser](0028-pure-sql-parser.md)
- [ADR-0029: Immutable Catalog Snapshots](0029-immutable-catalog-model.md)
- [ADR-0030: SQLite Schema Catalog Loader](0030-sqlite-schema-catalog-loader.md)
- [ADR-0031: Typed Immutable Bytecode Programs](0031-typed-bytecode-programs.md)
- [ADR-0032: Bytecode Virtual Machine](0032-read-only-bytecode-virtual-machine.md)
- [ADR-0033: Immutable Read-Only SELECT Binding](0033-immutable-select-binding.md)
- [ADR-0034: Immutable Logical SELECT Plans](0034-immutable-logical-select-plans.md)
- [ADR-0035: Deterministic Basic Read Optimization](0035-deterministic-basic-read-optimization.md)
- [ADR-0036: Physical Read Plan Lowering](0036-physical-read-plan-lowering.md)
- [ADR-0037: RAII Read Session API](0037-read-session-api.md)
- [ADR-0052: SQLite-Aligned Index Planning, Maintenance, and Statistics](0052-sqlite-aligned-index-planning-maintenance-and-statistics.md)
- [ADR-0053: SQLite-Aligned Advanced SQL Architecture and Ordered Delivery](0053-sqlite-aligned-advanced-sql-architecture.md)
- [ADR-0054: SQLite-Aligned ORDER BY and External Sorter](0054-sqlite-aligned-order-by-and-external-sorter.md)
- [ADR-0055: SQLite-Aligned Ephemeral Pager and Spillable Top-N](0055-sqlite-aligned-ephemeral-pager-and-spillable-top-n.md)
- [ADR-0056: SQLite-Aligned DISTINCT, VALUES, and Compound SELECT](0056-sqlite-aligned-distinct-values-and-compound-select.md)
- [ADR-0057: SQLite-Aligned Aggregate Roadmap](0057-sqlite-aligned-aggregates-and-grouping.md)
- [ADR-0058: Statement-Owned Temporary Storage Budgets](0058-statement-temporary-storage-budgets.md)
- [ADR-0068: SQLite-Aligned Grouped Aggregate Execution](0068-sqlite-aligned-grouped-aggregate-execution.md)
- [ADR-0089: Automatic Covering Join Indexes](0089-automatic-covering-join-indexes.md)
- [ADR-0090: Source-Correlated Scalar and EXISTS Queries](0090-source-correlated-scalar-and-exists-queries.md)
- [ADR-0120: SQLite WhereLoop and Path Solving](0120-sqlite-where-loop-and-path-solving.md)
- [ADR-0164: Composable Compiler Continuations](0164-composable-compiler-continuations.md)
- [ADR-0269: SQL Window Functions](0269-window-functions.md)
- [ADR-0270: Table Constraints, ON CONFLICT Resolution, Multi-Row INSERT / INSERT...SELECT, AUTOINCREMENT, and Non-Literal Defaults](0270-constraints-on-conflict-and-insert-select.md)
- [ADR-0271: Views, Triggers, `RAISE()`, and `PRAGMA recursive_triggers`](0271-views-and-triggers.md)
- [ADR-0272: SQLite Foreign Key Constraints, Referential Actions, and Deferred Enforcement](0272-foreign-keys.md)
- [ADR-0273: STRICT Tables, UPSERT (ON CONFLICT), and RETURNING](0273-upsert-returning-strict.md)
- [ADR-0274: Generated Columns (`VIRTUAL` and `STORED`)](0274-generated-columns.md)
- [ADR-0275: ALTER TABLE (`RENAME TO`, `ADD COLUMN`, `RENAME COLUMN`, `DROP COLUMN`)](0275-alter-table.md)
- [ADR-0276: `DROP TABLE`, `DROP INDEX` with Freelist Reclamation, and `CREATE TABLE AS SELECT`](0276-drop-table-index-and-ctas.md)
- [ADR-0277: Core `PRAGMA` Statements](0277-core-pragmas.md)
- [ADR-0281: Temporary Tables and Attached Databases](0281-temp-tables-and-attached-databases.md)
- [ADR-0284: Trusted Internal Release Bytecode Emission for Single-Scope Reads](0284-trusted-internal-release-bytecode-emission.md)

## APIs, Extensions, Verification & Baselines

- [ADR-0038: Pinned Read Compatibility Harness](0038-pinned-read-compatibility-harness.md)
- [ADR-0039: Pinned Read Performance Baseline](0039-pinned-read-performance-baseline.md)
- [ADR-0102: Change-Aware Verification](0102-change-aware-verification.md)
- [ADR-0256: Executable Change-Aware Verification](0256-executable-change-aware-verification.md)
- [ADR-0278: SQLite3 C API Compatibility Layer, `:memory:` Databases, and Session Extensions](0278-c-api-and-in-memory-databases.md)
- [ADR-0279: Virtual Table Contract, Table-Valued Functions, and Built-In Extensions](0279-virtual-tables-and-extensions.md)
- [ADR-0280: SQLite 3.54.0 JSON1 Extension and `->` / `->>` Operators](0280-json1-extension.md)
- [ADR-0283: Zero-Copy C++23 Public Database Facade and Connection Pool](0283-cpp23-database-facade-and-connection-pool.md)
