#!/usr/bin/env python3

from __future__ import annotations

import argparse
import hashlib
import io
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr
from copy import deepcopy
from unittest import mock


ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/write_performance.py"
TOOL_V2 = ROOT / "tools/write_performance_v2.py"
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools import write_performance
from tools import write_performance_v2
from tests.performance import write_benchmark_cli_test


CASES = (
    (
        "create-table-implicit",
        "create",
        "zero",
        "statement",
        ["CREATE TABLE tNNN(id INTEGER PRIMARY KEY,v BLOB NOT NULL DEFAULT x'')"],
        256,
        256,
        0,
    ),
    (
        "insert-point-implicit",
        "insert_point",
        "schema",
        "row",
        ["INSERT INTO kv(k,v,version) VALUES(?1,?2,0)"],
        512,
        512,
        512,
    ),
    (
        "insert-batch-explicit",
        "insert_batch",
        "schema",
        "row",
        ["BEGIN", "INSERT INTO kv(k,v,version) VALUES(?1,?2,0)", "COMMIT"],
        1,
        65_536,
        65_536,
    ),
    (
        "update-point-implicit",
        "update_point",
        "populated",
        "row",
        ["UPDATE kv SET v=?1,version=version+1 WHERE k=?2"],
        512,
        512,
        512,
    ),
    (
        "update-scan-implicit",
        "update_scan",
        "populated",
        "row",
        ["UPDATE kv SET v=?1,version=version+1 WHERE k>=1"],
        1,
        1,
        65_536,
    ),
    (
        "delete-point-implicit",
        "delete_point",
        "populated",
        "row",
        ["DELETE FROM kv WHERE k=?1"],
        512,
        512,
        512,
    ),
    (
        "delete-scan-implicit",
        "delete_scan",
        "populated",
        "row",
        ["DELETE FROM kv WHERE k>=1"],
        1,
        1,
        65_536,
    ),
    (
        "mixed-batch-commit",
        "mixed_commit",
        "populated",
        "row_mutation",
        [
            "BEGIN",
            "UPDATE kv SET v=?1,version=version+1 WHERE k=?2",
            "DELETE FROM kv WHERE k=?1",
            "INSERT INTO kv(k,v,version) VALUES(?1,?2,0)",
            "COMMIT",
        ],
        1,
        12_288,
        12_288,
    ),
    (
        "mixed-batch-rollback",
        "mixed_rollback",
        "populated",
        "row_mutation",
        [
            "BEGIN",
            "UPDATE kv SET v=?1,version=version+1 WHERE k=?2",
            "DELETE FROM kv WHERE k=?1",
            "INSERT INTO kv(k,v,version) VALUES(?1,?2,0)",
            "ROLLBACK",
        ],
        1,
        12_288,
        12_288,
    ),
)

EXPECTED_WORK = {
    "create-table-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 0,
            "changed_rows": 0,
            "final_rows": 0,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "424687ee21154511",
        },
        "baseline": {
            "transactions": 256,
            "dml_operations": 256,
            "row_mutations": 0,
            "changed_rows": 0,
            "final_rows": 0,
            "last_insert_rowid": 0,
            "schema_objects": 256,
            "digest": "67829c991b8509a9",
        },
    },
    "insert-point-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 1,
            "changed_rows": 1,
            "final_rows": 1,
            "last_insert_rowid": 1,
            "schema_objects": 1,
            "digest": "e0552c11f499c717",
        },
        "baseline": {
            "transactions": 512,
            "dml_operations": 512,
            "row_mutations": 512,
            "changed_rows": 512,
            "final_rows": 512,
            "last_insert_rowid": 512,
            "schema_objects": 1,
            "digest": "2138add81b82284d",
        },
    },
    "insert-batch-explicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 8,
            "row_mutations": 8,
            "changed_rows": 8,
            "final_rows": 8,
            "last_insert_rowid": 8,
            "schema_objects": 1,
            "digest": "d0bea8480021ad75",
        },
        "baseline": {
            "transactions": 1,
            "dml_operations": 65_536,
            "row_mutations": 65_536,
            "changed_rows": 65_536,
            "final_rows": 65_536,
            "last_insert_rowid": 65_536,
            "schema_objects": 1,
            "digest": "32312236c967f3ff",
        },
    },
    "update-point-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 1,
            "changed_rows": 1,
            "final_rows": 65_536,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "0a45750b4534b536",
        },
        "baseline": {
            "transactions": 512,
            "dml_operations": 512,
            "row_mutations": 512,
            "changed_rows": 512,
            "final_rows": 65_536,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "518e297c1461308c",
        },
    },
    "update-scan-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 8,
            "changed_rows": 8,
            "final_rows": 65_536,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "dc2ea3dddf5856ff",
        },
        "baseline": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 65_536,
            "changed_rows": 65_536,
            "final_rows": 65_536,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "2821e47c2a7bca80",
        },
    },
    "delete-point-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 1,
            "changed_rows": 1,
            "final_rows": 65_535,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "7839b461492409a8",
        },
        "baseline": {
            "transactions": 512,
            "dml_operations": 512,
            "row_mutations": 512,
            "changed_rows": 512,
            "final_rows": 65_024,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "6de42b7c34551b32",
        },
    },
    "delete-scan-implicit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 8,
            "changed_rows": 8,
            "final_rows": 65_528,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "ff71062fc55ae92f",
        },
        "baseline": {
            "transactions": 1,
            "dml_operations": 1,
            "row_mutations": 65_536,
            "changed_rows": 65_536,
            "final_rows": 0,
            "last_insert_rowid": 0,
            "schema_objects": 1,
            "digest": "cbf29ce484222325",
        },
    },
    "mixed-batch-commit": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 8,
            "row_mutations": 8,
            "changed_rows": 8,
            "final_rows": 65_538,
            "last_insert_rowid": 65_540,
            "schema_objects": 1,
            "digest": "132249e7b75e8215",
        },
        "baseline": {
            "transactions": 1,
            "dml_operations": 12_288,
            "row_mutations": 12_288,
            "changed_rows": 12_288,
            "final_rows": 65_536,
            "last_insert_rowid": 69_632,
            "schema_objects": 1,
            "digest": "43efe28707af1ec6",
        },
    },
    "mixed-batch-rollback": {
        "smoke": {
            "transactions": 1,
            "dml_operations": 8,
            "row_mutations": 8,
            "changed_rows": 8,
            "final_rows": 65_536,
            "last_insert_rowid": 65_540,
            "schema_objects": 1,
            "digest": "32312236c967f3ff",
        },
        "baseline": {
            "transactions": 1,
            "dml_operations": 12_288,
            "row_mutations": 12_288,
            "changed_rows": 12_288,
            "final_rows": 65_536,
            "last_insert_rowid": 69_632,
            "schema_objects": 1,
            "digest": "32312236c967f3ff",
        },
    },
}

MODERN_COUNTER_NAMES = (
    "allocations",
    "bytes_copied",
    "vfs_calls",
    "pages_read",
    "pages_written",
    "cache_hits",
    "cache_misses",
    "btree_comparisons",
    "vm_instructions",
    "planner_work",
)
SQLITE_COUNTER_NAMES = (
    "cache_bytes_current",
    "cache_hits",
    "cache_misses",
    "cache_writes",
    "changes",
    "fullscan_steps",
    "malloc_count_current",
    "malloc_count_highwater",
    "malloc_size_highwater",
    "reprepares",
    "statement_runs",
    "total_changes",
    "vm_steps",
)
VFS_FILE_COUNTER_NAMES = (
    "open_calls",
    "close_calls",
    "read_calls",
    "read_bytes",
    "write_calls",
    "write_bytes",
    "sync_calls",
    "truncate_calls",
    "delete_calls",
    "directory_sync_requests",
    "lock_calls",
    "unlock_calls",
    "access_calls",
    "full_path_calls",
)


def build_identity(instrumentation: bool) -> dict[str, object]:
    return {
        "architecture": "arm64",
        "build_type": "Release",
        "compiler": {"id": "clang", "version": "test"},
        "cplusplus": 202302,
        "coverage": False,
        "instrumentation": instrumentation,
        "sanitizers": False,
        "standard_library": {"id": "libc++", "version": "test"},
    }


def source_identity() -> dict[str, str]:
    return {"revision": "a" * 40, "tree": "b" * 40}


def sqlite_identity() -> dict[str, object]:
    return {
        "compile_options": list(
            write_performance._SQLITE_SEMANTIC_COMPILE_OPTIONS
        ),
        "source_id": write_performance.SQLITE_SOURCE_ID,
        "version": write_performance.SQLITE_VERSION,
    }


def initial_database(case_id: str) -> dict[str, object]:
    if case_id == "create-table-implicit":
        return {
            "sha256": hashlib.sha256(b"").hexdigest(),
            "size_bytes": 0,
            "page_count": 0,
            "freelist_count": 0,
            "schema_cookie": 0,
        }
    size_bytes = (
        8192
        if case_id.startswith("insert-")
        else 17_952_768
    )
    return {
        "sha256": "a" * 64,
        "size_bytes": size_bytes,
        "page_count": size_bytes // 4096,
        "freelist_count": 0,
        "schema_cookie": 1,
    }


def report_work(case_id: str, run_kind: str) -> dict[str, object]:
    work = deepcopy(EXPECTED_WORK[case_id][run_kind])
    initial = initial_database(case_id)
    if case_id == "mixed-batch-rollback":
        final_database = deepcopy(initial)
    else:
        page_count = 2
        final_database = {
            "sha256": "c" * 64,
            "size_bytes": page_count * 4096,
            "page_count": page_count,
            "freelist_count": 0,
            "schema_cookie": (
                work["dml_operations"]
                if case_id == "create-table-implicit"
                else initial["schema_cookie"]
            ),
        }
    work["final_database"] = final_database
    return work


def valid_manifest() -> dict[str, object]:
    digest = "1" * 16
    sha256 = "a" * 64
    return {
        "schema_version": 1,
        "workload_semantics_version": 1,
        "sqlite_profile": "sqlite-oracle-profile-v1",
        "sqlite_semantic_compile_options": list(
            write_performance._SQLITE_SEMANTIC_COMPILE_OPTIONS
        ),
        "configuration": {
            "page_size": 4096,
            "cache_pages": 512,
            "mmap_bytes": 0,
            "temp_store": "memory",
            "journal_mode": "delete",
            "matched_synchronous": "full",
            "locking_mode": "normal",
            "thread_mode": "single",
        },
        "diagnostic_work": "baseline",
        "profiles": [
            {
                "id": "engine-default",
                "guard": False,
                "sqlite_configuration": "default",
            },
            {
                "id": "matched-durable",
                "guard": True,
                "sqlite_configuration": "explicit",
            },
        ],
        "rounds": [
            {
                "index": 0,
                "case_order": "canonical",
                "engine_order": ["modern", "sqlite"],
            },
            {
                "index": 1,
                "case_order": "reverse",
                "engine_order": ["sqlite", "modern"],
            },
            {
                "index": 2,
                "case_order": "canonical",
                "engine_order": ["modern", "sqlite"],
            },
        ],
        "timing_repetitions": 3,
        "minimum_wall_ns": 20_000_000,
        "fixtures": [
            {
                "id": "schema",
                "path": "tests/fixtures/write_performance/schema.db",
                "sql_path": "tests/fixtures/write_performance/schema.sql",
                "sha256": sha256,
                "sql_sha256": sha256,
                "size_bytes": 8192,
                "page_size": 4096,
                "page_count": 2,
                "row_count": 0,
                "value_size": 256,
                "content_digest": digest,
                "freelist_count": 0,
                "schema_cookie": 1,
            },
            {
                "id": "populated",
                "path": "tests/fixtures/write_performance/populated.db",
                "sql_path": "tests/fixtures/write_performance/populated.sql",
                "sha256": sha256,
                "sql_sha256": sha256,
                "size_bytes": 17_952_768,
                "page_size": 4096,
                "page_count": 4383,
                "row_count": 65_536,
                "value_size": 256,
                "content_digest": digest,
                "freelist_count": 0,
                "schema_cookie": 1,
            },
        ],
        "cases": [
            {
                "id": case_id,
                "kind": kind,
                "fixture": fixture,
                "primary_unit": primary_unit,
                "sql": list(sql),
                "expected": deepcopy(EXPECTED_WORK[case_id]),
                "transactions": transactions,
                "dml_operations": dml_operations,
                "row_mutations": row_mutations,
            }
            for (
                case_id,
                kind,
                fixture,
                primary_unit,
                sql,
                transactions,
                dml_operations,
                row_mutations,
            ) in CASES
        ],
        "guard": {
            "profile": "matched-durable",
            "maximum_wall_ratio": {"numerator": 10, "denominator": 1},
            "maximum_cpu_ratio": {"numerator": 10, "denominator": 1},
        },
        "key_order": {
            "algorithm": "splitmix64-rejection-fisher-yates-v1",
            "seed": "d1b54a32d192ed03",
        },
    }


def valid_timing_report(
    *,
    engine: str = "modern",
    profile: str = "matched-durable",
    case_id: str = "insert-point-implicit",
    run_kind: str = "smoke",
) -> dict[str, object]:
    work = report_work(case_id, run_kind)
    repetition_count = 1 if run_kind == "smoke" else 3
    matched_configuration = {
        "page_size": 4096,
        "cache_size": 512,
        "mmap_bytes": 0,
        "temp_store": "memory",
        "journal_mode": "delete",
        "synchronous": "full",
        "locking_mode": "normal",
        "thread_mode": "single",
    }
    configuration = deepcopy(matched_configuration)
    if engine == "sqlite" and profile == "engine-default":
        configuration["cache_size"] = -2000
        configuration["temp_store"] = "default"
    repetitions = []
    for index in range(repetition_count):
        repetition = deepcopy(work)
        repetition.update(
            {
                "index": index,
                "wall_ns": 1_000_000
                if run_kind == "smoke"
                else 20_000_000 + index,
                "cpu_ns": 0,
            }
        )
        repetitions.append(repetition)
    return {
        "build": build_identity(False),
        "case": case_id,
        "completion": {
            "fresh_databases": repetition_count + 1,
            "measured_repetitions": repetition_count,
            "post_verifications": repetition_count + 1,
            "pre_verifications": 1,
            "status": "complete",
            "warmups": 1,
        },
        "effective_configuration": configuration,
        "engine": engine,
        "initial_database": initial_database(case_id),
        "mode": "timing",
        "profile": profile,
        "repetitions": repetitions,
        "run_kind": run_kind,
        "schema_version": 1,
        "source": source_identity(),
        "sqlite": sqlite_identity(),
        "timer": {
            "cpu": "CLOCK_PROCESS_CPUTIME_ID",
            "wall": "steady_clock",
        },
        "warmup": work,
        "workload_semantics_version": 1,
    }


def valid_diagnostic_report(
    *,
    engine: str = "modern",
    profile: str = "matched-durable",
    case_id: str = "insert-point-implicit",
) -> dict[str, object]:
    modern_counters: dict[str, int] = {}
    sqlite_counters: dict[str, int] = {}
    vfs_counters: dict[str, object] = {}
    if engine == "modern":
        modern_counters = {name: 1 for name in MODERN_COUNTER_NAMES}
        file_counters = {name: 0 for name in VFS_FILE_COUNTER_NAMES}
        file_counters.update(
            {
                "open_calls": 1,
                "close_calls": 1,
                "read_calls": 1,
                "read_bytes": 4096,
            }
        )
        vfs_counters = {
            "global": {"random_byte_calls": 0},
            "main_database": deepcopy(file_counters),
            "main_journal": {
                name: 0 for name in VFS_FILE_COUNTER_NAMES
            },
            "subjournal": {name: 0 for name in VFS_FILE_COUNTER_NAMES},
            "write_ahead_log": {
                name: 0 for name in VFS_FILE_COUNTER_NAMES
            },
        }
    else:
        sqlite_counters = {name: 1 for name in SQLITE_COUNTER_NAMES}
        sqlite_counters["reprepares"] = 0
        sqlite_counters["fullscan_steps"] = 0
    configuration = deepcopy(
        valid_timing_report(
            engine=engine,
            profile=profile,
            case_id=case_id,
        )["effective_configuration"]
    )
    return {
        "build": build_identity(True),
        "case": case_id,
        "completion": {
            "diagnostic_runs": 1,
            "fresh_databases": 2,
            "post_verifications": 2,
            "pre_verifications": 1,
            "status": "complete",
            "warmups": 1,
        },
        "counters": {
            "modern": modern_counters,
            "sqlite": sqlite_counters,
            "vfs": vfs_counters,
        },
        "diagnostic_schema_version": 1,
        "effective_configuration": configuration,
        "engine": engine,
        "initial_database": initial_database(case_id),
        "mode": "diagnostic",
        "profile": profile,
        "schema_version": 1,
        "source": source_identity(),
        "sqlite": sqlite_identity(),
        "work": report_work(case_id, "baseline"),
        "workload_semantics_version": 1,
    }


class WritePerformanceToolTest(unittest.TestCase):
    def run_tool(
        self,
        manifest_text: str | None,
        *extra: str,
        tool: pathlib.Path = TOOL,
    ) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as temporary:
            manifest = pathlib.Path(temporary) / "workloads.json"
            if manifest_text is not None:
                manifest.write_text(manifest_text, encoding="utf-8")
            return subprocess.run(
                [
                    sys.executable,
                    tool,
                    "validate-workloads",
                    "--workloads",
                    manifest,
                    *extra,
                ],
                cwd=ROOT,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )

    def test_accepts_the_canonical_manifest_shape(self) -> None:
        completed = self.run_tool(
            json.dumps(valid_manifest(), sort_keys=True)
        )
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertEqual(
            "validated 9 write performance cases and 2 profiles\n",
            completed.stdout,
        )
        self.assertEqual("", completed.stderr)

    def test_accepts_version_two_with_profile_specific_modern_temp_store(
        self,
    ) -> None:
        manifest = valid_manifest()
        manifest["workload_semantics_version"] = 2
        completed = self.run_tool(
            json.dumps(manifest, sort_keys=True),
            tool=TOOL_V2,
        )
        self.assertEqual(0, completed.returncode, completed.stderr)

        engine_default = valid_timing_report(
            engine="modern",
            profile="engine-default",
        )
        engine_default["workload_semantics_version"] = 2
        engine_default["effective_configuration"]["temp_store"] = "file"
        self.assertIs(
            engine_default,
            write_performance_v2.validate_raw_timing_report(
                engine_default,
                workload_manifest=manifest,
                expected_engine="modern",
                expected_profile="engine-default",
                expected_case="insert-point-implicit",
                expected_run_kind="smoke",
            ),
        )
        wrong_default = deepcopy(engine_default)
        wrong_default["effective_configuration"]["temp_store"] = "memory"
        with self.assertRaisesRegex(
            write_performance_v2.HarnessError,
            "effective configuration does not match",
        ):
            write_performance_v2.validate_raw_timing_report(
                wrong_default,
                workload_manifest=manifest,
                expected_engine="modern",
                expected_profile="engine-default",
                expected_case="insert-point-implicit",
                expected_run_kind="smoke",
            )

        matched = valid_timing_report(
            engine="modern",
            profile="matched-durable",
        )
        matched["workload_semantics_version"] = 2
        self.assertIs(
            matched,
            write_performance_v2.validate_raw_timing_report(
                matched,
                workload_manifest=manifest,
                expected_engine="modern",
                expected_profile="matched-durable",
                expected_case="insert-point-implicit",
                expected_run_kind="smoke",
            ),
        )

    def test_historical_input_references_do_not_bind_to_current_files(
        self,
    ) -> None:
        reference = {
            "role": "benchmark-source",
            "path": "historical/write_performance.cpp",
            "sha256": "a" * 64,
            "size_bytes": 123,
        }
        expected = ROOT / "historical/write_performance.cpp"
        self.assertEqual(
            expected,
            write_performance_v2._validate_input_reference(
                reference,
                repository_root=ROOT,
                label="historical input",
                verify_current_file=False,
            ),
        )
        with self.assertRaisesRegex(
            write_performance_v2.HarnessError,
            "input does not exist",
        ):
            write_performance_v2._validate_input_reference(
                reference,
                repository_root=ROOT,
                label="historical input",
            )

        malformed = dict(reference)
        malformed["sha256"] = "not-a-digest"
        with self.assertRaisesRegex(
            write_performance_v2.HarnessError,
            "sha256 is invalid",
        ):
            write_performance_v2._validate_input_reference(
                malformed,
                repository_root=ROOT,
                label="historical input",
                verify_current_file=False,
            )

    def test_accepts_timing_and_diagnostic_binary_identities(self) -> None:
        for instrumentation in (False, True):
            with self.subTest(instrumentation=instrumentation):
                identity = {
                    "build": build_identity(instrumentation),
                    "mode": "identity",
                    "schema_version": 1,
                    "source": source_identity(),
                    "sqlite": sqlite_identity(),
                }
                self.assertIs(
                    identity,
                    write_performance.validate_binary_identity(
                        identity,
                        instrumentation=instrumentation,
                    ),
                )

    def test_rejects_duplicate_json_keys(self) -> None:
        manifest = json.dumps(valid_manifest(), sort_keys=True)
        manifest = manifest.replace(
            '"schema_version": 1',
            '"schema_version": 1, "schema_version": 1',
            1,
        )
        completed = self.run_tool(manifest)
        self.assertEqual(1, completed.returncode)
        self.assertIn("duplicate JSON key: schema_version", completed.stderr)

    def test_rejects_unknown_fields_and_boolean_counts(self) -> None:
        for mutate, expected in (
            (
                lambda value: value.__setitem__("unknown", 1),
                "workload manifest has invalid keys",
            ),
            (
                lambda value: value["cases"][0].__setitem__(
                    "transactions", True
                ),
                "case create-table-implicit.transactions must be an integer",
            ),
            (
                lambda value: value.__setitem__("schema_version", True),
                "schema_version must be an integer",
            ),
            (
                lambda value: value["profiles"][0].__setitem__("guard", 0),
                "profiles[0].guard must be bool",
            ),
        ):
            with self.subTest(expected=expected):
                manifest = valid_manifest()
                mutate(manifest)
                completed = self.run_tool(json.dumps(manifest))
                self.assertEqual(1, completed.returncode)
                self.assertIn(expected, completed.stderr)

    def test_requires_exact_profiles_rounds_and_guard(self) -> None:
        mutations = (
            (
                lambda value: value["profiles"].reverse(),
                "profiles must be engine-default then matched-durable",
            ),
            (
                lambda value: value["rounds"][1].__setitem__(
                    "engine_order", ["modern", "sqlite"]
                ),
                "round 1 has the wrong engine order",
            ),
            (
                lambda value: value["guard"].__setitem__(
                    "profile", "engine-default"
                ),
                "guard.profile must be matched-durable",
            ),
        )
        for mutate, expected in mutations:
            with self.subTest(expected=expected):
                manifest = valid_manifest()
                mutate(manifest)
                completed = self.run_tool(json.dumps(manifest))
                self.assertEqual(1, completed.returncode)
                self.assertIn(expected, completed.stderr)

    def test_requires_every_immutable_case_exactly_once(self) -> None:
        manifest = valid_manifest()
        manifest["cases"].pop()
        completed = self.run_tool(json.dumps(manifest))
        self.assertEqual(1, completed.returncode)
        self.assertIn("case IDs do not match workload semantics version 1", completed.stderr)

        manifest = valid_manifest()
        manifest["cases"][0]["sql"][0] += " "
        completed = self.run_tool(json.dumps(manifest))
        self.assertEqual(1, completed.returncode)
        self.assertIn("case create-table-implicit.sql is not canonical", completed.stderr)

        manifest = valid_manifest()
        manifest["cases"][0]["expected"]["baseline"]["digest"] = "0" * 16
        completed = self.run_tool(json.dumps(manifest))
        self.assertEqual(1, completed.returncode)
        self.assertIn(
            "case create-table-implicit.expected.baseline is not canonical",
            completed.stderr,
        )

    def test_requires_the_pinned_key_order(self) -> None:
        manifest = valid_manifest()
        manifest["key_order"]["seed"] = "0000000000000000"
        completed = self.run_tool(json.dumps(manifest))
        self.assertEqual(1, completed.returncode)
        self.assertIn("key_order is not canonical", completed.stderr)

    def test_accepts_strict_smoke_and_baseline_timing_reports(self) -> None:
        manifest = valid_manifest()
        for engine, profile, run_kind in (
            ("modern", "engine-default", "smoke"),
            ("sqlite", "engine-default", "smoke"),
            ("modern", "matched-durable", "baseline"),
            ("sqlite", "matched-durable", "baseline"),
        ):
            with self.subTest(
                engine=engine,
                profile=profile,
                run_kind=run_kind,
            ):
                report = valid_timing_report(
                    engine=engine,
                    profile=profile,
                    run_kind=run_kind,
                )
                self.assertIs(
                    report,
                    write_performance.validate_raw_timing_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine=engine,
                        expected_profile=profile,
                        expected_case="insert-point-implicit",
                        expected_run_kind=run_kind,
                    ),
                )

    def test_rejects_malformed_timing_report_structure_and_types(self) -> None:
        manifest = valid_manifest()
        mutations = (
            (
                lambda report: report.__setitem__("unknown", 1),
                "timing report has invalid keys",
            ),
            (
                lambda report: report["repetitions"][0].__setitem__(
                    "wall_ns", True
                ),
                "wall_ns must be an integer",
            ),
            (
                lambda report: report.__setitem__("schema_version", True),
                "schema_version must be an integer",
            ),
            (
                lambda report: report["completion"].__setitem__(
                    "pre_verifications", True
                ),
                "pre_verifications must be an integer",
            ),
            (
                lambda report: report["completion"].__setitem__(
                    "fresh_databases", 3
                ),
                "completion does not match the run kind",
            ),
            (
                lambda report: report["effective_configuration"].__setitem__(
                    "cache_size", -2000
                ),
                "effective configuration does not match",
            ),
        )
        for mutate, expected in mutations:
            with self.subTest(expected=expected):
                report = valid_timing_report()
                mutate(report)
                with self.assertRaisesRegex(
                    write_performance.HarnessError,
                    expected,
                ):
                    write_performance.validate_raw_timing_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine="modern",
                        expected_profile="matched-durable",
                        expected_case="insert-point-implicit",
                        expected_run_kind="smoke",
                    )

    def test_rejects_wrong_work_repetitions_and_short_baseline(self) -> None:
        manifest = valid_manifest()
        mutations = (
            (
                lambda report: report["warmup"].__setitem__(
                    "changed_rows", 2
                ),
                "warmup does not match the workload manifest",
            ),
            (
                lambda report: report["repetitions"][1].__setitem__("index", 0),
                "repetition indexes are incomplete or duplicated",
            ),
            (
                lambda report: report["repetitions"][0].__setitem__(
                    "wall_ns", 19_999_999
                ),
                "below the 20000000 minimum wall time",
            ),
            (
                lambda report: report["repetitions"][0].__setitem__(
                    "digest", "0" * 16
                ),
                "does not match the workload manifest",
            ),
        )
        for mutate, expected in mutations:
            with self.subTest(expected=expected):
                report = valid_timing_report(run_kind="baseline")
                mutate(report)
                with self.assertRaisesRegex(
                    write_performance.HarnessError,
                    expected,
                ):
                    write_performance.validate_raw_timing_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine="modern",
                        expected_profile="matched-durable",
                        expected_case="insert-point-implicit",
                        expected_run_kind="baseline",
                    )

    def test_rejects_invalid_database_fingerprints(self) -> None:
        manifest = valid_manifest()
        mutations = (
            (
                "insert-point-implicit",
                lambda report: report["initial_database"].__setitem__(
                    "sha256", "0" * 64
                ),
                "initial database does not match the fixture",
            ),
            (
                "insert-point-implicit",
                lambda report: report["warmup"]["final_database"].__setitem__(
                    "page_count", True
                ),
                "page_count must be an integer",
            ),
            (
                "mixed-batch-rollback",
                lambda report: report["warmup"]["final_database"].__setitem__(
                    "sha256", "0" * 64
                ),
                "rollback database is not byte-identical",
            ),
        )
        for case_id, mutate, expected in mutations:
            with self.subTest(case=case_id, expected=expected):
                report = valid_timing_report(case_id=case_id)
                mutate(report)
                with self.assertRaisesRegex(
                    write_performance.HarnessError,
                    expected,
                ):
                    write_performance.validate_raw_timing_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine="modern",
                        expected_profile="matched-durable",
                        expected_case=case_id,
                        expected_run_kind="smoke",
                    )

    def test_strict_json_bytes_reject_duplicate_and_nonfinite_values(self) -> None:
        for data, expected in (
            (b'{"schema_version":1,"schema_version":1}', "duplicate JSON key"),
            (b'{"value":NaN}', "non-finite JSON number"),
            (b"\xff", "not UTF-8"),
            (b" " * (4 * 1024 * 1024 + 1), "exceeds the byte limit"),
        ):
            with self.subTest(expected=expected):
                with self.assertRaisesRegex(
                    write_performance.HarnessError,
                    expected,
                ):
                    write_performance.load_json_bytes_strict(
                        data,
                        "timing report",
                    )

    def test_accepts_engine_specific_diagnostic_reports(self) -> None:
        manifest = valid_manifest()
        for engine, profile in (
            ("modern", "engine-default"),
            ("sqlite", "engine-default"),
            ("modern", "matched-durable"),
            ("sqlite", "matched-durable"),
        ):
            with self.subTest(engine=engine, profile=profile):
                report = valid_diagnostic_report(
                    engine=engine,
                    profile=profile,
                )
                self.assertIs(
                    report,
                    write_performance.validate_raw_diagnostic_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine=engine,
                        expected_profile=profile,
                        expected_case="insert-point-implicit",
                    ),
                )

    def test_rejects_invalid_diagnostic_counter_families(self) -> None:
        manifest = valid_manifest()
        mutations = (
            (
                lambda report: report["counters"]["modern"].__setitem__(
                    "unknown", 1
                ),
                "Modern counter names are invalid",
            ),
            (
                lambda report: report["counters"].__setitem__(
                    "sqlite",
                    {name: 0 for name in SQLITE_COUNTER_NAMES},
                ),
                "SQLite counters must be empty for Modern",
            ),
            (
                lambda report: report["counters"]["vfs"][
                    "main_database"
                ].__setitem__("read_bytes", True),
                "read_bytes must be an integer",
            ),
            (
                lambda report: report["counters"]["modern"].__setitem__(
                    "allocations", 0
                ),
                "Modern diagnostic allocations must be positive",
            ),
        )
        for mutate, expected in mutations:
            with self.subTest(expected=expected):
                report = valid_diagnostic_report()
                mutate(report)
                with self.assertRaisesRegex(
                    write_performance.HarnessError,
                    expected,
                ):
                    write_performance.validate_raw_diagnostic_report(
                        report,
                        workload_manifest=manifest,
                        expected_engine="modern",
                        expected_profile="matched-durable",
                        expected_case="insert-point-implicit",
                    )

    def test_builds_the_paired_timing_and_diagnostic_schedules(self) -> None:
        manifest = valid_manifest()
        timing = write_performance.build_timing_schedule(manifest)
        diagnostics = write_performance.build_diagnostic_schedule(manifest)
        self.assertEqual(108, len(timing))
        self.assertEqual(
            {
                "ordinal": 0,
                "profile": "engine-default",
                "round": 0,
                "case": "create-table-implicit",
                "engine": "modern",
            },
            timing[0],
        )
        self.assertEqual(
            {
                "ordinal": 107,
                "profile": "matched-durable",
                "round": 2,
                "case": "mixed-batch-rollback",
                "engine": "sqlite",
            },
            timing[-1],
        )
        self.assertEqual(36, len(diagnostics))
        self.assertEqual(
            {
                "ordinal": 0,
                "profile": "engine-default",
                "case": "create-table-implicit",
                "engine": "modern",
            },
            diagnostics[0],
        )

    def test_aggregates_nine_samples_and_applies_only_matched_guard(self) -> None:
        manifest = valid_manifest()
        reports = {}
        for item in write_performance.build_timing_schedule(manifest):
            report = valid_timing_report(
                engine=item["engine"],
                profile=item["profile"],
                case_id=item["case"],
                run_kind="baseline",
            )
            wall_ns = 40_000_000 if item["engine"] == "modern" else 20_000_000
            cpu_ns = 200 if item["engine"] == "modern" else 100
            for repetition in report["repetitions"]:
                repetition["wall_ns"] = wall_ns
                repetition["cpu_ns"] = cpu_ns
            reports[
                (
                    item["profile"],
                    item["round"],
                    item["case"],
                    item["engine"],
                )
            ] = report
        aggregate = write_performance.aggregate_timing_reports(
            manifest,
            reports,
        )
        self.assertTrue(aggregate["guard_passed"])
        self.assertEqual(2, len(aggregate["profiles"]))
        for profile in aggregate["profiles"]:
            self.assertEqual(9, len(profile["cases"]))
            first = profile["cases"][0]
            self.assertEqual(9, first["wall"]["sample_count"])
            self.assertEqual(
                {
                    "numerator": 2,
                    "denominator": 1,
                    "decimal": "2.000000",
                },
                first["wall"]["ratio"],
            )
            self.assertEqual(3, len(first["wall"]["round_ratios"]))
            self.assertEqual(
                profile["id"] == "matched-durable",
                profile["guard"],
            )

        matched_key = (
            "matched-durable",
            0,
            "create-table-implicit",
            "modern",
        )
        for repetition in reports[matched_key]["repetitions"]:
            repetition["wall_ns"] = 220_000_000
        failed = write_performance.aggregate_timing_reports(
            manifest,
            reports,
        )
        self.assertFalse(failed["guard_passed"])
        engine_default = next(
            item
            for item in failed["profiles"]
            if item["id"] == "engine-default"
        )
        self.assertEqual("informational", engine_default["status"])

    def test_validates_a_complete_synthetic_baseline_directory(self) -> None:
        with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
            root = pathlib.Path(temporary)
            baseline = root / "baseline"
            baseline.mkdir()
            (baseline / "raw" / "timing").mkdir(parents=True)
            (baseline / "raw" / "diagnostic").mkdir(parents=True)
            workload_path = root / "workloads.json"
            manifest = valid_manifest()
            workload_path.write_text(
                json.dumps(manifest, sort_keys=True),
                encoding="utf-8",
            )

            def write_artifact(
                relative: str,
                data: bytes,
            ) -> dict[str, object]:
                path = baseline / relative
                path.write_bytes(data)
                return {
                    "path": relative,
                    "sha256": hashlib.sha256(data).hexdigest(),
                    "size_bytes": len(data),
                }

            timing_reports = {}
            timing_runs = []
            for item in write_performance.build_timing_schedule(manifest):
                report = valid_timing_report(
                    engine=item["engine"],
                    profile=item["profile"],
                    case_id=item["case"],
                    run_kind="baseline",
                )
                for repetition in report["repetitions"]:
                    repetition["cpu_ns"] = (
                        200 if item["engine"] == "modern" else 100
                    )
                key = (
                    item["profile"],
                    item["round"],
                    item["case"],
                    item["engine"],
                )
                timing_reports[key] = report
                stem = f"{item['ordinal']:03d}"
                stdout = json.dumps(
                    report,
                    sort_keys=True,
                    separators=(",", ":"),
                ).encode("utf-8")
                timing_runs.append(
                    {
                        **item,
                        "command": ["binary"] * 8,
                        "process": {
                            "returncode": 0,
                            "elapsed_ns": sum(
                                row["wall_ns"]
                                for row in report["repetitions"]
                            )
                            + 1,
                        },
                        "stdout": write_artifact(
                            f"raw/timing/{stem}.json",
                            stdout,
                        ),
                        "stderr": write_artifact(
                            f"raw/timing/{stem}.stderr",
                            b"",
                        ),
                    }
                )

            diagnostic_runs = []
            for item in write_performance.build_diagnostic_schedule(manifest):
                report = valid_diagnostic_report(
                    engine=item["engine"],
                    profile=item["profile"],
                    case_id=item["case"],
                )
                stem = f"{item['ordinal']:03d}"
                stdout = json.dumps(
                    report,
                    sort_keys=True,
                    separators=(",", ":"),
                ).encode("utf-8")
                diagnostic_runs.append(
                    {
                        **item,
                        "command": ["binary"] * 8,
                        "process": {
                            "returncode": 0,
                            "elapsed_ns": 1,
                        },
                        "stdout": write_artifact(
                            f"raw/diagnostic/{stem}.json",
                            stdout,
                        ),
                        "stderr": write_artifact(
                            f"raw/diagnostic/{stem}.stderr",
                            b"",
                        ),
                    }
                )

            aggregate = write_performance.aggregate_timing_reports(
                manifest,
                timing_reports,
            )
            aggregate_bytes = json.dumps(
                aggregate,
                sort_keys=True,
                separators=(",", ":"),
            ).encode("utf-8")
            aggregate_ref = write_artifact(
                "aggregate.json",
                aggregate_bytes,
            )
            identity_source = source_identity()
            def input_reference(
                role: str,
                path: pathlib.Path,
            ) -> dict[str, object]:
                data = path.read_bytes()
                return {
                    "role": role,
                    "path": path.relative_to(ROOT).as_posix(),
                    "sha256": hashlib.sha256(data).hexdigest(),
                    "size_bytes": len(data),
                }

            run_manifest = {
                "schema_version": 1,
                "status": "complete",
                "source": {
                    **identity_source,
                    "clean": True,
                    "status_sha256": hashlib.sha256(b"").hexdigest(),
                    "worktree_content_sha256": "c" * 64,
                },
                "host": {
                    "os": "test",
                    "kernel": "test",
                    "architecture": "test",
                    "cpu": "test",
                    "logical_cpu_count": 1,
                    "wall_timer": "steady_clock",
                    "cpu_timer": "CLOCK_PROCESS_CPUTIME_ID",
                },
                "inputs": [
                    input_reference("workload-manifest", workload_path),
                    input_reference(
                        "benchmark-source",
                        ROOT / "benchmarks/write_performance.cpp",
                    ),
                    input_reference(
                        "runner-source",
                        ROOT / "tools/write_performance.py",
                    ),
                    input_reference(
                        "fixture-schema",
                        ROOT / "tests/fixtures/write_performance/schema.db",
                    ),
                    input_reference(
                        "fixture-sql-schema",
                        ROOT
                        / "tests/fixtures/write_performance/schema.sql",
                    ),
                    input_reference(
                        "fixture-populated",
                        ROOT
                        / "tests/fixtures/write_performance/populated.db",
                    ),
                    input_reference(
                        "fixture-sql-populated",
                        ROOT
                        / "tests/fixtures/write_performance/populated.sql",
                    ),
                ],
                "binaries": {
                    "timing": {
                        "path": "build/timing",
                        "sha256": "d" * 64,
                        "size_bytes": 1,
                        "identity": {
                            "build": build_identity(False),
                            "mode": "identity",
                            "schema_version": 1,
                            "source": identity_source,
                            "sqlite": sqlite_identity(),
                        },
                    },
                    "diagnostic": {
                        "path": "build/diagnostic",
                        "sha256": "e" * 64,
                        "size_bytes": 1,
                        "identity": {
                            "build": build_identity(True),
                            "mode": "identity",
                            "schema_version": 1,
                            "source": identity_source,
                            "sqlite": sqlite_identity(),
                        },
                    },
                },
                "timing_runs": timing_runs,
                "diagnostic_runs": diagnostic_runs,
                "aggregate": aggregate_ref,
            }
            (baseline / "run-manifest.json").write_text(
                json.dumps(
                    run_manifest,
                    sort_keys=True,
                    separators=(",", ":"),
                ),
                encoding="utf-8",
            )
            validated = write_performance.validate_baseline_directory(
                baseline_path=baseline,
                repository_root=ROOT,
                workload_path=workload_path,
                verify_current_source=False,
            )
            self.assertEqual(aggregate, validated)

    def test_usage_and_missing_file_are_harness_failures(self) -> None:
        completed = subprocess.run(
            [sys.executable, TOOL],
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )
        self.assertEqual(1, completed.returncode)

        completed = self.run_tool(None)
        self.assertEqual(1, completed.returncode)
        self.assertIn("workload manifest does not exist", completed.stderr)


class WriteCliSchedulingTest(unittest.TestCase):
    arguments = [
        "--binary", "timing",
        "--diagnostic-binary", "diagnostic",
        "--schema-fixture", "schema.db",
        "--populated-fixture", "populated.db",
        "--workloads", "workloads.json",
    ]

    def test_default_preserves_the_complete_suite(self) -> None:
        parsed = write_benchmark_cli_test.parse_arguments(self.arguments)
        self.assertEqual("all", parsed.suite)
        self.assertIsNone(parsed.engine)
        self.assertIsNone(parsed.profile)
        self.assertIsNone(parsed.case)

    def test_diagnostic_selection_requires_one_complete_child(self) -> None:
        with redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                write_benchmark_cli_test.parse_arguments(
                    self.arguments + ["--suite", "diagnostic"]
                )
        parsed = write_benchmark_cli_test.parse_arguments(self.arguments + [
            "--suite", "diagnostic", "--engine", "modern",
            "--profile", "matched-durable", "--case", "insert-point-implicit",
        ])
        self.assertEqual(("modern", "matched-durable", "insert-point-implicit"),
                         (parsed.engine, parsed.profile, parsed.case))

    def test_selected_children_are_not_silently_accepted_in_smoke_mode(self) -> None:
        with redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                write_benchmark_cli_test.parse_arguments(
                    self.arguments + ["--suite", "smoke", "--engine", "modern"]
                )

    def test_child_progress_identifies_the_running_combination(self) -> None:
        case = write_benchmark_cli_test.WriteBenchmarkCliTest(
            "test_diagnostic_matrix_has_strict_engine_specific_counters"
        )
        case.arguments = argparse.Namespace(diagnostic_binary=pathlib.Path("diagnostic"))
        case.workloads = {}
        result = object()
        progress = io.StringIO()
        with mock.patch.object(write_performance_v2, "run_diagnostic_child", return_value=result), \
                redirect_stderr(progress):
            actual = case.run_validated_diagnostic(
                "modern", "matched-durable", "insert-point-implicit",
                pathlib.Path("fixture.db"), pathlib.Path("scratch"),
            )
        self.assertIs(result, actual)
        self.assertIn("start phase=diagnostic engine=modern profile=matched-durable "
                      "case=insert-point-implicit", progress.getvalue())
        self.assertIn("done phase=diagnostic engine=modern profile=matched-durable "
                      "case=insert-point-implicit", progress.getvalue())

    def test_child_failure_does_not_print_successful_completion(self) -> None:
        case = write_benchmark_cli_test.WriteBenchmarkCliTest(
            "test_diagnostic_matrix_has_strict_engine_specific_counters"
        )
        case.arguments = argparse.Namespace(diagnostic_binary=pathlib.Path("diagnostic"))
        case.workloads = {}
        progress = io.StringIO()
        with mock.patch.object(write_performance_v2, "run_diagnostic_child",
                               side_effect=write_performance_v2.HarnessError(
                                   "injected child failure")), \
                redirect_stderr(progress):
            with self.assertRaisesRegex(write_performance_v2.HarnessError,
                                        "injected child failure"):
                case.run_validated_diagnostic(
                    "sqlite", "engine-default", "mixed-batch-commit",
                    pathlib.Path("fixture.db"), pathlib.Path("scratch"),
                )
        self.assertIn("start phase=diagnostic engine=sqlite profile=engine-default "
                      "case=mixed-batch-commit", progress.getvalue())
        self.assertNotIn("done ", progress.getvalue())

    def test_unknown_child_case_fails_before_running_work(self) -> None:
        arguments = write_benchmark_cli_test.parse_arguments(self.arguments + [
            "--suite", "diagnostic", "--engine", "modern",
            "--profile", "matched-durable", "--case", "unknown-case",
        ])
        cls = write_benchmark_cli_test.WriteBenchmarkCliTest
        with mock.patch.object(write_benchmark_cli_test, "_COMMAND_LINE_ARGUMENTS", arguments), \
                mock.patch.object(cls, "arguments", None, create=True), \
                mock.patch.object(cls, "workloads", None, create=True), \
                mock.patch.object(write_performance_v2, "load_and_validate_workloads",
                                  return_value={"cases": [{"id": "insert-point-implicit"}]}):
            with self.assertRaisesRegex(write_performance_v2.HarnessError,
                                        "unknown diagnostic child"):
                cls.setUpClass()

    def test_v2_create_fixture_validation_order_and_protected_path(self) -> None:
        with tempfile.TemporaryDirectory() as raw:
            tmp = pathlib.Path(raw)
            existing = tmp / "existing.db"
            existing.write_bytes(b"already-here")
            missing = tmp / "missing"

            with self.assertRaisesRegex(
                write_performance_v2.HarnessError,
                "fixture ID must be schema or populated",
            ):
                write_performance_v2.create_fixture(
                    profile_path=missing,
                    sqlite_library_path=missing,
                    sqlite_c_path=missing,
                    sqlite_h_path=missing,
                    sql_path=missing,
                    fixture_id="bogus",
                    output_path=existing,
                )

            with self.assertRaisesRegex(
                write_performance_v2.HarnessError,
                "fixture input is not a file",
            ):
                write_performance_v2.create_fixture(
                    profile_path=missing,
                    sqlite_library_path=missing,
                    sqlite_c_path=missing,
                    sqlite_h_path=missing,
                    sql_path=missing,
                    fixture_id="schema",
                    output_path=existing,
                )

            dummy = tmp / "input.txt"
            dummy.write_text("x", encoding="utf-8")
            with self.assertRaisesRegex(
                write_performance_v2.HarnessError,
                "output path",
            ):
                write_performance_v2.create_fixture(
                    profile_path=dummy,
                    sqlite_library_path=dummy,
                    sqlite_c_path=dummy,
                    sqlite_h_path=dummy,
                    sql_path=dummy,
                    fixture_id="schema",
                    output_path=TOOL_V2,
                )

            completed = subprocess.run(
                [
                    sys.executable,
                    str(TOOL_V2),
                    "regenerate-fixture",
                    "--profile",
                    str(dummy),
                    "--sqlite-library",
                    str(dummy),
                    "--sqlite-c",
                    str(dummy),
                    "--sqlite-h",
                    str(dummy),
                    "--sql",
                    str(dummy),
                    "--fixture-id",
                    "schema",
                    "--output",
                    str(existing),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(1, completed.returncode)
            self.assertNotIn("Traceback", completed.stderr)
            self.assertIn("output path already exists", completed.stderr)


if __name__ == "__main__":
    unittest.main()
