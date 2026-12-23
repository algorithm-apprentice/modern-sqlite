# Implementation Dependency DAG

## Purpose

Modern SQLite's V1.0 implementation was constructed in topological order over
52 independently verifiable nodes. All 52/52 V1.0 nodes are complete
(`project/progress.json`).

The machine-readable graph is `project/module-graph.json`, validated by
`python3 tools/project_graph.py validate`. For live layer dependencies, see
[docs/codebase-map.md](codebase-map.md); for post-V1.0 releases and ongoing
work, see [CHANGELOG.md](../CHANGELOG.md) and [ROADMAP.md](../ROADMAP.md).

## Canonical topological order

1. `document-architecture`
2. `bootstrap-build`
3. `implement-bytes`
4. `implement-error-result`
5. `implement-instrumentation`
6. `implement-coding`
7. `implement-text`
8. `implement-sql-value`
9. `implement-collation`
10. `implement-function-registry`
11. `implement-record-codec`
12. `implement-vfs-contracts`
13. `implement-posix-vfs`
14. `implement-page-cache`
15. `implement-read-pager`
16. `implement-btree-page`
17. `implement-btree-read`
18. `implement-storage-diagnostics`
19. `implement-lexer`
20. `implement-ast`
21. `implement-parser`
22. `implement-catalog-model`
23. `implement-catalog-loader`
24. `implement-bytecode`
25. `implement-read-vm`
26. `implement-binder`
27. `implement-logical-plan`
28. `implement-basic-optimizer`
29. `implement-read-lowering`
30. `implement-read-session-api`
31. `build-read-compatibility-harness`
32. `build-read-performance-baseline`
33. `implement-journal-contracts`
34. `implement-rollback-journal`
35. `implement-write-pager`
36. `implement-btree-write`
37. `implement-transaction-coordinator`
38. `implement-dml-ddl`
39. `build-writable-mvp-harness`
40. `establish-write-performance-baseline`
41. `optimize-one-pass-mutations`
42. `implement-index-planning`
43. `implement-sql-joins-aggregates-subqueries`
44. `implement-core-expressions`
45. `implement-subqueries-cte-views`
46. `implement-dml-ddl-pragma-constraints`
47. `implement-concurrency-locking`
48. `implement-wal`
49. `implement-c-api-compatibility`
50. `implement-triggers-fk-windows`
51. `implement-extensions`
52. `harden-engine`

## Completed V1.0 Milestones

- **Architecture & Foundation (Nodes 1–11):** C++23 build policy, bytes, typed
  `Result`/`Status`, varints/coding, UTF-8 text, `SqlValue`, collations,
  function registry, and record codec.
- **Storage Read & Diagnostics (Nodes 12–18):** VFS contracts, POSIX/Win32 VFS,
  page cache, read pager, B-tree page/cursor readers, and storage inspector.
- **Read-Only SQL Pipeline (Nodes 19–32):** Pure lexer/AST/parser, catalog
  loader, typed bytecode + verifier, VM, binder, logical/physical planner,
  lowering, `ReadSession`, differential read harness, and read baseline.
- **Writable MVP (Nodes 33–41):** Rollback journal, writable pager, B-tree
  mutation, transaction coordinator, DML/DDL, one-pass scan mutations, crash
  tests, and write baselines.
- **Full SQL, Concurrency, C API & Hardening (Nodes 42–52):** Index planning,
  joins/aggregates/subqueries/CTEs/views, constraints/triggers/FKs/windows,
  multi-connection locking, WAL mode, `sqlite3_*` C API, virtual tables/JSON1,
  and V1.0 hardening.

## Completion Contract

Every production change maintains the same completion rules: test-first
regression coverage, green fast unit tier, malformed/OOM/crash coverage where
applicable, zero upward layer dependencies, and passing discipline checks
(`tools/check_engineering_discipline.py` and `tools/project_graph.py validate`).
