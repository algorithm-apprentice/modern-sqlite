# ADR-0265: Deferred Aggregate DISTINCT Shape

- Status: Accepted
- Date: 2026-11-15
- Module graph node: `implement-advanced-sql`
- Corrective predecessor: PR #337 main `9f081cd1`, held at ledger430
- Last qualified predecessor: PR #336 main `52523723`
- Related contracts: ADR-0059/0106/0111/0160/0192/0263/0264

## Confirmed regression and delivery hold

PR #337 moved LIMIT names before body binding but left an aggregate
value requirement inside that early traversal:

```sql
SELECT missing_result
LIMIT (SELECT group_concat(DISTINCT column1, ',') FROM t);
```

Pinned SQLite and qualified PR #336 report the missing outer column and
request schema validation. PR #337 instead reports that a DISTINCT aggregate
requires exactly one argument, without the schema request. Replacing the
outer result with `absent_result()` gives a second diagnostic regression.

Eight fresh native/predecessor/current controls retain both facades and
verified observer/library identities. Required malformed DISTINCT still
fails; valid one-argument DISTINCT and genuine missing argument names remain
controls. Child-WHERE, OFFSET and ignored-inner-query cases additionally
retain related pre-existing differences, not newly introduced regressions.
Ten separate prepare/step/reset controls cover required EXISTS, WHERE0,
nullary DISTINCT, ignored nested LIMIT, valid DISTINCT and comparison/modifier
names. Normalized error protocols are not proof of equal diagnostic ownership.

[The public delivery hold](https://github.com/algorithm-apprentice/modern-sqlite/pull/337#issuecomment-6886827654)
records independent `MainQualificationBlocked` acceptance. Original source
and main CI successes remain real historical executions, but neither
qualifies the known-bad main. Preserve the source references and four
stashes; use a normal corrective successor, never reset or rewrite main.

## Completed bounded mechanism and owner map

Native locations refer to the manifest-pinned amalgamation.

| Responsibility | Native / existing Modern owner |
|---|---|
| Function lookup, registered arity and aggregate permission | `resolveExprStep:111575-111835`; `BeginFunctionBinding`, `BeginAggregateBinding` |
| Complete SELECT names before source types and generation | `resolveSelectStep:112314-112575`, `sqlite3SelectPrep:155992-156010`, `sqlite3Select:157214-157217` |
| DISTINCT argument-count requirement | `resetAccumulator:156196-156217`; current unconditional `FinishAggregateCall` check |
| DISTINCT and ordered modifier construction | `resetAccumulator:156209-156256`; `BuildAggregateModifierRegisterLayout`, `AddAggregateModifierDescriptors` |
| Existing early LIMIT name scope and late values | `BindLimitNames`, `ValidateLimitValues`, `ValidateExpressionSyntax` |
| Real argument/query/aggregate ownership | `AggregateBindingWork`, `PendingAggregateInvocation`, `BoundAggregateInvocation`, `QueryBindingScope` |
| Comparison-name completion and temporary retirement | ADR-0263's `BindingPurpose::ComparisonNames`, binding continuation and arena checkpoint |
| Existing mutation value-failure handling | `BindError::value_requirement`, `BindMutationRhs`, `RunUpdate` |
| Unrequested child layout versus requested descriptors | `PrepareSubqueryFrames`, `AddReadDescriptors`, `EmitSubqueryBodies` |
| Last required DISTINCT descriptor boundary | `BuildAggregateDistinctDescriptor` |
| Typed late value causes | `MaterializeBoundLiteral`, `PlanLoweringError::cause`, `MaterializeLiteralConstant` |

The native check is not registered function arity: `group_concat` accepts
two arguments. DISTINCT's single-key requirement is checked when an
accumulator is generated. A result projection may be unused while its
aggregate program is still required, as in direct aggregate EXISTS.
Conversely, an entirely unrequested scalar child need not generate that
accumulator at all.

Modern already separates binder-wide `binding_only_` from per-expression
`requires_value`, and comparison names have their own explicit purpose.
The unconditional DISTINCT check bypasses those existing distinctions.
The current lowerer separately treats an invalid DISTINCT argument count as
an internal descriptor failure. Once names may retain this deferred value
requirement, reaching that condition is an expected SQL error, not evidence
of an invalid source/query identity.

## Decision

### One shared DISTINCT argument validator

Extract the existing single-argument rule and diagnostic into one binder-layer
validator taking the actual argument count and source span. Reuse it in
ordinary required aggregate binding and at the existing lowerer DISTINCT
descriptor boundary. Return the existing `kWrongFunctionArity` diagnostic
with `value_requirement` set. Do not change registered-function lookup,
ordinary arity, aggregate misuse, wildcard classification or modifier names.

This helper validates SQL DISTINCT shape, not a runtime aggregate's ordinary
argument contract. It adds no registry, owner, expression walk, public
placeholder, diagnostic-priority table or cached error.

### Keep name-only binding free of this value requirement

`FinishAggregateCall` applies the validator only for executable-purpose
binding when binder-wide binding-only mode is inactive. Ordinary early LIMIT
names and comparison-name trials do not enforce the DISTINCT shape.
Use the existing purpose and mode; do not introduce a new compatibility flag.

Do not gate the check merely on `requires_value` or whether the aggregate
result is projected. An executable aggregate may still require its
accumulator when its result column is ignored. Preserve that required EXISTS
and WHERE0 behavior.

Name-only binding retains the actual function, DISTINCT flag and every real
argument in the existing invocation. It must not truncate arguments,
substitute a one-argument call, fabricate a value, clear an error or lose
source/query ownership. This is a named invocation with a deferred value
requirement, not permission to emit an invalid DISTINCT relation.

The existing late LIMIT syntax-value validation remains the required check
for an executable LIMIT child. It runs through the same real name scopes and
canonical temporary-copy retirement already accepted by ADR-0264. No new
validation traversal or retry is added. Existing required alias and mutation
value handling uses the same typed value-error classification.

### Preserve an explicit error at actual descriptor demand

The lowerer's existing DISTINCT descriptor boundary calls the same validator.
A malformed deferred invocation produces a typed lowering value error owning
the original `BindError`, not `kInternalInvariant`.
Keep invalid collation/owner indices as structural invariant failures.

Reuse the existing tagged, cold-owned binding cause; add an explicit lowering
error category for this aggregate value requirement. Factor the existing
literal-cause construction only as needed so both consumers share that
conversion. Preserve literal diagnostics and the error carrier's footprint.
Do not add a second inline error, broad catch or success-shaped fallback.

Keep child layout preparation, actual descriptor-demand selection, aggregate
strategies, relation formats and runtime opening/reset/cleanup unchanged.
Unrequested named children must not acquire a new generation request merely
to validate their deferred shape. A reached required descriptor cannot be
published with an invalid DISTINCT count.

## Focused proof and scope

After independent design acceptance, first add an owning binder regression
for the outer missing-column/function cases and observe the original wrong
diagnostic/schema effect. Add only directly coupled focused cases:

- argument, WHERE, OFFSET and modifier names versus deferred DISTINCT shape;
- zero, one and two arguments, preserving required direct aggregate EXISTS;
- an entirely unrequested named child retaining its real arguments across
  owner moves and normal compilation, without requesting a new accumulator;
- required malformed shape, valid DISTINCT rows and prepare/reset/reuse;
- typed value-error propagation and existing allocation-prefix cleanup.

The complete accepted fast-unit baseline and existing 608-sample allocation/
lifetime population are available for the unchanged predecessor source.
Replay them with exact source identities and report added preparation work
honestly. Retain the original LIMIT and comparison populations, default
Windows stack/depth boundaries and all existing ceilings and deadlines.
Use owning binder/lowerer OOM tests; no new testing framework is needed.

Run the actual selected local closing union, required hosted gates and
independent exact-source review. A normal squash successor and separately
qualified actual main must close this delivery hold before retiring either
approved source reference.

This correction supersedes only the eager DISTINCT shape check within
ADR-0264's name-only entry and the classification of its deferred value
failure. It does not implement general SELECT name/value separation,
right-to-left core binding, adjacent-width scheduling, ON ordering or
whole-generator error arbitration. It does not admit IN or complete node43.
