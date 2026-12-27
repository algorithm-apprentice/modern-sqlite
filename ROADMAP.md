# Modern SQLite Roadmap

Goal: maintain a rock-solid, SQLite 3.54.x format-compatible, strict C++23
embedded database engine with bidirectional on-disk interoperability,
multi-core WAL concurrency, full production SQL + FTS5 + JSON1/JSONB, a
thread-safe `sqlite3.h` C API, and a zero-copy C++23 public API.

For detailed release notes and PR-by-PR history, see
[CHANGELOG.md](CHANGELOG.md). For active non-blocking divergences, see
[docs/known-divergences.md](docs/known-divergences.md).

## Completed Milestones

- [x] **V1.0 Foundation & Full SQL Engine (`v1.0.0`, 52/52 DAG nodes):**
  Strict C++23 storage engine (POSIX/Win32/`:memory:` VFS, page cache, rollback
  journal, WAL mode, B-tree balancing/overflow/freelist, transactions/savepoints),
  pure SQL compiler & cost-based optimizer, typed bytecode & VM, triggers,
  foreign keys, window functions, CTEs, views, UPSERT, `RETURNING`, `STRICT`,
  generated columns, virtual tables, JSON1, `sqlite3.h` C API, and official
  622-file `sqllogictest` validation.
- [x] **Performance, Packaging & Multi-Core Concurrency (`v1.1.0`–`v1.2.1`):**
  Engine-wide optimization surpassing native SQLite 3.54.1, `FULLMUTEX`/`NOMUTEX`
  C API thread safety, `VACUUM [INTO]`, conflict-free `modern_sqlite3` shared
  library + CMake/`pkg-config` install + interactive `modern-sqlite` CLI,
  FTS5 full-text search, lock-free multi-core WAL shared-memory read locks,
  modern `PascalCase` enums, and build-time-enforced acyclic layer libraries.
- [x] **Full SQLite 3.54.x Feature & Ecosystem Parity (`v1.3.0`–`v1.6.0`):**
  Interleaved single-connection active statements, partial & expression indexes,
  `WITHOUT ROWID`, binary JSONB & 8-bit value subtypes, multi-arm `WITH RECURSIVE`,
  `WAL_SHM_RDONLY`, `PRAGMA reverse_unordered_selects`/`optimize`/`auto_vacuum`/
  `incremental_vacuum`, FTS5 binary LSM shadow tables, `UPDATE ... FROM`,
  `EXPLAIN [QUERY PLAN]`, 31 `pragma_*` TVFs, 29 math functions, real
  `PRAGMA synchronous` & all 6 journal modes, dynamic C extension loading
  (`sqlite3_load_extension`, verified with `sqlite-vec`), **265 exported
  `sqlite3_*` symbols**, and 100% pass across CPython 3.14 `test_sqlite3`,
  Django, SQLAlchemy + Alembic, `rusqlite`, and `better-sqlite3`.
- [x] **Multi-Writer MVCC, Hardening & C++23 Embedded API (`v1.7.0`):**
  `BEGIN CONCURRENT` page-level optimistic WAL MVCC with SSI conflict detection,
  corrupt-image/FTS5/JSONB fuzzing + multi-process `SIGKILL`/`TerminateProcess`
  crash recovery, real-workload C API performance leadership, and first-class
  zero-copy `<modern_sqlite/database.hpp>` + `ConnectionPool`.
- [x] **Post-`v1.7.0` Compiler/VM Performance & Modularization Waves (#448–#564):**
  Parenthesized `USING`/`NATURAL` joins, TSan concurrency CI, `llvm-cov` +
  nightly quality pipeline, first-class `HashJoin`/`HashGroup` & subquery
  decorrelation, Leader-Follower WAL group commit, 24B `SqlValue` & 8B SSO
  `ByteBuffer`, `FastOp` flat-switch VM & trusted internal Release read
  finalization (ADR-0284), optional LTO & two-pass PGO presets, Waves 1–4
  file/header/function modularization ratchets (`<=2500L` `.cpp`, `<=1200L`
  internal `.hpp`, `<=500L` non-interpreter functions), `docs/codebase-map.md`,
  and `tools/README.md`.

- [x] **Architectural Simplification & Single Canonical Owner Waves (#565–#577):**
  Unified cross-layer canonical primitives with mechanical guards in
  `tools/check_engineering_discipline.py` (text/UTF-8/hex, SQL affinity/ordering/
  collation, schema/rowid classifiers, session SQL quoting/interrupt helpers,
  VM hash/spill codecs, WAL SHM helpers, direct `Error::*` factories across
  `.cpp` and internal `.hpp`, C ABI exception/RAII guards, CRTP `ALTER RENAME`
  rewriter, parameterized `write_performance` tool, declarative CMake helpers,
  and 6-job CI pipeline); retired negative-ROI B-tree micro-fast-paths (#570)
  and the redundant `TryVerifySimpleReadBuilderFrontDoor` duplicate verifier.

## Planned Next (Post-`v1.7.0`)

- **Empirical hot-path ablation (retain only benchmark-proven wins):**
  - **Bytecode/VM architecture resolution:** Keep the typed `Instruction` IR
    (verification, `EXPLAIN`, low prepare cost, clear cold-path semantics) paired
    with the compact 16-byte `FastOp` hot execution tier rather than flattening
    all bytecode into one monolithic representation; empirically ablate and
    retire cold/write `FastOp` specializations that do not deliver a material
    measured win.
  - Complete the empirical ablation audit of remaining B-tree
    `#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0` blocks so only
    benchmark-justified fast paths remain.
- **Optional P1 SQLite extensions** (tracked in [docs/known-divergences.md](docs/known-divergences.md)):
  - FTS5 `contentless_delete=1`, `version=5`, and `tokendata=1`/`locale=1`.
  - Value subtype transport across B-tree-spilled `DISTINCT` / sorted aggregate
    buffers.
- **Optional future performance tuning:**
  - SIMD multi-column record comparison and cross-statement retained B-tree
    write cursors.
