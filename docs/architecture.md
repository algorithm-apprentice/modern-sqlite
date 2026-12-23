# Architecture

## Purpose & Reference

Modern SQLite is a clean-room, strict standard C++23 reimplementation of
SQLite targeting bidirectional on-disk, rollback-journal, and WAL compatibility
with pinned **SQLite 3.54.0** (Fossil check-in
`65ec11f05a9ee5b23495427ece76c0550a8ffc28980a8a0c72d556ba0d2290e2`).

For the live **14-layer acyclic CMake/include DAG**, exact source layout,
pure-format file list, and enforced mechanical ratchets, see the single-page
canonical map in [docs/codebase-map.md](codebase-map.md).

## Coupling Avoided from Upstream SQLite

Upstream SQLite compresses logical layers through a 6,000-line master internal
header (`sqliteInt.h`), recursive compiler callbacks during schema bootstrap,
and interleaved parsing/planning/code-generation state. Modern SQLite preserves
upstream's persistent formats and SQL semantics while eliminating those cycles:

1. **Pure syntax:** Lexer and parser emit immutable ASTs with zero catalog
   mutation or bytecode emission.
2. **Explicit compilation stages:** Catalog -> Binder -> Logical Plan ->
   Cost-Based Physical Optimizer -> Lowering -> Bytecode Program -> VM. Every
   stage produces an inspectable, invariant-bearing value.
3. **Isolated persistent codecs:** Database header, WAL frame/index, SQLite
   record, and B-tree page geometry codecs perform zero filesystem or VFS I/O
   and are independently fuzzable.
4. **Acyclic storage & execution:** VFS -> Page Cache / Journal / Pager ->
   B-tree / Temporary Storage / Transaction Coordinator -> VM -> Session -> API.
   Lower layers never retain or include upper connection/SQL state.

## Required Design Rules

1. **No master internal header.** Each layer exposes minimal public headers
   under `include/modern_sqlite/` and keeps internals under `src/`.
2. **Build- and test-enforced DAG.** `CMakeLists.txt` layer targets and
   `tools/check_engineering_discipline.py` reject upward or cyclic includes.
3. **Parse, don't validate.** External bytes (SQL text, database pages,
   records, WAL frames, bytecode, PRAGMAs) are validated once at module
   boundaries into strongly typed representations.
4. **Single canonical owner.** Shared semantic rules (UTF-8/ASCII/hex helpers,
   SQL affinity, reserved schema/rowid names, identifier quoting, SQL key
   hashing, error factories) live in one authoritative home at the lowest
   applicable layer rather than duplicated per translation unit.
5. **Explicit RAII ownership.** Owning raw pointers are forbidden; pages are
   RAII-pinned, owned bytes use `ByteBuffer`, and borrowed slices use
   `ByteView`/`MutableByteView`.
6. **Explicit durability ordering.** Every persistent journal, WAL, and
   checkpoint transition specifies its exact sync barriers.
7. **Immutable executable programs.** Once built and verified, a
   `BytecodeProgram` is immutable during execution.
8. **Zero-cost optional instrumentation.** Development counters compile out of
   standard production builds (`MODERN_SQLITE_ENABLE_INSTRUMENTATION=0`).

## Compatibility Boundaries

- **Exact binary interoperability:** Database file headers, B-tree pages,
  overflow chains, freelists, pointer-map pages (`auto_vacuum`), record serial
  types, rollback journals, WAL frames/checksums, `-shm` wal-index layout,
  binary JSONB, and FTS5 binary LSM shadow tables interoperate bidirectionally
  with upstream SQLite 3.54.x (`PRAGMA integrity_check` passes).
- **SQL & API contract:** Valid SQL semantics, storage classes, NULL rules,
  collations, transactions, and `sqlite3_*` C API / C++23 `Database` contracts
  follow the tiered compatibility policy in [AGENTS.md](../AGENTS.md) and
  [docs/known-divergences.md](known-divergences.md).

## Verification & Performance Methodology

- **Layered verification** (see [docs/verification.md](verification.md)): unit
  tests, OOM/allocation sweeps, deterministic VFS fault injection, multi-process
  `SIGKILL`/`TerminateProcess` crash recovery, bidirectional pinned-SQLite
  interop, official 622-file `sqllogictest`, differential SQL fuzzing,
  binary-format `libFuzzer` targets, formal/model proofs (`tests/formal/`),
  sanitizers (ASan/UBSan/TSan), and live external ecosystem drivers.
- **Empirical performance discipline:** Profile against pinned SQLite 3.54.0 on
  deterministic workloads before introducing specialized fast paths; prefer
  canonical improvements over duplicated fast/slow tracks unless measurements
  prove a material win.

## Primary References

- [Codebase Map & 14-Layer DAG](codebase-map.md)
- [Verification Domains & Commands](verification.md)
- [Known Non-Blocking Divergences](known-divergences.md)
- [Architecture Decision Records](adr/README.md)
- Upstream SQLite docs: <https://sqlite.org/arch.html>,
  <https://sqlite.org/fileformat2.html>, <https://sqlite.org/atomiccommit.html>,
  <https://sqlite.org/opcode.html>, <https://sqlite.org/optoverview.html>
