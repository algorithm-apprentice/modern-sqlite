# ADR-0283: Zero-Copy C++23 Public Database Facade and Connection Pool

- **Status:** Accepted
- **Date:** 2026-12-11
- **Release:** `v1.7.0`

## Context

Modern SQLite already provides a drop-in C11 SQLite 3.54.x API (`sqlite3.h`, 265 exported symbols) and a low-level internal session layer (`WriteSession` / `WriteStatement`). However, C++23 application developers embedding Modern SQLite directly should not have to choose between raw C handles or verbose manual `Prepare`/`Bind`/`Step`/`Finalize` loops.

## Decision

Introduce a first-class, header-only C++23 embedded facade in the `api` layer, installed under the public include root alongside `modern_sqlite::modern_sqlite`:

- **`include/modern_sqlite/database.hpp`**:
  - `Database`: move-only RAII connection (`Open`, `OpenInMemory`, `Execute`, `Prepare`, `Query<Cols...>`, `QueryRow<Cols...>`, `QueryScalar<T>`, `QueryAll<Cols...>`, `BeginTransaction`, `BeginConcurrent`, `BeginSavepoint`, `WithTransaction`, `WithConcurrentRetry`, `CreateFunction`).
  - **Zero-copy streaming with compile-time lifetime safety**: `QueryRange<Cols...>` satisfies `std::ranges::input_range` and permits zero-copy `std::string_view` and `ByteView` column decoding (`SqlReadable`), while materializing APIs (`QueryAll`, `QueryRow`, `QueryScalar`) constrain on `SqlOwningReadable` so returning a dangling view into a finalized statement is a compile-time error.
  - **Typed error propagation (`Result<T>` / `Status`)**: zero exceptions thrown across the API boundary; `std::bad_alloc` inside convenience helpers maps cleanly to `Error::OutOfMemory()`.
  - **RAII transactions & optimistic MVCC retries**: `Transaction` (including `TransactionMode::Concurrent` for WAL `BEGIN CONCURRENT`) and SQL-escaped `Savepoint` roll back automatically on scope exit, and `WithConcurrentRetry` retries `Busy`/`Locked` (including `SQLITE_BUSY_SNAPSHOT`) with bounded exponential backoff.
  - **Type-safe lambda scalar UDFs**: `Database::CreateFunction` deduces arity, parameter types, and return types (`T`, `std::optional<T>`, `Result<T>`) directly from C++23 lambdas without manual `void*` plumbing.
- **`include/modern_sqlite/connection_pool.hpp`** (also included by `database.hpp`):
  - `ConnectionPool` and RAII `PooledConnection` backed by a `std::shared_ptr<PoolState>` so leases that outlive the pool close cleanly with zero use-after-free.
  - Opens new connections outside the pool mutex, enforces bounded `max_connections` and `acquire_timeout`, rejects multi-connection `:memory:` footguns, and automatically executes `ROLLBACK` before returning any connection left in an uncommitted transaction.

## Layering & Compatibility

Both headers belong strictly to the top `api` layer (enforced by `tools/check_engineering_discipline.py`), depend only on `base`, `platform`, `runtime`, and `session`, contain zero C API symbol coupling, and require strict portable C++23 (Clang, GCC, AppleClang, MSVC `/W4 /WX`).

## Consequences

- C++23 callers linking `modern_sqlite::modern_sqlite` gain ergonomic, zero-copy, exception-free database access and multi-core WAL pooling with a single `#include <modern_sqlite/database.hpp>`.
- Existing `WriteSession`, `ReadSession`, and C11 `sqlite3.h` contracts remain 100% unchanged.
