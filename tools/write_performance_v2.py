#!/usr/bin/env python3

"""Write-performance contract version 2; version 1 remains frozen."""

from __future__ import annotations

import argparse
import json
import pathlib
import sys
from typing import Any

if not __package__:
    _REPO_ROOT = str(pathlib.Path(__file__).resolve().parent.parent)
    if _REPO_ROOT not in sys.path:
        sys.path.insert(0, _REPO_ROOT)

from tools import write_performance as _v1

_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS = {1, 2}

SCHEMA_VERSION = _v1.SCHEMA_VERSION
SQLITE_PROFILE = _v1.SQLITE_PROFILE
SQLITE_VERSION = _v1.SQLITE_VERSION
SQLITE_SOURCE_ID = _v1.SQLITE_SOURCE_ID
MINIMUM_WALL_NS = _v1.MINIMUM_WALL_NS
TIMING_REPETITIONS = _v1.TIMING_REPETITIONS
_SHA256 = _v1._SHA256
_DIGEST = _v1._DIGEST
_TOP_KEYS = _v1._TOP_KEYS
_CONFIGURATION_KEYS = _v1._CONFIGURATION_KEYS
_PROFILE_KEYS = _v1._PROFILE_KEYS
_ROUND_KEYS = _v1._ROUND_KEYS
_FIXTURE_KEYS = _v1._FIXTURE_KEYS
_CASE_KEYS = _v1._CASE_KEYS
_GUARD_KEYS = _v1._GUARD_KEYS
_RATIO_KEYS = _v1._RATIO_KEYS
_KEY_ORDER_KEYS = _v1._KEY_ORDER_KEYS
_EXPECTED_GROUP_KEYS = _v1._EXPECTED_GROUP_KEYS
_WORK_KEYS = _v1._WORK_KEYS
_DATABASE_FINGERPRINT_KEYS = _v1._DATABASE_FINGERPRINT_KEYS
_REPORT_WORK_KEYS = _v1._REPORT_WORK_KEYS
_RAW_TIMING_KEYS = _v1._RAW_TIMING_KEYS
_EFFECTIVE_CONFIGURATION_KEYS = _v1._EFFECTIVE_CONFIGURATION_KEYS
_REPETITION_KEYS = _v1._REPETITION_KEYS
_COMPLETION_KEYS = _v1._COMPLETION_KEYS
_TIMER_KEYS = _v1._TIMER_KEYS
_RAW_DIAGNOSTIC_KEYS = _v1._RAW_DIAGNOSTIC_KEYS
_RAW_PROFILE_KEYS = _v1._RAW_PROFILE_KEYS
_PROFILE_COMPLETION_KEYS = _v1._PROFILE_COMPLETION_KEYS
_DIAGNOSTIC_COMPLETION_KEYS = _v1._DIAGNOSTIC_COMPLETION_KEYS
_COUNTER_GROUP_KEYS = _v1._COUNTER_GROUP_KEYS
MODERN_COUNTER_NAMES = _v1.MODERN_COUNTER_NAMES
SQLITE_COUNTER_NAMES = _v1.SQLITE_COUNTER_NAMES
VFS_FILE_COUNTER_NAMES = _v1.VFS_FILE_COUNTER_NAMES
_VFS_GROUP_KEYS = _v1._VFS_GROUP_KEYS
_VFS_GLOBAL_KEYS = _v1._VFS_GLOBAL_KEYS
_BUILD_KEYS = _v1._BUILD_KEYS
_TOOLCHAIN_KEYS = _v1._TOOLCHAIN_KEYS
_SOURCE_KEYS = _v1._SOURCE_KEYS
_SQLITE_IDENTITY_KEYS = _v1._SQLITE_IDENTITY_KEYS
_IDENTITY_KEYS = _v1._IDENTITY_KEYS
_GIT_OBJECT = _v1._GIT_OBJECT
_ARTIFACT_KEYS = _v1._ARTIFACT_KEYS
_INPUT_KEYS = _v1._INPUT_KEYS
_BINARY_REFERENCE_KEYS = _v1._BINARY_REFERENCE_KEYS
_PROCESS_KEYS = _v1._PROCESS_KEYS
_TIMING_RUN_KEYS = _v1._TIMING_RUN_KEYS
_DIAGNOSTIC_RUN_KEYS = _v1._DIAGNOSTIC_RUN_KEYS
_RUN_MANIFEST_KEYS = _v1._RUN_MANIFEST_KEYS
_SOURCE_STATE_KEYS = _v1._SOURCE_STATE_KEYS
_HOST_KEYS = _v1._HOST_KEYS
_EXPECTED_CONFIGURATION = _v1._EXPECTED_CONFIGURATION
_EXPECTED_PROFILES = _v1._EXPECTED_PROFILES
_EXPECTED_ROUNDS = _v1._EXPECTED_ROUNDS
_EXPECTED_KEY_ORDER = _v1._EXPECTED_KEY_ORDER
_EXPECTED_DIGESTS = _v1._EXPECTED_DIGESTS
_MATCHED_CONFIGURATION = _v1._MATCHED_CONFIGURATION
_SQLITE_DEFAULT_CONFIGURATION = _v1._SQLITE_DEFAULT_CONFIGURATION
_SQLITE_SEMANTIC_COMPILE_OPTIONS = _v1._SQLITE_SEMANTIC_COMPILE_OPTIONS
_EXPECTED_FIXTURES = _v1._EXPECTED_FIXTURES
_EXPECTED_CASES = _v1._EXPECTED_CASES
_FNV_OFFSET = _v1._FNV_OFFSET
_FNV_PRIME = _v1._FNV_PRIME
_SQLITE_OPEN_READONLY = _v1._SQLITE_OPEN_READONLY
_SQLITE_OK = _v1._SQLITE_OK
_SQLITE_ROW = _v1._SQLITE_ROW
_SQLITE_DONE = _v1._SQLITE_DONE

HarnessError = _v1.HarnessError
ChildRunFailure = _v1.ChildRunFailure
_ArgumentParser = _v1._ArgumentParser
_duplicate_rejecting_object = _v1._duplicate_rejecting_object
_reject_nonfinite = _v1._reject_nonfinite
_require_type = _v1._require_type
_require_keys = _v1._require_keys
_require_positive_integer = _v1._require_positive_integer
_load_json = _v1._load_json
load_json_bytes_strict = _v1.load_json_bytes_strict
_read_performance_module = _v1._read_performance_module
_validate_profiles = _v1._validate_profiles
_validate_rounds = _v1._validate_rounds
_validate_fixture = _v1._validate_fixture
_validate_fixtures = _v1._validate_fixtures
_canonical_work = _v1._canonical_work
_profile_expected_semantics = _v1._profile_expected_semantics
_validate_work_object = _v1._validate_work_object
_validate_database_fingerprint = _v1._validate_database_fingerprint
_fixture_by_id = _v1._fixture_by_id
_expected_initial_database = _v1._expected_initial_database
_validate_report_work = _v1._validate_report_work
_validate_final_database_state = _v1._validate_final_database_state
_validate_expected_work = _v1._validate_expected_work
_validate_case = _v1._validate_case
_validate_ratio = _v1._validate_ratio
_validate_guard = _v1._validate_guard
_validate_key_order = _v1._validate_key_order
_case_by_id = _v1._case_by_id
_validate_build_identity = _v1._validate_build_identity
_validate_source_identity = _v1._validate_source_identity
_validate_sqlite_identity = _v1._validate_sqlite_identity
validate_binary_identity = _v1.validate_binary_identity
read_binary_identity = _v1.read_binary_identity
_validate_counter_values = _v1._validate_counter_values
_validate_vfs_counters = _v1._validate_vfs_counters
TimingChildResult = _v1.TimingChildResult
DiagnosticChildResult = _v1.DiagnosticChildResult
build_timing_schedule = _v1.build_timing_schedule
build_diagnostic_schedule = _v1.build_diagnostic_schedule
_ratio_within = _v1._ratio_within
_ratio_less = _v1._ratio_less
_aggregate_metric = _v1._aggregate_metric
_repository_input_reference = _v1._repository_input_reference
_binary_reference = _v1._binary_reference
_write_child_artifacts = _v1._write_child_artifacts
_fixture_path_for_case = _v1._fixture_path_for_case
_validate_binary_reference = _v1._validate_binary_reference
_validate_source_state = _v1._validate_source_state
_sha256 = _v1._sha256
_fnv1a64 = _v1._fnv1a64
_expected_value = _v1._expected_value
_fixture_content_digest = _v1._fixture_content_digest


def _validate_configuration(value: Any, workload_semantics_version: int) -> None:
    _require_type(value, dict, "configuration")
    _require_keys(value, _CONFIGURATION_KEYS, "configuration")
    for key in ("page_size", "cache_pages", "mmap_bytes"):
        _require_type(value[key], int, f"configuration.{key}")
    for key in (
        "temp_store",
        "journal_mode",
        "matched_synchronous",
        "locking_mode",
        "thread_mode",
    ):
        _require_type(value[key], str, f"configuration.{key}")
    if value != _EXPECTED_CONFIGURATION:
        raise HarnessError(
            "configuration does not match write semantics version "
            f"{workload_semantics_version}"
        )


def _validate_cases(value: Any, workload_semantics_version: int) -> None:
    _require_type(value, list, "cases")
    ids = [_validate_case(case, index) for index, case in enumerate(value)]
    if ids != list(_EXPECTED_CASES):
        raise HarnessError(
            "case IDs do not match workload semantics version "
            f"{workload_semantics_version}"
        )


def load_and_validate_workloads(path: pathlib.Path) -> dict[str, Any]:
    value = _load_json(path)
    _require_keys(value, _TOP_KEYS, "workload manifest")
    _require_type(value["schema_version"], int, "schema_version")
    if value["schema_version"] != SCHEMA_VERSION:
        raise HarnessError("schema_version must be 1")
    _require_type(
        value["workload_semantics_version"],
        int,
        "workload_semantics_version",
    )
    if (
        value["workload_semantics_version"]
        not in _SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS
    ):
        raise HarnessError("workload_semantics_version must be 1 or 2")
    workload_semantics_version = value["workload_semantics_version"]
    _require_type(value["sqlite_profile"], str, "sqlite_profile")
    if value["sqlite_profile"] != SQLITE_PROFILE:
        raise HarnessError("sqlite_profile is invalid")
    _require_type(
        value["sqlite_semantic_compile_options"],
        list,
        "sqlite_semantic_compile_options",
    )
    if value["sqlite_semantic_compile_options"] != (
        _SQLITE_SEMANTIC_COMPILE_OPTIONS
    ):
        raise HarnessError("sqlite_semantic_compile_options are invalid")
    _validate_configuration(value["configuration"], workload_semantics_version)
    _require_type(value["diagnostic_work"], str, "diagnostic_work")
    if value["diagnostic_work"] != "baseline":
        raise HarnessError("diagnostic_work must be baseline")
    _validate_profiles(value["profiles"])
    _validate_rounds(value["rounds"])
    _require_type(value["timing_repetitions"], int, "timing_repetitions")
    if value["timing_repetitions"] != TIMING_REPETITIONS:
        raise HarnessError("timing_repetitions must be 3")
    _require_type(value["minimum_wall_ns"], int, "minimum_wall_ns")
    if value["minimum_wall_ns"] != MINIMUM_WALL_NS:
        raise HarnessError("minimum_wall_ns must be 20000000")
    _validate_fixtures(value["fixtures"])
    _validate_cases(value["cases"], workload_semantics_version)
    _validate_guard(value["guard"])
    _validate_key_order(value["key_order"])
    return value


def validate_workloads(path: pathlib.Path) -> tuple[int, int]:
    value = load_and_validate_workloads(path)
    return len(value["cases"]), len(value["profiles"])


def _validate_effective_configuration(
    value: Any,
    *,
    engine: str,
    profile: str,
    workload_semantics_version: int,
) -> dict[str, Any]:
    _require_type(value, dict, "timing report.effective_configuration")
    _require_keys(
        value,
        _EFFECTIVE_CONFIGURATION_KEYS,
        "timing report.effective_configuration",
    )
    for key in ("page_size", "cache_size", "mmap_bytes"):
        _require_type(
            value[key],
            int,
            f"timing report.effective_configuration.{key}",
        )
    for key in _EFFECTIVE_CONFIGURATION_KEYS - {
        "page_size",
        "cache_size",
        "mmap_bytes",
    }:
        _require_type(
            value[key],
            str,
            f"timing report.effective_configuration.{key}",
        )
    if engine == "sqlite" and profile == "engine-default":
        expected = _SQLITE_DEFAULT_CONFIGURATION
    elif (
        workload_semantics_version >= 2
        and engine == "modern"
        and profile == "engine-default"
    ):
        expected = {
            **_MATCHED_CONFIGURATION,
            "temp_store": "file",
        }
    else:
        expected = _MATCHED_CONFIGURATION
    if value != expected:
        raise HarnessError(
            "timing report effective configuration does not match "
            "the engine and profile"
        )
    return value


def validate_raw_timing_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
    expected_run_kind: str,
) -> dict[str, Any]:
    _require_type(value, dict, "timing report")
    _require_keys(value, _RAW_TIMING_KEYS, "timing report")
    _require_type(
        value["schema_version"],
        int,
        "timing report.schema_version",
    )
    if value["schema_version"] != SCHEMA_VERSION:
        raise HarnessError("timing report schema_version must be 1")
    _require_type(
        value["workload_semantics_version"],
        int,
        "timing report.workload_semantics_version",
    )
    if (
        value["workload_semantics_version"]
        != workload_manifest["workload_semantics_version"]
    ):
        raise HarnessError(
            "timing report workload_semantics_version differs from the manifest"
        )
    if expected_engine not in {"modern", "sqlite"}:
        raise HarnessError("expected engine must be modern or sqlite")
    if expected_profile not in {"engine-default", "matched-durable"}:
        raise HarnessError("expected profile is invalid")
    if expected_run_kind not in {"smoke", "baseline"}:
        raise HarnessError("expected run kind must be smoke or baseline")
    _require_type(value["mode"], str, "timing report.mode")
    if value["mode"] != "timing":
        raise HarnessError("timing report mode must be timing")
    for key, expected in (
        ("engine", expected_engine),
        ("profile", expected_profile),
        ("case", expected_case),
        ("run_kind", expected_run_kind),
    ):
        _require_type(value[key], str, f"timing report.{key}")
        if value[key] != expected:
            raise HarnessError(
                f"timing report {key} does not match the invocation"
            )
    _validate_build_identity(
        value["build"],
        instrumentation=False,
        label="timing report.build",
    )
    _validate_source_identity(value["source"], "timing report.source")
    _validate_sqlite_identity(value["sqlite"], "timing report.sqlite")

    case = _case_by_id(workload_manifest, expected_case)
    expected_work = case["expected"][expected_run_kind]
    initial_database = _validate_database_fingerprint(
        value["initial_database"],
        "timing report.initial_database",
    )
    if initial_database != _expected_initial_database(
        workload_manifest,
        case,
    ):
        raise HarnessError(
            "timing report initial database does not match the fixture"
        )
    _validate_effective_configuration(
        value["effective_configuration"],
        engine=expected_engine,
        profile=expected_profile,
        workload_semantics_version=workload_manifest[
            "workload_semantics_version"
        ],
    )
    timer = value["timer"]
    _require_type(timer, dict, "timing report.timer")
    _require_keys(timer, _TIMER_KEYS, "timing report.timer")
    if timer != {
        "wall": "steady_clock",
        "cpu": "CLOCK_PROCESS_CPUTIME_ID",
    }:
        raise HarnessError("timing report timer identities are invalid")

    warmup = _validate_report_work(
        value["warmup"],
        expected=expected_work,
        label="timing report warmup",
    )
    _validate_final_database_state(
        case=case,
        work=warmup,
        initial=initial_database,
        label="timing report warmup",
    )

    repetition_count = 1 if expected_run_kind == "smoke" else 3
    repetitions = value["repetitions"]
    _require_type(repetitions, list, "timing report.repetitions")
    if len(repetitions) != repetition_count:
        raise HarnessError(
            "timing report repetitions have the wrong count"
        )
    indexes = []
    for position, repetition in enumerate(repetitions):
        label = f"timing report.repetitions[{position}]"
        _require_type(repetition, dict, label)
        _require_keys(repetition, _REPETITION_KEYS, label)
        index = repetition["index"]
        wall_ns = repetition["wall_ns"]
        cpu_ns = repetition["cpu_ns"]
        _require_type(index, int, f"{label}.index")
        _require_type(wall_ns, int, f"{label}.wall_ns")
        _require_type(cpu_ns, int, f"{label}.cpu_ns")
        if index < 0:
            raise HarnessError(f"{label}.index must be nonnegative")
        if wall_ns <= 0:
            raise HarnessError(f"{label}.wall_ns must be positive")
        if cpu_ns < 0:
            raise HarnessError(f"{label}.cpu_ns must be nonnegative")
        if (
            expected_run_kind == "baseline"
            and wall_ns < workload_manifest["minimum_wall_ns"]
        ):
            raise HarnessError(
                f"{label} is below the "
                f"{workload_manifest['minimum_wall_ns']} minimum wall time"
            )
        work = {key: repetition[key] for key in _REPORT_WORK_KEYS}
        _validate_report_work(
            work,
            expected=expected_work,
            label=label,
        )
        _validate_final_database_state(
            case=case,
            work=work,
            initial=initial_database,
            label=label,
        )
        indexes.append(index)
    if indexes != list(range(repetition_count)):
        raise HarnessError(
            "timing report repetition indexes are incomplete or duplicated"
        )

    completion = value["completion"]
    _require_type(completion, dict, "timing report.completion")
    _require_keys(completion, _COMPLETION_KEYS, "timing report.completion")
    for key in _COMPLETION_KEYS - {"status"}:
        _require_type(
            completion[key],
            int,
            f"timing report.completion.{key}",
        )
        if completion[key] < 0:
            raise HarnessError(
                f"timing report.completion.{key} must be nonnegative"
            )
    _require_type(
        completion["status"],
        str,
        "timing report.completion.status",
    )
    expected_completion = {
        "fresh_databases": repetition_count + 1,
        "measured_repetitions": repetition_count,
        "post_verifications": repetition_count + 1,
        "pre_verifications": 1,
        "status": "complete",
        "warmups": 1,
    }
    if completion != expected_completion:
        raise HarnessError(
            "timing report completion does not match the run kind"
        )
    return value


def validate_raw_diagnostic_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
) -> dict[str, Any]:
    _require_type(value, dict, "diagnostic report")
    _require_keys(value, _RAW_DIAGNOSTIC_KEYS, "diagnostic report")
    for key in ("schema_version", "diagnostic_schema_version"):
        _require_type(value[key], int, f"diagnostic report.{key}")
        if value[key] != 1:
            raise HarnessError(f"diagnostic report {key} must be 1")
    _require_type(
        value["workload_semantics_version"],
        int,
        "diagnostic report.workload_semantics_version",
    )
    if (
        value["workload_semantics_version"]
        != workload_manifest["workload_semantics_version"]
    ):
        raise HarnessError(
            "diagnostic report workload_semantics_version differs from the manifest"
        )
    if expected_engine not in {"modern", "sqlite"}:
        raise HarnessError("expected engine must be modern or sqlite")
    if expected_profile not in {"engine-default", "matched-durable"}:
        raise HarnessError("expected profile is invalid")
    _require_type(value["mode"], str, "diagnostic report.mode")
    if value["mode"] != "diagnostic":
        raise HarnessError("diagnostic report mode must be diagnostic")
    for key, expected in (
        ("engine", expected_engine),
        ("profile", expected_profile),
        ("case", expected_case),
    ):
        _require_type(value[key], str, f"diagnostic report.{key}")
        if value[key] != expected:
            raise HarnessError(
                f"diagnostic report {key} does not match the invocation"
            )
    _validate_build_identity(
        value["build"],
        instrumentation=True,
        label="diagnostic report.build",
    )
    _validate_source_identity(value["source"], "diagnostic report.source")
    _validate_sqlite_identity(value["sqlite"], "diagnostic report.sqlite")

    case = _case_by_id(workload_manifest, expected_case)
    expected_work = case["expected"][workload_manifest["diagnostic_work"]]
    initial_database = _validate_database_fingerprint(
        value["initial_database"],
        "diagnostic report.initial_database",
    )
    if initial_database != _expected_initial_database(
        workload_manifest,
        case,
    ):
        raise HarnessError(
            "diagnostic report initial database does not match the fixture"
        )
    work = _validate_report_work(
        value["work"],
        expected=expected_work,
        label="diagnostic report work",
    )
    _validate_final_database_state(
        case=case,
        work=work,
        initial=initial_database,
        label="diagnostic report work",
    )
    _validate_effective_configuration(
        value["effective_configuration"],
        engine=expected_engine,
        profile=expected_profile,
        workload_semantics_version=workload_manifest[
            "workload_semantics_version"
        ],
    )

    completion = value["completion"]
    _require_type(completion, dict, "diagnostic report.completion")
    _require_keys(
        completion,
        _DIAGNOSTIC_COMPLETION_KEYS,
        "diagnostic report.completion",
    )
    for key in _DIAGNOSTIC_COMPLETION_KEYS - {"status"}:
        _require_type(
            completion[key],
            int,
            f"diagnostic report.completion.{key}",
        )
    expected_completion = {
        "diagnostic_runs": 1,
        "fresh_databases": 2,
        "post_verifications": 2,
        "pre_verifications": 1,
        "status": "complete",
        "warmups": 1,
    }
    if completion != expected_completion:
        raise HarnessError("diagnostic report completion is invalid")

    counters = value["counters"]
    _require_type(counters, dict, "diagnostic report.counters")
    _require_keys(counters, _COUNTER_GROUP_KEYS, "diagnostic report.counters")
    if expected_engine == "modern":
        modern = _validate_counter_values(
            counters["modern"],
            names=MODERN_COUNTER_NAMES,
            label="diagnostic report.counters.modern",
        )
        if modern["allocations"] <= 0:
            raise HarnessError(
                "Modern diagnostic allocations must be positive"
            )
        if modern["vfs_calls"] <= 0:
            raise HarnessError("Modern diagnostic VFS calls must be positive")
        if counters["sqlite"] != {}:
            raise HarnessError("SQLite counters must be empty for Modern")
        _validate_vfs_counters(counters["vfs"])
    else:
        if counters["modern"] != {}:
            raise HarnessError("Modern counters must be empty for SQLite")
        sqlite = _validate_counter_values(
            counters["sqlite"],
            names=SQLITE_COUNTER_NAMES,
            label="diagnostic report.counters.sqlite",
        )
        if sqlite["vm_steps"] <= 0 or sqlite["statement_runs"] <= 0:
            raise HarnessError(
                "SQLite diagnostic execution counters must be positive"
            )
        if counters["vfs"] != {}:
            raise HarnessError("VFS counters must be empty for SQLite")
    return value


def validate_profile_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
    expected_work: int,
) -> dict[str, Any]:
    _require_type(value, dict, "profile report")
    _require_keys(value, _RAW_PROFILE_KEYS, "profile report")
    _require_type(value["schema_version"], int, "profile report.schema_version")
    if value["schema_version"] != 1:
        raise HarnessError("profile report schema_version must be 1")
    _require_type(
        value["workload_semantics_version"],
        int,
        "profile report.workload_semantics_version",
    )
    if (
        value["workload_semantics_version"]
        != workload_manifest["workload_semantics_version"]
    ):
        raise HarnessError(
            "profile report workload_semantics_version differs from the manifest"
        )
    if value["mode"] != "profile":
        raise HarnessError("profile report mode must be profile")
    for key, expected in (
        ("engine", expected_engine),
        ("profile", expected_profile),
        ("case", expected_case),
        ("requested_work", expected_work),
    ):
        if value[key] != expected:
            raise HarnessError(
                f"profile report {key} does not match the invocation"
            )
    _validate_build_identity(
        value["build"],
        instrumentation=False,
        label="profile report.build",
    )
    _validate_source_identity(value["source"], "profile report.source")
    _validate_sqlite_identity(value["sqlite"], "profile report.sqlite")
    _validate_effective_configuration(
        value["effective_configuration"],
        engine=expected_engine,
        profile=expected_profile,
        workload_semantics_version=workload_manifest[
            "workload_semantics_version"
        ],
    )
    case = _case_by_id(workload_manifest, expected_case)
    initial = _validate_database_fingerprint(
        value["initial_database"],
        "profile report.initial_database",
    )
    if initial != _expected_initial_database(workload_manifest, case):
        raise HarnessError(
            "profile report initial database does not match the fixture"
        )
    result = value["result"]
    _require_type(result, dict, "profile report.result")
    _require_keys(result, _REPORT_WORK_KEYS, "profile report.result")
    semantic = {key: result[key] for key in _WORK_KEYS}
    _validate_work_object(semantic, "profile report.result semantic work")
    expected_semantics = _profile_expected_semantics(
        expected_case,
        expected_work,
    )
    for key, expected in expected_semantics.items():
        if semantic[key] != expected:
            raise HarnessError(
                "profile report result does not match requested work"
            )
    _validate_database_fingerprint(
        result["final_database"],
        "profile report.result.final_database",
    )
    _validate_final_database_state(
        case=case,
        work=result,
        initial=initial,
        label="profile report.result",
    )
    completion = value["completion"]
    _require_type(completion, dict, "profile report.completion")
    _require_keys(
        completion,
        _PROFILE_COMPLETION_KEYS,
        "profile report.completion",
    )
    if completion != {
        "fresh_databases": 2,
        "post_verifications": 2,
        "pre_verifications": 1,
        "profile_runs": 1,
        "status": "complete",
        "warmups": 1,
    }:
        raise HarnessError("profile report completion is invalid")
    return value


def run_timing_child(
    *,
    binary_path: pathlib.Path,
    repository_root: pathlib.Path,
    workload_manifest: dict[str, Any],
    engine: str,
    profile: str,
    case_id: str,
    fixture_path: pathlib.Path,
    scratch_path: pathlib.Path,
    run_kind: str,
    timeout_seconds: float | None = None,
) -> TimingChildResult:
    if engine not in {"modern", "sqlite"}:
        raise HarnessError("timing engine must be modern or sqlite")
    if profile not in {"engine-default", "matched-durable"}:
        raise HarnessError("timing profile is invalid")
    if run_kind not in {"smoke", "baseline"}:
        raise HarnessError("timing run kind must be smoke or baseline")
    if not binary_path.is_file():
        raise HarnessError(f"timing binary does not exist: {binary_path}")
    if not fixture_path.is_file():
        raise HarnessError(f"timing fixture does not exist: {fixture_path}")
    if not scratch_path.is_dir():
        raise HarnessError(
            f"timing scratch path is not a directory: {scratch_path}"
        )
    try:
        scratch_entries = list(scratch_path.iterdir())
    except OSError as error:
        raise HarnessError(f"cannot inspect timing scratch path: {error}") from error
    if scratch_entries:
        raise HarnessError("timing scratch path must be empty")
    _case_by_id(workload_manifest, case_id)
    command = (
        str(binary_path),
        "run",
        engine,
        profile,
        case_id,
        str(fixture_path),
        str(scratch_path),
        run_kind,
    )
    common = _read_performance_module()
    try:
        result = common.run_bounded(
            list(command),
            cwd=repository_root,
            timeout_seconds=(
                timeout_seconds
                if timeout_seconds is not None
                else (600.0 if run_kind == "baseline" else 120.0)
            ),
            stdout_limit=4 * 1024 * 1024,
            stderr_limit=1024 * 1024,
        )
    except common.ChildExecutionError as error:
        raise ChildRunFailure(
            str(error),
            command=command,
            returncode=error.returncode,
            stdout=error.stdout,
            stderr=error.stderr,
            elapsed_ns=error.elapsed_ns,
            timed_out=error.timed_out,
        ) from error
    except common.HarnessError as error:
        raise HarnessError(str(error)) from error
    def fail(message: str) -> None:
        raise ChildRunFailure(
            message,
            command=command,
            returncode=result.returncode,
            stdout=result.stdout,
            stderr=result.stderr,
            elapsed_ns=result.elapsed_ns,
            timed_out=False,
        )

    if result.returncode == 2:
        fail(
            f"timing child reported a correctness mismatch for "
            f"{engine} {profile} {case_id}"
        )
    if result.returncode != 0:
        fail(
            f"timing child failed for {engine} {profile} {case_id} "
            f"with exit {result.returncode}"
        )
    if result.stderr:
        fail(
            f"timing child wrote stderr for {engine} {profile} {case_id}"
        )
    try:
        report = load_json_bytes_strict(
            result.stdout,
            f"timing {engine} {profile} {case_id}",
        )
        validate_raw_timing_report(
            report,
            workload_manifest=workload_manifest,
            expected_engine=engine,
            expected_profile=profile,
            expected_case=case_id,
            expected_run_kind=run_kind,
        )
    except HarnessError as error:
        fail(str(error))
    try:
        remaining = list(scratch_path.iterdir())
    except OSError as error:
        raise HarnessError(f"cannot inspect timing scratch cleanup: {error}") from error
    if remaining:
        fail("timing child left scratch database artifacts")
    return TimingChildResult(
        command=command,
        returncode=result.returncode,
        stdout=result.stdout,
        stderr=result.stderr,
        elapsed_ns=result.elapsed_ns,
        report=report,
    )


def run_diagnostic_child(
    *,
    binary_path: pathlib.Path,
    repository_root: pathlib.Path,
    workload_manifest: dict[str, Any],
    engine: str,
    profile: str,
    case_id: str,
    fixture_path: pathlib.Path,
    scratch_path: pathlib.Path,
    timeout_seconds: float = 600.0,
) -> DiagnosticChildResult:
    if engine not in {"modern", "sqlite"}:
        raise HarnessError("diagnostic engine must be modern or sqlite")
    if profile not in {"engine-default", "matched-durable"}:
        raise HarnessError("diagnostic profile is invalid")
    if not binary_path.is_file():
        raise HarnessError(f"diagnostic binary does not exist: {binary_path}")
    if not fixture_path.is_file():
        raise HarnessError(
            f"diagnostic fixture does not exist: {fixture_path}"
        )
    if not scratch_path.is_dir():
        raise HarnessError(
            f"diagnostic scratch path is not a directory: {scratch_path}"
        )
    try:
        scratch_entries = list(scratch_path.iterdir())
    except OSError as error:
        raise HarnessError(
            f"cannot inspect diagnostic scratch path: {error}"
        ) from error
    if scratch_entries:
        raise HarnessError("diagnostic scratch path must be empty")
    _case_by_id(workload_manifest, case_id)
    command = (
        str(binary_path),
        "run",
        engine,
        profile,
        case_id,
        str(fixture_path),
        str(scratch_path),
        "diagnostic",
    )
    common = _read_performance_module()
    try:
        result = common.run_bounded(
            list(command),
            cwd=repository_root,
            timeout_seconds=timeout_seconds,
            stdout_limit=4 * 1024 * 1024,
            stderr_limit=1024 * 1024,
        )
    except common.ChildExecutionError as error:
        raise ChildRunFailure(
            str(error),
            command=command,
            returncode=error.returncode,
            stdout=error.stdout,
            stderr=error.stderr,
            elapsed_ns=error.elapsed_ns,
            timed_out=error.timed_out,
        ) from error
    except common.HarnessError as error:
        raise HarnessError(str(error)) from error

    def fail(message: str) -> None:
        raise ChildRunFailure(
            message,
            command=command,
            returncode=result.returncode,
            stdout=result.stdout,
            stderr=result.stderr,
            elapsed_ns=result.elapsed_ns,
            timed_out=False,
        )

    if result.returncode == 2:
        fail(
            f"diagnostic child reported a correctness mismatch for "
            f"{engine} {profile} {case_id}"
        )
    if result.returncode != 0:
        fail(
            f"diagnostic child failed for {engine} {profile} {case_id} "
            f"with exit {result.returncode}"
        )
    if result.stderr:
        fail(
            f"diagnostic child wrote stderr for {engine} {profile} {case_id}"
        )
    try:
        report = load_json_bytes_strict(
            result.stdout,
            f"diagnostic {engine} {profile} {case_id}",
        )
        validate_raw_diagnostic_report(
            report,
            workload_manifest=workload_manifest,
            expected_engine=engine,
            expected_profile=profile,
            expected_case=case_id,
        )
    except HarnessError as error:
        fail(str(error))
    try:
        remaining = list(scratch_path.iterdir())
    except OSError as error:
        raise HarnessError(
            f"cannot inspect diagnostic scratch cleanup: {error}"
        ) from error
    if remaining:
        fail("diagnostic child left scratch database artifacts")
    return DiagnosticChildResult(
        command=command,
        returncode=result.returncode,
        stdout=result.stdout,
        stderr=result.stderr,
        elapsed_ns=result.elapsed_ns,
        report=report,
    )


def aggregate_timing_reports(
    workload_manifest: dict[str, Any],
    reports: dict[tuple[str, int, str, str], dict[str, Any]],
) -> dict[str, Any]:
    expected_keys = {
        (
            item["profile"],
            item["round"],
            item["case"],
            item["engine"],
        )
        for item in build_timing_schedule(workload_manifest)
    }
    if set(reports) != expected_keys:
        raise HarnessError("timing report matrix is incomplete or duplicated")
    for profile, round_index, case_id, engine in sorted(expected_keys):
        validate_raw_timing_report(
            reports[(profile, round_index, case_id, engine)],
            workload_manifest=workload_manifest,
            expected_engine=engine,
            expected_profile=profile,
            expected_case=case_id,
            expected_run_kind="baseline",
        )

    guard = workload_manifest["guard"]
    guard_passed = True
    profile_rows = []
    for profile_definition in workload_manifest["profiles"]:
        profile_id = profile_definition["id"]
        guarded = profile_definition["guard"]
        case_rows = []
        profile_passed = True
        for case in workload_manifest["cases"]:
            wall = _aggregate_metric(
                reports=reports,
                profile=profile_id,
                case_id=case["id"],
                field="wall_ns",
            )
            cpu = _aggregate_metric(
                reports=reports,
                profile=profile_id,
                case_id=case["id"],
                field="cpu_ns",
            )
            case_passed = True
            if guarded:
                for metric, limit in (
                    (wall, guard["maximum_wall_ratio"]),
                    (cpu, guard["maximum_cpu_ratio"]),
                ):
                    if not _ratio_within(
                        metric["ratio"]["numerator"],
                        metric["ratio"]["denominator"],
                        limit,
                    ):
                        case_passed = False
                    for round_row in metric["round_ratios"]:
                        ratio = round_row["ratio"]
                        if not _ratio_within(
                            ratio["numerator"],
                            ratio["denominator"],
                            limit,
                        ):
                            case_passed = False
            profile_passed = profile_passed and case_passed
            case_rows.append(
                {
                    "id": case["id"],
                    "guard_passed": case_passed if guarded else None,
                    "wall": wall,
                    "cpu": cpu,
                }
            )
        if guarded:
            guard_passed = guard_passed and profile_passed
            status = "passed" if profile_passed else "failed"
        else:
            status = "informational"
        profile_rows.append(
            {
                "id": profile_id,
                "guard": guarded,
                "status": status,
                "cases": case_rows,
            }
        )
    return {
        "schema_version": SCHEMA_VERSION,
        "workload_semantics_version": workload_manifest[
            "workload_semantics_version"
        ],
        "status": "complete",
        "guard": guard,
        "guard_passed": guard_passed,
        "profiles": profile_rows,
    }


def generate_baseline(
    *,
    repository_root: pathlib.Path,
    workload_path: pathlib.Path,
    timing_binary_path: pathlib.Path,
    diagnostic_binary_path: pathlib.Path,
    output_path: pathlib.Path,
) -> dict[str, Any]:
    repository_root = repository_root.resolve()
    workload_path = workload_path.resolve()
    timing_binary_path = timing_binary_path.resolve()
    diagnostic_binary_path = diagnostic_binary_path.resolve()
    output_path = output_path.resolve()
    workload_manifest = load_and_validate_workloads(workload_path)
    common = _read_performance_module()
    protected = [
        workload_path,
        timing_binary_path,
        diagnostic_binary_path,
        pathlib.Path(__file__).resolve(),
        repository_root / "benchmarks/write_performance.cpp",
    ]
    common.validate_new_output_path(output_path, protected_paths=protected)
    baseline_relative = common._repository_relative_path(
        output_path,
        repository_root,
        "baseline output",
    )
    source = common._capture_source_state(
        repository_root,
        baseline_relative,
    )
    if not source["clean"]:
        raise HarnessError("baseline generation requires a clean worktree")
    timing_identity = read_binary_identity(
        binary_path=timing_binary_path,
        repository_root=repository_root,
        instrumentation=False,
    )
    diagnostic_identity = read_binary_identity(
        binary_path=diagnostic_binary_path,
        repository_root=repository_root,
        instrumentation=True,
    )
    expected_source = {
        "revision": source["revision"],
        "tree": source["tree"],
    }
    if (
        timing_identity["source"] != expected_source
        or diagnostic_identity["source"] != expected_source
    ):
        raise HarnessError(
            "benchmark binary source identity does not match the clean tree"
        )
    timing_build = dict(timing_identity["build"])
    diagnostic_build = dict(diagnostic_identity["build"])
    timing_build.pop("instrumentation")
    diagnostic_build.pop("instrumentation")
    if (
        timing_build != diagnostic_build
        or timing_identity["sqlite"] != diagnostic_identity["sqlite"]
    ):
        raise HarnessError(
            "timing and diagnostic binary identities do not match"
        )

    try:
        output_path.mkdir()
        for group in ("timing", "diagnostic"):
            (output_path / "raw" / group).mkdir(parents=True)
        scratch_root = output_path / "scratch"
        scratch_root.mkdir()
        zero_path = scratch_root / "zero-input.db"
        zero_path.write_bytes(b"")
    except OSError as error:
        raise HarnessError(
            f"cannot initialize write baseline output: {error}"
        ) from error

    timing_reports: dict[
        tuple[str, int, str, str],
        dict[str, Any],
    ] = {}
    timing_records = []
    diagnostic_records = []
    try:
        for item in build_timing_schedule(workload_manifest):
            stem = (
                f"{item['ordinal']:03d}-round-{item['round']}-"
                f"{item['profile']}-{item['case']}-{item['engine']}"
            )
            scratch = scratch_root / f"timing-{item['ordinal']:03d}"
            scratch.mkdir()
            fixture_path = _fixture_path_for_case(
                repository_root=repository_root,
                workload_manifest=workload_manifest,
                case_id=item["case"],
                zero_path=zero_path,
            )
            try:
                result = run_timing_child(
                    binary_path=timing_binary_path,
                    repository_root=repository_root,
                    workload_manifest=workload_manifest,
                    engine=item["engine"],
                    profile=item["profile"],
                    case_id=item["case"],
                    fixture_path=fixture_path,
                    scratch_path=scratch,
                    run_kind="baseline",
                )
            except ChildRunFailure as error:
                _write_child_artifacts(
                    baseline_path=output_path,
                    group="timing",
                    stem=stem,
                    stdout=error.stdout,
                    stderr=error.stderr,
                )
                raise
            stdout_ref, stderr_ref = _write_child_artifacts(
                baseline_path=output_path,
                group="timing",
                stem=stem,
                stdout=result.stdout,
                stderr=result.stderr,
            )
            timing_records.append(
                {
                    **item,
                    "command": [
                        timing_binary_path.name,
                        "run",
                        item["engine"],
                        item["profile"],
                        item["case"],
                        fixture_path.name,
                        "SCRATCH",
                        "baseline",
                    ],
                    "process": {
                        "returncode": result.returncode,
                        "elapsed_ns": result.elapsed_ns,
                    },
                    "stdout": stdout_ref,
                    "stderr": stderr_ref,
                }
            )
            timing_reports[
                (
                    item["profile"],
                    item["round"],
                    item["case"],
                    item["engine"],
                )
            ] = result.report
            scratch.rmdir()

        diagnostic_reports = {}
        for item in build_diagnostic_schedule(workload_manifest):
            stem = (
                f"{item['ordinal']:03d}-{item['profile']}-"
                f"{item['case']}-{item['engine']}"
            )
            scratch = scratch_root / f"diagnostic-{item['ordinal']:03d}"
            scratch.mkdir()
            fixture_path = _fixture_path_for_case(
                repository_root=repository_root,
                workload_manifest=workload_manifest,
                case_id=item["case"],
                zero_path=zero_path,
            )
            try:
                result = run_diagnostic_child(
                    binary_path=diagnostic_binary_path,
                    repository_root=repository_root,
                    workload_manifest=workload_manifest,
                    engine=item["engine"],
                    profile=item["profile"],
                    case_id=item["case"],
                    fixture_path=fixture_path,
                    scratch_path=scratch,
                )
            except ChildRunFailure as error:
                _write_child_artifacts(
                    baseline_path=output_path,
                    group="diagnostic",
                    stem=stem,
                    stdout=error.stdout,
                    stderr=error.stderr,
                )
                raise
            stdout_ref, stderr_ref = _write_child_artifacts(
                baseline_path=output_path,
                group="diagnostic",
                stem=stem,
                stdout=result.stdout,
                stderr=result.stderr,
            )
            diagnostic_records.append(
                {
                    **item,
                    "command": [
                        diagnostic_binary_path.name,
                        "run",
                        item["engine"],
                        item["profile"],
                        item["case"],
                        fixture_path.name,
                        "SCRATCH",
                        "diagnostic",
                    ],
                    "process": {
                        "returncode": result.returncode,
                        "elapsed_ns": result.elapsed_ns,
                    },
                    "stdout": stdout_ref,
                    "stderr": stderr_ref,
                }
            )
            diagnostic_reports[
                (item["profile"], item["case"], item["engine"])
            ] = result.report
            scratch.rmdir()

        expected_diagnostic_keys = {
            (item["profile"], item["case"], item["engine"])
            for item in build_diagnostic_schedule(workload_manifest)
        }
        if set(diagnostic_reports) != expected_diagnostic_keys:
            raise HarnessError(
                "diagnostic report matrix is incomplete or duplicated"
            )
        aggregate = aggregate_timing_reports(
            workload_manifest,
            timing_reports,
        )
        common._write_new_json(output_path / "aggregate.json", aggregate)
        inputs = [
            _repository_input_reference(
                role="workload-manifest",
                path=workload_path,
                repository_root=repository_root,
            ),
            _repository_input_reference(
                role="benchmark-source",
                path=repository_root / "benchmarks/write_performance.cpp",
                repository_root=repository_root,
            ),
            _repository_input_reference(
                role="runner-source",
                path=pathlib.Path(__file__).resolve(),
                repository_root=repository_root,
            ),
        ]
        for fixture in workload_manifest["fixtures"]:
            inputs.append(
                _repository_input_reference(
                    role=f"fixture-{fixture['id']}",
                    path=repository_root
                    / pathlib.PurePosixPath(fixture["path"]),
                    repository_root=repository_root,
                )
            )
            inputs.append(
                _repository_input_reference(
                    role=f"fixture-sql-{fixture['id']}",
                    path=repository_root
                    / pathlib.PurePosixPath(fixture["sql_path"]),
                    repository_root=repository_root,
                )
            )
        run_manifest = {
            "schema_version": SCHEMA_VERSION,
            "status": "complete",
            "source": source,
            "host": common._capture_host_provenance(repository_root),
            "inputs": inputs,
            "binaries": {
                "timing": _binary_reference(
                    path=timing_binary_path,
                    identity=timing_identity,
                    repository_root=repository_root,
                ),
                "diagnostic": _binary_reference(
                    path=diagnostic_binary_path,
                    identity=diagnostic_identity,
                    repository_root=repository_root,
                ),
            },
            "timing_runs": timing_records,
            "diagnostic_runs": diagnostic_records,
            "aggregate": common._artifact_reference(
                output_path / "aggregate.json",
                output_path,
            ),
        }
        common._write_new_json(
            output_path / "run-manifest.json",
            run_manifest,
        )
        zero_path.unlink()
        scratch_root.rmdir()
        validate_baseline_directory(
            baseline_path=output_path,
            repository_root=repository_root,
            workload_path=workload_path,
            verify_current_source=True,
        )
        return aggregate
    except (HarnessError, OSError) as error:
        failure_path = output_path / "failure.json"
        if not failure_path.exists():
            common._write_new_json(
                failure_path,
                {
                    "schema_version": SCHEMA_VERSION,
                    "status": "failed",
                    "error_kind": type(error).__name__,
                    "message": str(error),
                },
            )
        if isinstance(error, OSError):
            raise HarnessError(
                f"write baseline filesystem operation failed: {error}"
            ) from error
        raise


def _validate_input_reference(
    value: Any,
    *,
    repository_root: pathlib.Path,
    label: str,
    verify_current_file: bool = True,
) -> pathlib.Path:
    _require_type(value, dict, label)
    _require_keys(value, _INPUT_KEYS, label)
    for key in ("role", "path", "sha256"):
        _require_type(value[key], str, f"{label}.{key}")
    _require_type(value["size_bytes"], int, f"{label}.size_bytes")
    if value["size_bytes"] < 0:
        raise HarnessError(f"{label}.size_bytes must be nonnegative")
    if _SHA256.fullmatch(value["sha256"]) is None:
        raise HarnessError(f"{label}.sha256 is invalid")
    pure = pathlib.PurePosixPath(value["path"])
    if pure.is_absolute() or ".." in pure.parts:
        raise HarnessError(f"{label}.path is not repository-relative")
    path = repository_root.joinpath(*pure.parts)
    if not verify_current_file:
        return path
    if not path.is_file():
        raise HarnessError(f"{label} input does not exist")
    if path.stat().st_size != value["size_bytes"] or _sha256(path) != value["sha256"]:
        raise HarnessError(f"{label} input fingerprint differs")
    return path


def _validate_run_record(
    value: Any,
    *,
    expected: dict[str, Any],
    baseline_path: pathlib.Path,
    workload_manifest: dict[str, Any],
    diagnostic: bool,
    expected_identity: dict[str, Any],
) -> tuple[pathlib.Path, pathlib.Path, dict[str, Any]]:
    common = _read_performance_module()
    label = (
        f"diagnostic_runs[{expected['ordinal']}]"
        if diagnostic
        else f"timing_runs[{expected['ordinal']}]"
    )
    _require_type(value, dict, label)
    _require_keys(
        value,
        _DIAGNOSTIC_RUN_KEYS if diagnostic else _TIMING_RUN_KEYS,
        label,
    )
    for key in ("ordinal", "profile", "case", "engine"):
        if value[key] != expected[key]:
            raise HarnessError(f"{label}.{key} does not match the schedule")
    if not diagnostic and value["round"] != expected["round"]:
        raise HarnessError(f"{label}.round does not match the schedule")
    _require_type(value["command"], list, f"{label}.command")
    if len(value["command"]) != 8 or any(
        not isinstance(item, str) or not item
        for item in value["command"]
    ):
        raise HarnessError(f"{label}.command is invalid")
    process = value["process"]
    _require_type(process, dict, f"{label}.process")
    _require_keys(process, _PROCESS_KEYS, f"{label}.process")
    if process["returncode"] != 0:
        raise HarnessError(f"{label}.process did not succeed")
    _require_type(process["elapsed_ns"], int, f"{label}.process.elapsed_ns")
    if process["elapsed_ns"] <= 0:
        raise HarnessError(f"{label}.process.elapsed_ns must be positive")
    stdout_path = common._validate_artifact_reference(
        value["stdout"],
        baseline_path=baseline_path,
        label=f"{label}.stdout",
        maximum_size=4 * 1024 * 1024,
    )
    stderr_path = common._validate_artifact_reference(
        value["stderr"],
        baseline_path=baseline_path,
        label=f"{label}.stderr",
        maximum_size=1024 * 1024,
    )
    if stderr_path.stat().st_size != 0:
        raise HarnessError(f"{label}.stderr is not empty")
    report = load_json_bytes_strict(
        stdout_path.read_bytes(),
        label,
    )
    if diagnostic:
        validate_raw_diagnostic_report(
            report,
            workload_manifest=workload_manifest,
            expected_engine=expected["engine"],
            expected_profile=expected["profile"],
            expected_case=expected["case"],
        )
    else:
        validate_raw_timing_report(
            report,
            workload_manifest=workload_manifest,
            expected_engine=expected["engine"],
            expected_profile=expected["profile"],
            expected_case=expected["case"],
            expected_run_kind="baseline",
        )
        measured_wall = sum(
            repetition["wall_ns"]
            for repetition in report["repetitions"]
        )
        if process["elapsed_ns"] < measured_wall:
            raise HarnessError(
                f"{label}.process elapsed time is below measured wall time"
            )
    if (
        report["build"] != expected_identity["build"]
        or report["source"] != expected_identity["source"]
        or report["sqlite"] != expected_identity["sqlite"]
    ):
        raise HarnessError(f"{label} identity differs from its binary")
    return stdout_path, stderr_path, report


def validate_baseline_directory(
    *,
    baseline_path: pathlib.Path,
    repository_root: pathlib.Path,
    workload_path: pathlib.Path,
    verify_current_source: bool,
    verify_current_inputs: bool = True,
) -> dict[str, Any]:
    baseline_path = baseline_path.resolve()
    repository_root = repository_root.resolve()
    workload_path = workload_path.resolve()
    if not baseline_path.is_dir():
        raise HarnessError(f"write baseline does not exist: {baseline_path}")
    workload_manifest = load_and_validate_workloads(workload_path)
    run_manifest = _load_json(baseline_path / "run-manifest.json")
    aggregate = _load_json(baseline_path / "aggregate.json")
    _require_keys(run_manifest, _RUN_MANIFEST_KEYS, "run manifest")
    if run_manifest["schema_version"] != SCHEMA_VERSION:
        raise HarnessError("run manifest schema_version must be 1")
    if run_manifest["status"] != "complete":
        raise HarnessError("run manifest status is not complete")
    common = _read_performance_module()
    baseline_relative = common._repository_relative_path(
        baseline_path,
        repository_root,
        "write baseline",
    )
    _validate_source_state(
        run_manifest["source"],
        repository_root=repository_root,
        baseline_relative=baseline_relative,
        verify_current_source=verify_current_source,
    )
    host = run_manifest["host"]
    _require_type(host, dict, "run manifest.host")
    _require_keys(host, _HOST_KEYS, "run manifest.host")
    for key in _HOST_KEYS - {"logical_cpu_count"}:
        _require_type(host[key], str, f"run manifest.host.{key}")
    _require_type(
        host["logical_cpu_count"],
        int,
        "run manifest.host.logical_cpu_count",
    )
    if host["logical_cpu_count"] <= 0:
        raise HarnessError("run manifest host CPU count must be positive")
    inputs = run_manifest["inputs"]
    _require_type(inputs, list, "run manifest.inputs")
    roles = []
    for index, value in enumerate(inputs):
        _validate_input_reference(
            value,
            repository_root=repository_root,
            label=f"run manifest.inputs[{index}]",
            verify_current_file=(
                verify_current_inputs
                or not (
                    isinstance(value, dict)
                    and isinstance(value.get("role"), str)
                    and value["role"].endswith("-source")
                )
            ),
        )
        roles.append(value["role"])
    expected_roles = {
        "workload-manifest",
        "benchmark-source",
        "runner-source",
        "fixture-schema",
        "fixture-sql-schema",
        "fixture-populated",
        "fixture-sql-populated",
    }
    if set(roles) != expected_roles or len(roles) != len(expected_roles):
        raise HarnessError("run manifest input roles are incomplete or duplicated")
    binaries = run_manifest["binaries"]
    _require_type(binaries, dict, "run manifest.binaries")
    _require_keys(binaries, {"timing", "diagnostic"}, "run manifest.binaries")
    _validate_binary_reference(
        binaries["timing"],
        instrumentation=False,
        label="run manifest.binaries.timing",
    )
    _validate_binary_reference(
        binaries["diagnostic"],
        instrumentation=True,
        label="run manifest.binaries.diagnostic",
    )
    timing_build = dict(binaries["timing"]["identity"]["build"])
    diagnostic_build = dict(binaries["diagnostic"]["identity"]["build"])
    timing_build.pop("instrumentation")
    diagnostic_build.pop("instrumentation")
    if (
        timing_build != diagnostic_build
        or binaries["timing"]["identity"]["source"]
        != binaries["diagnostic"]["identity"]["source"]
        or binaries["timing"]["identity"]["sqlite"]
        != binaries["diagnostic"]["identity"]["sqlite"]
    ):
        raise HarnessError("baseline binary identities differ")
    expected_binary_source = {
        "revision": run_manifest["source"]["revision"],
        "tree": run_manifest["source"]["tree"],
    }
    if binaries["timing"]["identity"]["source"] != expected_binary_source:
        raise HarnessError(
            "baseline binary source does not match the run manifest"
        )

    referenced_paths = {
        baseline_path / "run-manifest.json",
        baseline_path / "aggregate.json",
    }
    timing_records = run_manifest["timing_runs"]
    timing_schedule = build_timing_schedule(workload_manifest)
    _require_type(timing_records, list, "run manifest.timing_runs")
    if len(timing_records) != len(timing_schedule):
        raise HarnessError("run manifest timing run count is invalid")
    timing_reports = {}
    for record, expected in zip(
        timing_records,
        timing_schedule,
        strict=True,
    ):
        stdout_path, stderr_path, report = _validate_run_record(
            record,
            expected=expected,
            baseline_path=baseline_path,
            workload_manifest=workload_manifest,
            diagnostic=False,
            expected_identity=binaries["timing"]["identity"],
        )
        referenced_paths.update((stdout_path, stderr_path))
        timing_reports[
            (
                expected["profile"],
                expected["round"],
                expected["case"],
                expected["engine"],
            )
        ] = report

    diagnostic_records = run_manifest["diagnostic_runs"]
    diagnostic_schedule = build_diagnostic_schedule(workload_manifest)
    _require_type(
        diagnostic_records,
        list,
        "run manifest.diagnostic_runs",
    )
    if len(diagnostic_records) != len(diagnostic_schedule):
        raise HarnessError("run manifest diagnostic run count is invalid")
    for record, expected in zip(
        diagnostic_records,
        diagnostic_schedule,
        strict=True,
    ):
        stdout_path, stderr_path, _ = _validate_run_record(
            record,
            expected=expected,
            baseline_path=baseline_path,
            workload_manifest=workload_manifest,
            diagnostic=True,
            expected_identity=binaries["diagnostic"]["identity"],
        )
        referenced_paths.update((stdout_path, stderr_path))

    aggregate_path = common._validate_artifact_reference(
        run_manifest["aggregate"],
        baseline_path=baseline_path,
        label="run manifest.aggregate",
        maximum_size=4 * 1024 * 1024,
    )
    if aggregate_path != baseline_path / "aggregate.json":
        raise HarnessError("run manifest aggregate path is invalid")
    recomputed = aggregate_timing_reports(
        workload_manifest,
        timing_reports,
    )
    if aggregate != recomputed:
        raise HarnessError("write aggregate does not match raw timing reports")
    actual_paths = {
        path
        for path in baseline_path.rglob("*")
        if path.is_file()
    }
    if actual_paths != referenced_paths:
        raise HarnessError("write baseline contains missing or extra artifacts")
    return aggregate


def create_fixture(
    *,
    profile_path: pathlib.Path,
    sqlite_library_path: pathlib.Path,
    sqlite_c_path: pathlib.Path,
    sqlite_h_path: pathlib.Path,
    sql_path: pathlib.Path,
    fixture_id: str,
    output_path: pathlib.Path,
) -> dict[str, Any]:
    if fixture_id not in {"schema", "populated"}:
        raise HarnessError("fixture ID must be schema or populated")
    common = _read_performance_module()
    inputs = [
        profile_path,
        sqlite_library_path,
        sqlite_c_path,
        sqlite_h_path,
        sql_path,
        pathlib.Path(__file__),
        pathlib.Path(common.__file__),
    ]
    for path in inputs:
        if not path.is_file():
            raise HarnessError(f"fixture input is not a file: {path}")
    try:
        common.validate_new_output_path(output_path, protected_paths=inputs)
        return _v1.create_fixture(
            profile_path=profile_path,
            sqlite_library_path=sqlite_library_path,
            sqlite_c_path=sqlite_c_path,
            sqlite_h_path=sqlite_h_path,
            sql_path=sql_path,
            fixture_id=fixture_id,
            output_path=output_path,
        )
    except common.HarnessError as error:
        raise HarnessError(str(error)) from error


def _parse_arguments() -> argparse.Namespace:
    parser = _ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    validate = subparsers.add_parser("validate-workloads")
    validate.add_argument("--workloads", required=True, type=pathlib.Path)
    regenerate = subparsers.add_parser("regenerate-fixture")
    regenerate.add_argument("--profile", required=True, type=pathlib.Path)
    regenerate.add_argument(
        "--sqlite-library", required=True, type=pathlib.Path
    )
    regenerate.add_argument("--sqlite-c", required=True, type=pathlib.Path)
    regenerate.add_argument("--sqlite-h", required=True, type=pathlib.Path)
    regenerate.add_argument("--sql", required=True, type=pathlib.Path)
    regenerate.add_argument(
        "--fixture-id",
        required=True,
        choices=("schema", "populated"),
    )
    regenerate.add_argument("--output", required=True, type=pathlib.Path)
    generate = subparsers.add_parser("generate-baseline")
    generate.add_argument(
        "--repository-root",
        required=True,
        type=pathlib.Path,
    )
    generate.add_argument("--workloads", required=True, type=pathlib.Path)
    generate.add_argument(
        "--timing-binary",
        required=True,
        type=pathlib.Path,
    )
    generate.add_argument(
        "--diagnostic-binary",
        required=True,
        type=pathlib.Path,
    )
    generate.add_argument("--output", required=True, type=pathlib.Path)
    validate_baseline = subparsers.add_parser("validate-baseline")
    validate_baseline.add_argument(
        "--repository-root",
        required=True,
        type=pathlib.Path,
    )
    validate_baseline.add_argument(
        "--workloads",
        required=True,
        type=pathlib.Path,
    )
    validate_baseline.add_argument(
        "--baseline",
        required=True,
        type=pathlib.Path,
    )
    validate_historical = subparsers.add_parser(
        "validate-historical-baseline"
    )
    validate_historical.add_argument(
        "--repository-root",
        required=True,
        type=pathlib.Path,
    )
    validate_historical.add_argument(
        "--workloads",
        required=True,
        type=pathlib.Path,
    )
    validate_historical.add_argument(
        "--baseline",
        required=True,
        type=pathlib.Path,
    )
    return parser.parse_args()


def main() -> int:
    try:
        arguments = _parse_arguments()
        if arguments.command == "generate-baseline":
            aggregate = generate_baseline(
                repository_root=arguments.repository_root,
                workload_path=arguments.workloads,
                timing_binary_path=arguments.timing_binary,
                diagnostic_binary_path=arguments.diagnostic_binary,
                output_path=arguments.output,
            )
            print(json.dumps(aggregate, sort_keys=True))
            return 0 if aggregate["guard_passed"] else 2
        if arguments.command == "validate-baseline":
            aggregate = validate_baseline_directory(
                baseline_path=arguments.baseline,
                repository_root=arguments.repository_root,
                workload_path=arguments.workloads,
                verify_current_source=False,
            )
            print(
                "validated write baseline with "
                f"{len(aggregate['profiles'])} profiles"
            )
            return 0
        if arguments.command == "validate-historical-baseline":
            aggregate = validate_baseline_directory(
                baseline_path=arguments.baseline,
                repository_root=arguments.repository_root,
                workload_path=arguments.workloads,
                verify_current_source=False,
                verify_current_inputs=False,
            )
            print(
                "validated historical write baseline with "
                f"{len(aggregate['profiles'])} profiles"
            )
            return 0
        if arguments.command == "regenerate-fixture":
            metadata = create_fixture(
                profile_path=arguments.profile.resolve(),
                sqlite_library_path=arguments.sqlite_library.resolve(),
                sqlite_c_path=arguments.sqlite_c.resolve(),
                sqlite_h_path=arguments.sqlite_h.resolve(),
                sql_path=arguments.sql.resolve(),
                fixture_id=arguments.fixture_id,
                output_path=arguments.output.resolve(),
            )
            print(json.dumps(metadata, sort_keys=True))
            return 0
        if arguments.command == "validate-workloads":
            cases, profiles = validate_workloads(arguments.workloads)
            print(
                f"validated {cases} write performance cases and "
                f"{profiles} profiles"
            )
            return 0
        raise HarnessError("unknown command")
    except HarnessError as error:
        print(error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
