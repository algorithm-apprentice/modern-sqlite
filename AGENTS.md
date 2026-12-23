# Agent Contract

This repository implements Modern SQLite in strict standard C++23 with an
acyclic 14-layer architecture and SQLite 3.54.0 on-disk compatibility.

## Core Priorities

Ship complete, correct, maintainable database features and hardening. Follow
`docs/codebase-map.md` (single-page 14-layer layout, pure-format rules, and
enforced ratchets), `docs/architecture.md` (design principles), `ROADMAP.md`,
and `tools/README.md` (automation catalog).

## Compatibility Tiers

Every discrepancy against pinned SQLite 3.54.0 falls into one of three tiers:

- **P0 — Hard contract (must fix before merge):**
  - Query results, storage classes, NULL semantics, collations, ordering, and
    side effects for valid SQL.
  - Database file format, rollback journal, and WAL bidirectional
    interoperability (`PRAGMA integrity_check` passes in pinned SQLite).
  - Transaction atomicity, crash recovery, and memory safety (no UB, leaks,
    use-after-free, or OOM crashes).
  - Binary accept/reject agreement (valid SQL succeeds; invalid SQL returns a
    typed error without corrupting state).
- **P1 — Tracked backlog (record in `docs/known-divergences.md`, do NOT block features):**
  - Performance gaps, secondary PRAGMA details, non-critical diagnostic text.
- **P2 — Explicit non-goals (do NOT patch or open prerequisite chains):**
  - Error precedence order when an invalid SQL statement contains multiple
    independent errors.
  - Internal failure-path side-effect counts (schema-check count before error,
    internal constructor/expression visit order, register allocation timing).
  - Speculative edge-case parity audits that halt feature delivery.

## Development Workflow

- Use English for code, identifiers, comments, tests, documentation, and commit
  messages.
- Keep commits and pull requests focused on one coherent feature slice or
  behavior-preserving refactor.
- **Anti-rabbit-hole rule:** If you notice an unrelated edge-case divergence
  while implementing a feature, record it in `docs/known-divergences.md` and
  finish the current feature. Do not detour into multi-PR prerequisite chains.
- **Circuit breaker:** If a subtle compatibility corner case fails 3 attempts
  or requires invasive cross-layer state machines out of proportion to its
  value, stop, simplify, and document the boundary.
- **Lightweight design docs:** Write a concise design note or ADR (50–150 lines)
  only when introducing a major subsystem, changing a persistent format, or
  changing a public contract. Do **not** write ADRs for bugfixes, refactors,
  tests, or CI/tooling adjustments.
- Run `python3 tools/project_graph.py validate` after editing `project/` metadata.

## Architecture & Code Rules

- Preserve the acyclic 14-layer dependency DAG in `docs/codebase-map.md` and
  `tools/check_engineering_discipline.py`. Lower layers must never include upper
  layers (`session`, `planner`, `vm`, `syntax`, `api`).
- Persistent-format modules perform no filesystem I/O.
- Parser produces immutable syntax data with no catalog mutation or bytecode
  emission.
- Planner produces physical plans; only lowering emits bytecode; VM executes
  verified bytecode without parser/planner types.
- Use strict standard C++23. Compiler extensions and undefined behavior are
  forbidden.
- Expected database errors use typed `Result` / `Status` via `Error::*`
  factories directly (not exceptions, silent fallbacks, or per-TU forwarding
  wrappers that obscure `std::source_location`).
- Owning raw pointers are forbidden. Owned raw bytes use `ByteBuffer`; borrowed
  bytes use `ByteView` / `MutableByteView` (`BYTE_VECTOR_RESIZABLE_SCRATCH`
  only for explicitly documented resizable scratch).
- Keep translation units, headers, and functions modular and readable (enforced
  mechanically by `tools/check_engineering_discipline.py`: `.cpp <= 2,500`
  lines, public `.hpp <= 2,200` lines, internal `src/**/*.hpp <= 1,200` lines,
  and non-interpreter production functions `<= 500` lines).
- **Parse, don't validate:** Convert raw or untrusted inputs (SQL, on-disk
  pages/records, bytecode, PRAGMA/config values) into strongly typed,
  invariant-bearing representations at module boundaries; internal layers
  consume those proven types directly instead of re-validating defensively at
  every call site.
- **Single canonical owner (generalizing *Parse, don't validate*):** Unify
  repeated semantic logic — text/UTF-8/hex primitives, SQL affinity/collation
  rules, reserved schema/rowid classification, SQL identifier quoting, value
  hashing, record/cell codecs, and verification rules — in **one canonical
  owner** at the lowest valid layer. Prefer one clean canonical implementation
  over duplicated fast/slow tracks or copy-pasted per-TU helpers; retain a
  specialized fast path only when empirical profiling proves a material win
  that cannot be expressed cleanly in the canonical path.

## Testing & Verification

- New behavior follows test-first development: add focused unit and differential
  tests covering normal, boundary, malformed, and failure paths, then implement
  the smallest clean solution.
- Fast inner loop: build affected targets, run focused tests, then run the unit
  test executable (`modern_sqlite_unit_tests`).
- Never distort production algorithms to chase slow sanitizer OOM test
  deadlines; adjust test sharding, labels, or sanitizer timeouts instead.
- Defer benchmark campaigns and micro-optimizations until the scheduled
  hardening/performance pass unless a change introduces an obvious algorithmic
  regression.
