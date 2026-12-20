# Repository Tools Catalog

Overview of automation scripts and native CLI/diagnostic tools under `tools/`.
See `docs/codebase-map.md` for the C++ engine layout and `docs/verification.md`
for full verification tiers.

## Engineering Discipline, Build & CI Gates

| File | Purpose |
|---|---|
| `tools/check_engineering_discipline.py` | Enforces the 14-layer include/CMake DAG, pure-format no-I/O rule, `ByteBuffer`/`ByteView` discipline, and all file/header/function line-limit ratchets. |
| `tools/project_graph.py` | Validates and queries `project/module-graph.json` and `project/progress.json`. |
| `tools/run_changed_clang_tidy.py` | Runs `clang-tidy` exclusively on changed production translation units. |
| `tools/check_shared_exports.py` | Verifies that `modern_sqlite_c_api_shared` exports strictly public `sqlite3_*` symbols. |
| `tools/install_ci_cmake.py` | Bootstraps the pinned macOS CMake binary in macOS CI jobs. |
| `tools/verify_install_consumer.py` | Builds and executes an external CMake/pkg-config consumer against a relocated install prefix. |
| `tools/report_coverage.py` | Collects and reports Clang/LLVM (`llvm-cov`) source coverage grouped by architecture layer. |

## Verification & Local Inner-Loop Runners

| File | Purpose |
|---|---|
| `tools/verify.py` | Change-aware verification planner and runner used by local workflows and CI. |
| `tools/run_fast_tests.py` | Executes the fast local unit-test suite without waiting for slow qualification suites. |
| `tools/native_python_startup_observer.ps1` | Windows CI diagnostic helper observing native Python process startup timings. |
| `tools/native_temporary_storage_probe.py` | Probes native temporary-storage root behavior during Windows CI checks. |

## Compatibility, Fuzzing & Ecosystem Interop

| File | Purpose |
|---|---|
| `tools/read_compatibility.py` | Runs pinned SQLite 3.54.0 differential read-compatibility corpora and oracle checks. |
| `tools/differential_sql_fuzz.py` | Differential SQL fuzzer comparing Modern SQLite against live Python `sqlite3`. |
| `tools/run_official_sqllogictest.py` | Runs Modern SQLite against the 622-file official SQLite `sqllogictest` corpus. |
| `tools/sqllogictest_oracle.py` | Differential SQLite oracle verifier and corpus generator for `sqllogictest`. |
| `tools/verify_crash_recovery_interop.py` | Multi-process OS crash-recovery and upstream SQLite 3.54.x bidirectional interoperability verifier. |
| `tools/verify_ecosystem_drivers.py` | Verifies real-world SQLite ecosystem drivers (Python SQLAlchemy/Alembic/Django, Rust `rusqlite`, Node.js `better-sqlite3`) against Modern SQLite. |

## Performance Contracts & Baselines

| File | Purpose |
|---|---|
| `tools/read_performance.py` | Generates and validates pinned read-performance baseline contracts (`benchmarks/read-baseline-v1/`). |
| `tools/write_performance.py` | Frozen v1 write-performance contract runner and baseline validator (`benchmarks/write-baseline-v1/`). |
| `tools/write_performance_v2.py` | Version 2 write-performance contract runner and baseline validator (`benchmarks/write-baseline-v2/`). |
| `tools/index_performance.py` | Index scan/seek workload and historical baseline validator (`benchmarks/index-baseline-v1/`). |
| `tools/order_by_performance.py` | `ORDER BY` / top-N / sorter workload and baseline validator (`benchmarks/order-by-baseline-v1/`). |
| `tools/distinct_compound_performance.py` | `DISTINCT` and compound-query (`UNION`/`INTERSECT`/`EXCEPT`) baseline validator (`benchmarks/distinct-compound-baseline-v1/`). |
| `tools/aggregate_performance.py` | Aggregate and grouping workload and baseline validator (`benchmarks/aggregate-baseline-v1/`). |
| `tools/in_performance.py` | `IN (...)` membership list performance baseline validator (`benchmarks/in-baseline-v1/`). |
| `tools/preparation_performance.py` | Matched SQL parse/prepare latency measurement against pinned SQLite. |
| `tools/prepare_native_parser.py` | Generates the pinned SQLite native SELECT syntax adapter used by preparation benchmarks. |

## Native C++ CLI & Diagnostic Executables

| File | Purpose |
|---|---|
| `tools/modern_sqlite_cli.cpp` | Interactive `modern-sqlite` SQL shell with dot-commands, formatting modes, and batch execution. |
| `tools/modern_sqlite_inspect.cpp` | CLI storage inspector printing database headers, B-tree page maps, and freelist diagnostics. |
| `tools/modern_sqlite_read_trace.cpp` | Structured read/execution trace tool used by differential compatibility harnesses. |
| `tools/modern_sqlite_pgo_trainer.cpp` | Representative SQL workload driver for Profile-Guided Optimization (`release-pgo-generate`). |
| `tools/console_io.hpp` | Minimal platform-safe console I/O helper shared by `tools/modern_sqlite_inspect.cpp` and `tools/modern_sqlite_read_trace.cpp`. |
