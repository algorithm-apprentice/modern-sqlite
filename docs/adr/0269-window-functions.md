# ADR-0269: SQL Window Functions

- **Status:** Accepted
- **Date:** 2026-12-04

## Context

Phase 5.1 of the V1.0 roadmap calls for SQLite 3.54.0-compatible SQL window
functions: `OVER (...)`, named `WINDOW` clauses with chaining, `PARTITION BY`,
`ORDER BY` (including `ASC`/`DESC`, `NULLS FIRST`/`NULLS LAST`, and collations),
`ROWS`/`RANGE`/`GROUPS` frames with all five bound kinds and all four `EXCLUDE`
modes, `FILTER (WHERE ...)`, all 11 built-in window functions (`row_number`,
`rank`, `dense_rank`, `percent_rank`, `cume_dist`, `ntile`, `first_value`,
`last_value`, `nth_value`, `lag`, `lead`), and all built-in aggregate functions
as window functions (`count`, `sum`, `total`, `avg`, `min`, `max`,
`group_concat`, `string_agg`).

Window functions evaluate after `FROM`, `WHERE`, `GROUP BY`, and `HAVING`, and
before outer projection, `DISTINCT`, compound set operations, outer `ORDER BY`,
and `LIMIT`/`OFFSET`. They must compose cleanly with aggregates inside window
arguments/clauses, multiple distinct `OVER` specifications in the same `SELECT`,
correlated subqueries, derived tables, and CTEs without duplicating lowering
logic across all six read-plan execution modes.

## Decision

1. **Syntax & AST (`syntax`):**
   - Represent `OVER name` / `OVER (...)` as an optional `WindowSpecification`
     on `FunctionCallExpression` and `WINDOW name AS (...)` definitions on
     `SelectCore`.
   - Preserve contextual lexing for `WINDOW`, `OVER`, and `FILTER` so ordinary
     identifier usage remains valid.

2. **Binder Rewrite (`binder`):**
   - Allow window functions only in `SelectCore` result columns and
     non-compound `ORDER BY` terms. Reject nested window functions, window
     functions inside aggregates, `DISTINCT` or argument `ORDER BY` on window
     functions, `FILTER` on non-aggregate window functions, `RANGE` with offset
     bounds unless `ORDER BY` has exactly one expression, illegal named-window
     overrides, aliased window references outside permitted scopes, and window
     functions in recursive CTE steps.
   - In `FinishSelectQueryCore`, rewrite any `SelectCore` containing one or more
     window invocations into two nested materialized `BoundQuery` nodes
     following the existing `BoundRecursiveQuery` pattern:
     - `input_query`: executes the original `FROM`, `WHERE`, `GROUP BY`,
       `HAVING`, and aggregates, outputting deduplicated pass-through terminals
       followed by every window invocation's partition keys, order keys,
       arguments, and optional `FILTER` predicate.
     - `window_query` (`BoundQuery::window`): wraps `input_query` and produces
       `[pass_through..., window_results...]`.
     - The outer `SelectCore` replaces its `FROM` with a single
       `BoundSourceKind::kSubquery` referencing `window_query`, rewriting outer
       terminals, window calls, and outer correlated subquery captures to column
       references on that source while preserving `DISTINCT`, outer `ORDER BY`,
       `LIMIT`/`OFFSET`, and compound operators unchanged.

3. **Planner, Optimizer, Bytecode, Lowering & VM:**
   - Add `LogicalWindowNode` and `PhysicalWindowNode` mirroring
     `LogicalRecursiveNode` and `PhysicalRecursiveNode`.
   - Add a typed `WindowDescriptor` table and a single verified
     `EvaluateWindowInstruction` to `BytecodeProgram`.
   - `PlanLowerer::EmitWindowMaterialization` materializes `input_query` into a
     sealed `kMaterialized` ephemeral relation, evaluates any constant frame
     offset expressions into contiguous bound registers, executes
     `EvaluateWindowInstruction` to populate the caller's `output_relation`, and
     closes `input_relation`.
   - `Vm::Impl::Execute(EvaluateWindowInstruction)` groups invocations by
     `(partition_by, order_by)` key signature, stably sorts each distinct group
     using SQLite collations and null placement, partitions and identifies peer
     groups, validates frame offsets on non-empty input, evaluates built-in and
     aggregate window functions (using non-destructive
     `AggregateFunction::CurrentValue` for O(M) `UNBOUNDED PRECEDING` frames),
     and appends `[pass_through..., window_results...]` to `output_relation`.

## Consequences

- Window functions compose automatically with joins, indexes, `GROUP BY`,
  `HAVING`, `DISTINCT`, `ORDER BY`, `LIMIT`/`OFFSET`, compounds, derived tables,
  CTEs, and correlated subqueries with minimal cross-layer surface area.
- Multiple distinct `OVER` specifications in one `SELECT` execute in a single
  window stage without multi-level subquery rewriting.
- Layer boundaries remain strictly acyclic: bytecode and VM hold only typed
  column indices, symbols, and enums with no AST, binder, or planner types.
