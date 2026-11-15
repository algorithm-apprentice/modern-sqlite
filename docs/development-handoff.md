# Current Development Handoff

Updated: 2026-11-15. Traceability: `implement-advanced-sql`, ADR-0106,
ADR-0111, ADR-0255, ADR-0256, ADR-0257, ADR-0258, ADR-0259, ADR-0260,
ADR-0261, ADR-0262, ADR-0263, ADR-0264, ADR-0265, ADR-0266, ADR-0267.

This is the current portable starting point. The repository and linked
pull-request evidence are authoritative; an earlier machine's session
directory, binaries and absolute paths are not prerequisites.

## Qualified main and retained history

[PR #339's qualified main handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/339#issuecomment-6892710202)
records main `67599bd79574042ddd58d4c2023205db96c7c020`, tree
`2e4fa60e20e1aa3939261181e1d2962cf5001901`, MainQualified ledger447
and retirement/handoff ledger448. The deferred-replay lifetime correction is
delivered. Its fifteen-step local plan, original source CI and full-production
quality, and original actual-main CI passed. No hosted retry was requested.
The local missing-loader and Windows-mounted-loader failures remain separate
from the complete successful same-library Linux-search configuration.
Only its approved source refs were retired; every other ref and all four
stashes were preserved.

[PR #338's qualified main handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/338#issuecomment-6889946952)
records main `b107a217e0ba8f58c2d934f9cf6881ec71a3c975`, tree
`2e6ba7211e4f0da19d4e393807f0907e9acf5589`, main acceptance ledger438
and retirement/handoff ledger439. The full thirty-eight-step local plan,
full-production source quality and original actual-main CI passed.
Source CI is the accepted eleven-original-plus-one-diagnostic composition,
not twelve fresh executions. Its original sanitizer cancellation remains
failed evidence, its cause is unproven and its diagnostic allowance is spent.
The failed local reconciliation is retained separately from the completed
configuration-corrected full plan.

[PR #337's earlier delivery hold](https://github.com/algorithm-apprentice/modern-sqlite/pull/337#issuecomment-6886827654)
is closed through that qualified descendant, not by retroactively qualifying
old main `9f081cd1`. Both approved source references were retired with
expected-OID guards; every other reference and all four stashes were preserved.

[PR #336's predecessor handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/336#issuecomment-6883561784)
records main `5252372350d3cd9cd5dd5cd94f5421020777816f`, tree
`7ba8bb719d10f36f407941f7549e31a304d722dc`, main review ledger425 and
retirement/handoff ledger426. The fifteen-step local union and full-production
quality passed. Original source CI and original actual-main CI passed without
retry or a diagnostic request. Main executed the three new regressions in
six runtime profiles and both native-contract bodies. The normal squash
preserves the reviewed source tree.

[PR #335's predecessor handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/335#issuecomment-6881251364)
retains the private source-preparation qualification. Its source compiler
correction is delivered; two original ten-second tooling timeouts remain
failed observations. The accepted eleven-original-plus-one-diagnostic
composition did not establish their cause. That allowance is exhausted.

[PR #334's predecessor handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/334#issuecomment-6874592721)
retains the constructor/startup qualification lineage. Its older Windows
startup timeout and cancelled source quality run remain
failed observations. The accepted startup-only correction qualified a new
head; it did not replay those jobs or establish their historical causes.
The rejected direct-replay proposal sent no request.

[PR #333's predecessor handoff](https://github.com/algorithm-apprentice/modern-sqlite/pull/333#issuecomment-6857728951)
retains the earlier qualification lineage, including closure of PR #332's
delivery block and its failed original runs. Its diagnostic allowance
remains closed.

The approved source branches were retired with expected-OID guards; all four
stashes remain preserved. Retain the original failures and unexecuted
suffixes as failed evidence: later qualification does not establish their
cause. Do not reset main, reopen completed delivery controllers or reuse an
earlier diagnostic request allowance.

The active DAG node is still `implement-advanced-sql`; nodes 44-48 remain
blocked. Use [project progress](../project/progress.json) and the
[module graph](../project/module-graph.json) for node state, not historical
test totals or a previous session's todo count.

## Delivered prerequisites and next SQL boundary

[ADR-0256](adr/0256-executable-change-aware-verification.md) owns canonical
plan execution and truthful analysis receipts. PR #331 separates declared
report outputs from immutable inputs; PR #332's fresh fifteen-step local
plan subsequently passed without relabelling the earlier failed plans.

[ADR-0258](adr/0258-canonical-analysis-tool-identities.md) selects one measured
tooling correction: use the existing command-file identity helper once per
analysis snapshot instead of reading one resolved executable separately for
aliased roles. Keep all before/after checks and fail incomplete tool snapshots
before launch. This removes duplicate work, not the historical failure record
or any required gate. PR #333 completed descendant qualification and the
approved source retirement described above.

[ADR-0259](adr/0259-canonical-ordinary-construction-events.md) is delivered:
wildcard function arguments use one zero-argument classification, and selected
ordinary construction shares the existing lexical event owner with VALUES.
Function constructors and parameter occurrences retain that native order
before later binding.

[ADR-0260](adr/0260-native-python-startup-budget.md) supplies a normal
configuration correction: this one Windows Python owner gets thirty seconds
for startup, retaining ten seconds after full module readiness. It does not
relax functional/child limits or explain the separate quality cancellation.
The corrective source and actual main are qualified as recorded above.
Private source preparation is delivered by PR #335; non-descending comparison
(`NC_NoSelect`) is delivered by qualified PR #336. LIMIT entry under ADR-0264
and ADR-0265's DISTINCT value-phase correction are qualified through PR #338.
[ADR-0266](adr/0266-retained-deferred-aggregate-scopes.md) is delivered:
deferred replay selects a surviving definition namespace using the actual
checkpoint query prefix. Consumer aliases and template name chains that skip
the semantic consumer remain correct. Ledger440 retains the original Windows
access violation and ASan finding; ledger447/448 closes this prerequisite.

The next bounded work is
[ADR-0267](adr/0267-complete-query-name-phase.md), an independently accepted
complete-name phase before ordinary value binding; implementation is active.
Its locally verified candidate closes four differences in the fifty-six-case
qualified-main baseline (twenty-one matches and thirty-five differences).
The population is not an exhaustive remaining-task count. Safe temporary
definition reuse and empty-capacity handoff retain the original full OOM
workload and ten-second deadline. Independent implementation review and
ordered-batch delivery remain required. The prior root-name proposal was never
accepted or implemented. The intended related batch groups root names,
core/adjacent-width ordering and WHERE/ON control, with separate accepted
design and per-commit gates for each. None is a new SQL feature.
The established source prerequisites are:

- [ADR-0254](adr/0254-canonical-source-binding-scope.md): one active/saved
  source-state owner; delivered by PR #328.
- [ADR-0255](adr/0255-canonical-source-namespace-operations.md): canonical
  wildcard and USING enumeration with immediate borrowed column views;
  delivered by PR #329 without changing preparation-phase behavior.

[ADR-0257](adr/0257-canonical-select-initialization-entry.md) supplies the
bounded entry correction in current main: common SELECT initialization
precedes existing query-width admission. It does not close source expansion,
general constructor ordering or `NC_NoSelect`. Its earlier main delivery
block is now closed by the qualified descendant, not retroactively passed.

[ADR-0261](adr/0261-canonical-table-source-definitions.md) separates
catalog/schema definitions from executable publication. Its internal
prefix closes no behavioral difference by itself.
[ADR-0262](adr/0262-native-select-source-preparation.md) owns the dependent
correction: prepare sources, JOIN metadata and wildcard metadata before
names, with native pending-error guards, converted compound traversal and
detached VALUES first-producer entry. It retains no public placeholder IDs
or alternate column arena. The fourteen-case starting matrix's eight
error-owner differences are closed by the qualified batch.

[ADR-0263](adr/0263-non-descending-comparison-name-resolution.md) extends
the existing binder completion owner for comparison names. Child SELECTs
remain unmaterialized while ordinary sibling names and function-list abort
boundaries retain their native schema-check effects. Query-bearing aliases
borrow their real existing targets; executable consumers keep canonical
query copying. No public placeholder or second expression walker is added.
Its twenty-one admitted baseline differences are closed. The unsupported
IN query-RHS control remains a parser boundary, not a repaired comparison
case or a new feature admission.

[ADR-0264](adr/0264-native-limit-name-resolution-entry.md) establishes early
LIMIT/OFFSET name binding through real existing owners, while retaining later
value validation and source-metadata order. Its ordinary callback control
is delivered together with
[ADR-0265](adr/0265-deferred-aggregate-distinct-shape.md), which keeps DISTINCT
shape requirements out of name-only binding through the canonical value
validator and actual descriptor owner. Required aggregate EXISTS and mutation
behavior remain enforced; real deferred arguments are retained.

Per-core direction/width, combined WHERE/ON name control and broader value
arbitration remain open. Refresh the bounded native/current matrix before
selecting a design. Do not simply reverse the existing mixed name/value loop:
a later literal or scalar-width error must not preempt earlier required
names. Reuse the existing continuation, query/core owners and source-type
ranges rather than adding an error-priority retry or another walker.

The [current audit boundary](sqlite-reference-audit.md#current-open-boundaries)
records the remaining mechanism groups. These groups are not a claim that
all individual cases have been enumerated. IN query RHS and later SQL
features remain blocked by the open prerequisite work.

## Where each kind of information lives

| Information | Canonical entry |
|---|---|
| Required context, ownership and development rules | [Agent contract](../AGENTS.md) |
| Layering and dependency constraints | [Architecture](architecture.md), [DAG](dependency-dag.md) |
| Active node and prerequisites | [Manifest](../project/manifest.json), [graph](../project/module-graph.json), [progress](../project/progress.json) |
| Verification commands and evidence boundaries | [Verification](verification.md) |
| Decisions, rationale and supersession | [ADR navigation](adr/README.md) |
| Prior baseline instructions and public evidence | [Historical handoff through PR #260](history/development-through-pr260.md) |

Read the repository-required context and only the ADRs applicable to the
selected work; the chronological ADR archive is not a mandatory sequential
reading list. This handoff is an index, not another copy of those contracts.

## Resume safely

Use the existing checkout where available. On a new machine, clone the
repository and follow [build setup](../README.md#build) and
[verification](verification.md), including the platform-specific boundaries.
Use the committed workflow and pinned manifest to recreate tools and the
SQLite reference; do not copy old build caches or compiled libraries.

```sh
git switch main
git pull --ff-only
git status --short
python3 tools/project_graph.py validate
python3 tools/project_graph.py next-ready --json
```

Inspect and preserve local changes and stashes before switching branches.
Use the current main checkout. The approved PR #331-339 source references were
intentionally retired; the preserved stashes are not disposable source
branches. Keep future handoffs current when qualification or next work changes.
