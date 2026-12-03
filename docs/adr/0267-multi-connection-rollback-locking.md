# ADR-0267: Multi-Connection Rollback-Mode Locking, Busy Handling, and Interruption

## Status

Accepted.

## Context

Modern SQLite's VFS (`PosixVfs`, `WindowsVfs`) already implements SQLite's
five-state byte-range locking protocol (`NONE`, `SHARED`, `RESERVED`, `PENDING`,
`EXCLUSIVE`), and `Pager` / `TransactionCoordinator` / `WriteSession` /
`ReadSession` handle single-connection rollback-journal transactions and catalog
version validation.

To support concurrent multi-connection and multi-process rollback-mode workloads
with SQLite 3.54.0 parity (`implement-concurrency-locking`), the engine needs:

1. Strict five-state lock acquisition across all lock upgrade paths, including
   `SHARED -> PENDING -> EXCLUSIVE` during hot-journal recovery and
   `BEGIN EXCLUSIVE` transactions.
2. SQLite-aligned busy handling (`BusyHandler` and progressive-backoff
   `SetBusyTimeout`) with deadlock-aware retry rules.
3. Thread-safe execution and busy-wait interruption (`Interrupt()`).
4. Reliable cross-connection schema refresh and retryable `COMMIT` / `ROLLBACK`
   recovery after `kBusy` contention.

## Decisions

### 1. Five-State Lock Transitions and `BEGIN EXCLUSIVE`

- Both `WindowsFile::DoLock` and `PosixFile::DoLock` acquire the `PENDING` byte
  exclusively before attempting `EXCLUSIVE` from either `SHARED` or `RESERVED`.
- `File::current_lock()` optionally exposes the backend's current `DatabaseLock`
  so `Pager::database_lock()` accurately reflects `DatabaseLock::kPending` when
  an `EXCLUSIVE` upgrade encounters active readers.
- `BEGIN EXCLUSIVE [TRANSACTION]` is supported end-to-end across AST, parser,
  binder, planner, optimizer, `TransactionCoordinator`, and `WriteSession`:
  it acquires `SHARED -> RESERVED -> PENDING -> EXCLUSIVE` before returning
  success, and releases all locks cleanly back to `NONE` if contention exhausts
  retries.

### 2. Deadlock-Aware Busy Handling

- `BusyHandler = std::function<bool(std::uint32_t prior_invocations)>` is shared
  via `vfs.hpp` so `Pager`, `TransactionCoordinator`, `ReadSession`, and
  `WriteSession` use one contract without adding header dependencies.
- `SetBusyTimeout(std::chrono::milliseconds)` installs SQLite's progressive
  backoff handler (`1, 2, 5, 10, 15, 20, 25, 25, 25, 50, 50, 100 ms` via
  `Vfs::Sleep`, capped to remaining timeout).
- Retry rules strictly prevent upgrade deadlocks:
  - **`NONE -> SHARED`** (`Pager::BeginRead`): invokes busy handler and retries.
    If hot-journal recovery gets `kBusy` upgrading to `EXCLUSIVE`, `Pager`
    releases `SHARED` back to `NONE` before calling the busy handler and
    retrying from the start.
  - **Fresh write transaction (`BEGIN IMMEDIATE`, `BEGIN EXCLUSIVE`, or
    autocommit write where `SHARED` was just acquired)**: if `RESERVED` returns
    `kBusy`, `TransactionCoordinator` releases `SHARED` back to `NONE` first,
    invokes the busy handler, and retries from `BeginRead()` so no writer is
    deadlocked by a waiting reader. For `BEGIN EXCLUSIVE`, once `RESERVED` is
    acquired, `Pager::AcquireExclusiveLock` upgrades `RESERVED -> PENDING ->
    EXCLUSIVE` using the shared busy-attempt budget while holding `PENDING` (so
    new readers cannot starve it), rolling back to `NONE` if retries are
    exhausted.
  - **Deferred upgrade (`BEGIN DEFERRED` after a prior read holding `SHARED`)**:
    does **not** invoke the busy handler when `RESERVED` returns `kBusy`; it
    returns `ErrorCode::kBusy` immediately while leaving the deferred read
    transaction intact so the caller can `ROLLBACK` and retry without deadlock.
  - **`RESERVED -> PENDING -> EXCLUSIVE`** (`Pager::EnsureExclusiveLock` during
    `Commit` or `SpillPage`): invokes the busy handler while holding `PENDING`
    so new readers cannot starve the committing writer.
  - If explicit `COMMIT` fails with `kBusy` before the transaction reaches
    `kWriterFinished`, `TransactionCoordinator` keeps the explicit transaction
    open (holding `PENDING`/`RESERVED`) so the caller may either retry `COMMIT`
    once readers drain or issue `ROLLBACK`.

### 3. Thread-Safe Interruption

- `ReadSession` and `WriteSession` own a shared `std::atomic<bool>` interrupt
  flag exposed via thread-safe `Interrupt()` and `is_interrupted()`.
- The flag is checked in busy-wait loops (returning `ErrorCode::kInterrupted`
  immediately instead of sleeping), on statement entry, and periodically inside
  `Vm::Step()` (every 256 instructions).
- Interrupted write statements roll back cleanly through `TransactionCoordinator`
  preserving ACID atomicity; once the interrupted operation finishes, the flag
  clears so subsequent statements succeed normally.

## Consequences

- Multi-connection and multi-process readers and writers coordinate safely
  through the on-disk five-state protocol and interoperate cleanly with pinned
  SQLite 3.54.0.
- The `BusyHandler` and `Interrupt()` primitives directly support Phase 3.2
  (WAL mode) and Phase 4.1 (C API `sqlite3_busy_handler`, `sqlite3_busy_timeout`,
  `sqlite3_interrupt`).
