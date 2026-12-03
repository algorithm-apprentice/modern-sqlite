# ADR-0268: Write-Ahead Logging (WAL) Mode

- Status: Accepted
- Date: 2026-12-03

## Context

Phase 3.1 (`implement-concurrency-locking`) delivered 5-state rollback locking,
busy handling, deadlock-safe retries, and interruption. Rollback mode still
serializes readers against committing writers via `PENDING`/`EXCLUSIVE` locks.
Phase 3.2 (`implement-wal`) adds SQLite 3.54.0 format-compatible Write-Ahead
Logging (WAL) with shared-memory `-shm` WAL-index coordination so readers and a
single writer operate concurrently with snapshot isolation and bidirectional
cross-process interoperability with pinned SQLite 3.54.0.

## Decision

### 1. Pure WAL Format Layer (`storage/journal/wal_format`)

A pure codec module with zero filesystem I/O implements the exact SQLite 3.54.0
binary contracts:

- **WAL file header (32 bytes)**: big-endian magic (`0x377f0682` little-endian
  checksums or `0x377f0683` big-endian checksums), format version `3007000`,
  power-of-two page size (`512..65536`), checkpoint sequence, 8-byte salt
  (`salt1`, `salt2`), and cumulative checksum over bytes `[0..23]`.
- **WAL frame header (24 bytes)**: big-endian `pgno`, `db_size` (non-zero on
  commit frames), verbatim 8-byte salt copied from the WAL header, and
  cumulative checksum over bytes `[0..7]` plus the page payload.
- **WAL-index (`-shm`, 32,768-byte regions)**:
  - Two native-endian 48-byte `WalIndexHeader` copies at offsets `0` and `48`
    (`iVersion = 3007000`, `iChange`, `isInit`, `bigEndCksum`, `szPage` with
    `1 == 65536`, `mxFrame`, `nPage`, `aFrameCksum[2]`, raw 8-byte `aSalt`, and
    native-endian `aCksum[2]` over bytes `[0..39]`).
  - 40-byte `WalCheckpointInfo` at offset `96` (`nBackfill`, `aReadMark[5]`,
    8 opaque lock bytes at offsets `120..127`, `nBackfillAttempted`, padding).
  - Hash tables (`HASHTABLE_NPAGE = 4096`, `HASHTABLE_NPAGE_ONE = 4062`,
    `HASHTABLE_NSLOT = 8192`, hash `(pgno * 383) & 8191`, linear probing).

### 2. WAL Engine (`storage/journal/wal`)

`Wal` coordinates `-wal` file I/O and `-shm` mapping/locking over `Vfs` / `File`:

- **8 SHM lock slots** matching SQLite 3.54.0 (`kWalWriteLock = 0`,
  `kWalCkptLock = 1`, `kWalRecoverLock = 2`, `kWalReadLock(0..4) = 3..7`).
- **Recovery (`RecoverIndex`)**: acquires `WRITE`, `CKPT`, `RECOVER`, and
  `READ_LOCK(1..4)`, scans valid frames sequentially from `-wal` validating
  salts and cumulative checksums, rebuilds `-shm` hash tables, publishes both
  `WalIndexHeader` copies with `SharedMemoryBarrier()`, and initializes
  `WalCheckpointInfo`.
- **MVCC Reader Snapshots (`BeginReadTransaction` / `EndReadTransaction`)**:
  verifies both header copies across a barrier (recovering if uninitialized),
  claims `READ_LOCK(0)` when `nBackfill == mxFrame` or selects/updates a slot in
  `READ_LOCK(1..4)` matching `mxFrame`, and re-verifies the header to prevent
  wrap races. Readers never block writers and writers never block readers.
- **Writer, Savepoints & Rollback**: acquires `WAL_WRITE_LOCK` (returning
  `ErrorCode::kBusy` immediately if the snapshot is stale to prevent upgrade
  deadlocks), restarts the WAL at frame 1 when `nBackfill == mxFrame` and no
  readers hold `READ_LOCK(1..4)`, supports savepoints and full transaction undo
  by rewinding `mxFrame` and cleaning hash entries, and commits atomically via a
  final frame with `db_size = page_count` followed by sync and dual-header publish.
- **Checkpointing**: supports `kPassive`, `kFull`, `kRestart`, and `kTruncate`
  modes, backfilling unique latest frames in ascending page-number order up to
  `mxSafeFrame`, syncing the main DB, updating `nBackfill`, and truncating
  `-wal` on `kTruncate`.
- **Last-Connection Close**: attempts non-blocking `DatabaseLock::kExclusive` on
  the main database file; if acquired, checkpoints remaining WAL frames, deletes
  `-shm` and `-wal`, and releases the database lock.

### 3. Pager, Coordinator & Session Integration

- `Pager` automatically attaches `Wal` when opening a database with header
  `read_version == 2 && write_version == 2` (holding `DatabaseLock::kShared` on
  the main database file for the duration of attachment, matching SQLite 3.54.0).
- `WindowsVfs::AttachSharedMemory` permits read-only main database handles to
  attach `-shm`, aligning `ReadSession` WAL support across Windows and POSIX.
- `Pager`, `TransactionCoordinator`, and `WriteSession` expose journal-mode
  switching (`kDelete <-> kWal`), manual WAL checkpointing, auto-checkpoint
  threshold configuration (default `1000` frames), and `journal_mode()`.

## Consequences

- Full concurrent MVCC reads + single writer without reader/writer blocking.
- Bit-for-bit on-disk `-wal` and live `-shm` compatibility with SQLite 3.54.0.
- Clean hook points for Phase 2.3 `PRAGMA journal_mode` and `PRAGMA wal_checkpoint`.
