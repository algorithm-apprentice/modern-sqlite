# ADR-0278: SQLite3 C API Compatibility Layer, `:memory:` Databases, and Session Extensions

## Status

Accepted

## Context

Phase 4.1 of `ROADMAP.md` (`implement-c-api-compatibility`) requires:
1. Full `:memory:` database support with standard SQLite transaction, rollback,
   savepoint, and `PRAGMA` semantics without filesystem I/O.
2. Session-scoped custom scalar functions, custom aggregate functions, and
   custom collations usable across queries, constraints, indexes, and
   recompilation.
3. A drop-in `sqlite3.h` C API compatibility layer (`modern_sqlite_c_api`) built
   strictly above the public `session` and `runtime` C++23 contracts, enabling
   standard C/C++ clients and `sqllogictest` (Phase 4.2) to run against Modern
   SQLite.

## Decision

1. **In-Memory VFS (`MemoryVfs`)**:
   - Introduce `include/modern_sqlite/platform/memory_vfs.hpp` and
     `src/platform/memory_vfs.cpp` implementing `Vfs` and `File` over 4 KiB
     `ByteBuffer` blocks with zero filesystem I/O.
   - `WriteSession::Open(":memory:")` and `WriteSession::Open("")` instantiate
     an isolated `MemoryVfs` with `TemporaryStoreMode::kMemory`. All existing
     `Pager`, `RollbackJournal`, `Btree`, and `TransactionCoordinator`
     transaction/savepoint/rollback machinery works unchanged.
   - `PRAGMA database_list` reports an empty filename (`""`), `PRAGMA
     journal_mode` reports `"memory"`, and WAL transitions are cleanly declined.

2. **Read-Only & `create_if_missing` Session Modes**:
   - Extend `WritablePagerOptions` with `create_if_missing` (default `true`) and
     add `TransactionCoordinator::OpenReadOnly`, allowing `WriteSession::Open`
     to open databases read-only (`SQLITE_OPEN_READONLY`) or without auto-create
     (`SQLITE_OPEN_READWRITE` without `SQLITE_OPEN_CREATE`), while returning
     `ErrorCode::kReadOnly` on write attempts.

3. **Immutable Registration Snapshots for Custom Functions & Collations**:
   - Extend `ScalarFunction` with a non-owning custom callback + `void*` context
     and `AggregateFunction` with `Kind::kCustom` backed by `std::optional<ByteBuffer>`
     per-group state (invoking `finalize` even on 0-row inputs, matching SQLite).
   - Add `SessionRegistrationTable` in `src/session/session_registrations.{hpp,cpp}`
     producing immutable `std::shared_ptr<const SessionRegistrationSnapshot>`
     objects retained by `StatementExecution` (declared before `Vm` so VM
     aggregate states release before snapshots drop).
   - Re-registering or deleting functions/collations bumps the session
     registration generation so existing prepared statements transparently
     recompile on their next step without dangling pointers.

4. **Strict Top-Layer C API (`modern_sqlite_c_api`)**:
   - Place the pure C99/C11 + C++23 header at `include/modern_sqlite/api/sqlite3.h`
     and implement it in `src/api/sqlite3_c_api.cpp` and
     `src/api/sqlite3_c_api_util.cpp` as a separate static library target
     `modern_sqlite::c_api` linking privately against `modern_sqlite::modern_sqlite`.
   - Enforce layering via `tests/project/test_api_layering.py` (C API depends
     only on public `session`/`runtime`/`base`/`text`/`platform` headers) and
     keep `tests/project/test_verification_layering.py` forbidding `sqlite3`
     symbols across all core engine layers (`base` through `session`).
   - Support connection lifecycle (`open`, `open_v2`, `close`, `close_v2` zombie
     finalization), error inspection, `changes`/`total_changes`/`last_insert_rowid`,
     `exec`/`get_table`/`free_table`, `prepare`/`v2`/`v3`, `bind_*`, `step`,
     `reset`, `finalize`, `clear_bindings`, `column_*`, `value_*`, `result_*`,
     `create_function`/`v2`, `create_collation`/`v2`, `busy_timeout`/`busy_handler`,
     `interrupt`, `wal_checkpoint`/`v2`/`autocheckpoint`, `malloc`/`realloc`/`free`,
     `complete`, `stricmp`/`strnicmp`, and `mprintf`/`snprintf`.

## Consequences

- Completes Phase 4.1 of `ROADMAP.md` and unblocks Phase 4.2 (`sqllogictest`).
- Core engine layers remain 100% pure C++23 with zero C-API coupling.
- Intentional scope boundaries: UTF-8 text encoding only (`SQLITE_UTF8` /
  `SQLITE_ANY`), single attached `main` database, and standard single-connection
  private `:memory:` databases (no URI shared-cache yet).
