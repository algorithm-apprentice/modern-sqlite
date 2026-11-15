# ADR-0264: Native LIMIT Name-Resolution Entry

- Status: Accepted
- Date: 2026-11-14
- Module graph node: `implement-advanced-sql`
- Prerequisite: qualified PR #336 main `52523723`, ledger425/426
- Related contracts: ADR-0092/0106/0111/0143/0192/0257/0259/0262/0263

## Confirmed boundary and scope

After construction and source preparation, native resolves LIMIT/OFFSET
names before the query body. Modern calls `BindLimit` after the body and
ordering, and its static compound-width check runs before either.

For `SELECT absent_result() LIMIT missing_limit`, pinned SQLite reports the
missing LIMIT name and requests schema validation. Modern reports the result
function and loses that request. The inverse function/name pairing exposes
an unnecessary request. OFFSET, nested queries, ordinary VALUES fallback and
converted compounds retain the same entry discrepancy.

The thirty-case read-only matrix on the qualified source contains twenty-two
diagnostic and twenty schema-effect differences across LIMIT, core ordering
and ON ordering. Only LIMIT name entry is selected here. Core visitation,
adjacent-width ownership and HAVING/WHERE/ON ordering remain separate.

Forty-six additional statement/reset controls preserve successful LIMIT
forms, scalar/EXISTS demand, source metadata and genuine eager construction.
Their normalized protocols match; raw diagnostics separately expose
LIMIT-value-before-OFFSET-name and metadata-before-value differences.
Protocol normalization is not evidence of equal diagnostic ownership.

Moving the current value-binding call earlier is wrong:
`SELECT missing_result LIMIT 0x10000000000000000` must still report the
result name before the literal value error. Unknown functions make the
observed VALUES rows ordinary fallbacks; real eager literal/source failures
remain constructor/source prerequisites before this name entry.

Implementation review exposed a missing prerequisite in the initial design:
per-expression inactive value requirements do not suppress every aggregate
argument's value demand. Merely enabling binder-wide suppression is also
insufficient because ordinary function diagnostics control subsequent name
walking. The first implementation was rejected; the corrected implementation
follows this independently accepted revision. Original failed observations
remain retained.

The corrected pinned observations distinguish a prohibited aggregate whose
argument is a binary expression from one with a direct missing identifier.
The former retains aggregate misuse and does not request schema validation;
the latter reaches lookup and retains its name error/request. A failed
function may still allow an enclosing identifier or OFFSET lookup, whereas
a newly entered ordinary binary subtree aborts after the existing error.
The ordinary callback matrix also covers NULL tests, IS truth handling and
child SELECTs. These are observable error/lookup controls, not value execution.

## Completed selected source and ownership map

Native locations refer to the manifest-pinned `sqlite3.c`.

| Responsibility | Native / existing Modern owner |
| --- | --- |
| Construction and eager/fallback selection | `sqlite3MultiValues:139901-140003`, `exprNodeIsConstantFunction:115297-115326`; ADR-0259 construction events |
| Expansion, names, then source type information | `sqlite3SelectPrep:155992-156010`; `BindQueryWithSourceTypeInfo` |
| LIMIT/OFFSET empty name context before body | `resolveSelectStep:112354-112370`; `BindQuery`, `BindLimit` |
| Combined expression-height accounting | `sqlite3ResolveExprNames:112623-112655`; `LimitExpressionHeight`, `BindExpression` |
| Normal child SELECT name resolution | `resolveExprStep:111838-111865`; `BindSubquery`, query-binding cache, `QueryBindingScope` |
| Later LIMIT value emission and OFFSET order | `computeLimitRegisters:152013-152064`; lowering `EmitLimitInitialization` |
| Scalar/EXISTS counter adaptation | `sqlite3CodeSubselect:116711-116834`; `BindSingleRowDemand` |
| Integer literal recognition versus unary wrappers | `sqlite3ExprIsInteger:115756-115806`; `NonnegativeIntegerLiteralValue`, bound literal/token forms |
| Deferred values with real bound identities | `BindLiteral`, `BoundLiteralTokenExpression`, current binding requirements |
| Existing syntax-value validation and retirement | `ValidateResultSyntax`, `BindExpressionTemplateCopy`, `BindingArenaCheckpoint` |
| Diagnostic before function children and callback pruning | `resolveExprStep:111575-111835`; existing function/aggregate continuation phases |
| Ordinary global-error abort versus identifier callbacks | `resolveExprStep:111422-111573,111865-111933`; `BindingStep`, `BindingFrame`, leaf dispatch |
| Child-walk completion versus abort | `sqlite3WalkExprNN:110228-110260`, `sqlite3WalkExprList:110269-110280`; existing continuation stack |
| Per-expression-list failure boundary | `sqlite3ResolveExprListNames:112669-112717`; existing SELECT result binding |
| Source-metadata clause composition | ADR-0192 `ValuesTypeInfoScope`, `ValuesTypeInfoRange`, `AppendValuesTypeInfoRange` |
| Canonical LIMIT consumers | `BoundLimit`, optimizer `FixedLimitEstimate`, lowering `EmitLimitInitialization` |

The normal binder already supports name binding without literal/collation
value demand or scalar-width demand. Unlike ADR-0263 comparison trials,
LIMIT names must descend into child SELECTs and retain their real owners.
Do not reuse the non-descending comparison completion for this purpose.

The value validator already copies a named expression through its original
scope, suppresses source-type recording and retires its temporary arena.
Its result-only aggregate permission is not suitable for LIMIT. The existing
template flag protects validated depth; it must not acquire a new implicit
meaning as permission to skip a fresh name phase.

## Decision

### Keep ordinary name control explicit in the existing binder

The early LIMIT/OFFSET name scope must enable the existing binder-wide
names-only suppression, not merely set the root expression's requirements.
Restore it on every exit. Aggregate argument helpers must not force literal,
collation or scalar-width values while this scope is active.

Add a private ordinary-name diagnostic/control context to the existing
expression completion and continuation owner. It retains the actual expected
diagnostic separately from whether the current walk completed or aborted.
It is active only for early LIMIT name resolution and its entered child-query
names. Comparison suppression/`NC_NoSelect` remains a distinct purpose;
executable value binding outside this context keeps its existing path.
Reuse the existing private binding completion carrier for a failed
non-value completion, adding explicit walk-abort control where required.
Keep the actual diagnostic in the scoped owner. Public expression callers
still receive a real bound identity or a typed error at their native
name-root boundary; incomplete nodes never become public placeholders.

Record function name/arity, aggregate permission, modifier and likelihood
diagnostics at their native callback point, before visiting children. Reuse
the existing diagnostic/classification helpers. Ordinary errors then abort
new generic expression callbacks, but direct identifier callbacks and
function callbacks retain their explicit native return behavior. A function
handles its own argument-list abort and permits the enclosing walk to
continue. Do not replace the retained error with a repeated finish-stage
diagnostic after a later lookup already supplied the native error.

Use the same mechanism for the admitted NULL-test and IS truth callbacks,
including their explicit child-visit order and abort handling. Preserve
constructor normalization and deleted syntax. Child SELECTs still use
canonical query/source owners and the existing per-expression-list error
boundary; do not continue later result columns after the native list wrapper
would have stopped.
If a child query is entered with an ordinary diagnostic already pending and
no LIMIT root stops entry, native reaches only its rightmost output term's
first result before that wrapper stops. Reuse the existing core/VALUES
construction owner for this failed entry; do not run static-width admission
or later clause names first.
An expanded wildcard or eager-cohort column is a generic abort, not a reason
to revisit producer syntax. This failed-entry guard does not reorder ordinary
successful core binding or claim the separate core-order correction.

LIMIT and OFFSET share one native root walk: a diagnostic from a pruned
LIMIT function may still permit an OFFSET identifier, while a real walk
abort stops OFFSET. A nested LIMIT root entered after an existing ordinary
diagnostic must retain its native root guard and height accounting.
Restore prior contexts after nested entry; do not clear statement-level
schema requests or invent successful value IDs for failed completions.

Only genuinely completed, error-free names publish the existing BoundLimit.
Failed builder state and temporary owners retire through their current
typed/allocation-failure paths. No second name walker, diagnostic-selection
retry, query arena, public error placeholder or broad exception catch is
introduced. The context is native traversal state, not a post-hoc priority
table derived from final error codes.

### Share the existing syntax-value validator

Extract the body of `ValidateResultSyntax` into one private syntax-value
validation helper accepting the actual binding scope. Result callers
keep their current permissions, aliases, ordering and behavior and call the
shared validator without an additional retained forwarding frame. LIMIT uses
an empty source/alias/outward-name scope with aggregates prohibited.

Retain the same template-copy owner, depth handling, source-type-recording
suppression and temporary arena retirement. Do not create another expression
walker, syntax copy model, query cache or collation registry.

Give this canonical validator an explicit scoped value-validation mode.
Queries entered by its already-named copies use the existing late LIMIT
value-binding path directly, rather than recursively starting another
LIMIT-name pass and another validation copy. Restore the mode through the
existing scoped-state mechanism on all exits. It is not a general caller
option, a parser mode or an alias-copy/depth flag.

This reuses the accepted immutable-input validation mechanism; it is not
permission to run speculative value binding before names and then choose an
error by priority. Record its additional temporary work in matched controls.

### Bind fresh LIMIT names once at query entry

After the existing constructor and complete source-preparation entry, bind
a present LIMIT and OFFSET before body names or static compound-width
admission. Use the ordinary binder with value and scalar-width requirements
disabled and with the actual combined LIMIT height. Keep LIMIT then OFFSET
order, including the parser's comma-form normalization.

Reserve this query's existing core slots before a LIMIT child can acquire
real query/core identities. Keep one canonical slot-reservation operation;
do not invent an empty public query, sentinel source or second core arena.
Queries without a LIMIT retain their current admission/allocation fast path.
Select the shared query-entry specialization in its existing caller, without
retaining LIMIT-only scratch or a forwarding frame on ordinary recursive
query paths. Keep the original native-stack depth controls unchanged.

Store the real expressions in the existing `BoundLimit`. Child queries,
sources, captures and origins remain the same canonical owners. Empty scope
means no fresh outer source or result-alias lookup, not a fake parent ID.
Names and function errors propagate normally, including their actual
schema-check effects. Constructor and source errors still precede this entry.

At the existing late LIMIT point, validate the already-named LIMIT and OFFSET
through the shared syntax-value helper when values are required. Retain
LIMIT-before-OFFSET value order. An enclosing names-only binding does not
perform this value validation. Value-validation copies take the direct late
path described above.

The name-bound `BoundLimit` remains the real executable owner; only the
validator's scratch is retired. No successful result can retain an unchecked
required literal, collation or scalar-width failure. Do not clear schema
requests, manufacture a value completion, or rebind the query body as a
fallback after a failed value attempt.

### Preserve metadata order independently of visit order

An early LIMIT child can append source-type work before `BeginQueryCore`.
Keep that one existing LIMIT clause range detached by indices while body
cores bind. Reattach it to the same final core's LIMIT clause at the old
late entry, before the existing core finalizer composes metadata work.

Reuse `ValuesTypeInfoRange` and its append operation; no second work arena
or traversal is added. Value validation remains recording-suppressed.
Typed and allocation failure retire the same name-root work suffix through
`BindQueryWithSourceTypeInfo`; no speculative duplicate range may survive.
Keep the mutation name-root boundary and native type-info order unchanged.

### Keep deferred literal consumers equivalent

The existing optimizer integer classifier and lowering literal emitter
already consume deferred tokens. Extend only the existing single-row-demand
leaf check where a name-bound integer token now replaces a materialized
integer literal. Reuse `NonnegativeIntegerLiteralValue` for that actual leaf.

Do not unwrap unary, COLLATE or arbitrary expressions for this check.
Their counter adaptation and compound-comparison consequences differ from
bare integer leaves. Preserve existing boolean handling. The frozen controls
distinguish `1`, `(1)`, hexadecimal and underscored literals from `+1`, booleans,
real/text values and explicit COLLATE wrappers.

Keep the public bound model, planner, lowering, VM, runtime counter
conversion and reset behavior unchanged. Real identities may follow the
earlier LIMIT encounter, but every dependent reference must still name its
correct query/core/source owner. Do not depend on a previous sibling's numeric
ID being the first allocated ID.

## Proof and delivery

After independent design acceptance, add one focused owning regression for
the lost LIMIT-name/schema effect and observe it fail before production
changes. Cover result/WHERE/ORDER/width competition, OFFSET and comma form,
ordinary fallback and real eager constructors, converted compounds,
scalar/EXISTS children, forbidden outer names, both session facades and reuse.

Retain the forty-six successful/protocol controls with their raw diagnostics.
Add scalar-width and source-metadata competition, deep LIMIT/query-copy
boundaries, distinct real parent/source identities after owner moves, and
allocation-prefix failure sweeps. Require unchanged ordinary no-LIMIT behavior,
no leaked temporary queries/captures/type work, and no recursive repeated
name-validation growth.

Before correcting production, add focused red cases for the review finding
and the ordinary diagnostic matrix: direct versus compound aggregate
arguments, nested scalar calls, modifier suppression, function/arity errors
followed by identifiers versus ordinary subtrees, NULL/IS callbacks,
child-query first-result guards and LIMIT-to-OFFSET continuation.
Use the established replacement fixture with different schema cookies;
the exploratory equal-cookie probe is not schema-refresh evidence.

Use the matched allocation/lifetime observer and focused LIMIT populations
before and after; preserve all ceilings and deadlines. Run focused green,
complete fast units, the actual closing union and required hosted gates.
Review exact source before committing; retain node/ADR and ledger evidence.

This closes only LIMIT name entry and its directly dependent ownership.
Static/core width checks after LIMIT, core direction, ON scheduling and later
metadata/key/value-generation arbitration remain open. Do not claim the
separate metadata-before-value diagnostic repaired, admit IN query RHS, or
complete node43.
