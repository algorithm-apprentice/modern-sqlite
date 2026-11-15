# ADR-0266: Retained Deferred Aggregate Name Scopes

- Status: Accepted
- Date: 2026-11-15
- Module graph node: `implement-advanced-sql`
- Prerequisite: PR #338 main `b107a217`, ledger438/439
- Related contracts: ADR-0092/0106/0110/0111/0264/0265

## Confirmed requirement

The first, uncommitted ADR-0266 proposal separated complete query names from
value validation. Independent review rejected its lifetime assumption.
Proposal tree `ed22e328` is retained in ledger440; it was not implemented.
Repair the existing deferred replay owner before extending that mechanism.
The revised checkpoint-frontier design was independently accepted at tree
`332286dc`, after rejecting a lexical-consumer lookup that missed legitimate
alias-template name chains.

On unchanged main, this statement succeeds in pinned SQLite but crashes the
native Windows Modern observer:

```sql
SELECT EXISTS(SELECT 1 ORDER BY (SELECT sum(o.Id))) FROM Items o;
```

The existing ASan trace reports `stack-use-after-return` in
`ResolveOuterSourceName`, reading `BindSubquery`'s retired local `saved`.
The direct `ORDER BY sum(o.Id)` control succeeds. Deeper nesting, surviving
consumer aliases and aggregate modifiers also crash the Windows observer.
These are separate native, Windows and sanitizer observations, not a design
acceptance or an owning test red.

ADR-0110 already requires the original definition scope only when it survives
rollback. The current queue instead copies the innermost `NameScopeView`,
including its borrowed outer link and spans. Copying that structure does not
retain the saved frames or their storage.

## Completed source and ownership map

Native locations refer to the manifest-pinned `sqlite3.c`; Modern locations
refer to `src/binder/bound_select.cpp` on `b107a217`.

| Responsibility | Canonical owner and ordering |
|---|---|
| Native lexical scopes | `resolveSelectStep:112314-112551` keeps `sNC` on the active resolver stack, exposes results after the projection and resolves ordering before returning. |
| Native aggregate ownership | `resolveExprStep:111778-111833` resolves arguments, local ordering and FILTER, then selects the nearest referenced source context and records nesting depth on the resolved expression. |
| Native nested-source exclusion | `sqlite3ReferencesSrcList:120010-120136` excludes sources local to argument subqueries and releases its temporary cursor list on completion, including allocation failure. |
| Native owner registration | `analyzeAggregate:120304-120478` consumes resolved column identities and aggregate depth, not retired resolver contexts. `sqlite3Select:157991-158001` analyzes the owner's result, ordering and HAVING expressions. |
| Native discarded order cleanup | `sqlite3Select:157191-157217` registers unneeded ordering for parse cleanup before clearing it. Already resolved ancestor-owned aggregate work has its own registration. |
| Borrowed namespace | `NameScopeView:201-213` borrows source states, table sources, result columns, result definitions and its outer link. It owns no namespace. |
| Namespace storage | Active source/result vectors or `CoreBindingMetadata` own the elements. `SaveQueryScope:4327-4350` moves active scratch without moving its elements; `RestoreQueryScope` moves it back. |
| Outer-link lifetime | `BindSubquery:4408-4431` publishes `&saved.names` only while that child binds. Restoration destroys that stack frame; retaining its address is invalid even if some moved-back elements survive. |
| Query lifetime frontier | `BindSubquery:4399-4404` appends query identities after the existing prefix; `BindingArenaCheckpoint::queries` records exactly which identities `RestoreBindingArena` retains. Lexical parentage and template name ancestry are intentionally distinct. |
| Replay admission | `FinishAggregateCall:10576-10886` inspects all argument/modifier binding dependencies, selects the owner, rejects vanished alias provenance and nested aggregate contexts, and stages an eligible replay. |
| Checkpoint lifetime | `BindQueryOrdering:4214-4273` lets the outermost rolling-back ORDER own the queue. Nested queries return before that owner rewinds its arena and consumes the queue. |
| Arena retirement | `RestoreBindingArena:4155-4193` truncates speculative expressions, queries, cores, registrations and cache entries. The checkpoint consumer and its pre-ORDER namespace survive. |
| Canonical replay | `BindExpressionTemplateCopy:9714-9764` supplies a scoped namespace and fresh range in the existing query cache, restoring both on every exit. |
| Publication | `ReparentExpressionQueries`, `RecordOwnerAggregateCaptures` and the existing per-core finalizer reattach invocation children and publish only upward captures. |

The eight-case pinned-native control set includes direct/deep replay,
surviving consumer alias success/error, a local-owner control, vanished-alias
unsupported behavior and aggregate ORDER/FILTER. The vanished-alias case is
native-valid but remains an explicit Modern boundary; do not count it as
parity. Additional owning cases must cover checkpoint nesting, required
value failures and query-containing aliases.

## Decision

### Select a surviving namespace before any descendant frame retires

Keep ADR-0110's admission, outermost checkpoint, owner selection and replay
schedule. For an admitted deferred call, select its replay namespace while
the complete definition-scope chain is still alive.

Retain the outermost ORDER checkpoint's query prefix in its existing
`DiscardedOrderBinding`, replacing that frame's unused replay-offset field.
The local `replay_begin` remains the queue-suffix owner. Query zero and the
checkpoint's existing nested-query prefix survive; subsequently appended
query identities do not.

Walk the existing visible outer-name chain past scopes whose query identities
will be retired. Copy the first surviving view by value into the existing
replay record, not a pointer to its possibly retiring stack wrapper. If the
definition already survives, retain that original view. A missing surviving
scope is a typed internal-invariant error, not an owner-scope fallback.

Use the actual checkpoint frontier, not an assumed lexical-ancestor chain.
ADR-0092 alias instantiation may skip the consumer in its name chain:

```sql
SELECT (SELECT sum(o.Id)) AS x FROM Items o
HAVING EXISTS(SELECT 100 AS Id ORDER BY x);
```

The copied scalar query has the EXISTS consumer as its semantic parent but
inherits names directly from `x`'s outer definition. Its replay must retain
that definition, not expose the consumer's shadowing `Id` or reject the
legitimate missing consumer link. Conversely, an ordinary nested query keeps
the consumer's visible aliases. A query-prefix comparison at each link gives
one linear walk without repeated ancestry traversals.

Do not add a namespace container, deep-copy scratch, retain discarded queries
or introduce another expression walker.

The existing admission proves the removed prefix is unnecessary:

- A source dependency owned in that prefix would have selected a nearer
  aggregate owner, so the call would not qualify for this ancestor replay.
- Mandatory alias provenance rejects any dependency on a result definition
  in a query that the checkpoint removes, including field-free aliases.
- Existing nested aggregate-context rejection remains unchanged.

The selected view's spans therefore refer only to pre-checkpoint
scratch/core metadata in the original definition-name chain. Moving scratch
back out of saved frames preserves its element storage. Its remaining outer
links belong to original definition ancestors whose binding calls remain
active through replay. Neither a removed query's spans nor its stack wrapper
enter the queue.

### Preserve surviving aliases and actual value demand

The replay's source-column, result-alias and outer-name visibility must come
from the selected namespace. Retaining the child's projection permissions
would hide consumer aliases that were visible through its original outer
chain. In particular, `100 AS Id` in the EXISTS consumer must still shadow
an outer unqualified `Id`; selecting only the aggregate owner is incorrect.

Keep the original consumer identity and separately selected aggregate owner,
core, phase and permissions. Continue to enable the existing replay value
and scalar-width demands. Reuse the original template binder, query-cache
range, capture propagation, deduplication and finalizer.

Required alias values and invocation arguments/modifiers still report their
normal width, literal, collation and runtime errors. Local discarded work
remains discarded. No unsupported alias or nested-aggregate boundary is
newly admitted, and no ordinary name/value phase is reordered.

## Acceptance and delivery

Accept this bounded design independently before production changes. Add an
owning nested-ORDER regression and record its failure on unchanged production
code, then repair the queue's namespace selection. Cover deeper and nested
checkpoints, surviving scalar/query aliases and consumer-skipping template
namespaces, modifiers, multiple queued calls,
local-owner and vanished-alias controls, value errors and statement movement,
reset and finalization through the shared read/write path.

Extend the existing binder allocation-prefix owner for successful replay and
error unwinding. Preserve its 1024-allocation ceiling and original cases.
Require the focused green, complete fast units, affected sanitizer/model and
change-aware closing gates, plus independent implementation review. Confirm
the original ASan reproducer no longer accesses retired scope storage.
Record retained ownership and fixed-work evidence; this lifetime correction
does not claim a preparation speedup or change benchmark thresholds.

Deliver one coherent reviewed slice under ADR-0106. Only after qualification
may the complete name-root/value proposal be reconsidered. Core direction,
width/WHERE/ON ordering, IN query RHS and node44+ remain outside this repair.
Node43 is not complete.
