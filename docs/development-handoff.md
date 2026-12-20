# Current Development Handoff

All V1.0 milestones (52/52 DAG nodes), post-V1.0 Stages A, B, C, D, E, and F
(`v1.1.0`–`v1.5.0`), the `v1.2.1` hardening pass, the `v1.6.0` production
hardening and ecosystem release, the `v1.7.0` WAL `BEGIN CONCURRENT` MVCC,
adversarial reliability, performance dominance, and zero-copy C++23 API release,
the final standard-SQL parenthesized `USING`/`NATURAL` join completion (#448),
and the 5-PR engineering quality hardening pass (#449–#453: TSan CI, execution-time
OOM & binary-format libFuzzers, relocated install-tree & standalone header
verification + `linux-arm64`/SLSA provenance, `-Wframe-larger-than=` guards +
header/TU modularization, and `llvm-cov` + `nightly-quality.yml`) are complete.
Ongoing maintenance and future features follow [ROADMAP.md](../ROADMAP.md) and
[AGENTS.md](../AGENTS.md).

## Source of Truth

| Topic | Canonical File |
|---|---|
| Engineering rules & compatibility tiers | [AGENTS.md](../AGENTS.md) |
| Single-page codebase navigation map & ratchets | [docs/codebase-map.md](codebase-map.md), [tools/README.md](../tools/README.md) |
| Roadmap & completed releases (`v1.0.0`–`v1.7.0`) | [ROADMAP.md](../ROADMAP.md), [CHANGELOG.md](../CHANGELOG.md) |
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
