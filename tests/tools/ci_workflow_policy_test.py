#!/usr/bin/env python3
"""Policy tests for GitHub Actions CI workflows and CMake preset contracts."""

from __future__ import annotations

import json
import pathlib
import re
import unittest

REPOSITORY_ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOWS_DIR = REPOSITORY_ROOT / ".github/workflows"
STANDARD_CI_WORKFLOW = WORKFLOWS_DIR / "ci.yml"
FULL_QUALITY_WORKFLOW = WORKFLOWS_DIR / "full-quality.yml"
NIGHTLY_QUALITY_WORKFLOW = WORKFLOWS_DIR / "nightly-quality.yml"
CMAKE_PRESETS = REPOSITORY_ROOT / "CMakePresets.json"
TESTS_CMAKE = REPOSITORY_ROOT / "tests/CMakeLists.txt"


def section_block(workflow: str, key: str, indent: int = 2) -> str:
    lines = workflow.splitlines()
    marker = (" " * indent) + f"{key}:"
    start = lines.index(marker)
    block = []
    for line in lines[start + 1 :]:
        leading = len(line) - len(line.lstrip())
        if line.strip() and leading <= indent:
            break
        block.append(line)
    return "\n".join(block)


def list_values(block: str, key: str) -> list[str]:
    lines = block.splitlines()
    marker = f"    {key}:"
    start = lines.index(marker)
    values = []
    for line in lines[start + 1 :]:
        leading = len(line) - len(line.lstrip())
        if line.strip() and leading <= 4:
            break
        if line.startswith("      - "):
            values.append(line.removeprefix("      - ").strip("\"'"))
    return values


def top_level_job_names(workflow: str) -> list[str]:
    jobs_block = section_block(workflow, "jobs", indent=0)
    return re.findall(r"^  ([a-zA-Z0-9_-]+):\s*$", jobs_block, re.MULTILINE)


class CiWorkflowPolicyTest(unittest.TestCase):
    def test_all_workflow_actions_are_sha_pinned(self) -> None:
        uses_re = re.compile(r"^\s*-?\s*uses:\s*([^\s#]+)", re.MULTILINE)
        sha_re = re.compile(r"^[^@]+@[0-9a-f]{40}$")
        for path in sorted(WORKFLOWS_DIR.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            uses = uses_re.findall(text)
            self.assertTrue(uses, f"{path.name} has no actions")
            for action in uses:
                with self.subTest(workflow=path.name, action=action):
                    self.assertRegex(action, sha_re)

    def test_standard_ci_triggers_ignore_markdown_and_not_labels(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        pr_block = section_block(ci, "pull_request")
        push_block = section_block(ci, "push")
        self.assertEqual(["**/*.md"], list_values(pr_block, "paths-ignore"))
        self.assertEqual(["**/*.md"], list_values(push_block, "paths-ignore"))
        self.assertNotIn("labeled", list_values(pr_block, "types"))

    def test_full_quality_is_manual_or_label_only_not_every_main_push(self) -> None:
        fq = FULL_QUALITY_WORKFLOW.read_text(encoding="utf-8")
        on_block = section_block(fq, "on", indent=0)
        self.assertIn("workflow_dispatch:", on_block)
        self.assertIn("pull_request:", on_block)
        self.assertNotIn("  push:", on_block)
        self.assertIn("github.event.label.name == 'full-quality'", fq)
        self.assertIn("contains(github.event.pull_request.labels.*.name, 'full-quality')", fq)

    def test_standard_ci_exposes_six_clean_jobs_with_single_macos_runner(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        jobs = top_level_job_names(ci)
        self.assertEqual(
            ["quality", "linux-release", "macos-release", "windows-msvc", "sanitizer", "tsan"],
            jobs,
        )
        macos_runners = re.findall(r"^\s+runs-on:\s*macos-\S+", ci, re.MULTILINE)
        self.assertEqual(["    runs-on: macos-26"], macos_runners)

        macos = section_block(ci, "macos-release")
        self.assertIn("uname -m | grep -Fx arm64", macos)
        self.assertIn("check_shared_exports.py", macos)
        self.assertIn("verify_install_consumer.py", macos)

    def test_quality_job_runs_discipline_format_and_parallel_changed_clang_tidy(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        quality = section_block(ci, "quality")
        self.assertIn("runs-on: ubuntu-26.04", quality)
        self.assertIn("CC: clang-22", quality)
        self.assertIn("CXX: clang++-22", quality)
        self.assertIn("python3 tools/check_engineering_discipline.py", quality)
        self.assertIn("python3 tools/project_graph.py validate", quality)
        self.assertIn("cmake --build --preset clang-tidy --target check-format", quality)
        self.assertIn("python3 tools/run_changed_clang_tidy.py", quality)
        self.assertIn("--jobs 4", quality)
        self.assertIn("--smoke-source src/base/bytes.cpp", quality)

    def test_linux_and_windows_verify_pinned_sqlite_exports_and_install_consumer(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        linux = section_block(ci, "linux-release")
        windows = section_block(ci, "windows-msvc")
        for name, block in (("linux-release", linux), ("windows-msvc", windows)):
            with self.subTest(job=name):
                self.assertIn("MODERN_SQLITE_PINNED_SQLITE_C", block)
                self.assertIn("MODERN_SQLITE_PINNED_SQLITE_H", block)
                self.assertIn("4cee66a6b5eecaf9a016fd62bdc64be75a1f5ab1c34c5881a539fdca639fada6", block)
                self.assertIn("ab12aaa090d3921ba8fd2c8c198ae1e8cafce79fd9897a5b89830fab1f6ecef5", block)
                self.assertIn("check_shared_exports.py", block)
                self.assertIn("verify_install_consumer.py", block)
                self.assertIn("MODERN_SQLITE_CTEST_UNIT_SHARDS=8", block)
        self.assertIn("ctest --preset windows-debug --parallel 4", windows)
        self.assertIn("windows_vfs.cpp.obj", windows)

    def test_ccache_keys_are_isolated_per_job_and_pr_restores_read_only(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        nightly = NIGHTLY_QUALITY_WORKFLOW.read_text(encoding="utf-8")

        # Every ccache-bearing job in ci.yml must use read-only actions/cache/restore on PRs.
        for job in ("linux-release", "macos-release", "windows-msvc", "sanitizer", "tsan"):
            block = section_block(ci, job)
            with self.subTest(job=job):
                self.assertIn("if: github.event_name == 'pull_request'", block)
                self.assertIn("uses: actions/cache/restore@", block)
                self.assertIn("if: github.event_name != 'pull_request'", block)
                self.assertIn("uses: actions/cache@", block)

        # Primary ccache save keys must be strictly unique across ci.yml and nightly-quality.yml.
        key_re = re.compile(r"^\s+key:\s*(ccache-v2-\S+)", re.MULTILINE)
        ci_slots = set(re.findall(r"ccache-v2-\$\{\{ runner\.os \}\}-\$\{\{ runner\.arch \}\}-([a-z0-9-]+)-\$\{\{", ci))
        nightly_slots = set(re.findall(
            r"^\s+key:\s*ccache-v2-\$\{\{ runner\.os \}\}-\$\{\{ runner\.arch \}\}-([a-z0-9-]+)-\$\{\{",
            nightly,
            re.MULTILINE,
        ))
        self.assertEqual(
            {"linux-release", "macos-release", "windows-debug", "asan-ubsan", "tsan"},
            ci_slots,
        )
        self.assertEqual(
            {"nightly-fuzz", "nightly-crash", "nightly-ecosystem", "nightly-coverage", "nightly-perf"},
            nightly_slots,
        )
        self.assertTrue(ci_slots.isdisjoint(nightly_slots))
        self.assertTrue(key_re.findall(ci))
        self.assertTrue(key_re.findall(nightly))

    def test_sanitizer_presets_keep_debug_asserts_with_o1_g1_flags(self) -> None:
        presets = json.loads(CMAKE_PRESETS.read_text(encoding="utf-8"))
        by_name = {item["name"]: item for item in presets["configurePresets"]}
        for name in ("asan-ubsan", "tsan"):
            with self.subTest(preset=name):
                preset = by_name[name]
                self.assertEqual("dev-debug", preset["inherits"])
                cv = preset["cacheVariables"]
                self.assertEqual("-O1 -g1", cv["CMAKE_C_FLAGS_DEBUG"])
                self.assertEqual("-O1 -g1", cv["CMAKE_CXX_FLAGS_DEBUG"])

    def test_unit_sharding_option_partitions_unit_tests_without_dropping_coverage(self) -> None:
        cmake = TESTS_CMAKE.read_text(encoding="utf-8")
        self.assertIn("if(MODERN_SQLITE_CTEST_UNIT_SHARDS GREATER 0)", cmake)
        self.assertIn("GTEST_TOTAL_SHARDS=${MODERN_SQLITE_CTEST_UNIT_SHARDS}", cmake)
        self.assertIn("GTEST_SHARD_INDEX=${_modern_sqlite_unit_shard}", cmake)
        self.assertNotIn("RUN_SERIAL TRUE", cmake)

    def test_nightly_quality_covers_full_clang_tidy_and_benchmark_cli_smoke(self) -> None:
        nightly = NIGHTLY_QUALITY_WORKFLOW.read_text(encoding="utf-8")
        jobs = top_level_job_names(nightly)
        self.assertEqual(
            [
                "fuzzers",
                "crash-and-differential",
                "ecosystem-drivers",
                "coverage",
                "performance-trend",
                "full-clang-tidy",
            ],
            jobs,
        )
        self.assertIn("_benchmark_cli", section_block(nightly, "performance-trend"))
        self.assertIn("modern_sqlite modern_sqlite_instrumentation", section_block(nightly, "full-clang-tidy"))


if __name__ == "__main__":
    unittest.main()
