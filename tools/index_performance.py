#!/usr/bin/env python3

from __future__ import annotations

import argparse
import copy
import json
import pathlib
import sys
from typing import Any

if __package__:
    from tools import read_performance as common
else:
    import read_performance as common


HarnessError = common.HarnessError
PerformanceMismatch = common.PerformanceMismatch

FIXTURE_ID = "indexed"
PAGE_SIZE = 4096
PAGE_COUNT = 206
ROW_COUNT = 4096
PAYLOAD_SIZE = 128
APPLICATION_ID = 1_297_305_937
USER_VERSION = 1
MINIMUM_WALL_NS = 5_000_000

CASE_IDS = (
    "index-equality-covering-hit",
    "index-equality-covering-miss",
    "index-equality-noncovering-hit",
    "index-multi-equality-covering",
    "index-range-covering",
    "index-range-noncovering",
    "index-range-lower-only-covering",
    "index-range-upper-only-covering",
    "index-unselective-noncovering",
    "index-unselective-covering",
    "index-insert",
    "index-update",
    "index-delete",
    "index-create",
    "index-analyze",
)

_TOP_KEYS = {
    "schema_version",
    "workload_semantics_version",
    "sqlite_profile",
    "sqlite_semantic_compile_options",
    "configuration",
    "minimum_wall_ns",
    "permutation",
    "rounds",
    "fixtures",
    "cases",
    "guard",
}
_FIXTURE_KEYS = {
    "id",
    "path",
    "sql_path",
    "sha256",
    "sql_sha256",
    "size_bytes",
    "page_size",
    "page_count",
    "row_count",
    "payload_size",
}
_CASE_KEYS = {
    "id",
    "fixture",
    "kind",
    "sql",
    "primary_unit",
    "warmup_iterations",
    "measured_iterations",
    "diagnostic_iterations",
    "items_per_iteration",
    "query_only",
    "expected",
}
_EXPECTED_KEYS = {"warmup", "measured", "diagnostic", "smoke", "verification"}
_CASE_CONTRACTS = {
    "index-equality-covering-hit": (
        "index",
        "SELECT id,score FROM items WHERE category=?1",
        "lookup",
        128,
        4096,
        128,
        1,
        True,
    ),
    "index-equality-covering-miss": (
        "index",
        "SELECT id,score FROM items WHERE category=?1",
        "lookup",
        128,
        4096,
        128,
        1,
        True,
    ),
    "index-equality-noncovering-hit": (
        "index",
        "SELECT payload FROM items WHERE category=?1",
        "lookup",
        128,
        4096,
        128,
        1,
        True,
    ),
    "index-multi-equality-covering": (
        "index",
        "SELECT id FROM items WHERE category=?1 AND score=?2",
        "lookup",
        128,
        4096,
        128,
        1,
        True,
    ),
    "index-range-covering": (
        "index",
        "SELECT id,score FROM items WHERE category>=?1 AND category<?2",
        "range",
        2,
        2048,
        2,
        64,
        True,
    ),
    "index-range-noncovering": (
        "index",
        "SELECT payload FROM items WHERE category>=?1 AND category<?2",
        "range",
        2,
        2048,
        2,
        64,
        True,
    ),
    "index-range-lower-only-covering": (
        "index",
        "SELECT id,score FROM items WHERE category>=?1",
        "range",
        2,
        2048,
        2,
        64,
        True,
    ),
    "index-range-upper-only-covering": (
        "index",
        "SELECT id,score FROM items WHERE category<?1",
        "range",
        2,
        2048,
        2,
        64,
        True,
    ),
    "index-unselective-noncovering": (
        "scan",
        "SELECT payload FROM items WHERE flag=?1",
        "traversal",
        1,
        32,
        1,
        2048,
        True,
    ),
    "index-unselective-covering": (
        "index",
        "SELECT id FROM items WHERE flag=?1",
        "traversal",
        1,
        256,
        1,
        2048,
        True,
    ),
    "index-insert": (
        "write",
        "INSERT INTO items(id,category,score,flag,payload) VALUES(?1,?2,?3,?4,?5)",
        "statement",
        4,
        32,
        8,
        1,
        False,
    ),
    "index-update": (
        "write",
        "UPDATE items SET category=?1,score=?2 WHERE id=?3",
        "statement",
        4,
        32,
        8,
        1,
        False,
    ),
    "index-delete": (
        "write",
        "DELETE FROM items WHERE id=?1",
        "statement",
        4,
        32,
        8,
        1,
        False,
    ),
    "index-create": (
        "schema",
        "CREATE INDEX benchmark_payload_{iteration} ON items(payload)",
        "index-build",
        8,
        8,
        8,
        4096,
        False,
    ),
    "index-analyze": (
        "schema",
        "ANALYZE",
        "analysis",
        1,
        16,
        1,
        12288,
        False,
    ),
}

_COMMON_EXPECTED_COMPLETION = common._expected_completion
_COMMON_VALIDATE_RAW_DIAGNOSTIC_REPORT = common.validate_raw_diagnostic_report
_COMMON_VALIDATE_RAW_TIMING_REPORT = common.validate_raw_timing_report


def create_fixture(
    *,
    profile_path: pathlib.Path,
    sqlite_library_path: pathlib.Path,
    sqlite_c_path: pathlib.Path,
    sqlite_h_path: pathlib.Path,
    sql_path: pathlib.Path,
    output_path: pathlib.Path,
) -> dict[str, Any]:
    return common.create_canonical_items_fixture(
        profile_path=profile_path,
        sqlite_library_path=sqlite_library_path,
        sqlite_c_path=sqlite_c_path,
        sqlite_h_path=sqlite_h_path,
        sql_path=sql_path,
        output_path=output_path,
        caller_file=pathlib.Path(__file__),
        label="index",
        fixture_id=FIXTURE_ID,
        page_size_expected=PAGE_SIZE,
        page_count_expected=PAGE_COUNT,
        row_count_expected=ROW_COUNT,
        payload_size_expected=PAYLOAD_SIZE,
        application_id_expected=APPLICATION_ID,
        user_version_expected=USER_VERSION,
        expected_objects=(
            "index:items_category_score:items|"
            "index:items_flag:items|"
            "index:items_score_desc:items|"
            "table:items:items"
        ),
        stat_index_name="items_flag",
        expected_stat="4096 4096",
    )


def _require_keys(value: dict[str, Any], expected: set[str], label: str) -> None:
    common._require_dict_keys(value, expected, label)


def validate_workload_manifest(
    value: Any,
    *,
    repository_root: pathlib.Path,
    manifest_path: pathlib.Path,
) -> dict[str, Any]:
    _require_keys(value, _TOP_KEYS, "index workload manifest")
    if value["schema_version"] != 1 or value["workload_semantics_version"] != 1:
        raise HarnessError("index workload schema versions must be 1")
    try:
        manifest_path.resolve().relative_to(repository_root.resolve())
    except ValueError as error:
        raise HarnessError("index workload manifest escapes the repository") from error

    profile_path = common._resolve_repository_file(
        repository_root,
        value["sqlite_profile"],
        "index workload sqlite_profile",
    )
    profile = common._validate_profile(
        common.load_json_strict(profile_path),
        label="SQLite profile",
    )
    if value["sqlite_semantic_compile_options"] != profile["build"][
        "semantic_compile_options"
    ]:
        raise HarnessError("index workload compile options do not match the profile")

    expected_configuration = {
        "page_size": PAGE_SIZE,
        "cache_pages": 512,
        "mmap_bytes": 0,
        "temp_store": "memory",
        "synchronous": "full",
        "journal_mode": "delete",
        "query_only": True,
        "thread_mode": "single",
    }
    if value["configuration"] != expected_configuration:
        raise HarnessError("index workload configuration is not pinned")
    if value["minimum_wall_ns"] != MINIMUM_WALL_NS:
        raise HarnessError("index workload minimum wall duration is not pinned")
    if value["permutation"] != {
        "algorithm": "splitmix64-rejection-fisher-yates-v1",
        "fingerprint": "fnv1a64-v1",
        "fit_seed": "9e3779b97f4a7c15",
        "pressure_seed": "d1b54a32d192ed03",
    }:
        raise HarnessError("index workload permutation contract is not pinned")
    expected_rounds = [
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
    ]
    if value["rounds"] != expected_rounds:
        raise HarnessError("index workload round schedule is not pinned")

    fixtures = value["fixtures"]
    common._require_type(fixtures, list, "index workload fixtures")
    if len(fixtures) != 1:
        raise HarnessError("index workload must contain one fixture")
    fixture = fixtures[0]
    _require_keys(fixture, _FIXTURE_KEYS, "index workload fixture")
    if fixture["id"] != "fit":
        raise HarnessError("index workload fixture ID must be fit")
    database = common._resolve_repository_file(
        repository_root,
        fixture["path"],
        "index workload fixture path",
    )
    sql = common._resolve_repository_file(
        repository_root,
        fixture["sql_path"],
        "index workload fixture SQL path",
    )
    if (
        fixture["sha256"] != common._sha256(database)
        or fixture["sql_sha256"] != common._sha256(sql)
        or fixture["size_bytes"] != database.stat().st_size
        or fixture["page_size"] != PAGE_SIZE
        or fixture["page_count"] != PAGE_COUNT
        or fixture["row_count"] != ROW_COUNT
        or fixture["payload_size"] != PAYLOAD_SIZE
    ):
        raise HarnessError("index workload fixture metadata does not match")

    cases = value["cases"]
    common._require_type(cases, list, "index workload cases")
    for index, case in enumerate(cases):
        common._require_type(case, dict, f"index workload cases[{index}]")
    if tuple(case.get("id") for case in cases) != CASE_IDS:
        raise HarnessError(f"index workload case IDs must be {list(CASE_IDS)}")
    for index, case in enumerate(cases):
        label = f"index workload cases[{index}]"
        _require_keys(case, _CASE_KEYS, label)
        contract = _CASE_CONTRACTS[case["id"]]
        exact = {
            "fixture": "fit",
            "kind": contract[0],
            "sql": contract[1],
            "primary_unit": contract[2],
            "warmup_iterations": contract[3],
            "measured_iterations": contract[4],
            "diagnostic_iterations": contract[5],
            "items_per_iteration": contract[6],
            "query_only": contract[7],
        }
        for key, expected in exact.items():
            if case[key] != expected:
                raise HarnessError(
                    f"{label}.{key} must be {expected!r} for {case['id']}"
                )
        expected_groups = case["expected"]
        _require_keys(expected_groups, _EXPECTED_KEYS, f"{label}.expected")
        for group in sorted(_EXPECTED_KEYS):
            common._validate_work(
                expected_groups[group],
                f"{label}.expected.{group}",
            )
        measured = expected_groups["measured"]
        if (
            measured["operations"] != case["measured_iterations"]
            or measured["items"]
            != case["measured_iterations"] * case["items_per_iteration"]
        ):
            raise HarnessError(f"{label} measured work does not match its scale")

    guard = value["guard"]
    _require_keys(guard, common._GUARD_KEYS, "index workload guard")
    for key in sorted(common._GUARD_KEYS):
        if guard[key] != {"numerator": 10, "denominator": 1}:
            raise HarnessError(f"index workload guard {key} must be exactly 10/1")
    return value


def _smoke_work(
    workload_manifest: dict[str, Any],
    case: dict[str, Any],
) -> dict[str, Any]:
    del workload_manifest
    return case["expected"]["smoke"]


def _collect_input_references(
    *,
    repository_root: pathlib.Path,
    workload_path: pathlib.Path,
    workload_manifest: dict[str, Any],
) -> list[dict[str, Any]]:
    profile_path = common._resolve_repository_file(
        repository_root,
        workload_manifest["sqlite_profile"],
        "index workload sqlite_profile",
    )
    references = [
        common._repository_input_reference(
            role="workload-manifest",
            path=workload_path,
            repository_root=repository_root,
        ),
        common._repository_input_reference(
            role="sqlite-profile",
            path=profile_path,
            repository_root=repository_root,
        ),
        common._repository_input_reference(
            role="benchmark-source",
            path=repository_root / "benchmarks/index_performance.cpp",
            repository_root=repository_root,
        ),
        common._repository_input_reference(
            role="shared-runner-source",
            path=repository_root / "tools/read_performance.py",
            repository_root=repository_root,
        ),
        common._repository_input_reference(
            role="index-runner-source",
            path=repository_root / "tools/index_performance.py",
            repository_root=repository_root,
        ),
    ]
    for fixture in workload_manifest["fixtures"]:
        references.append(
            common._repository_input_reference(
                role=f"fixture-{fixture['id']}",
                path=repository_root / pathlib.PurePosixPath(fixture["path"]),
                repository_root=repository_root,
            )
        )
        references.append(
            common._repository_input_reference(
                role=f"fixture-sql-{fixture['id']}",
                path=repository_root / pathlib.PurePosixPath(fixture["sql_path"]),
                repository_root=repository_root,
            )
        )
    return references


def _expected_stateful_completion(
    case: dict[str, Any],
    *,
    mode: str,
) -> dict[str, Any]:
    if mode == "baseline":
        repetition_count = 3
        iterations = case["measured_iterations"]
    elif mode == "smoke":
        repetition_count = 1
        iterations = 1
    elif mode == "diagnostic":
        repetition_count = 1
        iterations = case["diagnostic_iterations"]
    else:
        raise HarnessError("unknown stateful completion mode")
    execution_count = 1 + repetition_count
    if case["id"] == "index-create":
        statement_prepares = (
            case["warmup_iterations"] + iterations * repetition_count + 2
        )
    else:
        statement_prepares = execution_count + 2
    return {
        "session_opens": execution_count + 2,
        "statement_prepares": statement_prepares,
        "statement_finalizes": statement_prepares,
        "statement_resets": (
            case["warmup_iterations"] + iterations * repetition_count + 2
        ),
        "pre_verifications": 1,
        "post_verifications": execution_count + 1,
        "status": "complete",
    }


def _validate_stateful_configuration(
    value: dict[str, Any],
    workload_manifest: dict[str, Any],
    label: str,
) -> None:
    expected = dict(workload_manifest["configuration"])
    expected["query_only"] = False
    if value != expected:
        raise HarnessError(f"{label} does not match the writable index contract")


def _validate_completion_shape(value: Any, label: str) -> None:
    common._require_type(value, dict, label)
    common._require_exact_keys(value, common._COMPLETION_KEYS, label)
    if value["status"] != "complete":
        raise HarnessError(f"{label}.status must be complete")
    for key in common._COMPLETION_KEYS - {"status"}:
        common._require_integer(value[key], f"{label}.{key}", minimum=1)


def _validate_stateful_timing_shape(value: Any) -> None:
    common._require_type(value, dict, "timing report")
    common._require_exact_keys(value, common._RAW_TIMING_KEYS, "timing report")
    common._require_type(
        value["effective_configuration"],
        dict,
        "timing report.effective_configuration",
    )
    _validate_completion_shape(value["completion"], "timing report.completion")


def _validate_stateful_diagnostic_shape(
    value: Any,
    *,
    expected_engine: str,
) -> None:
    common._require_type(value, dict, "diagnostic report")
    common._require_exact_keys(
        value,
        common._RAW_DIAGNOSTIC_KEYS,
        "diagnostic report",
    )
    common._require_type(
        value["effective_configuration"],
        dict,
        "diagnostic report.effective_configuration",
    )
    _validate_completion_shape(value["completion"], "diagnostic report.completion")
    counters = value["counters"]
    common._require_type(counters, dict, "diagnostic report.counters")
    common._require_exact_keys(
        counters,
        common._COUNTER_GROUP_KEYS,
        "diagnostic report.counters",
    )
    if expected_engine == "modern":
        common._validate_counter_object(
            counters["modern"],
            expected_names=common.MODERN_COUNTER_NAMES,
            label="diagnostic report.counters.modern",
        )
        if counters["sqlite"] != {}:
            raise HarnessError(
                "Modern diagnostics must not publish SQLite counters"
            )
    elif expected_engine == "sqlite":
        common._validate_counter_object(
            counters["sqlite"],
            expected_names=common.SQLITE_COUNTER_NAMES,
            label="diagnostic report.counters.sqlite",
        )
        if counters["modern"] != {}:
            raise HarnessError(
                "SQLite diagnostics must not publish Modern counters"
            )
    else:
        raise HarnessError("expected engine must be modern or sqlite")


def validate_raw_timing_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_case: str,
    expected_run_kind: str = "baseline",
) -> dict[str, Any]:
    case = common._case_by_id(workload_manifest, expected_case)
    if case["query_only"]:
        return _COMMON_VALIDATE_RAW_TIMING_REPORT(
            value,
            workload_manifest=workload_manifest,
            expected_engine=expected_engine,
            expected_case=expected_case,
            expected_run_kind=expected_run_kind,
        )
    _validate_stateful_timing_shape(value)
    normalized = copy.deepcopy(value)
    normalized["effective_configuration"]["query_only"] = True
    normalized["completion"] = _COMMON_EXPECTED_COMPLETION(
        case,
        mode=expected_run_kind,
    )
    _COMMON_VALIDATE_RAW_TIMING_REPORT(
        normalized,
        workload_manifest=workload_manifest,
        expected_engine=expected_engine,
        expected_case=expected_case,
        expected_run_kind=expected_run_kind,
    )
    _validate_stateful_configuration(
        value["effective_configuration"],
        workload_manifest,
        "timing report.effective_configuration",
    )
    common._validate_completion(
        value["completion"],
        "timing report.completion",
        _expected_stateful_completion(case, mode=expected_run_kind),
    )
    return value


def validate_raw_diagnostic_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_case: str,
) -> dict[str, Any]:
    case = common._case_by_id(workload_manifest, expected_case)
    if case["query_only"]:
        return _COMMON_VALIDATE_RAW_DIAGNOSTIC_REPORT(
            value,
            workload_manifest=workload_manifest,
            expected_engine=expected_engine,
            expected_case=expected_case,
        )
    _validate_stateful_diagnostic_shape(
        value,
        expected_engine=expected_engine,
    )
    normalized = copy.deepcopy(value)
    normalized["effective_configuration"]["query_only"] = True
    normalized["completion"] = _COMMON_EXPECTED_COMPLETION(
        case,
        mode="diagnostic",
    )
    if expected_engine == "modern":
        normalized["counters"]["modern"]["pages_written"] = 0
        normalized["counters"]["modern"]["pages_read"] = 0
        normalized["counters"]["modern"]["cache_misses"] = 0
    else:
        normalized["counters"]["sqlite"]["cache_writes"] = 0
        normalized["counters"]["sqlite"]["cache_misses"] = 0
    _COMMON_VALIDATE_RAW_DIAGNOSTIC_REPORT(
        normalized,
        workload_manifest=workload_manifest,
        expected_engine=expected_engine,
        expected_case=expected_case,
    )
    _validate_stateful_configuration(
        value["effective_configuration"],
        workload_manifest,
        "diagnostic report.effective_configuration",
    )
    common._validate_completion(
        value["completion"],
        "diagnostic report.completion",
        _expected_stateful_completion(case, mode="diagnostic"),
    )
    counters = value["counters"][expected_engine]
    write_counter = "pages_written" if expected_engine == "modern" else "cache_writes"
    if counters[write_counter] == 0:
        raise HarnessError(
            f"diagnostic report.counters.{expected_engine}.{write_counter} must be nonzero"
        )
    if expected_engine == "modern" and counters["pages_read"] != counters["cache_misses"]:
        raise HarnessError(
            "Modern stateful diagnostic page reads and cache misses must match"
        )
    return value


def _capture_actual_build_flags(
    *,
    cache: dict[str, str],
    repository_root: pathlib.Path,
    build_directory: pathlib.Path,
    sqlite_source_directory: pathlib.Path,
) -> dict[str, str]:
    return common.capture_target_build_flags(
        target="modern_sqlite_index_benchmark",
        cache=cache,
        repository_root=repository_root,
        build_directory=build_directory,
        sqlite_source_directory=sqlite_source_directory,
        label_prefix="index",
    )


def _configure_common() -> None:
    common.EXPECTED_CASE_IDS = CASE_IDS
    common.MINIMUM_WALL_NS = MINIMUM_WALL_NS
    common.MAX_BASELINE_ARTIFACTS = 260
    common.ENFORCE_GUARD_ON_VALIDATION = True
    common.validate_workload_manifest = validate_workload_manifest
    common._smoke_work = _smoke_work
    common._collect_input_references = _collect_input_references
    common.validate_raw_timing_report = validate_raw_timing_report
    common.validate_raw_diagnostic_report = validate_raw_diagnostic_report
    common._capture_actual_build_flags = _capture_actual_build_flags


def _build_parser() -> argparse.ArgumentParser:
    return common.build_family_cli_parser(include_create_fixture=True)


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    try:
        _configure_common()
        arguments = parser.parse_args(argv)
        if arguments.command == "create-fixture":
            metadata = create_fixture(
                profile_path=arguments.profile.resolve(),
                sqlite_library_path=arguments.sqlite_library.resolve(),
                sqlite_c_path=arguments.sqlite_c.resolve(),
                sqlite_h_path=arguments.sqlite_h.resolve(),
                sql_path=arguments.sql.resolve(),
                output_path=arguments.output.resolve(),
            )
            print(json.dumps(metadata, sort_keys=True, separators=(",", ":")))
            return 0
        if arguments.command == "validate-workloads":
            validate_workload_manifest(
                common.load_json_strict(arguments.workloads.resolve()),
                repository_root=arguments.repository_root.resolve(),
                manifest_path=arguments.workloads.resolve(),
            )
            return 0
        if arguments.command == "generate-baseline":
            try:
                aggregate = common.generate_baseline(
                    repository_root=arguments.repository_root,
                    workload_path=arguments.workloads,
                    timing_binary_path=arguments.timing_binary,
                    diagnostic_binary_path=arguments.diagnostic_binary,
                    sqlite_c_path=arguments.sqlite_c,
                    sqlite_h_path=arguments.sqlite_h,
                    output_path=arguments.output,
                )
            except PerformanceMismatch:
                failure_path = arguments.output.resolve() / "failure.json"
                if failure_path.exists():
                    failure_path.unlink()
                aggregate = common.validate_baseline_directory(
                    baseline_path=arguments.output,
                    repository_root=arguments.repository_root,
                    workload_path=arguments.workloads,
                )
                print(
                    json.dumps(
                        {
                            "guard_passed": aggregate["guard_passed"],
                            "output": str(arguments.output),
                        },
                        sort_keys=True,
                        separators=(",", ":"),
                    )
                )
                return 2
            print(
                json.dumps(
                    {
                        "guard_passed": aggregate["guard_passed"],
                        "output": str(arguments.output),
                    },
                    sort_keys=True,
                    separators=(",", ":"),
                )
            )
            return 0
        if arguments.command in {"validate-baseline", "validate-historical-baseline"}:
            common.validate_baseline_directory(
                baseline_path=arguments.baseline,
                repository_root=arguments.repository_root,
                workload_path=arguments.workloads,
                verify_current_inputs=arguments.command == "validate-baseline",
            )
            return 0
        raise HarnessError(f"unsupported command: {arguments.command}")
    except (HarnessError, OSError) as error:
        print(f"index performance harness error: {error}", file=sys.stderr)
        return 1
    except PerformanceMismatch as error:
        print(f"index performance mismatch: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
