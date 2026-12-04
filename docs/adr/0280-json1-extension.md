# ADR-0280: SQLite 3.54.0 JSON1 Extension and `->` / `->>` Operators

- **Status:** Accepted
- **Date:** 2026-12-05
- **Supersedes / Extends:** ADR-0279 (Virtual Tables and Table-Valued Functions)
- **Roadmap Node:** Phase 5.2 Part 2 (`implement-extensions`)

## Context

SQLite 3.54.0 ships JSON1 as a built-in extension providing JSON/JSON5 parsing,
canonical serialization, path extraction and mutation functions, JSON aggregate
builders, the `->` and `->>` extraction operators, and the eponymous
table-valued functions `json_each` and `json_tree`.

Phase 5.2 Part 1 (ADR-0279) established the pure runtime virtual table contract
and built-in eponymous TVF execution path. Building JSON1 cleanly inside the
`runtime` layer with minimal syntax/binder wiring preserves strict acyclic
layering without adding any VM opcodes or planner nodes.

## Decision

1. **`SqlValue` JSON Subtype (`'J'`):**
   - `SqlValue` encodes subtype `'J'` (`kJsonSqlValueSubtype`) via two
     zero-overhead `LogicalValue` variant alternatives (`JsonText` and
     `BorrowedJsonText`), preserving `sizeof(SqlValue)` and
     `sizeof(BoundExpression) == 112` with no extra fields. It is propagated
     through moves, clones, and register copies (`SqlValueAccess::BorrowStable`
     / `Copy`), and cleared on value overwrites, casts, and persistent record
     encoding.
   - JSON-producing functions (`json`, `json_array`, `json_object`,
     `json_quote`, `json_insert`, `json_replace`, `json_set`,
     `json_array_insert`, `json_remove`, `json_patch`, `->`, `json_group_array`,
     `json_group_object`, and array/object results of `json_extract`/
     `json_each`/`json_tree`) stamp subtype `'J'` so nested builders embed
     values as JSON rather than double-quoting them as strings. Matching SQLite
     3.54.0, `->>` and `json_pretty` return plain TEXT without subtype `'J'`.

2. **`->` and `->>` Operators:**
   - The lexer already tokenizes `->` (2 bytes) and `->>` (3 bytes) as
     `TokenKind::kPointer`.
   - The parser maps `TokenKind::kPointer` to `BinaryOperator::kJsonExtract` /
     `BinaryOperator::kJsonExtractText` at `kConcatenateBinding` (left-associative,
     matching SQLite's `%left CONCAT PTR.`).
   - `StatementBinder::FinishBinaryBinding` desugars them directly into
     `BoundScalarCallExpression` invocations of the built-in scalar functions
     `"->"` and `"->>"`, requiring zero optimizer, lowering, bytecode, or VM
     changes.

3. **Arena-Backed JSON/JSON5 Engine (`src/runtime/json1_*`):**
   - `src/runtime/json1_core.cpp`: Arena-backed `JsonDocument` with explicit
     nesting ceiling (`kJsonMaxDepth = 1000`), strict RFC 8259 and JSON5 parser
     with 1-based byte error offsets, canonical & pretty serializers, SQLite
     path evaluator (`$.key`, `$."quoted"`, `$[N]`, `$[#]`, `$[#-N]`), in-place
     mutators, and RFC 7396 `json_patch`.
   - `src/runtime/json1_functions.cpp`: 19 built-in scalar functions (`json`,
     `json_valid`, `json_error_position`, `json_pretty`, `json_array`,
     `json_object`, `json_array_length`, `json_type`, `json_quote`,
     `json_extract`, `->`, `->>`, `json_insert`, `json_replace`, `json_set`,
     `json_array_insert`, `json_remove`, `json_patch`) plus `json_group_array`
     and `json_group_object` aggregates (supporting `GROUP BY`, `FILTER`,
     `ORDER BY`, `DISTINCT`, and window frames).
   - `src/runtime/json1_vtab.cpp`: Eponymous TVF modules `json_each` and
     `json_tree` with SQLite's exact 10-column schema (`key, value, type, atom,
     id, parent, fullkey, path, json HIDDEN, root HIDDEN`), `BestIndex` EQ
     pushdown with `omit = true`, and iterative depth-first traversal.

## Consequences

- Full text JSON1 + JSON5 parity with SQLite 3.54.0, including correlated
  lateral joins over `json_each` / `json_tree` and C API visibility.
- Zero new bytecode instructions or layer dependencies; `CoreVirtualTableRegistry`
  remains lazily initialized for non-virtual-table queries.
- Binary JSONB (`jsonb*`) remains out of scope for this slice and is tracked
  separately if needed.
