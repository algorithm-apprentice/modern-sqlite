# ADR-0282: WAL Page-Level Optimistic Concurrency (`BEGIN CONCURRENT`)

## Context

In standard SQLite WAL mode, all write transactions serialize on a single
`WAL_WRITE_LOCK` from their first write statement (or `BEGIN IMMEDIATE`) until
`COMMIT`. On modern multi-core hardware, this prevents concurrent writers that
modify disjoint tables or disjoint B-tree pages from executing parsing,
planning, index lookups, and B-tree page mutations in parallel.

Modern SQLite's layered architecture (`Wal` -> `Pager` -> `TransactionCoordinator`
-> `WriteSession`) isolates per-connection dirty pages in `PageCache` and maps
the standard SQLite `-shm` `aPgno[]` frame table in shared memory. This enables
page-level optimistic concurrency control (OCC) while preserving 100% SQLite
3.54.0 on-disk database, `-wal`, and `-shm` format compatibility.

## Decision

1. **Syntax & Mode:**
   - Support `BEGIN CONCURRENT [TRANSACTION]` as a contextual transaction mode
     (`BeginTransactionMode::Concurrent` -> `TransactionMode::Concurrent`),
     leaving `concurrent` a non-reserved identifier and keeping
     `sqlite3_keyword_count()` unchanged.
   - On non-WAL databases, read-only connections, empty (0-page) databases, or
     attached secondary databases, degrade cleanly to standard `Deferred` write
     locking so multi-database atomicity and initialization semantics remain
     unchanged.

2. **Snapshot Pinning & Page-Set Tracking:**
   - When `BEGIN CONCURRENT` begins on a WAL database, `Pager` arms concurrent
     tracking before the first statement and acquires a `READ_LOCK(1..4)` slot
     (skipping `READ_LOCK(0)`), which prevents concurrent checkpoints or WAL
     restarts from invalidating the transaction's WAL frame range.
   - All page reads and page writes during the transaction record touched
     snapshot pages (`2..snapshot_page_count`) in a per-transaction `PageBitvec`
     plus explicit `read_page1` / `wrote_page1` flags. Cache-peek and
     unpinned-borrow shortcuts are disabled while tracking is active so no page
     access bypasses tracking.
   - Writes enter `Pager` without acquiring `WAL_WRITE_LOCK`. Dirty pages remain
     isolated in the connection's private `PageCache` (no mid-transaction WAL
     spills). `SAVEPOINT`, `ROLLBACK TO`, `RELEASE`, and statement-level abort
     rollbacks operate via lazy copy-on-write in-memory page snapshots.

3. **Atomic Commit Validation & Publishing:**
   - Read-only `BEGIN CONCURRENT` transactions commit without acquiring
     `WAL_WRITE_LOCK`.
   - Modifying transactions acquire `WAL_WRITE_LOCK` at `COMMIT` (honoring
     `busy_timeout` / `busy_handler` for transient lock contention) and inspect
     intervening committed WAL frames `(snapshot_max_frame, live_max_frame]` in
     `-shm`:
     - Any WAL reset/restart, salt mismatch, database shrinkage
       (`live.page_count < snapshot_page_count`), or dual page-count resize
       (`image_size_changed && live.page_count != snapshot_page_count`) aborts
       validation with `SQLITE_BUSY_SNAPSHOT` (517).
     - Any overlap between intervening written pages (`>= 2`) and the
       transaction's combined read + write page set aborts with
       `SQLITE_BUSY_SNAPSHOT`, preventing both write-write anomalies and
       read-write write skew (Serializable Snapshot Isolation).
     - If another transaction modified Page 1, commit succeeds only if this
       transaction neither read nor dirtied Page 1 nor changed `page_count`, and
       live Page 1 preserves `schema_cookie`, `schema_format`, `text_encoding`,
       `write_version`/`read_version`, `largest_root_page`, `incremental_vacuum`,
       `user_version`, and `application_id`.
   - On conflict, `WAL_WRITE_LOCK` is released without mutating `-wal`, leaving
     the transaction open for explicit `ROLLBACK` (matching SQLite's
     `begin-concurrent` contract).
   - On validation success, `Wal` advances its write tail to `live`, appends all
     dirty pages as standard SQLite 3.54.0 WAL frames with
     `db_size = max(live.page_count, current_page_count)`, publishes the updated
     WAL-index header, and evicts clean pages from `PageCache` if intervening
     commits occurred so subsequent reads observe all committed changes.

## Consequences

- Concurrent writers touching disjoint tables or disjoint B-tree pages execute
  SQL and B-tree mutations in parallel across CPU cores and commit cleanly into
  standard SQLite 3.54.0 WAL files verified by upstream `PRAGMA integrity_check`.
- Non-concurrent (`DEFERRED`, `IMMEDIATE`, `EXCLUSIVE`) transactions incur zero
  algorithmic change and negligible branch overhead.
