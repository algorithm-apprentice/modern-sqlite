#!/usr/bin/env python3
"""Collect and report Clang/LLVM source-based code coverage by architecture layer.

Runs one or more instrumented test binaries (built with `-DMODERN_SQLITE_ENABLE_COVERAGE=ON`),
merges `.profraw` profiles with `llvm-profdata`, exports summary JSON via `llvm-cov`,
groups coverage metrics by Modern SQLite's acyclic architecture layers (`base`..`api`),
and emits Markdown and JSON reports.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools.check_engineering_discipline import classify_layer  # noqa: E402

LAYER_ORDER: tuple[str, ...] = (
    "base",
    "platform",
    "runtime",
    "syntax",
    "pager",
    "bytecode",
    "storage",
    "diagnostics",
    "planner",
    "lowering",
    "vm",
    "session",
    "api",
)

IGNORE_FILENAME_REGEX = r"(^|/|\\)(tests|benchmarks|_deps|examples|tools)(/|\\)"


@dataclass
class MetricCounts:
    covered: int = 0
    count: int = 0

    def add(self, covered: int, count: int) -> None:
        self.covered += covered
        self.count += count

    @property
    def percent(self) -> float:
        if self.count == 0:
            return 0.0
        return (100.0 * self.covered) / self.count

    def to_dict(self) -> dict[str, Any]:
        return {
            "covered": self.covered,
            "count": self.count,
            "percent": round(self.percent, 2),
        }


@dataclass
class CoverageBucket:
    files: int = 0
    lines: MetricCounts | None = None
    regions: MetricCounts | None = None
    functions: MetricCounts | None = None
    branches: MetricCounts | None = None

    def __post_init__(self) -> None:
        if self.lines is None:
            self.lines = MetricCounts()
        if self.regions is None:
            self.regions = MetricCounts()
        if self.functions is None:
            self.functions = MetricCounts()
        if self.branches is None:
            self.branches = MetricCounts()

    def add_summary(self, summary: dict[str, Any]) -> None:
        self.files += 1
        for field_name in ("lines", "regions", "functions", "branches"):
            metric = summary.get(field_name)
            if not isinstance(metric, dict):
                continue
            target: MetricCounts = getattr(self, field_name)
            target.add(int(metric.get("covered", 0)), int(metric.get("count", 0)))

    def to_dict(self) -> dict[str, Any]:
        assert self.lines is not None
        assert self.regions is not None
        assert self.functions is not None
        assert self.branches is not None
        return {
            "files": self.files,
            "lines": self.lines.to_dict(),
            "regions": self.regions.to_dict(),
            "functions": self.functions.to_dict(),
            "branches": self.branches.to_dict(),
        }


def find_llvm_tool(base_name: str, explicit: str | None = None) -> str:
    if explicit:
        found = shutil.which(explicit)
        if found:
            return found
        if Path(explicit).is_file():
            return str(Path(explicit).resolve())
        raise RuntimeError(f"{base_name} executable not found: {explicit}")

    candidates = [base_name] + [f"{base_name}-{ver}" for ver in range(24, 14, -1)]
    for candidate in candidates:
        found = shutil.which(candidate)
        if found:
            return found
    raise RuntimeError(
        f"Unable to locate {base_name} on PATH (tried: {', '.join(candidates[:5])}, ...)"
    )


def normalize_repo_relative(filename: str, repo_root: Path = ROOT) -> str | None:
    if not filename or filename.startswith("<"):
        return None
    normalized = filename.replace("\\", "/")
    rel: str | None = None
    try:
        resolved = Path(filename).resolve()
        rel = resolved.relative_to(repo_root.resolve()).as_posix()
    except (ValueError, OSError):
        pass
    if rel is None:
        raw_root = str(repo_root).replace("\\", "/").rstrip("/") + "/"
        resolved_root = repo_root.resolve().as_posix().rstrip("/") + "/"
        for prefix in (raw_root, resolved_root):
            if normalized.startswith(prefix) or normalized.lower().startswith(prefix.lower()):
                rel = normalized[len(prefix) :]
                break
    if rel is None or not (rel.startswith("src/") or rel.startswith("include/modern_sqlite/")):
        return None
    return rel


def _summary_line_score(summary: dict[str, Any]) -> tuple[int, int]:
    lines_info = summary.get("lines", {})
    if not isinstance(lines_info, dict):
        return (0, 0)
    return (int(lines_info.get("covered", 0)), int(lines_info.get("count", 0)))


def aggregate_llvm_cov_export(
    export_data: dict[str, Any],
    *,
    repo_root: Path = ROOT,
    lowest_file_min_lines: int = 50,
    lowest_file_limit: int = 10,
) -> dict[str, Any]:
    layers: dict[str, CoverageBucket] = {layer: CoverageBucket() for layer in LAYER_ORDER}
    total = CoverageBucket()
    best_by_file: dict[str, tuple[str, dict[str, Any]]] = {}

    for block in export_data.get("data", []):
        for entry in block.get("files", []):
            raw_name = str(entry.get("filename", ""))
            rel = normalize_repo_relative(raw_name, repo_root=repo_root)
            if rel is None:
                continue
            layer = classify_layer(rel)
            if layer is None or layer not in layers:
                continue
            summary = entry.get("summary")
            if not isinstance(summary, dict):
                continue
            prev = best_by_file.get(rel)
            if prev is None or _summary_line_score(summary) > _summary_line_score(prev[1]):
                best_by_file[rel] = (layer, summary)

    file_entries: list[dict[str, Any]] = []
    for rel in sorted(best_by_file):
        layer, summary = best_by_file[rel]
        layers[layer].add_summary(summary)
        total.add_summary(summary)

        lines_info = summary.get("lines", {})
        line_count = int(lines_info.get("count", 0))
        line_covered = int(lines_info.get("covered", 0))
        line_pct = (100.0 * line_covered / line_count) if line_count > 0 else 0.0
        file_entries.append(
            {
                "path": rel,
                "layer": layer,
                "lines_covered": line_covered,
                "lines_count": line_count,
                "lines_percent": round(line_pct, 2),
            }
        )

    eligible_low = [f for f in file_entries if f["lines_count"] >= lowest_file_min_lines]
    eligible_low.sort(key=lambda item: (item["lines_percent"], -item["lines_count"], item["path"]))

    return {
        "total": total.to_dict(),
        "layers": {
            layer: layers[layer].to_dict()
            for layer in LAYER_ORDER
            if layers[layer].files > 0
        },
        "lowest_coverage_files": eligible_low[:lowest_file_limit],
    }


def render_markdown_report(report: dict[str, Any]) -> str:
    lines: list[str] = [
        "## Code Coverage Summary (Clang `llvm-cov`)",
        "",
        "| Layer | Files | Lines | Regions | Functions | Branches |",
        "|---|---:|---:|---:|---:|---:|",
    ]

    def _fmt(metric: dict[str, Any]) -> str:
        if metric["count"] == 0:
            return "—"
        return f"{metric['percent']:.2f}% ({metric['covered']}/{metric['count']})"

    for layer, bucket in report.get("layers", {}).items():
        lines.append(
            f"| `{layer}` | {bucket['files']} | {_fmt(bucket['lines'])} | "
            f"{_fmt(bucket['regions'])} | {_fmt(bucket['functions'])} | {_fmt(bucket['branches'])} |"
        )

    total = report["total"]
    lines.append(
        f"| **Total** | **{total['files']}** | **{_fmt(total['lines'])}** | "
        f"**{_fmt(total['regions'])}** | **{_fmt(total['functions'])}** | **{_fmt(total['branches'])}** |"
    )

    lowest = report.get("lowest_coverage_files", [])
    if lowest:
        lines.extend(
            [
                "",
                "### Lowest-Coverage Production Files (>= 50 executable lines)",
                "",
                "| File | Layer | Line Coverage |",
                "|---|---|---:|",
            ]
        )
        for item in lowest:
            lines.append(
                f"| `{item['path']}` | `{item['layer']}` | "
                f"{item['lines_percent']:.2f}% ({item['lines_covered']}/{item['lines_count']}) |"
            )

    lines.append("")
    return "\n".join(lines)


def build_llvm_cov_export_command(
    llvm_cov: str,
    profdata: Path,
    binaries: list[Path],
) -> list[str]:
    if not binaries:
        raise RuntimeError("At least one instrumented binary is required for llvm-cov export")
    cmd = [
        llvm_cov,
        "export",
        "--summary-only",
        f"--ignore-filename-regex={IGNORE_FILENAME_REGEX}",
        f"-instr-profile={profdata}",
        str(binaries[0]),
    ]
    for extra in binaries[1:]:
        cmd.extend(["-object", str(extra)])
    return cmd


def run_checked(
    cmd: list[str],
    *,
    env: dict[str, str] | None = None,
    label: str = "",
) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        prefix = f"[{label}] " if label else ""
        sys.stderr.write(f"{prefix}command failed (rc={proc.returncode}): {' '.join(cmd)}\n")
        if proc.stdout:
            sys.stderr.write(f"--- stdout ---\n{proc.stdout[-4000:]}\n")
        if proc.stderr:
            sys.stderr.write(f"--- stderr ---\n{proc.stderr[-4000:]}\n")
        raise RuntimeError(f"{prefix}command failed with exit code {proc.returncode}")
    return proc


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--binary",
        action="append",
        type=Path,
        required=True,
        help="Path to an instrumented test executable (repeatable)",
    )
    parser.add_argument(
        "--profraw-dir",
        type=Path,
        default=None,
        help="Directory for/containing .profraw files (defaults to temporary directory)",
    )
    parser.add_argument(
        "--no-run",
        action="store_true",
        help="Skip executing binaries and merge existing .profraw files from --profraw-dir",
    )
    parser.add_argument("--llvm-profdata", default=None, help="Explicit llvm-profdata path")
    parser.add_argument("--llvm-cov", default=None, help="Explicit llvm-cov path")
    parser.add_argument("--json-out", type=Path, default=None, help="Write JSON report to path")
    parser.add_argument(
        "--markdown-out", type=Path, default=None, help="Write Markdown report to path"
    )
    parser.add_argument(
        "--github-step-summary",
        action="store_true",
        help="Append Markdown report to $GITHUB_STEP_SUMMARY when set",
    )
    parser.add_argument(
        "--min-line-coverage",
        type=float,
        default=None,
        help="Fail if total production line coverage percentage is below this threshold",
    )
    args = parser.parse_args(argv)

    binaries = [b.resolve() for b in args.binary]
    for binary in binaries:
        if not binary.is_file():
            raise RuntimeError(f"Instrumented binary does not exist: {binary}")

    if args.no_run and args.profraw_dir is None:
        raise RuntimeError("--no-run requires --profraw-dir")

    llvm_profdata = find_llvm_tool("llvm-profdata", args.llvm_profdata)
    llvm_cov = find_llvm_tool("llvm-cov", args.llvm_cov)

    with tempfile.TemporaryDirectory(prefix="modern-sqlite-cov-") as tmp:
        work_dir = Path(tmp)
        profraw_dir = args.profraw_dir.resolve() if args.profraw_dir is not None else (work_dir / "profraw")
        profraw_dir.mkdir(parents=True, exist_ok=True)

        if not args.no_run:
            base_env = os.environ.copy()
            base_env["GTEST_BRIEF"] = "1"
            for idx, binary in enumerate(binaries):
                env = base_env.copy()
                env["LLVM_PROFILE_FILE"] = str(profraw_dir / f"bin{idx}-%p-%m.profraw")
                print(f"[coverage] running {binary.name} ...")
                run_checked([str(binary)], env=env, label=f"run:{binary.name}")

        profraw_files = sorted(profraw_dir.rglob("*.profraw"))
        if not profraw_files:
            raise RuntimeError(f"No .profraw files generated under {profraw_dir}")

        merged = work_dir / "merged.profdata"
        merge_cmd = [llvm_profdata, "merge", "-sparse", *[str(p) for p in profraw_files], "-o", str(merged)]
        run_checked(merge_cmd, label="llvm-profdata-merge")

        export_cmd = build_llvm_cov_export_command(llvm_cov, merged, binaries)
        exported = run_checked(export_cmd, label="llvm-cov-export")
        export_json = json.loads(exported.stdout)

        report = aggregate_llvm_cov_export(export_json)
        if report["total"]["files"] == 0 or report["total"]["lines"]["count"] == 0:
            raise RuntimeError(
                "Coverage export contained zero instrumented production files/lines; "
                "verify binaries were built with -DMODERN_SQLITE_ENABLE_COVERAGE=ON"
            )

        markdown = render_markdown_report(report)
        print(markdown)

        if args.json_out is not None:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        if args.markdown_out is not None:
            args.markdown_out.parent.mkdir(parents=True, exist_ok=True)
            args.markdown_out.write_text(markdown, encoding="utf-8")
        if args.github_step_summary:
            summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
            if summary_path:
                with Path(summary_path).open("a", encoding="utf-8") as fh:
                    fh.write(markdown)

        total_line_pct = float(report["total"]["lines"]["percent"])
        if args.min_line_coverage is not None and total_line_pct < args.min_line_coverage:
            sys.stderr.write(
                f"Total line coverage {total_line_pct:.2f}% is below threshold "
                f"{args.min_line_coverage:.2f}%\n"
            )
            return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
