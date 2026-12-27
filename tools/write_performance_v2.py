#!/usr/bin/env python3

"""Write-performance contract version 2; version 1 remains frozen."""

from __future__ import annotations

import argparse
import pathlib
import sys
from typing import Any

if not __package__:
    _REPO_ROOT = str(pathlib.Path(__file__).resolve().parent.parent)
    if _REPO_ROOT not in sys.path:
        sys.path.insert(0, _REPO_ROOT)

from tools import write_performance as _v1

_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS = frozenset({1, 2})

SCHEMA_VERSION = _v1.SCHEMA_VERSION
SQLITE_PROFILE = _v1.SQLITE_PROFILE
SQLITE_VERSION = _v1.SQLITE_VERSION
SQLITE_SOURCE_ID = _v1.SQLITE_SOURCE_ID
MINIMUM_WALL_NS = _v1.MINIMUM_WALL_NS
TIMING_REPETITIONS = _v1.TIMING_REPETITIONS
MODERN_COUNTER_NAMES = _v1.MODERN_COUNTER_NAMES
SQLITE_COUNTER_NAMES = _v1.SQLITE_COUNTER_NAMES
VFS_FILE_COUNTER_NAMES = _v1.VFS_FILE_COUNTER_NAMES

HarnessError = _v1.HarnessError
ChildRunFailure = _v1.ChildRunFailure
TimingChildResult = _v1.TimingChildResult
DiagnosticChildResult = _v1.DiagnosticChildResult

load_json_bytes_strict = _v1.load_json_bytes_strict
validate_binary_identity = _v1.validate_binary_identity
read_binary_identity = _v1.read_binary_identity
build_timing_schedule = _v1.build_timing_schedule
build_diagnostic_schedule = _v1.build_diagnostic_schedule
_validate_input_reference = _v1._validate_input_reference
_validate_configuration = _v1._validate_configuration
_validate_cases = _v1._validate_cases
_validate_effective_configuration = _v1._validate_effective_configuration


def load_and_validate_workloads(path: pathlib.Path) -> dict[str, Any]:
    return _v1.load_and_validate_workloads(
        path,
        supported_semantics_versions=_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS,
    )


def validate_workloads(path: pathlib.Path) -> tuple[int, int]:
    return _v1.validate_workloads(
        path,
        supported_semantics_versions=_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS,
    )


def validate_raw_timing_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
    expected_run_kind: str,
) -> dict[str, Any]:
    return _v1.validate_raw_timing_report(
        value,
        workload_manifest=workload_manifest,
        expected_engine=expected_engine,
        expected_profile=expected_profile,
        expected_case=expected_case,
        expected_run_kind=expected_run_kind,
        match_manifest_semantics=True,
    )


def validate_raw_diagnostic_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
) -> dict[str, Any]:
    return _v1.validate_raw_diagnostic_report(
        value,
        workload_manifest=workload_manifest,
        expected_engine=expected_engine,
        expected_profile=expected_profile,
        expected_case=expected_case,
        match_manifest_semantics=True,
    )


def validate_profile_report(
    value: Any,
    *,
    workload_manifest: dict[str, Any],
    expected_engine: str,
    expected_profile: str,
    expected_case: str,
    expected_work: int,
) -> dict[str, Any]:
    return _v1.validate_profile_report(
        value,
        workload_manifest=workload_manifest,
        expected_engine=expected_engine,
        expected_profile=expected_profile,
        expected_case=expected_case,
        expected_work=expected_work,
        match_manifest_semantics=True,
    )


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
    return _v1.run_timing_child(
        binary_path=binary_path,
        repository_root=repository_root,
        workload_manifest=workload_manifest,
        engine=engine,
        profile=profile,
        case_id=case_id,
        fixture_path=fixture_path,
        scratch_path=scratch_path,
        run_kind=run_kind,
        timeout_seconds=timeout_seconds,
        match_manifest_semantics=True,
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
    return _v1.run_diagnostic_child(
        binary_path=binary_path,
        repository_root=repository_root,
        workload_manifest=workload_manifest,
        engine=engine,
        profile=profile,
        case_id=case_id,
        fixture_path=fixture_path,
        scratch_path=scratch_path,
        timeout_seconds=timeout_seconds,
        match_manifest_semantics=True,
    )


def aggregate_timing_reports(
    workload_manifest: dict[str, Any],
    reports: dict[tuple[str, int, str, str], dict[str, Any]],
) -> dict[str, Any]:
    return _v1.aggregate_timing_reports(
        workload_manifest,
        reports,
        match_manifest_semantics=True,
    )


def generate_baseline(
    *,
    repository_root: pathlib.Path,
    workload_path: pathlib.Path,
    timing_binary_path: pathlib.Path,
    diagnostic_binary_path: pathlib.Path,
    output_path: pathlib.Path,
) -> dict[str, Any]:
    return _v1.generate_baseline(
        repository_root=repository_root,
        workload_path=workload_path,
        timing_binary_path=timing_binary_path,
        diagnostic_binary_path=diagnostic_binary_path,
        output_path=output_path,
        supported_semantics_versions=_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS,
        match_manifest_semantics=True,
        runner_source_path=pathlib.Path(__file__),
    )


def validate_baseline_directory(
    *,
    baseline_path: pathlib.Path,
    repository_root: pathlib.Path,
    workload_path: pathlib.Path,
    verify_current_source: bool,
    verify_current_inputs: bool = True,
) -> dict[str, Any]:
    return _v1.validate_baseline_directory(
        baseline_path=baseline_path,
        repository_root=repository_root,
        workload_path=workload_path,
        verify_current_source=verify_current_source,
        verify_current_inputs=verify_current_inputs,
        supported_semantics_versions=_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS,
        match_manifest_semantics=True,
    )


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
    return _v1.create_fixture(
        profile_path=profile_path,
        sqlite_library_path=sqlite_library_path,
        sqlite_c_path=sqlite_c_path,
        sqlite_h_path=sqlite_h_path,
        sql_path=sql_path,
        fixture_id=fixture_id,
        output_path=output_path,
        extra_protected_paths=(pathlib.Path(__file__),),
    )


def _parse_arguments() -> argparse.Namespace:
    return _v1._parse_arguments(include_historical_validation=True)


def main() -> int:
    return _v1.main(
        supported_semantics_versions=_SUPPORTED_WORKLOAD_SEMANTICS_VERSIONS,
        match_manifest_semantics=True,
        include_historical_validation=True,
        runner_source_path=pathlib.Path(__file__),
        extra_protected_fixture_paths=(pathlib.Path(__file__),),
    )


if __name__ == "__main__":
    raise SystemExit(main())
