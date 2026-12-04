# ADR-0277: Core `PRAGMA` Statements

## Status

Accepted

## Context

Phase 2.3 requires SQLite 3.54.0-compatible core `PRAGMA` statements for schema
introspection, database integrity verification, and storage/header control:
- Introspection: `table_info`, `table_xinfo`, `index_list`, `index_info`,
  `index_xinfo`, `foreign_key_list`, `table_list`, `database_list`.
- Integrity verification: `integrity_check`, `quick_check`.
- Storage, journal & database header controls: `journal_mode`, `wal_checkpoint`,
  `wal_autocheckpoint`, `synchronous`, `page_size`, `cache_size`, `page_count`,
  `freelist_count`, `user_version`, `schema_version`, `application_id`,
  `encoding`, `busy_timeout`.
- Existing connection controls: `foreign_keys`, `defer_foreign_keys`,
  `foreign_key_check`, `recursive_triggers`, plus SQLite-compatible silent
  no-op for unrecognized `PRAGMA` names.

## Decision

1. **Cache, Pager & Transaction Controls**:
   - Add `PageCache::SetCapacityPages(std::size_t)` to dynamically resize and
     evict clean pages when `PRAGMA cache_size` changes.
   - Add `SynchronousMode` (`kOff`, `kNormal`, `kFull`, `kExtra`),
     `Pager::SetEmptyDatabasePageSize(ByteCount)`,
     `Pager::SetCacheCapacityPages(std::size_t)`,
     `Pager::SetSynchronousMode(SynchronousMode)`, and typed 32-bit header
     writers `Pager::SetUserVersion`, `Pager::SetSchemaCookie`, and
     `Pager::SetApplicationId` (exposed through `TransactionCoordinator` and
     `TransactionWriter`).

2. **Binder (`BoundPragma`)**:
   - Extend `BoundPragmaKind` and `BoundPragma` (`bool_value`, `int_value`,
     `text_value`, `target_name`, `has_argument`, `schema_qualified`) to bind
     all core PRAGMAs and map unrecognized PRAGMAs to `BoundPragmaKind::kNoOp`.

3. **Dedicated Session Execution Module (`src/session/write_session_pragma.{hpp,cpp}`)**:
   - Extract all `PRAGMA` result-column metadata and execution out of
     `src/session/write_session.cpp` into `write_session_pragma.{hpp,cpp}`.
   - Implement live `integrity_check` and `quick_check` directly over the active
     `Pager`, `BtreeDatabase`, and `CatalogSnapshot` layers (preserving strict
     acyclic layering without depending on `diagnostics`), verifying header
     invariants, freelist trunk/leaf chains, B-tree page structure, cell
     ordering, uniqueness, overflow chains, unreferenced pages, `NOT NULL`,
     `CHECK`, `STRICT` types, and (for full `integrity_check`) secondary index
     entry parity.
   - Match SQLite 3.54.0 row schemas, LIFO ordering (`index_list`,
     `foreign_key_list`), generated-column filtering (`table_info` vs
     `table_xinfo`), `DEFAULT` outer-parenthesis stripping, view column
     introspection, transactional header updates (`user_version`,
     `schema_version`, `application_id`), and active-transaction guards
     (`synchronous`, `journal_mode`).

## Consequences

- Completes all remaining Phase 2.3 SQL features in `ROADMAP.md`.
- Shrinks `src/session/write_session.cpp` by delegating all PRAGMA logic to a
  dedicated, modular translation unit.
- Intentional scope boundaries (recorded in `docs/known-divergences.md`):
  `PRAGMA journal_mode` supports `delete` and `wal` modes (unrecognized or
  unsupported modes return the unchanged current mode); `PRAGMA synchronous`
  validates, stores, and reports the SQLite safety level while actual filesystem
  flushes continue to use the pager's safe `SyncMode::kNormal` durability path.
