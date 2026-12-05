#!/usr/bin/env python3
"""Run Modern SQLite against the full 622-file official SQLite sqllogictest corpus.

Usage:
  python3 tools/run_official_sqllogictest.py --runner <path-to-runner> [--corpus-dir <dir>]

If --corpus-dir does not exist, --clone can shallow-clone the official mirror
(https://github.com/gregrahn/sqllogictest.git) into that directory.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys
import time

OFFICIAL_REPO_URL = "https://github.com/gregrahn/sqllogictest.git"

# Explicitly verified non-bug exclusions in the 622-file official corpus.
KNOWN_EXCLUSIONS: dict[str, str] = {
    "evidence/slt_lang_aggfunc.test": (
        "4 queries at lines 480-499 rely on 2008 slt_sqlite.c ignoring SQLITE_ERROR "
        "from sqlite3_step() and truncating %.3f to 15 significant digits; Modern SQLite "
        "matches live SQLite 3.54.1 identically."
    ),
    "evidence/slt_lang_createview.test": (
        "Requires CREATE TEMP/TEMPORARY VIEW (tracked as P1 deferred TEMP schema)."
    ),
}

STATS_RE = re.compile(r"statements=(\d+)/(\d+) queries=(\d+)/(\d+)")


def run_one(
    runner: pathlib.Path, test_root: pathlib.Path, path: pathlib.Path, timeout_sec: float
) -> tuple[str, int, str, str]:
    rel = path.relative_to(test_root).as_posix()
    if path.stat().st_size == 0:
        return (rel, 0, "EMPTY_FILE", "")
    try:
        proc = subprocess.run(
            [str(runner), "--file", str(path)],
            capture_output=True,
            text=True,
            timeout=timeout_sec,
            check=False,
        )
        return (rel, proc.returncode, proc.stdout, proc.stderr)
    except subprocess.TimeoutExpired:
        return (rel, -999, "", f"TIMEOUT (>{timeout_sec:.0f}s)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--runner",
        required=True,
        type=pathlib.Path,
        help="Path to modern_sqlite_sqllogictest_runner executable",
    )
    parser.add_argument(
        "--corpus-dir",
        type=pathlib.Path,
        default=pathlib.Path(".cache/official_sqllogictest"),
        help="Directory containing cloned sqllogictest repository (or test/ tree)",
    )
    parser.add_argument(
        "--clone",
        action="store_true",
        help="Shallow-clone the official sqllogictest mirror if --corpus-dir is missing",
    )
    parser.add_argument(
        "--workers",
        type=int,
        default=min(12, max(1, os.cpu_count() or 4)),
        help="Parallel worker count",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=120.0,
        help="Per-file timeout in seconds",
    )
    parser.add_argument(
        "--filter",
        default="",
        help="Optional substring filter on relative .test paths",
    )
    args = parser.parse_args()

    if not args.runner.is_file():
        print(f"error: runner not found: {args.runner}", file=sys.stderr)
        return 2

    corpus_dir: pathlib.Path = args.corpus_dir
    if not corpus_dir.exists():
        if not args.clone:
            print(
                f"error: corpus directory not found: {corpus_dir} "
                f"(pass --clone to shallow-clone {OFFICIAL_REPO_URL})",
                file=sys.stderr,
            )
            return 2
        corpus_dir.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["git", "clone", "--depth", "1", OFFICIAL_REPO_URL, str(corpus_dir)],
            check=True,
        )

    test_root = corpus_dir / "test" if (corpus_dir / "test").is_dir() else corpus_dir
    all_files = sorted(test_root.rglob("*.test"))
    if args.filter:
        all_files = [p for p in all_files if args.filter in p.relative_to(test_root).as_posix()]
    if not all_files:
        print(f"error: no .test files found under {test_root}", file=sys.stderr)
        return 2

    t0 = time.monotonic()
    cat_stats: dict[str, list[int]] = {}
    pass_files = 0
    excluded_fail_files = 0
    unexpected_failures: list[tuple[str, int, str, str]] = []
    passed_stmts = total_stmts = passed_queries = total_queries = 0

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as pool:
        futures = [
            pool.submit(run_one, args.runner, test_root, path, args.timeout) for path in all_files
        ]
        for fut in futures:
            rel, rc, out, err = fut.result()
            parts = rel.split("/")
            cat = (
                "/".join(parts[:2])
                if len(parts) > 2
                else (parts[0] if len(parts) == 2 else "(root)")
            )
            st = cat_stats.setdefault(cat, [0, 0, 0, 0])
            st[1] += 1
            if out == "EMPTY_FILE":
                pass_files += 1
                st[0] += 1
                continue
            m = STATS_RE.search(out)
            if m:
                ps, ts, pq, tq = map(int, m.groups())
                passed_stmts += ps
                total_stmts += ts
                passed_queries += pq
                total_queries += tq
                st[2] += pq
                st[3] += tq
            if rc == 0:
                pass_files += 1
                st[0] += 1
            elif rel in KNOWN_EXCLUSIONS:
                excluded_fail_files += 1
            else:
                unexpected_failures.append((rel, rc, out.strip(), err.strip()))

    elapsed = time.monotonic() - t0
    print(f"=== Official sqllogictest sweep ({elapsed:.1f}s, {len(all_files)} files) ===")
    print(
        f"Files:      {pass_files}/{len(all_files)} passed "
        f"({excluded_fail_files} documented exclusions, {len(unexpected_failures)} unexpected failures)"
    )
    print(
        f"Statements: {passed_stmts}/{total_stmts} "
        f"({100.0 * passed_stmts / max(1, total_stmts):.4f}%)"
    )
    print(
        f"Queries:    {passed_queries}/{total_queries} "
        f"({100.0 * passed_queries / max(1, total_queries):.6f}%)"
    )
    print("\nBy category:")
    for cat in sorted(cat_stats):
        pf, tf, pq, tq = cat_stats[cat]
        pct = 100.0 * pq / max(1, tq)
        print(f"  {cat:28s}: files {pf:3d}/{tf:3d}  queries {pq:8d}/{tq:8d} ({pct:7.3f}%)")

    if unexpected_failures:
        print("\nUNEXPECTED FAILURES:", file=sys.stderr)
        for rel, rc, out, err in unexpected_failures:
            print(f"  FAIL {rel} (rc={rc}): {out}", file=sys.stderr)
            for line in err.splitlines()[:10]:
                print(f"    {line}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
