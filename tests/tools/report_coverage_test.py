#!/usr/bin/env python3

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

from tools import report_coverage


class ReportCoverageTest(unittest.TestCase):
    def test_aggregate_groups_layers_and_filters_non_production_files(self) -> None:
        root = report_coverage.ROOT
        sample = {
            "data": [
                {
                    "files": [
                        {
                            "filename": str(root / "src/base/bytes.cpp"),
                            "summary": {
                                "lines": {"covered": 90, "count": 100},
                                "regions": {"covered": 45, "count": 50},
                                "functions": {"covered": 9, "count": 10},
                                "branches": {"covered": 18, "count": 20},
                            },
                        },
                        {
                            "filename": str(root / "src/syntax/parser_select.cpp"),
                            "summary": {
                                "lines": {"covered": 120, "count": 200},
                                "regions": {"covered": 80, "count": 100},
                                "functions": {"covered": 10, "count": 12},
                                "branches": {"covered": 30, "count": 60},
                            },
                        },
                        {
                            "filename": str(root / "include/modern_sqlite/database.hpp"),
                            "summary": {
                                "lines": {"covered": 75, "count": 80},
                                "regions": {"covered": 40, "count": 40},
                                "functions": {"covered": 15, "count": 15},
                                "branches": {"covered": 12, "count": 16},
                            },
                        },
                        {
                            "filename": str(root / "tests/unit/base/bytes_test.cpp"),
                            "summary": {
                                "lines": {"covered": 50, "count": 50},
                                "regions": {"covered": 10, "count": 10},
                                "functions": {"covered": 5, "count": 5},
                                "branches": {"covered": 0, "count": 0},
                            },
                        },
                        {
                            "filename": "/usr/include/c++/13/vector",
                            "summary": {"lines": {"covered": 10, "count": 100}},
                        },
                        {
                            "filename": "<built-in>",
                            "summary": {"lines": {"covered": 1, "count": 1}},
                        },
                        {
                            "filename": "",
                            "summary": {"lines": {"covered": 1, "count": 1}},
                        },
                    ]
                }
            ]
        }

        report = report_coverage.aggregate_llvm_cov_export(sample)
        self.assertEqual(report["total"]["files"], 3)
        self.assertEqual(report["total"]["lines"]["covered"], 285)
        self.assertEqual(report["total"]["lines"]["count"], 380)
        self.assertAlmostEqual(report["total"]["lines"]["percent"], 75.0)
        self.assertEqual(list(report["layers"].keys()), ["base", "syntax", "api"])
        self.assertEqual(report["layers"]["syntax"]["lines"]["percent"], 60.0)
        self.assertEqual(report["lowest_coverage_files"][0]["path"], "src/syntax/parser_select.cpp")

        md = report_coverage.render_markdown_report(report)
        self.assertIn("| `base` |", md)
        self.assertIn("| `syntax` |", md)
        self.assertIn("| `api` |", md)
        self.assertIn("| **Total** | **3** | **75.00% (285/380)** |", md)
        self.assertNotIn("bytes_test.cpp", md)

    def test_duplicate_canonical_filenames_keep_higher_coverage_entry(self) -> None:
        root = report_coverage.ROOT
        sample = {
            "data": [
                {
                    "files": [
                        {
                            "filename": str(root / "include/modern_sqlite/database.hpp"),
                            "summary": {"lines": {"covered": 10, "count": 80}},
                        },
                        {
                            "filename": str(root / "src/../include/modern_sqlite/database.hpp"),
                            "summary": {"lines": {"covered": 72, "count": 80}},
                        },
                    ]
                }
            ]
        }
        report = report_coverage.aggregate_llvm_cov_export(sample)
        self.assertEqual(report["total"]["files"], 1)
        self.assertEqual(report["total"]["lines"]["covered"], 72)
        self.assertAlmostEqual(report["total"]["lines"]["percent"], 90.0)

    def test_windows_backslash_paths_and_empty_export_zero_percent(self) -> None:
        win_root = Path("C:/repo/modern-sqlite")
        rel = report_coverage.normalize_repo_relative(
            r"C:\repo\modern-sqlite\src\vm\vm_step.cpp",
            repo_root=win_root,
        )
        self.assertEqual(rel, "src/vm/vm_step.cpp")
        empty = report_coverage.aggregate_llvm_cov_export({"data": []})
        self.assertEqual(empty["total"]["files"], 0)
        self.assertEqual(empty["total"]["lines"]["count"], 0)
        self.assertEqual(empty["total"]["lines"]["percent"], 0.0)

    def test_build_llvm_cov_export_command_multi_binary(self) -> None:
        cmd = report_coverage.build_llvm_cov_export_command(
            "llvm-cov",
            Path("/tmp/merged.profdata"),
            [Path("/tmp/bin_a"), Path("/tmp/bin_b"), Path("/tmp/bin_c")],
        )
        self.assertEqual(
            cmd,
            [
                "llvm-cov",
                "export",
                "--summary-only",
                f"--ignore-filename-regex={report_coverage.IGNORE_FILENAME_REGEX}",
                f"-instr-profile={Path('/tmp/merged.profdata')}",
                str(Path("/tmp/bin_a")),
                "-object",
                str(Path("/tmp/bin_b")),
                "-object",
                str(Path("/tmp/bin_c")),
            ],
        )

    def test_build_llvm_cov_export_command_requires_binary(self) -> None:
        with self.assertRaises(RuntimeError):
            report_coverage.build_llvm_cov_export_command("llvm-cov", Path("/tmp/m.profdata"), [])

    def test_main_enforces_empty_export_threshold_and_outputs(self) -> None:
        root = report_coverage.ROOT
        sample_export = json.dumps(
            {
                "data": [
                    {
                        "files": [
                            {
                                "filename": str(root / "src/base/bytes.cpp"),
                                "summary": {
                                    "lines": {"covered": 80, "count": 100},
                                    "regions": {"covered": 40, "count": 50},
                                    "functions": {"covered": 8, "count": 10},
                                    "branches": {"covered": 16, "count": 20},
                                },
                            }
                        ]
                    }
                ]
            }
        )

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake_bin = tmp_path / "fake_test"
            fake_bin.write_text("stub", encoding="utf-8")
            profraw_dir = tmp_path / "profraw"
            profraw_dir.mkdir()
            (profraw_dir / "a.profraw").write_bytes(b"prof")
            json_out = tmp_path / "out/cov.json"
            md_out = tmp_path / "out/cov.md"
            gh_summary = tmp_path / "gh_summary.md"

            def fake_run(cmd: list[str], *, env: dict[str, str] | None = None, label: str = ""):
                if label == "llvm-cov-export":
                    return subprocess.CompletedProcess(cmd, 0, stdout=sample_export, stderr="")
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            with (
                mock.patch.object(report_coverage, "find_llvm_tool", side_effect=lambda name, _e=None: name),
                mock.patch.object(report_coverage, "run_checked", side_effect=fake_run),
                mock.patch.dict(os.environ, {"GITHUB_STEP_SUMMARY": str(gh_summary)}),
            ):
                rc_pass = report_coverage.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--profraw-dir",
                        str(profraw_dir),
                        "--no-run",
                        "--json-out",
                        str(json_out),
                        "--markdown-out",
                        str(md_out),
                        "--github-step-summary",
                        "--min-line-coverage",
                        "75.0",
                    ]
                )
                self.assertEqual(rc_pass, 0)
                self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["total"]["lines"]["percent"], 80.0)
                self.assertIn("`base`", md_out.read_text(encoding="utf-8"))
                self.assertIn("`base`", gh_summary.read_text(encoding="utf-8"))

                rc_fail = report_coverage.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--profraw-dir",
                        str(profraw_dir),
                        "--no-run",
                        "--min-line-coverage",
                        "85.0",
                    ]
                )
                self.assertEqual(rc_fail, 1)

            # Empty export must raise RuntimeError rather than silently passing threshold.
            def empty_export_run(cmd: list[str], *, env: dict[str, str] | None = None, label: str = ""):
                if label == "llvm-cov-export":
                    return subprocess.CompletedProcess(cmd, 0, stdout='{"data": []}', stderr="")
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            with (
                mock.patch.object(report_coverage, "find_llvm_tool", side_effect=lambda name, _e=None: name),
                mock.patch.object(report_coverage, "run_checked", side_effect=empty_export_run),
            ):
                with self.assertRaises(RuntimeError):
                    report_coverage.main(
                        [
                            "--binary",
                            str(fake_bin),
                            "--profraw-dir",
                            str(profraw_dir),
                            "--no-run",
                            "--min-line-coverage",
                            "50.0",
                        ]
                    )

            # Missing .profraw files must raise RuntimeError.
            empty_profraw = tmp_path / "empty_profraw"
            empty_profraw.mkdir()
            with mock.patch.object(report_coverage, "find_llvm_tool", side_effect=lambda name, _e=None: name):
                with self.assertRaises(RuntimeError):
                    report_coverage.main(
                        [
                            "--binary",
                            str(fake_bin),
                            "--profraw-dir",
                            str(empty_profraw),
                            "--no-run",
                        ]
                    )

            # Missing llvm tool must raise RuntimeError.
            with self.assertRaises(RuntimeError):
                report_coverage.find_llvm_tool("llvm-cov", explicit="/nonexistent/llvm-cov-tool")


if __name__ == "__main__":
    unittest.main()
