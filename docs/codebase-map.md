# Modern SQLite Codebase Map

A single-page navigation guide for developers and coding agents. For detailed
architectural rationale see `docs/architecture.md`; for engineering contracts
and compatibility tiers see `AGENTS.md`; for automation scripts see
`tools/README.md`.

## End-to-End Execution Pipeline

```text
SQL text
  -> syntax      (lexer + recursive-descent parser -> immutable AST)
  -> planner     (catalog loader -> binder & subquery decorrelation -> logical plan -> WHERE/index cost optimizer -> physical plan)
  -> lowering    (physical plan -> register/cursor allocation -> bytecode emission)
  -> bytecode    (Program, descriptors, single-pass verifier & dataflow analysis)
  -> vm          (register machine, fast-op interpreter loop, hash join/group, window eval)
  -> storage     (record codec, B-tree reader/writer/balancer, temporary sorter/relations, transaction coordinator)
  -> pager       (page cache, database format, rollback journal, WAL & group commit)
  -> platform    (VFS abstraction: POSIX, Win32, :memory:, lock-free SHM locks)
       ^
       |-- session (ReadSession, WriteSession, WriteStatement, DDL, PRAGMA, triggers, VACUUM, ATTACH)
       |-- api     (C API sqlite3_* wrapper & modern C++23 Database / ConnectionPool)
```

## 14-Layer Acyclic Architecture

Every layer may include only itself and its listed lower layers. Both
`CMakeLists.txt` link targets and `tools/check_engineering_discipline.py`
(`LAYER_ALLOWED_DEPS`) enforce this DAG at build and test time.

| Layer | CMake Target | Public Headers (`include/modern_sqlite/`) | Implementation (`src/`) | Key Entry Files & Responsibilities |
|---|---|---|---|---|
| `instrumentation` | `modern_sqlite_instrumentation` | `instrumentation/counters.hpp` | `src/instrumentation/` | Compile-time gated counters (`MODERN_SQLITE_ENABLE_INSTRUMENTATION`). |
| `base` | `modern_sqlite::base` | `base/`, `text/text.hpp`, `temporary_storage/options.hpp` | `src/base/`, `src/text/` | `Result`/`Status`, `ByteBuffer`/`ByteView`, varints (`coding.hpp`), `CompilerArena`, `SmallVector`, UTF-8/ASCII text helpers, temporary-storage options. |
| `platform` | `modern_sqlite::platform` | `platform/` | `src/platform/` | `Vfs` interface, `PosixVfs`, `WindowsVfs`, `MemoryVfs`, `src/platform/shm_lock_table.hpp` (cache-line-padded SHM read locks). |
| `runtime` | `modern_sqlite::runtime` | `runtime/` | `src/runtime/` | `SqlValue`, collations, `FunctionRegistry`, built-in scalar/math/datetime/printf/aggregate functions, JSON1/JSONB, FTS5 LSM vtab, `VirtualTable` interface. |
| `syntax` | `modern_sqlite::syntax` | `syntax/` | `src/syntax/` | Pure immutable `Lexer`, recursive-descent `Parser` (`parser.cpp`, `parser_select.cpp`, `parser_ddl.cpp`, `parser_statements.cpp`), immutable AST nodes (`ast.cpp`, `ast_statements.cpp`). Zero catalog/bytecode coupling. |
| `pager` | `modern_sqlite::pager` | `pager/`, `storage/database_format.hpp`, `storage/page_bitvec.hpp`, `storage/page_number.hpp`, `storage/cache/`, `storage/journal/` | `src/pager/`, `src/storage/cache/`, `src/storage/journal/`, `src/storage/database_format.cpp`, `src/storage/page_bitvec.cpp` | `Pager` (`pager.cpp`, `write_pager.cpp`, `wal_pager.cpp`), `PageCache`, pure on-disk header/WAL codecs, `RollbackJournal`, `Wal` + `src/storage/journal/wal_group_commit.cpp`. |
| `bytecode` | `modern_sqlite::bytecode` | `bytecode/` | `src/bytecode/` | `BytecodeProgram`, `Instruction`, descriptors, `RecycledProgramStorage`, `src/bytecode/program_fast_verify.cpp`, `program_validation.cpp`, `program_dataflow.cpp`. |
| `storage` | `modern_sqlite::storage` | `format/record_codec.hpp`, `storage/btree/`, `temporary_storage/temporary_storage.hpp`, `transaction/` | `src/format/`, `src/storage/btree/`, `src/temporary_storage/`, `src/transaction/` | Pure `RecordView`/`RecordCursor` & `BtreePageGeometry` codecs, `BtreeDatabase`/`TableBtreeCursor`/`IndexBtreeCursor`/`BtreeWriteSession` (`writer_balance.cpp`, `writer_index_fast.cpp`, `writer_table_ops.cpp`), `RecordSorter`/`EphemeralRelation`/`BoundedTopN`, `TransactionCoordinator`. |
| `diagnostics` | `modern_sqlite::diagnostics` | `diagnostics/storage_inspector.hpp` | `src/diagnostics/` | Read-only storage/page/freelist/B-tree inspection for CLI & integrity checks. |
| `planner` | `modern_sqlite::planner` | `catalog/`, `binder/`, `planner/`, `optimizer/` | `src/catalog/`, `src/binder/`, `src/planner/`, `src/optimizer/` | `CatalogSnapshot` & `catalog_loader.cpp`, `StatementBinder` (`statement_binder_internal.hpp`, `decorrelate_subqueries.cpp`, `bind_schema_expressions.cpp`), logical plans (`logical_plan.cpp`), physical plans & `WhereLoop` solver (`where_loop_solver.cpp`, `index_analysis.cpp`). |
| `lowering` | `modern_sqlite::lowering` | `lowering/plan_lowering.hpp` | `src/lowering/` | `PlanLowerer` (`plan_lowerer_internal.hpp`, `lower_expressions.cpp`, `lower_join_loops.cpp`, `lower_streaming_joins.cpp`, `lower_mutations.cpp`, `lower_window.cpp`, `lower_inspect.cpp`). Only layer that emits bytecode. |
| `vm` | `modern_sqlite::vm` | `vm/vm.hpp` | `src/vm/` | `Vm` (`vm_internal.hpp`, `vm_step.cpp`, `vm_cursor_mutation.cpp`), fast-op compiler & interpreter (`vm_fast_ops_build.cpp`, `vm_fast_ops_exec.cpp`), `vm_hash_join.cpp`, `vm_hash_group.cpp`, `vm_window_eval.cpp`. |
| `session` | `modern_sqlite::modern_sqlite` | `session/` | `src/session/` | `ReadSession`, `WriteSession`, `WriteStatement` (`write_session_state.hpp`, `write_statement_impl.hpp`), DDL/ALTER/DROP/CTAS, PRAGMAs & `pragma_*` TVFs, triggers, FK enforcement, `VACUUM`, `ATTACH`, `WITHOUT ROWID`, prepared statement cache. |
| `api` | `modern_sqlite_c_api`, `modern_sqlite_c_api_shared` | `api/sqlite3.h`, `api/sqlite3ext.h`, `database.hpp`, `connection_pool.hpp` | `src/api/` | SQLite 3.54.x compatible `sqlite3_*` C API (`sqlite3_c_api.cpp`, `sqlite3_c_api_stmt.cpp`, `sqlite3_c_api_vtab.cpp`, `sqlite3_c_api_vfs.cpp`) and zero-copy C++23 `Database` / `ConnectionPool` facade. |

**Pure persistent-format modules (no filesystem/VFS I/O enforced mechanically via `PURE_FORMAT_PATHS`):**
`include/modern_sqlite/storage/database_format.hpp`, `src/storage/database_format.cpp`,
`include/modern_sqlite/storage/journal/wal_format.hpp`, `src/storage/journal/wal_format.cpp`,
`include/modern_sqlite/format/record_codec.hpp`, `src/format/record_codec.cpp`,
`src/format/record_codec_internal.hpp`,
`include/modern_sqlite/storage/btree/page.hpp`, `src/storage/btree/page.cpp`.

## Quick Lookup: Where to Make Changes

| Task | Primary Files to Inspect |
|---|---|
| Add or modify SQL grammar / AST nodes | `include/modern_sqlite/syntax/ast.hpp`, `src/syntax/lexer.cpp`, `src/syntax/parser*.cpp` |
| Add a scalar, math, datetime, JSON, or aggregate function | `src/runtime/function_registry.cpp`, `src/runtime/core_scalar_functions.cpp`, `src/runtime/math_string_functions.cpp`, `src/runtime/aggregate_functions.cpp`, `src/runtime/json1_functions.cpp`, `src/runtime/datetime_functions.cpp` |
| Modify FTS5 full-text search | `src/runtime/fts5_format.cpp`, `src/runtime/fts5_lsm.cpp`, `src/runtime/fts5_query.cpp`, `src/runtime/fts5_vtab.cpp` |
| Modify name resolution, subquery rewrite, or DDL/DML binding | `src/binder/statement_binder_internal.hpp`, `src/binder/bind_query.cpp`, `src/binder/bind_expressions.cpp`, `src/binder/decorrelate_subqueries.cpp`, `src/binder/bind_ddl_dml.cpp` |
| Tune index selection, partial indexes, or join order | `src/optimizer/physical_plan.cpp`, `src/optimizer/where_loop_candidates.cpp`, `src/optimizer/where_loop_solver.cpp`, `src/optimizer/index_analysis.cpp`, `src/optimizer/partial_index_implication.cpp` |
| Change bytecode lowering or `EXPLAIN` output | `src/lowering/plan_lowerer_internal.hpp`, `src/lowering/lower_expressions.cpp`, `src/lowering/lower_join_loops.cpp`, `src/lowering/lower_mutations.cpp`, `src/lowering/lower_inspect.cpp` |
| Add or optimize a VM opcode / fast-op | `include/modern_sqlite/bytecode/instructions.hpp`, `src/bytecode/program_fast_verify.cpp`, `src/vm/vm_step.cpp`, `src/vm/vm_fast_ops_build.cpp`, `src/vm/vm_fast_ops_exec.cpp` |
| Change B-tree cell layout, balancing, or index fast paths | `src/storage/btree/page.cpp`, `src/storage/btree/writer_balance.cpp`, `src/storage/btree/writer_index_fast.cpp`, `src/storage/btree/writer_table_ops.cpp` |
| Change WAL frames, checkpointing, or concurrent group commit | `src/storage/journal/wal.cpp`, `src/storage/journal/wal_group_commit.cpp`, `src/pager/wal_pager.cpp`, `src/platform/shm_lock_table.hpp` |
| Change DDL execution, PRAGMAs, triggers, or `WriteStatement` | `src/session/write_session.cpp`, `src/session/write_statement.cpp`, `src/session/write_session_ddl_steps.cpp`, `src/session/write_session_pragma.cpp`, `src/session/write_session_triggers.cpp` |
| Change C API (`sqlite3_*`) or C++23 `Database` wrapper | `src/api/sqlite3_c_api.cpp`, `src/api/sqlite3_c_api_stmt.cpp`, `src/api/sqlite3_c_api_vtab.cpp`, `include/modern_sqlite/database.hpp` |

## Tests, Presets & Verification

- **Unit & OOM tests (`tests/unit/`):** Consolidated into `modern_sqlite_unit_tests`, plus standalone OOM/allocation executables declared via `modern_sqlite_add_standalone_test` in `tests/CMakeLists.txt`.
- **Differential & compatibility suites:** `tests/compatibility/`, `tests/differential/`, `tests/sqllogictest/`, `tests/model/`, `tests/formal/`, `tests/fuzz/`.
- **Architecture & CI policy tests (`tests/project/`, `tests/tools/`):** Run with:
  ```sh
  python3 tools/check_engineering_discipline.py
  python3 tools/project_graph.py validate
  python3 -m pytest tests/project tests/tools/ci_workflow_policy_test.py
  ```
- **Formatting (`cmake/Format.cmake`, `cmake/RunClangFormat.cmake`):** Auto-discovers all repo C/C++ sources in batches; run `--target check-format` or `--target format`.
- **Key `CMakePresets.json` presets:** `dev-debug`, `release`, `release-lto`, `release-pgo-generate` / `release-pgo-use`, `windows-debug`, `asan-ubsan`, `tsan`, `clang-tidy`, `instrumentation`, `benchmark`, `coverage`, `fuzz`.

## Enforced Mechanical Ratchets

Verified automatically by `tools/check_engineering_discipline.py` and tested in
`tests/project/test_engineering_discipline.py`:

| Guard | Limit / Rule | Scope |
|---|---|---|
| Acyclic layer DAG | `LAYER_ALLOWED_DEPS` exact include & CMake check | `include/`, `src/`, `CMakeLists.txt` |
| Pure persistent formats | Zero filesystem/VFS/pager includes | `PURE_FORMAT_PATHS` (9 files) |
| Production `.cpp` ceiling | `<= 2,500` lines (`MAX_PRODUCTION_CPP_LINES`) | `src/**/*.cpp` |
| Public `.hpp` ceiling | `<= 2,200` lines (`MAX_PRODUCTION_HPP_LINES`) | `include/**/*.hpp` |
| Internal `.hpp` ceiling | `<= 1,200` lines (`MAX_INTERNAL_HPP_LINES`) | `src/**/*.hpp` |
| Production function ceiling | `<= 500` lines (`MAX_PRODUCTION_FUNCTION_LINES`) | `src/**/*.cpp` (sole exemption: `src/vm/vm_fast_ops_exec.cpp:TryRunFastOps`) |
| Test file ceilings | `.cpp`/`.c <= 2,500L` (`MAX_TEST_CPP_LINES`), `.hpp`/`.h <= 2,200L` (`MAX_TEST_HPP_LINES`) | `tests/**/*.{cpp,c,hpp,h}` |
| Raw byte ownership | `ByteBuffer`/`ByteView`; `std::vector<std::byte>` requires `BYTE_VECTOR_RESIZABLE_SCRATCH` | Mechanically checked on `BTREE_WRITER_TESTS`; `include/` & `src/` governed by `AGENTS.md` |
| Single canonical owners | Zero trivial per-TU `Error` forwarding wrappers or copy-pasted canonical text/affinity/quoting helpers (`check_single_canonical_owners`) | `src/**/*.cpp` |

## Search Hygiene

`.ignore` excludes high-noise archived artifacts (`docs/adr/`,
binary `tests/fixtures/`, `tests/fuzz/corpus/`, `tests/sqllogictest/official/`,
generated oracle/corpus JSONs, and frozen `benchmarks/*-baseline-v*/` trees)
from default `rg`/`fd`/agent searches while leaving Git tracking untouched.
Pass `--no-ignore` or an explicit directory path when consulting historical
ADRs or raw fixtures.
