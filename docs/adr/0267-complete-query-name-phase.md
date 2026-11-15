# ADR-0267: Complete Query Name Phase

- Status: Accepted
- Date: 2026-11-15
- Module graph node: `implement-advanced-sql`
- Prerequisite: MainQualified PR #339, main `67599bd`, ledger447/448
- Design review: accepted at documentation tree `c530f7b5`
- Performance revision: independently accepted; implementation qualification pending
- Related contracts: ADR-0092/0106/0111/0160/0192/0263/0264/0265/0266

## Confirmed boundary

The refreshed fifty-six-case population on qualified main has twenty-one
matches and thirty-five diagnostic/schema-effect differences. All fifty-six
native observations are fresh; the 112 current read/write observations agree.
No result changed from the preceding phase matrix. This population is not an
exhaustive remaining-task count.

These statements require complete names before ordinary value errors:

```sql
SELECT 0x10000000000000000, missing_result;
SELECT 0x10000000000000000 UNION ALL SELECT missing_right;
SELECT (SELECT 1,2) UNION ALL SELECT missing_right;
SELECT absent_result() + missing_result;
```

Native reaches the missing name and its schema-check request. Current binding
can stop at the preceding literal, scalar-width or function error. The
inverse compound controls and the separate comma-separated result-list
failure boundary already match and must remain correct.

ADR-0266 repairs the deferred-replay lifetime defect found while reviewing an
earlier name-root proposal. That proposal was never accepted or implemented.
This decision reconsiders the name/value boundary without publishing a new
global literal representation or changing the public query model.

## Completed phase and ownership inventory

Native locations refer to the manifest-pinned `sqlite3.c`; Modern locations
refer to `src/binder/bound_select.cpp` on `67599bd`.

| Responsibility | Native / canonical Modern owner |
|---|---|
| Construct and prepare sources before names | `sqlite3SelectPrep:155992-156010`; `InitializeCommon:2543-2575`, `PrepareSources:3876-3901` |
| Complete SELECT names before generation | `resolveSelectStep:112314-112575`, `sqlite3Select:157150-157217`; `RunSelect:1767-1785`, `BindQueryWithSourceTypeInfo:3903-3960` |
| Ordinary callback and list stopping | `resolveExprStep:111422-111933`, `sqlite3ResolveExprListNames:112669-112717`; ADR-0264's `OrdinaryNameState` and existing expression continuations |
| Query identity and original parent | `BindSubquery:4380-4434`; one append-only query arena, checked IDs and scoped query scratch |
| Borrowed definition names versus semantic parent | ADR-0092 `NameScopeView`, `SaveQueryScope` and `RestoreQueryScope`; ADR-0266's retained replay prefix |
| Temporary expression binding and query-cache suffix | `BindExpressionTemplateCopy:9713-9763`, `ValidateExpressionSyntax:9776-9797`; existing statement arena checkpoint |
| Deferred value requirements | `BindLiteral`, `RequireCollation:11313-11322`, `BindSubquery` scalar adaptation, ADR-0265 DISTINCT-shape validator |
| Alias value proof state | `ValidateResultDefinition:9809-9838`, `ValidateResultDefinitionsInSyntaxOrder:9840-9877`, `BindAliasReference` |
| Name-root source metadata | ADR-0192; `ValuesTypeInfoScope`, `RequireValuesSourceTypes:3499-3558` and constructor/chunk work indices |
| Constructor roots outside later checkpoints | `PrepareConstructionValuesRow:6976-7028`, `ConstructValuesRow:7031-7097`; cached syntax bindings and native generation roots |
| DML name-root boundary | `BindSubquery::mutation_query`; existing INSERT/UPDATE/DELETE owners and UPDATE value-error handling |

The source preparation cache owns catalog definitions and syntax-derived
source metadata, not a second bound query model. Constructor bindings and
parameter assignment precede the proposed temporary phase. Query scope
restoration and arena retirement remain separate operations: the original
active query must be restored before retiring captures and arena suffixes.

## Decision

### Qualify complete names before the existing executable binding

At the two existing name-root entries -- a top-level SELECT and an outermost
SELECT reached from a mutation -- run one complete names-only qualification
through the canonical binder before the root's existing ordinary binding.
Keep construction and source preparation earlier.

Use one real temporary query identity in the existing statement arena.
Its destination and parent are the original query's destination and parent.
Its outward names start at the original query's outward name chain, not at
the original query's own namespace. Do not invent an expression ID, synthetic
SQL, placeholder query, alternate arena or copied syntax tree.

Enter the existing ordinary-name context and binder-wide `binding_only_`
mode. Arguments, modifiers and nested SELECTs use that same context.
Function/identifier callbacks and native list-abort boundaries remain in the
existing expression continuation owner. Required name, arity, permission and
structural errors remain errors; ordinary literal, collation, scalar-width
and DISTINCT value requirements remain inactive.

On successful complete names, drain source-type obligations at the existing
name-root boundary. A source-type failure returns there before ordinary value
binding. Do not defer mutation-child source types until the whole mutation
finishes, and do not fold constructor-owned early errors into this phase.

Restore the caller's active query and scratch, then retire the temporary
query/core/expression/aggregate/capture suffix and its fresh query-cache range.
Keep schema-check provenance, immutable syntax, source preparation,
constructor roots and parameter assignment intact. Every error and allocation
exit follows those same owners; no temporary name view may escape.

Only after successful qualification continue the original root's existing
binding path. That result is the published model. Preserve ordinary required
literal materialization, early LIMIT-name owner identities, actual alias
copies, value validation, aggregate finalization and lowering contracts.
Existing ignored-value token representations remain limited to their existing
consumers; this slice does not turn every published literal into a token.

This is a fixed names-before-values phase, not a value attempt followed by a
retry or a priority choice between errors. It reuses one syntax-to-bound
implementation for distinct phases. It narrowly extends ADR-0160's
single-successful-binding rule to one root-name qualification followed by
the unchanged published binding; it does not authorize duplicate executable
value materialization or arbitrary successful retries.

### Share scope and cache lifetime operations

Extract the existing checked query admission, scoped query restoration and
query-binding-cache suffix operations for use by both ordinary subqueries/
template copies and the temporary root. Do not duplicate those algorithms
inside the new phase.

Nested SELECTs within the temporary name root contribute to it; they do not
start another complete-root qualification. Existing expression value
validation likewise must not recursively start a new name phase. Use the
existing explicit ordinary-name/value-validation contexts to distinguish
these entries, not the validated-template depth flag or SQL-text heuristics.

Preserve the original definition and consumer depth admissions. The temporary
name pass does not grant a new depth exemption, and the published pass keeps
its current checks. Keep the ordinary non-root/direct-leaf paths free of a
new per-child name-root loop frame.

During ordinary names-only qualification, alias/result-definition value
validators must neither demand values nor set `value_checked` for unchecked
syntax. The subsequent ordinary binder remains responsible for actual value
proofs. This must not suppress required GROUP/ORDER/alias values in an
executed EXISTS or other real consumer.

### Keep traversal changes separate

Retain current core direction, structural width admission and ON scheduling
in this first correction. It closes the selected root-name/value differences,
not all thirty-five observations. Core direction/adjacent width and combined
WHERE/ON continuation each require their own accepted source map and TDD.
Do not reverse the existing mixed loop or introduce a second name walker.

## Acceptance and bounded delivery

Review this design before production changes. Record focused owning reds for
the four selected controls and retain their inverse/list controls. Cover
metadata-before-value errors, eager constructors, alias value proof state,
required/ignored LIMIT and aggregates, query-cache isolation, parent/capture
ownership, moves/reset and shared read/write results.

Use the qualified 608 historical allocation samples and 128 replay-lifetime
samples as the starting evidence. Measure the additional temporary name
work, peak ownership and complete retirement explicitly; neither allocation
neutrality nor a speedup is claimed. Add bounded nested-root controls that
would expose accidental repeated qualification. Existing 1024 binder and
all downstream allocation ceilings, source/depth limits and deadlines remain
hard gates. Revise an unsuitable design instead of weakening them.

The first implementation passed the three focused regressions and 432
binder/session semantic controls, but the existing allocation owner rejected
repeated names: one result used 23 calls and thirty-two results used 41,
exceeding its unchanged sixteen-call growth allowance. The shared output
reservation sized result columns but left their paired result-definition
vector growing geometrically in both phases. Reserve that existing vector
through `ReserveOutputStorage` with the same bounded output capacity. This
removes measured redundant growth without a new container or a budget change.

The complete ASan allocation-prefix owner then exceeded its unchanged
ten-second deadline. Same-configuration diagnostic-only runs measured
6.82 seconds on the qualified predecessor and 12.63 seconds on the candidate.
The 152 historical sweeps grew from 6084 to 8297 allocations; the four new
sweeps added 117 allocations and only 0.08 seconds. These diagnostic runs
do not qualify the failed CTest owner or authorize a longer deadline.

The existing expression loop's direct-child completion applied only to
executable binding. Complete ordinary names consequently moved continuation
frames for leaf children that already have canonical direct dispatch. Reuse
that same shortcut when ordinary-name root selection admits a direct child.
Pending-diagnostic and constructor cases retain their existing continuation.
Route a direct child's expected failure into the same loop error/abort
handling, including parent function and NULL-test recovery; do not duplicate
that control algorithm. Comparison-name query pruning remains unchanged.
Direct-root failures also retain their abort independently of whether an
inner callback already recorded a diagnostic. Implementation review found
that `LIMIT (SELECT absent_function()) OFFSET missing_offset` incorrectly
continued to OFFSET. Five pinned/current controls and an owning red confirm
that boundary. Direct leaves abort; function and NULL-test continuations keep
their existing recovery behavior. An existing diagnostic is not proof that
the enclosing query walk completed.

### Reuse completed local name definitions in temporary qualification

Direct-child reuse alone did not meet the deadline. Phase accounting measured
4.81 seconds inside temporary root qualification, including 1970 template-copy
entries; aggregate leaf analysis and capture finalization were only 0.10 and
0.08 seconds. Do not remove their checks to chase the timeout.

Native `resolveAlias:110495-110535` copies already-resolved syntax rather
than resolving the copied query again; `sqlite3SelectDup:114774-114820`
retains `SF_Resolved`, which `resolveSelectStep:112329-112331` prunes.
Modern's temporary name root has no executable consumer. Within that
temporary root only, a completed definition in the same active query may
reuse its existing bound target through `BindResultDefinitionCopy`.
Distinguish this root using one explicit bit in the existing
`OrdinaryNameState`; ordinary early-LIMIT binding remains executable and
must keep its real query instances.

Pass the existing result index and name view to that canonical helper,
instead of only the result-definition object. Check both parallel spans.
Same-query equality alone was rejected by independent review: two local
alias uses inside different ancestor-owned aggregate arguments could
reparent one shared child to different ancestors. Keep real instantiation
for such consumers. Reuse requires the temporary-name bit, equal definition
and active query identities, and either no semantic query parent or an
`kAllowed`/`kGrouping` aggregate permission in the copy scope. Aggregate
arguments and modifiers carry `kProhibited`; a parentless query cannot
transfer an invocation to an ancestor. This restriction uses existing query
parentage and binding permissions, not a new alias classification or walker.

For an admitted reuse, retain the original target and replay its recorded
source-type range with `ReplayValuesTypeInfo`. Keep definition/consumer aggregate checks,
alias scalarity, GROUP validation, source precedence and capture recording
at their existing callers. The target and its query/source identities stay
owned by the live definition throughout this temporary pass.

Cross-query alias consumers, deferred outer-aggregate replay, construction,
comparison trials and the subsequent ordinary binding keep their existing
paths. Do not modify a reused target, reparent its queries for a new alias,
cache the reuse across a query scope, or publish it as an executable alias
instance. Existing local definitions already registered their named
aggregate work; an ORDER reference in this non-executable phase must not
create additional executable instances. Existing finalization and structural
checks remain, and the later ordinary pass still creates each actual
invocation and enforces its original limits.

Independent review accepted the revised ownership restriction against
aggregate reparenting and pre-checkpoint constructor roots. The rejected
design's multi-ancestor aggregate example is an owning control; it and all
2409 native units passed before implementing reuse. Retain
all existing alias/aggregate/constructor/metadata/depth controls, full
allocation-prefix sweeps and exact published-shape comparisons. This is not
permission to skip names, replace the original value pass, weaken an owner,
or alter deadlines.

### Reuse empty capacity after successful qualification

Safe definition reuse reduces the measured repeated work, but the complete
owner, including its added multi-ancestor control, still exceeds ten seconds
(11.75 seconds in a separate diagnostic run). The temporary root currently
destroys its owned source/result/order vectors before the ordinary root
allocates the same storage again. Reuse their capacity, not their elements
or identities, at this fixed phase boundary.

Only after successful names and source-type completion, and before restoring
the saved query scope, transfer eligible empty-vector storage to that original
scope/query. Use one private operation: if the destination is empty and its
capacity is smaller, clear the retiring vector and swap the two existing
vectors. Otherwise preserve both. No allocation, copied element, second
container, retained temporary owner or allocator pool is introduced.

The temporary query may supply compound operators/collations, ordering and
output-column capacity to the original query. Its first SELECT core may
supply source-state/table-source, result-column/result-definition and GROUP
capacity to the matching original scratch vectors. VALUES row/chunk storage
and all other query/core state keep their current retirement. Nonempty
original vectors are never changed; borrowed outer scopes and any original
constructor/capture prefix therefore remain intact.

After this empty-capacity handoff, restore the original scope and retire the
same arena/cache suffix as before. Normal binding still repopulates every
vector and publishes only fresh checked identities. Typed failure and OOM
retain the existing unwind, with no handoff from an incomplete query.
Independent design review accepted this handoff. The unchanged complete
allocation/retirement, native-shape, constructor and sanitizer owners remain
required before delivery.

## Implementation evidence

After correcting the direct-query abort, five focused owners and all 2410
native isolated units pass. The complete ASan binder allocation-prefix owner
passes in 9.51 seconds under its unchanged ten-second deadline, including the
multi-ancestor and direct-abort controls. All 208 sanitizer
binder/replay/allocation owners pass. The earlier review-rejected source,
failed candidates and diagnostic-only timings remain retained separately.

The refreshed read/write observations close the four selected differences
without regressing any prior match in the fifty-six-case population. The
five additional review controls also match in both facades. The
608 historical, 128 replay-lifetime and 64 nested-root allocation samples
reconcile to 800 distinct observations; every retirement count is zero.
Both the 85-record root/depth and 93-record replay published-shape populations
are unchanged. This demonstrates the bounded slice, not complete SQL phase
parity or a general preparation-speed claim.

## Ordered delivery

The intended normal ADR-0106 batch is three ordered, coherent commits:
complete query names, core/adjacent-width name ordering, and combined WHERE/ON
name control. This ADR defines only the first design. Each successor still
needs accepted design, its own focused red/green, complete fast units,
implementation review and ledger record before it begins. Open one draft
after the first accepted commit; run integrated closing gates on the final
exact batch head. Split if scope grows beyond the normal reviewable bound.

Broader value-generation arbitration, IN query RHS and node44+ remain outside
this batch. Node43 is not complete.
