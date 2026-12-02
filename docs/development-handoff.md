# Current Development Handoff

Active development follows the pragmatic V1.0 plan in [ROADMAP.md](../ROADMAP.md)
and [AGENTS.md](../AGENTS.md).

## Source of Truth

| Topic | Canonical File |
|---|---|
| Engineering rules & compatibility tiers | [AGENTS.md](../AGENTS.md) |
| V1.0 milestones & checklist | [ROADMAP.md](../ROADMAP.md) |
| Non-blocking P1/P2 divergences | [docs/known-divergences.md](known-divergences.md) |
| Architecture & layering | [docs/architecture.md](architecture.md) |
| Machine-readable task graph | [project/module-graph.json](../project/module-graph.json), [project/progress.json](../project/progress.json) |

## Quick Commands

```sh
python3 tools/project_graph.py validate
python3 tools/project_graph.py next-ready --json
```

Historical ledger-style handoffs prior to the V1.0 workflow reset remain in git
history and `docs/history/development-through-pr260.md`.
