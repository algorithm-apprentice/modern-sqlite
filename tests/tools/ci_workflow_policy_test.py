#!/usr/bin/env python3

import contextlib
import hashlib
import importlib.util
import io
import json
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile
import textwrap
import unittest
import urllib.error
from concurrent.futures import Future, ThreadPoolExecutor
from unittest import mock

REPOSITORY_ROOT = pathlib.Path(__file__).resolve().parents[2]
STANDARD_CI_WORKFLOW = REPOSITORY_ROOT / ".github/workflows/ci.yml"
FULL_QUALITY_WORKFLOW = REPOSITORY_ROOT / ".github/workflows/full-quality.yml"


def tool_module(name: str):
    spec = importlib.util.spec_from_file_location(
        name, REPOSITORY_ROOT / "tools" / (name + ".py"),
    )
    if spec is None or spec.loader is None:
        raise RuntimeError(f"tool module is unavailable: {name}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def event_block(workflow: str, event: str) -> str:
    lines = workflow.splitlines()
    marker = f"  {event}:"
    start = lines.index(marker)
    block = []
    for line in lines[start + 1 :]:
        indentation = len(line) - len(line.lstrip())
        if line.strip() and indentation <= 2:
            break
        block.append(line)
    return "\n".join(block)


def list_values(block: str, key: str) -> list[str]:
    lines = block.splitlines()
    marker = f"    {key}:"
    start = lines.index(marker)
    values = []
    for line in lines[start + 1 :]:
        indentation = len(line) - len(line.lstrip())
        if line.strip() and indentation <= 4:
            break
        if line.startswith("      - "):
            values.append(line.removeprefix("      - ").strip("\"'"))
    return values


def configured_test_cases(projects: list[str]) -> list[Future[list[dict]]]:
    def configure(project: str) -> list[dict]:
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            build = root / "build"
            (root / "CMakeLists.txt").write_text(project, encoding="utf-8")
            commands = (
                ["cmake", "-G", "Ninja", "-S", str(root), "-B", str(build)],
                ["ctest", "--test-dir", str(build), "--show-only=json-v1"],
            )
            for command in commands:
                result = subprocess.run(
                    command, capture_output=True, text=True, check=False,
                )
                if result.returncode != 0:
                    raise AssertionError(
                        f"{command!r} exited with {result.returncode}\n"
                        + result.stdout + result.stderr
                    )
            return json.loads(result.stdout)["tests"]

    with ThreadPoolExecutor(max_workers=2) as executor:
        return [executor.submit(configure, project) for project in projects]


class CiWorkflowPolicyTest(unittest.TestCase):
    def test_native_startup_contracts_have_isolated_windows_owners(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests" / "CMakeLists.txt").read_text(encoding="utf-8")
        start = cmake.index("set(_modern_sqlite_policy_owner_arguments ")
        end = cmake.index("add_test(\n  NAME cli.storage_inspector\n", start)
        registration = cmake[start:end]
        contracts = ("samples", "protocol", "exit", "ownership")
        variants = (True, False)
        futures = configured_test_cases(
            [
                "cmake_minimum_required(VERSION 3.25)\n"
                "project(NativeStartupPolicy NONE)\nenable_testing()\n"
                f"set(WIN32 {'TRUE' if native else 'FALSE'})\n"
                f"set(Python3_EXECUTABLE [==[{sys.executable}]==])\n"
                f"set(PROJECT_SOURCE_DIR [==[{REPOSITORY_ROOT}]==])\n"
                + registration
                for native in variants
            ]
        )
        for native, future in zip(variants, futures, strict=True):
            with self.subTest(native=native):
                tests = {test["name"]: test for test in future.result()}
                new_names = {name for name in tests if name.startswith("tools.native_python_startup_")}
                expected = {f"tools.native_python_startup_{name}" for name in contracts} if native else set()
                self.assertEqual(expected, new_names)
                original = {item["name"]: item["value"] for item in tests["tools.ci_workflow_policy"]["properties"]}
                self.assertEqual(30, original["TIMEOUT"])
                self.assertNotIn("TIMEOUT_AFTER_MATCH", original)
                self.assertEqual(2, original.get("PROCESSORS", 1))
                self.assertEqual(["tools"], original["LABELS"])
                self.assertEqual(REPOSITORY_ROOT, pathlib.Path(original["WORKING_DIRECTORY"]))
                self.assertEqual(
                    ["-X", "importtime", "-m", "unittest", "-v",
                     "tests/tools/ci_workflow_policy_test.py"],
                    tests["tools.ci_workflow_policy"]["command"][1:],
                )
                verification = tests["tools.verification"]
                self.assertEqual(
                    ["-m", "unittest", "tests/tools/verification_test.py"],
                    verification["command"][1:],
                )
                verification_properties = {
                    item["name"]: item["value"] for item in verification["properties"]
                }
                self.assertEqual(30, verification_properties["TIMEOUT"])
                self.assertNotIn("TIMEOUT_AFTER_MATCH", verification_properties)
                self.assertEqual(
                    REPOSITORY_ROOT, pathlib.Path(verification_properties["WORKING_DIRECTORY"]),
                )
                for contract in contracts if native else ():
                    test = tests[f"tools.native_python_startup_{contract}"]
                    self.assertEqual(pathlib.Path(sys.executable), pathlib.Path(test["command"][0]))
                    self.assertEqual(
                        ["-m", "unittest", "-v",
                         "tests.tools.native_python_startup_observer_test."
                         f"NativePythonStartupObserverTest.test_{contract}"],
                        test["command"][1:],
                    )
                    properties = {item["name"]: item["value"] for item in test["properties"]}
                    self.assertEqual(10, properties["TIMEOUT"])
                    self.assertEqual(2, properties["PROCESSORS"])
                    self.assertIn("tools", properties["LABELS"])
                    self.assertEqual(REPOSITORY_ROOT, pathlib.Path(properties["WORKING_DIRECTORY"]))
        windows = event_block(STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "windows-native")
        tooling = windows.split("- name: Run native verification and workflow tooling", 1)[1].split(
            "- name:", 1
        )[0]
        selector = re.search(r"-R '([^']+)'", tooling)
        self.assertIsNotNone(selector)
        for name in ("verification", "ci_workflow_policy", *(
            f"native_python_startup_{contract}" for contract in contracts
        )):
            self.assertIsNotNone(re.fullmatch(selector.group(1), "tools." + name))
        self.assertIsNone(re.fullmatch(selector.group(1), "tools.unrelated"))
        self.assertNotIn("--parallel", tooling)

    def test_quality_bootstrap_exposes_owned_phases_without_changing_commands(self) -> None:
        phases = (
            (
                "Install quality compiler tools",
                [
                    "sudo apt-get update",
                    "sudo apt-get install --yes clang-22 clang-tidy-22 libc++-22-dev libc++abi-22-dev ninja-build python3-venv",
                ],
            ),
            (
                "Verify quality toolchain",
                [
                    "cmake --version",
                    "ctest --version",
                    "clang++-22 --version",
                    "clang-tidy-22 --version",
                ],
            ),
            (
                "Install quality formatter",
                [
                    "python3 -m venv .quality-tools",
                    ".quality-tools/bin/pip install clang-format==23.1.2",
                ],
            ),
            (
                "Publish quality tool paths",
                [
                    'echo "$PWD/.quality-tools/bin" >> "$GITHUB_PATH"',
                ],
            ),
        )
        for path, job in (
            (STANDARD_CI_WORKFLOW, "quality_shards"),
            (FULL_QUALITY_WORKFLOW, "full-quality"),
        ):
            with self.subTest(job=job):
                block = event_block(path.read_text(encoding="utf-8"), job)
                previous = -1
                for name, commands in phases:
                    marker = "- name: " + name
                    self.assertEqual(1, block.count(marker), name)
                    position = block.index(marker)
                    self.assertGreater(position, previous)
                    previous = position
                    phase = block.split(marker, 1)[1].split("- name:", 1)[0]
                    self.assertRegex(phase, r"(?m)^\s+shell: bash$")
                    self.assertNotIn("continue-on-error", phase)
                    self.assertNotIn("if:", phase)
                    self.assertIn("run: |", phase)
                    actual = [
                        line.strip()
                        for line in phase.split("run: |", 1)[1].splitlines()
                        if line.strip()
                    ]
                    self.assertEqual(commands, actual)
                self.assertNotIn("- name: Install quality tools", block)
                self.assertLess(previous, block.index("- name: Configure"))

    def test_changed_quality_workers_preserve_bounded_coverage_gate(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        workers = event_block(ci, "quality_shards")
        gate = event_block(ci, "quality")
        self.assertIn("name: quality-shard (${{ matrix.shard }})", workers)
        self.assertIn("runs-on: ubuntu-26.04", workers)
        self.assertIn("CC: clang-22", workers)
        self.assertIn("CXX: clang++-22", workers)
        self.assertIn(
            "timeout-minutes: ${{ github.event_name == 'pull_request' && 60 || 10 }}",
            workers,
        )
        self.assertIn("max-parallel: 3", workers)
        self.assertIn("fail-fast: false", workers)
        self.assertIn(
            "fromJSON(github.event_name == 'pull_request' && '[0, 1, 2]' || '[0]')",
            workers,
        )
        self.assertIn("--jobs 1", workers)
        self.assertIn("--shard-index ${{ matrix.shard }}", workers)
        self.assertIn("--smoke-source src/base/bytes.cpp", workers)
        for step, command in (
            ("Check engineering discipline", "python3 tools/check_engineering_discipline.py"),
            ("Check formatting", "cmake --build --preset clang-tidy --target check-format"),
        ):
            block = workers.split("- name: " + step, 1)[1].split("- name:", 1)[0]
            self.assertIn("github.event_name != 'pull_request' || matrix.shard == 2", block)
            self.assertIn(command, block)
        analysis = workers.split("- name: Check changed translation units", 1)[1].split(
            "- name:", 1
        )[0]
        self.assertIn("if: github.event_name == 'pull_request'", analysis)
        self.assertIn("needs: quality_shards", gate)
        self.assertIn("if: always()", gate)
        self.assertIn("timeout-minutes: 10", gate)
        script = gate.split("run:", 1)[1].strip()
        self.assertEqual('test "${{ needs.quality_shards.result }}" = success', script)
        self.assertNotIn("continue-on-error", workers + gate)
        if sys.platform != "win32":
            for result in ("success", "failure", "cancelled", "skipped", ""):
                with self.subTest(result=result):
                    completed = subprocess.run(
                        ["bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "-c",
                         script.replace("${{ needs.quality_shards.result }}", "$1"),
                         "quality-gate", result],
                        capture_output=True, text=True, check=False,
                    )
                    self.assertEqual(0 if result == "success" else 1, completed.returncode)

    def test_macos_jobs_select_the_shared_verified_cmake_profile(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        for workflow, job, step, guard_step in (
            (ci, "build-and-test", "Install Ninja on macOS", "Install Ninja on macOS"),
            (ci, "read-performance-contract", "Install benchmark tools on macOS",
             "Install benchmark tools on macOS"),
        ):
            with self.subTest(job=job):
                block = event_block(workflow, job)
                installation = block.split("- name: " + step, 1)[1].split("- name:", 1)[0]
                architecture = block.split("- name: " + guard_step, 1)[1].split("- name:", 1)[0]
                select = "cmake_bin=$(python3 tools/install_ci_cmake.py)"
                self.assertIn(select, installation)
                self.assertIn("uname -m | grep -Fx arm64", architecture)
                if step == guard_step:
                    self.assertLess(installation.index("uname -m | grep -Fx arm64"),
                                    installation.index(select))
                else:
                    self.assertLess(block.index("- name: " + guard_step),
                                    block.index("- name: " + step))
                self.assertIn('export PATH="$cmake_bin:$PATH"', installation)
                self.assertIn("cmake --version", installation)
                self.assertIn("ctest --version", installation)
        cmake = (REPOSITORY_ROOT / "tests" / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("DISCOVERY_TIMEOUT 30", cmake)

    def test_ci_cmake_publication_requires_a_complete_verified_tool_pair(self) -> None:
        installer = tool_module("install_ci_cmake")
        for failure in (None, "opening-504", "opening-504-again", "opening-504-expired",
                        "opening-504-hash", "opening-504-read", "opening-403", "transport",
                        "download", "truncated", "oversized", "hash", "extract",
                        "missing-tool", "cmake-version", "ctest-version"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                root = pathlib.Path(temporary)
                alias_parent = root / "alias-parent"
                alias_parent.mkdir()
                runner = alias_parent / ".." / "runner with spaces"
                runner.mkdir()
                existing = runner / "existing"
                existing.write_bytes(b"untouched")
                path_file = root / "github-path"
                path_file.write_text("existing-path\n", encoding="utf-8")
                buffer = io.BytesIO()
                with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
                    for tool in ("cmake", "ctest"):
                        if failure == "missing-tool" and tool == "ctest":
                            continue
                        member = tarfile.TarInfo(
                            f"cmake-{installer.VERSION}-macos-universal/"
                            f"CMake.app/Contents/bin/{tool}"
                        )
                        member.size = 4
                        member.mode = 0o755
                        archive.addfile(member, io.BytesIO(b"tool"))
                payload = b"invalid archive" if failure == "extract" else buffer.getvalue()
                expected_size = len(payload) + (
                    1 if failure == "truncated" else -1 if failure == "oversized" else 0
                )
                expected_hash = (
                    "0" * 64 if failure in ("hash", "opening-504-hash")
                    else hashlib.sha256(payload).hexdigest()
                )
                response = io.BytesIO(payload)
                if failure == "opening-504-read":
                    response.read = mock.Mock(side_effect=[
                        payload[:len(payload) // 2], OSError("injected stream failure"),
                    ])
                first_504 = failure is not None and failure.startswith("opening-504")
                retry = first_504 and failure != "opening-504-expired"
                error_bodies = []
                recovery_progress = io.StringIO()

                def version(command, **_kwargs):
                    tool = pathlib.Path(command[0]).name
                    value = "0.0.0" if failure == tool + "-version" else installer.VERSION
                    return f"{tool} version {value}\n"

                with (
                    mock.patch.object(installer, "ARCHIVE_SIZE", expected_size),
                    mock.patch.object(installer, "ARCHIVE_SHA256", expected_hash),
                    mock.patch.object(installer.time, "monotonic",
                                      side_effect=[100, 160 if failure == "opening-504-expired" else 112]),
                    mock.patch.object(installer.urllib.request, "urlopen",
                                      return_value=response) as download,
                    mock.patch.object(installer.subprocess, "run",
                                      wraps=installer.subprocess.run) as extract,
                    mock.patch.object(installer.subprocess, "check_output",
                                      side_effect=version) as identify,
                    contextlib.redirect_stderr(recovery_progress),
                ):
                    if failure == "download":
                        download.side_effect = OSError("injected download failure")
                    if failure == "transport":
                        download.side_effect = urllib.error.URLError("injected transport failure")
                    if first_504 or failure == "opening-403":
                        error_bodies.append(io.BytesIO(b"opening error"))
                        first_error = urllib.error.HTTPError(
                            installer.ARCHIVE_URL, 504 if first_504 else 403,
                            "injected opening error", None, error_bodies[-1],
                        )
                        if failure == "opening-504-again":
                            error_bodies.append(io.BytesIO(b"second opening error"))
                            download.side_effect = [
                                first_error,
                                urllib.error.HTTPError(
                                    installer.ARCHIVE_URL, 504, "second opening error", None, error_bodies[1],
                                ),
                            ]
                        else:
                            download.side_effect = [first_error, response]
                    if failure in (None, "opening-504"):
                        binary = installer.install_profile(runner, path_file)
                        self.assertTrue((binary / "cmake").is_file())
                        self.assertTrue((binary / "ctest").is_file())
                        self.assertTrue(binary.is_relative_to(runner.resolve()))
                        self.assertEqual(
                            "existing-path\n" + str(binary) + "\n",
                            path_file.read_text(encoding="utf-8"),
                        )
                        self.assertEqual(2, identify.call_count)
                    else:
                        with self.assertRaises((OSError, RuntimeError,
                                                subprocess.CalledProcessError)):
                            installer.install_profile(runner, path_file)
                        self.assertEqual("existing-path\n",
                                         path_file.read_text(encoding="utf-8"))
                        self.assertEqual([existing], list(runner.iterdir()))
                        if failure in ("download", "transport", "opening-403", "opening-504-again",
                                       "opening-504-expired", "opening-504-hash", "opening-504-read",
                                       "truncated", "oversized", "hash", "extract", "missing-tool"):
                            self.assertEqual(0, identify.call_count)
                        if failure in ("download", "transport", "opening-403", "opening-504-again",
                                       "opening-504-expired", "opening-504-hash", "opening-504-read",
                                       "truncated", "oversized", "hash"):
                            extract.assert_not_called()
                    self.assertEqual(2 if retry else 1, download.call_count)
                    for call in download.call_args_list:
                        self.assertEqual((installer.ARCHIVE_URL,), call.args)
                        self.assertGreater(call.kwargs["timeout"], 0)
                        self.assertLessEqual(call.kwargs["timeout"], 60)
                    self.assertEqual({"timeout": 60}, download.call_args_list[0].kwargs)
                    if retry:
                        self.assertEqual({"timeout": 48}, download.call_args_list[1].kwargs)
                        self.assertEqual(1, recovery_progress.getvalue().count("retrying opening once"))
                        self.assertIn("HTTP504", recovery_progress.getvalue())
                    else:
                        self.assertNotIn("retrying opening once", recovery_progress.getvalue())
                    for error_body in error_bodies:
                        self.assertTrue(error_body.closed)
                    if failure == "opening-504-read":
                        self.assertTrue(response.closed)
                self.assertEqual(b"untouched", existing.read_bytes())

    def test_ci_cmake_rejects_invalid_roots_and_non_macos_before_installing(self) -> None:
        installer = tool_module("install_ci_cmake")
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            path_file = root / "github-path"
            path_file.write_text("existing-path\n", encoding="utf-8")
            for runner, destination in (
                (pathlib.Path("relative-root"), path_file),
                (root / "missing", path_file),
                (path_file, path_file),
                (root, pathlib.Path("relative-path")),
                (root, root / "missing-path"),
                (root, root),
            ):
                with (
                    self.subTest(runner=runner, destination=destination),
                    mock.patch.object(installer.urllib.request, "urlopen") as download,
                    mock.patch.object(installer.tempfile, "mkdtemp") as create,
                    self.assertRaises((OSError, ValueError)),
                ):
                    try:
                        installer.install_profile(runner, destination)
                    finally:
                        create.assert_not_called()
                        download.assert_not_called()
            error = io.StringIO()
            with (
                mock.patch.object(installer.sys, "platform", "win32"),
                mock.patch.object(installer, "install_profile") as install,
                contextlib.redirect_stderr(error),
            ):
                self.assertEqual(1, installer.main())
            install.assert_not_called()
            self.assertIn("requires macOS", error.getvalue())
            self.assertEqual([path_file], list(root.iterdir()))

    def test_macos_ci_pins_arm64_and_separates_architecture_caches(self) -> None:
        ci = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        full = FULL_QUALITY_WORKFLOW.read_text(encoding="utf-8")
        runtime = event_block(ci, "build-and-test")
        native = event_block(ci, "read-performance-contract")
        quality = event_block(ci, "quality_shards")
        full_quality = event_block(full, "full-quality")
        self.assertEqual(
            [
                ("ubuntu-latest", "dev-debug", "false"),
                ("ubuntu-latest", "release", "true"),
                ("macos-15", "dev-debug", "true"),
                ("macos-15", "release", "true"),
            ],
            re.findall(
                r"^\s+- os: (\S+)\n\s+preset: (\S+)\n\s+run_on_pr: (true|false)$",
                runtime, re.MULTILINE,
            ),
        )
        self.assertEqual(
            [("ubuntu-latest", "true"), ("macos-15", "false")],
            re.findall(r"^\s+- os: (\S+)\n\s+run_on_pr: (true|false)$",
                       native, re.MULTILINE),
        )
        self.assertNotIn("macos-latest", ci + full)
        for block, minutes in ((runtime, 30), (native, 20), (full_quality, 45)):
            self.assertIn(f"timeout-minutes: {minutes}", block)
        for block in (runtime, native):
            self.assertIn(
                "runs-on: ${{ (github.event_name == 'push' || matrix.run_on_pr) && matrix.os || 'ubuntu-latest' }}",
                block,
            )
            self.assertIn("github.event_name == 'push' || matrix.run_on_pr", block)
        # Keep PR macOS arm64 runner allocation bounded to active PR macOS jobs only (<= 2).
        pr_macos_jobs = [
            entry
            for entry in re.findall(
                r"^\s+- os: (macos-\S+)\n(?:\s+preset: \S+\n)?\s+run_on_pr: (true|false)$",
                runtime + "\n" + native, re.MULTILINE,
            )
            if entry[1] == "true"
        ]
        self.assertLessEqual(len(pr_macos_jobs), 2)
        for block in (quality, full_quality):
            self.assertIn("runs-on: ubuntu-26.04", block)
            self.assertIn("CC: clang-22", block)
            self.assertIn("CXX: clang++-22", block)
            self.assertIn("CXXFLAGS: -stdlib=libc++", block)
            self.assertIn("clang-tidy-22", block)
            self.assertIn("clang-format==23.1.2", block)
            self.assertIn("cmake --build --preset clang-tidy", block)
        self.assertIn(
            'ctest --preset "${{ matrix.preset }}" --parallel ${{ runner.os == \'Linux\' && 4 || 3 }}',
            runtime,
        )
        self.assertIn("-DMODERN_SQLITE_CTEST_UNIT_SHARDS=8", runtime)
        self.assertIn("python3 tools/verify.py build-native", native)
        self.assertNotIn("continue-on-error", ci + full)

        guards = []
        for block, step in (
            (runtime, "Install Ninja on macOS"),
            (native, "Install benchmark tools on macOS"),
        ):
            installation = block.split("- name: " + step, 1)[1].split("- name:", 1)[0]
            self.assertRegex(installation, r"(?m)^\s+shell: bash$")
            checks = re.findall(r"^\s*(uname -m[^\n]+)$", installation, re.MULTILINE)
            self.assertEqual(["uname -m | grep -Fx arm64"], checks)
            guards.extend(checks)
        self.assertEqual(1, len(set(guards)))
        for block in (runtime, event_block(ci, "sanitizer"), native):
            keys = re.findall(r"^\s+(?:key|restore-keys): (.+)$", block, re.MULTILINE)
            self.assertGreaterEqual(len(keys), 2)
            for key in keys:
                self.assertTrue(
                    key.startswith("ccache-${{ runner.os }}-${{ runner.arch }}-")
                    or key.startswith("pinned-sqlite-${{ runner.os }}-${{ runner.arch }}-"),
                    key,
                )

        if sys.platform != "win32":
            script = (
                'machine=$1; status=$2\n'
                'uname() { printf "%s\\n" "$machine"; return "$status"; }\n'
                + guards[0]
            )
            for machine, status, expected in (
                ("arm64", 0, 0), ("x86_64", 0, 1),
                ("arm64-extra", 0, 1), ("arm64", 1, 1),
            ):
                with self.subTest(machine=machine, status=status):
                    result = subprocess.run(
                        ["bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "-c", script,
                         "profile-check", machine, str(status)],
                        capture_output=True, text=True, check=False,
                    )
                    self.assertEqual(expected, result.returncode, result.stdout + result.stderr)

    def test_native_import_profile_changes_only_the_declared_python_owner(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests" / "CMakeLists.txt").read_text(encoding="utf-8")
        start = cmake.index("add_test(\n  NAME cli.read_trace\n")
        end = cmake.index("set(_modern_sqlite_oracle_inputs", start)
        registration = cmake[start:end]
        python = pathlib.Path(sys.executable).as_posix()
        repository = REPOSITORY_ROOT.as_posix()
        helper = (REPOSITORY_ROOT / "cmake" / "Verification.cmake").as_posix()

        variants = (True, False)
        futures = configured_test_cases(
            [
                "cmake_minimum_required(VERSION 3.25)\n"
                "project(ImportOwnerPolicy NONE)\nenable_testing()\n"
                f"set(WIN32 {'TRUE' if native else 'FALSE'})\n"
                f"set(Python3_EXECUTABLE [==[{python}]==])\n"
                f"set(PROJECT_SOURCE_DIR [==[{repository}]==])\n"
                "add_executable(modern_sqlite_read_trace IMPORTED)\n"
                "set_target_properties(modern_sqlite_read_trace PROPERTIES "
                'IMPORTED_LOCATION "${Python3_EXECUTABLE}")\n'
                + registration
                + f"include([==[{helper}]==])\n"
                "modern_sqlite_label_shared_verification_tests()\n"
                for native in variants
            ]
        )
        for native, future in zip(variants, futures, strict=True):
            with self.subTest(native=native):
                tests = future.result()
                self.assertEqual(2, len(tests))
                by_name = {test["name"]: test for test in tests}
                self.assertEqual(
                    {"cli.read_trace", "differential.read_compatibility_tool"},
                    set(by_name),
                )
                owner = by_name["differential.read_compatibility_tool"]
                self.assertEqual(
                    [python, *(["-X", "importtime"] if native else []),
                     "-m", "unittest", "-v",
                     "tests/differential/read_compatibility_tool_test.py"],
                    owner["command"],
                )
                properties = {item["name"]: item["value"] for item in owner["properties"]}
                self.assertEqual(["configuration-independent", "differential"],
                                 properties["LABELS"])
                self.assertEqual(30 if native else 10, properties["TIMEOUT"])
                self.assertEqual(2, properties["PROCESSORS"])
                if native:
                    self.assertEqual(
                        {
                            "timeout": 10,
                            "regex": [
                                r'read-compatibility-progress \{"test":null,"phase":"module-ready",'
                            ],
                        },
                        properties["TIMEOUT_AFTER_MATCH"],
                    )
                else:
                    self.assertNotIn("TIMEOUT_AFTER_MATCH", properties)
                self.assertEqual(REPOSITORY_ROOT, pathlib.Path(properties["WORKING_DIRECTORY"]))
                control = by_name["cli.read_trace"]
                self.assertEqual(
                    [python, repository + "/tests/cli/read_trace_cli_test.py",
                     "--binary", python, "--fixture",
                     repository + "/tests/fixtures/session/sqlite-3.54.0-session-v1.db"],
                    control["command"],
                )
                control_properties = {
                    item["name"]: item["value"] for item in control["properties"]
                }
                self.assertEqual(["cli"], control_properties["LABELS"])
                self.assertEqual(10, control_properties["TIMEOUT"])
                self.assertNotIn("TIMEOUT_AFTER_MATCH", control_properties)

    def test_native_temporary_storage_is_job_owned_before_checkout(self) -> None:
        windows = event_block(STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "windows-native")
        name = "- name: Own native temporary storage"
        self.assertIn(name, windows)
        setup = windows.split(name, 1)[1].split("- name:", 1)[0].split("- uses:", 1)[0]
        for required in ("RUNNER_TEMP", "IsPathFullyQualified", "New-Item",
                         "[guid]::NewGuid()", "GITHUB_ENV", "-Encoding utf8",
                         "MODERN_SQLITE_ORIGINAL_TEMP=$env:TEMP",
                         "MODERN_SQLITE_NATIVE_TEMP=", '"TEMP=', '"TMP=', "throw"):
            with self.subTest(required=required):
                self.assertIn(required, setup)
        self.assertLess(windows.index(name), windows.index("- uses: actions/checkout"))
        for excluded in ("-Force", "Remove-Item", "D:\\", "SetEnvironmentVariable"):
            self.assertNotIn(excluded, setup)
        self.assertIn('--system-root "$env:MODERN_SQLITE_ORIGINAL_TEMP"', windows)
        self.assertIn('--runner-root "$env:RUNNER_TEMP"', windows)

    def test_native_storage_probe_preserves_complete_paired_work_and_owned_cleanup(self) -> None:
        probe = tool_module("native_temporary_storage_probe")
        with tempfile.TemporaryDirectory() as temporary:
            roots = {role: pathlib.Path(temporary) / role for role in ("system", "runner")}
            for root in roots.values():
                root.mkdir()
                (root / "existing").write_bytes(b"untouched")
            output = io.StringIO()
            with mock.patch.object(probe.os, "fsync") as sync:
                probe.run_probe(roots["system"], roots["runner"], output)
            self.assertEqual(300, sync.call_count)
            prefix = "native-storage-probe "
            records = [json.loads(line.removeprefix(prefix)) for line in output.getvalue().splitlines()]
            operations = [record for record in records if record["phase"] == "sync"]
            expected = []
            for index in range(50):
                roles = ("system", "runner") if index % 2 == 0 else ("runner", "system")
                for role in roles:
                    for operation, size in (("journal-header", 512), ("journal-payload", 4096),
                                            ("database-page", 4096)):
                        expected.append((role, index, operation, size))
            self.assertEqual(expected, [
                (record["role"], record["round"], record["operation"], record["bytes"])
                for record in operations
            ])
            for record in operations:
                for key in ("write_ns", "sync_ns", "cpu_ns"):
                    self.assertGreaterEqual(record[key], 0)
            completed = [record for record in records if record["phase"] == "root-complete"]
            self.assertEqual(["system", "runner"], [record["role"] for record in completed])
            for record in completed:
                self.assertEqual((150, 150, 435200),
                                 (record["writes"], record["syncs"], record["verified_bytes"]))
            self.assertEqual({"phase": "complete", "roots": 2, "writes": 300, "syncs": 300}, records[-1])
            for record in records:
                if record["phase"] == "root":
                    child = pathlib.Path(record["owned_child"])
                    self.assertEqual(roots[record["role"]].resolve(), child.parent)
                    self.assertFalse(child.exists())
            for root in roots.values():
                self.assertEqual(["existing"], sorted(path.name for path in root.iterdir()))
                self.assertEqual(b"untouched", (root / "existing").read_bytes())

    def test_native_storage_probe_rejects_both_invalid_roots_before_creating_children(self) -> None:
        probe = tool_module("native_temporary_storage_probe")
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            existing = root / "existing"
            existing.write_bytes(b"untouched")
            for system, runner in ((root / "missing", root), (root, root / "missing"),
                                   (existing, root), (root, existing)):
                with self.subTest(system=system, runner=runner):
                    output = io.StringIO()
                    with self.assertRaises((OSError, ValueError)):
                        probe.run_probe(system, runner, output)
                    self.assertEqual("", output.getvalue())
                    self.assertEqual(["existing"], [path.name for path in root.iterdir()])

    def test_native_storage_probe_rejects_short_writes_before_sync_and_wrong_bytes(self) -> None:
        probe = tool_module("native_temporary_storage_probe")
        file = mock.Mock()
        file.write.return_value = 2
        with mock.patch.object(probe.os, "fsync") as sync:
            with self.assertRaisesRegex(OSError, "short write"):
                probe.write_and_sync(file, b"full", io.StringIO(), "system", 0, "database-page")
            sync.assert_not_called()
        with self.assertRaisesRegex(OSError, "byte verification"):
            probe.verify_bytes(io.BytesIO(b"wrong"), b"right")

    def test_native_storage_probe_errors_preserve_existing_files_and_remove_owned_children(self) -> None:
        probe = tool_module("native_temporary_storage_probe")
        for failure in ("sync", "clock", "bytes", "output", "short-output", "backwards-clock"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                root = pathlib.Path(temporary)
                (root / "existing").write_bytes(b"untouched")
                output = io.StringIO()
                with contextlib.ExitStack() as patches:
                    patches.enter_context(mock.patch.object(probe.os, "fsync"))
                    if failure == "sync":
                        patches.enter_context(mock.patch.object(
                            probe.os, "fsync", side_effect=OSError("injected sync failure")))
                    elif failure == "clock":
                        patches.enter_context(mock.patch.object(
                            probe.time, "process_time_ns", side_effect=OSError("injected clock failure")))
                    elif failure == "bytes":
                        patches.enter_context(mock.patch.object(
                            probe, "verify_bytes", side_effect=OSError("injected byte failure")))
                    elif failure == "output":
                        patches.enter_context(mock.patch.object(
                            output, "write", side_effect=OSError("injected output failure")))
                    elif failure == "short-output":
                        patches.enter_context(mock.patch.object(output, "write", return_value=0))
                    else:
                        patches.enter_context(mock.patch.object(
                            probe.time, "perf_counter_ns", side_effect=(10, 9, 20)))
                    with self.assertRaises(OSError):
                        probe.run_probe(root, root, output)
                self.assertNotIn('"phase": "complete"', output.getvalue())
                self.assertEqual(["existing"], [path.name for path in root.iterdir()])
                self.assertEqual(b"untouched", (root / "existing").read_bytes())

    def test_native_storage_probe_cli_reports_errors_instead_of_returning_success(self) -> None:
        probe = tool_module("native_temporary_storage_probe")
        with tempfile.TemporaryDirectory() as temporary:
            arguments = ["probe", "--system-root", temporary, "--runner-root", temporary]
            errors = io.StringIO()
            with mock.patch.object(probe.sys, "argv", arguments), \
                    mock.patch.object(probe.os, "fsync", side_effect=OSError("sync failed")), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(errors):
                self.assertEqual(1, probe.main())
            self.assertIn("native storage control failed: sync failed", errors.getvalue())
            self.assertEqual([], list(pathlib.Path(temporary).iterdir()))

    def test_native_storage_controls_precede_the_unchanged_complete_selection(self) -> None:
        windows = event_block(STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "windows-native")
        name = "- name: Measure native temporary storage controls"
        self.assertIn(name, windows)
        control = windows.split(name, 1)[1].split("- name:", 1)[0]
        for required in ("native_temporary_storage_probe.py",
                         '--system-root "$env:MODERN_SQLITE_ORIGINAL_TEMP"',
                         '--runner-root "$env:RUNNER_TEMP"'):
            with self.subTest(required=required):
                self.assertIn(required, control)
        self.assertLess(windows.index(name), windows.index(
            "- name: Run the complete declared native correctness tier"
        ))
        self.assertNotRegex(windows, r"\$env:(?:TEMP|TMP)\s*=")
        for excluded in ("continue-on-error", "--repeat", "--retry"):
            self.assertNotIn(excluded, windows)

    def test_native_model_progress_preserves_the_original_complete_owner(self) -> None:
        windows = event_block(STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "windows-native")
        name = "- name: Publish native write-owner progress"
        self.assertIn(name, windows)
        publication = windows.split(name, 1)[1].split("- name:", 1)[0]
        for required in ("if: always()", "LastTest.log", "Select-String", "^write-(model|session)-",
                         "write-model-", "write-session-", "read-compatibility-progress \\{",
                         "TEMP=", "TMP=", "RUNNER_TEMP=",
                         "ORIGINAL_TEMP=", "NATIVE_TEMP="):
            with self.subTest(required=required):
                self.assertIn(required, publication)
        self.assertEqual(
            ["ctest --preset windows-debug --verbose 2>&1 | ForEach-Object {"],
            re.findall(r"^\s+(ctest --preset windows-debug[^\n]*)$", windows, re.MULTILINE),
        )
        self.assertLess(
            windows.index("- name: Run the complete declared native correctness tier"),
            windows.index(name),
        )
        for excluded in ("continue-on-error", "--repeat", "--retry", "run_fast_tests.py"):
            self.assertNotIn(excluded, windows)
        self.assertNotRegex(windows, r"\$env:(?:TEMP|TMP)\s*=")
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        model = re.search(
            r"gtest_discover_tests\(\s+modern_sqlite_write_session_model_test\b(.*?)\n\)",
            cmake, re.DOTALL,
        )
        self.assertIsNotNone(model)
        for required in ("DISCOVERY_MODE PRE_TEST", "LABELS model", "TIMEOUT 20"):
            self.assertIn(required, model.group(1))

    if sys.platform == "win32":
        def test_native_publication_copies_and_requires_python_progress(self) -> None:
            windows = event_block(STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "windows-native")
            publication = windows.split(
                "- name: Publish native write-owner progress", 1
            )[1].split("- name:", 1)[0]
            body = textwrap.dedent(publication.split("run: |", 1)[1]).replace(
                "${{ steps.native_correctness.outcome }}", "success"
            )
            python_progress = (
                'read-compatibility-progress {"phase":"extension-exec-return",'
                '"operation_wall_ns":7,"begin_report_wall_ns":11}'
            )
            inline_progress = (
                "test_example (ReadCompatibilityValidationTest.test_example) ... "
                'read-compatibility-progress {"phase":"fixture-start"}'
            )
            import_progress = "import time: 12 | 12 | _hashlib"
            with tempfile.TemporaryDirectory() as temporary:
                root = pathlib.Path(temporary)
                log = root / "build/windows-msvc-debug/Testing/Temporary/LastTest.log"
                log.parent.mkdir(parents=True)
                write_progress = "write-model-control\nwrite-session-control\n"
                (root / "complete.log").write_text(
                    write_progress + python_progress + "\n" + inline_progress + "\n" + import_progress
                    + "\nunrelated output\n", encoding="utf-8"
                )
                (root / "inline-only.log").write_text(
                    write_progress + inline_progress + "\n", encoding="utf-8"
                )
                (root / "missing.log").write_text(write_progress, encoding="utf-8")
                script = (
                    "$ErrorActionPreference = 'Stop'\n$publication = {\n"
                    + body + "\n}\n"
                    "$results = foreach ($case in @('complete', 'inline-only', 'missing')) {\n"
                    "  Copy-Item -LiteralPath ($case + '.log') "
                    "-Destination 'build\\windows-msvc-debug\\Testing\\Temporary\\LastTest.log'\n"
                    "  try {\n"
                    "    $lines = @(& $publication)\n"
                    "    [pscustomobject]@{ case = $case; lines = $lines; error = $null }\n"
                    "  } catch {\n"
                    "    [pscustomobject]@{ case = $case; lines = @(); error = $_.Exception.Message }\n"
                    "  }\n"
                    "}\n$results | ConvertTo-Json -Depth 4 -Compress\n"
                )
                (root / "publish.ps1").write_text(script, encoding="utf-8")
                result = subprocess.run(
                    ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", "publish.ps1"],
                    cwd=root, text=True, capture_output=True, check=False,
                )
                self.assertEqual(0, result.returncode, result.stdout + result.stderr)
                complete, inline_only, missing = json.loads(result.stdout)
                self.assertIsNone(complete["error"])
                self.assertIn(python_progress, complete["lines"])
                self.assertIn(inline_progress, complete["lines"])
                self.assertIn(import_progress, complete["lines"])
                self.assertIn("write-model-control", complete["lines"])
                self.assertIn("write-session-control", complete["lines"])
                self.assertNotIn("unrelated output", complete["lines"])
                self.assertIsNone(inline_only["error"])
                self.assertIn(inline_progress, inline_only["lines"])
                self.assertIsNotNone(missing["error"])
                self.assertIn("read-compatibility-progress", missing["error"])

    def test_native_windows_executes_the_declared_correctness_selection(self) -> None:
        workflow = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        windows = event_block(workflow, "windows-native")
        for required in (
            "runs-on: windows-2025-vs2026",
            "Native Windows (MSVC)",
            "vswhere.exe",
            "vcvars64.bat",
            "nmake /nologo /f",
            "JIM_TCLSH=",
            "host-tools",
            "file normalize",
            "cb547ab3e931c7766e24834af5ef6c4578863e3d",
            "4cee66a6b5eecaf9a016fd62bdc64be75a1f5ab1c34c5881a539fdca639fada6",
            "cmake --preset windows-debug",
            "cmake --build --preset windows-debug",
            "(Get-Command ctest.exe).Source",
            "ctest --version",
            "ctest --preset windows-debug",
            "Build native owning contracts",
            "Run native owning contracts",
            "modern_sqlite_windows_vfs_tests",
            "modern_sqlite_windows_vfs_oom_test",
            "clang-tidy.exe",
            "src/platform/windows_vfs.cpp.obj",
        ):
            with self.subTest(required=required):
                self.assertIn(required, windows)
        self.assertNotIn("msys2/", windows)
        self.assertNotIn("mingw", windows.lower())
        steps = (
            "- name: Build native owning contracts",
            "- name: Run native owning contracts",
            "- name: Build native Windows",
            "- name: Run the complete declared native correctness tier",
        )
        for before, after in zip(steps, steps[1:]):
            self.assertLess(windows.index(before), windows.index(after))
        presets = json.loads((REPOSITORY_ROOT / "CMakePresets.json").read_text())
        configure = next(
            preset for preset in presets["configurePresets"]
            if preset["name"] == "windows-debug"
        )
        self.assertEqual("cl", configure["cacheVariables"]["CMAKE_C_COMPILER"])
        self.assertEqual("cl", configure["cacheVariables"]["CMAKE_CXX_COMPILER"])
        self.assertEqual("${sourceDir}/build/windows-msvc-debug", configure["binaryDir"])
        self.assertEqual({"value": "x64", "strategy": "external"}, configure["architecture"])
        native_tests = next(
            preset for preset in presets["testPresets"]
            if preset["name"] == "windows-debug"
        )
        selection = native_tests["filter"]["include"]["label"]
        for label in (
            "unit", "platform", "model", "compatibility", "differential",
            "cli", "project", "fuzz",
        ):
            with self.subTest(label=label):
                self.assertRegex(label, selection)

    def test_platform_regression_is_an_explicit_dispatch_without_changed_limits(self) -> None:
        workflow = FULL_QUALITY_WORKFLOW.read_text(encoding="utf-8")
        dispatch = event_block(workflow, "workflow_dispatch")
        self.assertIn("platform_regression:", dispatch)
        self.assertIn("default: false", dispatch)
        for job in ("platform-regression", "platform-fuzz"):
            block = event_block(workflow, job)
            self.assertIn("github.event_name == 'workflow_dispatch'", block)
            self.assertIn("inputs.platform_regression", block)
        regression = event_block(workflow, "platform-regression")
        self.assertIn("cmake --preset dev-debug", regression)
        self.assertIn("cmake --preset instrumentation", regression)
        self.assertIn("tools/verify.py run-shared", regression)
        fuzz = event_block(workflow, "platform-fuzz")
        for required in ("runs-on: ubuntu-26.04", "CC: clang-22", "CXX: clang++-22",
                         "#include <expected>", "-std=c++23 -pedantic-errors"):
            self.assertIn(required, fuzz)
        for required in ("family: [read, write]", "fail-fast: false", "timeout-minutes: 25",
                         "-runs=20000", "-seed=102", "-timeout=10", "-max_len=65536",
                         "-max_len=4096", "modern_sqlite_${{ matrix.family }}_sql_fuzz",
                         "modern_sqlite_${{ matrix.family }}_database_fuzz"):
            self.assertIn(required, fuzz)

    def test_standard_ci_is_not_triggered_by_labels(self) -> None:
        workflow = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")

        self.assertNotRegex(workflow, re.compile(r"^      - labeled$", re.MULTILINE))
        self.assertNotRegex(
            workflow, re.compile(r"^  full-quality:$", re.MULTILINE)
        )

    def test_sanitizer_preserves_limits_and_isolation_with_bounded_jobs(self) -> None:
        workflow = event_block(
            STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"), "sanitizer"
        )
        self.assertIn("timeout-minutes: 40", workflow)
        self.assertIn("cmake --preset asan-ubsan", workflow)
        self.assertIn("-DCMAKE_CXX_COMPILER_LAUNCHER=ccache", workflow)
        self.assertIn("-DMODERN_SQLITE_CTEST_UNIT_SHARDS=8", workflow)
        self.assertIn("cmake --build --preset asan-ubsan --parallel 4", workflow)
        self.assertEqual(
            ["ctest --preset asan-ubsan --parallel 4"],
            re.findall(r"^\s+run:\s+(ctest[^\n]+)$", workflow, re.MULTILINE),
        )
        for excluded in ("run_fast_tests.py", "ASAN_OPTIONS", "UBSAN_OPTIONS"):
            self.assertNotIn(excluded, workflow)

    def test_unit_sharding_option_partitions_unit_tests_without_dropping_coverage(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        start = cmake.index("set(\n  MODERN_SQLITE_CTEST_UNIT_SHARDS")
        end = cmake.index("add_executable(\n  modern_sqlite_record_codec_allocation_test", start)
        snippet = cmake[start:end]
        project = (
            "cmake_minimum_required(VERSION 3.25)\n"
            "project(UnitShardPolicy NONE)\nenable_testing()\n"
            "set(MODERN_SQLITE_ENABLE_ASAN ON)\n"
            "set(MODERN_SQLITE_CTEST_UNIT_SHARDS 8)\n"
            "add_executable(modern_sqlite_unit_tests IMPORTED)\n"
            f"set_target_properties(modern_sqlite_unit_tests PROPERTIES IMPORTED_LOCATION [==[{sys.executable}]==])\n"
            + snippet
        )
        tests = configured_test_cases([project])[0].result()
        self.assertEqual(8, len(tests))
        expected_names = [f"unit.modern_sqlite_unit_tests.shard_{i}" for i in range(8)]
        self.assertEqual(expected_names, [test["name"] for test in tests])
        for index, test in enumerate(tests):
            props = {item["name"]: item["value"] for item in test["properties"]}
            self.assertEqual(["unit"], props["LABELS"])
            self.assertEqual(180, props["TIMEOUT"])
            self.assertIn("GTEST_TOTAL_SHARDS=8", props["ENVIRONMENT"])
            self.assertIn(f"GTEST_SHARD_INDEX={index}", props["ENVIRONMENT"])

    def test_lowering_oom_retains_one_complete_two_cpu_watchdog_owner(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        registration = re.search(
            r"add_test\(\s+NAME lowering\.plan_lowering_oom\s+"
            r"COMMAND\s+modern_sqlite_plan_lowering_oom_test\s*\)",
            cmake,
        )
        self.assertIsNotNone(registration)
        properties = re.search(
            r"set_tests_properties\(\s+lowering\.plan_lowering_oom\s+"
            r"lowering\.plan_lowering_oom_thread_domains\s+PROPERTIES(.*?)\n\)",
            cmake, re.DOTALL,
        )
        self.assertIsNotNone(properties)
        for required in ("LABELS unit", "TIMEOUT ${_modern_sqlite_unit_timeout}", "PROCESSORS 2"):
            self.assertIn(required, properties.group(1))
        self.assertRegex(
            cmake,
            r"NAME lowering\.plan_lowering_oom_thread_domains\s+"
            r"COMMAND modern_sqlite_plan_lowering_oom_test --verify-thread-domains",
        )
        source = (
            REPOSITORY_ROOT / "tests/unit/lowering/plan_lowering_oom_test.cpp"
        ).read_text(encoding="utf-8")
        self.assertIn("std::array<std::thread, 2> workers", source)
        self.assertIn("static_assert(case_count == 186U)", source)
        self.assertIn("failure < allocation_count", source)
        self.assertIn("item.prefixes != item.allocations", source)
        self.assertIn("item.recoveries != 1U", source)
        self.assertNotIn("--allocation-partition", source)
        for relative in (
            "tests/unit/lowering/plan_lowering_oom_test.cpp",
            "tests/unit/optimizer/physical_plan_oom_test.cpp",
        ):
            self.assertIn(
                '#include "tests/support/compiler_allocation_fault.hpp"',
                (REPOSITORY_ROOT / relative).read_text(encoding="utf-8"),
            )

    def test_sanitizer_discovery_partitions_preserve_lowering_and_parallel_units(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        family = "_modern_sqlite_sanitizer_serial_unit_filter"
        complement = "_modern_sqlite_unit_discovery_filter"
        serial_properties = "_modern_sqlite_sanitizer_serial_properties"
        self.assertRegex(
            cmake,
            rf'set\({family}\s+"ReadLowering\*\.\*"\)',
        )
        self.assertRegex(
            cmake,
            rf'set\({complement}\s+TEST_FILTER\s+"-\$\{{{family}\}}"\)',
        )
        discoveries = re.findall(
            r"gtest_discover_tests\(\s+modern_sqlite_unit_tests\b(.*?)\n\s*\)",
            cmake, re.DOTALL,
        )
        self.assertEqual(2, len(discoveries))
        protected = [body for body in discoveries if f'TEST_FILTER "${{{family}}}"' in body]
        parallel = [body for body in discoveries if f"${{{complement}}}" in body]
        self.assertEqual(1, len(protected))
        self.assertEqual(1, len(parallel))
        self.assertIn(f"${{{serial_properties}}}", protected[0])
        self.assertNotIn(serial_properties, parallel[0])
        for body in discoveries:
            self.assertIn("DISCOVERY_MODE PRE_TEST", body)
            self.assertIn("LABELS unit", body)
            self.assertIn("TIMEOUT ${_modern_sqlite_unit_timeout}", body)
            self.assertNotIn("TEST_PREFIX", body)
            self.assertNotIn("TEST_SUFFIX", body)

    def test_sanitizer_lowering_and_oom_retain_uncontended_watchdog_domains(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        properties = "_modern_sqlite_sanitizer_serial_properties"
        self.assertIsNotNone(
            re.search(
                rf"if\(MODERN_SQLITE_ENABLE_ASAN\)\s+"
                rf"set\({properties}\s+RUN_SERIAL\s+TRUE\)", cmake,
            ),
            "ASan must retain the shared uncontended resource-property list",
        )
        unit_discovery = re.search(
            r"gtest_discover_tests\(\s+modern_sqlite_unit_tests\b(.*?)\n\s*\)",
            cmake, re.DOTALL,
        )
        self.assertIsNotNone(unit_discovery)
        self.assertIn(
            'TEST_FILTER "${_modern_sqlite_sanitizer_serial_unit_filter}"',
            unit_discovery.group(1),
        )
        self.assertIn(f"${{{properties}}}", unit_discovery.group(1))
        oom_cases = re.search(
            r"foreach\(partition RANGE 0 3\)(.*?)\nendforeach\(\)",
            cmake, re.DOTALL,
        )
        self.assertIsNotNone(oom_cases)
        self.assertIn("TIMEOUT 10 RESOURCE_LOCK session_read_oom_databases", oom_cases.group(1))
        self.assertIn(f"${{{properties}}}", oom_cases.group(1))

    def test_sanitizer_native_differentials_retain_uncontended_deadlines(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        options = "_modern_sqlite_read_compatibility_parallel_options"
        resources = "_modern_sqlite_read_compatibility_parallel_properties"
        self.assertRegex(
            cmake,
            rf"set\({options}\)\s+set\({resources}\)",
        )
        registrations = re.findall(
            r"add_test\(\s+NAME (differential\.\w+_compatibility)\s+"
            r"COMMAND(.*?)\n\)", cmake, re.DOTALL,
        )
        self.assertEqual(7, len(registrations))
        for name, command in registrations:
            with self.subTest(name=name):
                self.assertIn("tests/differential/read_compatibility_test.py", command)
                self.assertIn(f"${{{options}}}", command)
                properties = re.search(
                    rf"set_tests_properties\(\s+{re.escape(name)}\s+"
                    r"PROPERTIES(.*?)\n\)", cmake, re.DOTALL,
                )
                self.assertIsNotNone(properties)
                self.assertIn(
                    "TIMEOUT ${_modern_sqlite_read_compatibility_timeout}",
                    properties.group(1),
                )
                self.assertIn(
                    "${_modern_sqlite_sanitizer_serial_properties}", properties.group(1)
                )
                self.assertIn(f"${{{resources}}}", properties.group(1))
        tool_control = re.search(
            r"set_tests_properties\(\s+differential\.read_compatibility_tool\s+"
            r"PROPERTIES(.*?)\n\)", cmake, re.DOTALL,
        )
        self.assertIsNotNone(tool_control)
        self.assertNotIn("_modern_sqlite_sanitizer_serial_properties", tool_control.group(1))
        self.assertNotRegex(tool_control.group(1), r"\bRUN_SERIAL\b")
        self.assertIn("PROCESSORS 2", tool_control.group(1))
        self.assertIn("TIMEOUT 10", tool_control.group(1))

        start = cmake.index(f"set({options})")
        end = cmake.index("get_property(_modern_sqlite_test_targets", start)
        registration = cmake[start:end]
        variants = [
            (apple, build_type, asan)
            for apple in (False, True)
            for build_type in ("Debug", "Release")
            for asan in (False, True)
        ]
        projects = []
        for apple, build_type, asan in variants:
            serial = "RUN_SERIAL TRUE" if asan else ""
            projects.append(
                "cmake_minimum_required(VERSION 3.25)\n"
                "project(CorpusSchedulingPolicy NONE)\nenable_testing()\n"
                f"set(APPLE {'TRUE' if apple else 'FALSE'})\n"
                f"set(CMAKE_BUILD_TYPE {build_type})\n"
                f"set(MODERN_SQLITE_ENABLE_ASAN {'TRUE' if asan else 'FALSE'})\n"
                f"set(_modern_sqlite_sanitizer_serial_properties {serial})\n"
                f"set(Python3_EXECUTABLE [==[{sys.executable}]==])\n"
                f"set(PROJECT_SOURCE_DIR [==[{REPOSITORY_ROOT}]==])\n"
                "add_executable(modern_sqlite_read_trace IMPORTED)\n"
                "set_target_properties(modern_sqlite_read_trace PROPERTIES "
                'IMPORTED_LOCATION "${Python3_EXECUTABLE}")\n'
                + registration
            )
        futures = configured_test_cases(projects)
        for (apple, build_type, asan), future in zip(variants, futures, strict=True):
            with self.subTest(apple=apple, build_type=build_type, asan=asan):
                tests = future.result()
                self.assertEqual({name for name, _ in registrations}, {test["name"] for test in tests})
                parallel = asan or (apple and build_type == "Debug")
                for test in tests:
                    command = test["command"]
                    properties = {row["name"]: row["value"] for row in test["properties"]}
                    self.assertEqual(120 if asan else 60, properties["TIMEOUT"])
                    self.assertEqual(2 if parallel else 1, properties.get("PROCESSORS", 1))
                    self.assertEqual(asan, properties.get("RUN_SERIAL", False))
                    self.assertEqual(int(parallel), command.count("--jobs"))
                    if parallel:
                        self.assertEqual("2", command[command.index("--jobs") + 1])
                    self.assertEqual(pathlib.Path(sys.executable), pathlib.Path(command[0]))
                    self.assertEqual(
                        REPOSITORY_ROOT / "tests/differential/read_compatibility_test.py",
                        pathlib.Path(command[1]),
                    )
                    corpus = test["name"].removeprefix("differential.").removesuffix(
                        "_compatibility"
                    ).replace("_", "-")
                    for option, expected in (
                        ("--tool", REPOSITORY_ROOT / "tools/read_compatibility.py"),
                        ("--runner", pathlib.Path(sys.executable)),
                        ("--repository-root", REPOSITORY_ROOT),
                        ("--corpus", REPOSITORY_ROOT / f"tests/compatibility/{corpus}-corpus-v1.json"),
                        ("--oracle", REPOSITORY_ROOT / f"tests/compatibility/{corpus}-oracle-v1.json"),
                    ):
                        self.assertEqual(expected, pathlib.Path(command[command.index(option) + 1]))

    def test_read_session_preparation_sweeps_retain_every_partition_and_deadline(self) -> None:
        source = (
            REPOSITORY_ROOT / "tests/unit/session/read_session_oom_test.cpp"
        ).read_text(encoding="utf-8")
        cases = re.search(r"kPrepareConsumers\{(.*?)\n\};", source, re.DOTALL)
        self.assertIsNotNone(cases)
        names = re.findall(r'\.name\s*=\s*"([^"]+)"', cases.group(1))
        self.assertEqual(10, len(names))
        self.assertEqual(len(names), len(set(names)))
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        registrations = re.search(
            r"foreach\(prepare_case IN ITEMS(.*?)\)(.*?)\nendforeach\(\)",
            cmake, re.DOTALL,
        )
        self.assertIsNotNone(registrations)
        self.assertEqual(sorted(names), sorted(registrations.group(1).split()))
        body = registrations.group(2)
        for required in (
            "foreach(partition RANGE 0 3)",
            "session.read_session_oom.prepare_${prepare_case}.${partition}",
            '--prepare-consumer "${prepare_case}"',
            '--allocation-partition "${partition}"',
            "LABELS unit TIMEOUT 10 RESOURCE_LOCK session_read_oom_databases",
            "${_modern_sqlite_sanitizer_serial_properties}",
        ):
            with self.subTest(required=required):
                self.assertIn(required, body)
        self.assertIn("NAME session.read_session_oom.invalid_prepare_selector", cmake)

    def test_full_quality_has_isolated_triggers_and_job(self) -> None:
        workflow = FULL_QUALITY_WORKFLOW.read_text(encoding="utf-8")

        for trigger in (
            "  workflow_dispatch:",
            "  pull_request:",
            "  push:",
            "      - labeled",
            "      - synchronize",
            "      - reopened",
            "      - main",
        ):
            with self.subTest(trigger=trigger):
                self.assertIn(trigger, workflow)

        self.assertRegex(workflow, re.compile(r"^  full-quality:$", re.MULTILINE))
        self.assertIn("github.event.label.name == 'full-quality'", workflow)
        self.assertIn(
            "contains(github.event.pull_request.labels.*.name, 'full-quality')",
            workflow,
        )
        self.assertIn("group: full-quality-", workflow)

    def test_automatic_workflows_ignore_markdown_only_changes(self) -> None:
        for workflow_path in (STANDARD_CI_WORKFLOW, FULL_QUALITY_WORKFLOW):
            workflow = workflow_path.read_text(encoding="utf-8")
            for event in ("pull_request", "push"):
                with self.subTest(workflow=workflow_path.name, event=event):
                    block = event_block(workflow, event)
                    self.assertEqual(["**/*.md"], list_values(block, "paths-ignore"))

    def test_write_diagnostics_have_independent_registration_and_ci_coverage(self) -> None:
        cmake = (REPOSITORY_ROOT / "tests/CMakeLists.txt").read_text(encoding="utf-8")
        for required in (
            "performance.write_benchmark_diagnostic_${write_engine}_${write_profile_id}_${write_case_id}",
            "--suite diagnostic",
            "TIMEOUT 630",
            "foreach(write_engine IN ITEMS modern sqlite)",
            "foreach(write_profile IN ITEMS engine-default matched-durable)",
        ):
            with self.subTest(required=required):
                self.assertTrue(required in cmake, f"CTest must include {required}")
        workflow = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        patterns = re.findall(r"-R '([^']+)'", workflow)
        self.assertTrue(any(re.fullmatch(
            pattern,
            "performance.write_benchmark_diagnostic_modern_matched_durable_update_point_implicit",
        ) for pattern in patterns))

    def test_ci_covers_aggregate_performance_contracts(self) -> None:
        workflow = event_block(
            STANDARD_CI_WORKFLOW.read_text(encoding="utf-8"),
            "read-performance-contract",
        )
        for required in (
            "tools/aggregate_performance.py validate-workloads",
            "tools/aggregate_performance.py validate-historical-baseline",
            "benchmarks/aggregate-baseline-v1",
        ):
            with self.subTest(required=required):
                self.assertTrue(required in workflow, f"CI must include {required}")
        targets = json.loads(
            (REPOSITORY_ROOT / "project/verification-policy.json").read_text()
        )["native_targets"]
        self.assertIn("tools/verify.py build-native", workflow)
        self.assertIn("modern_sqlite_aggregate_benchmark", targets)
        self.assertIn("modern_sqlite_aggregate_diagnostics", targets)

        smoke_patterns = re.findall(r"-R '([^']+)'", workflow)
        self.assertTrue(
            any(
                re.fullmatch(pattern, "performance.aggregate_benchmark_cli")
                for pattern in smoke_patterns
            ),
            "CI must execute the aggregate timing and diagnostic CLI matrix",
        )

    def test_native_target_set_preserves_the_previous_ci_contract(self) -> None:
        expected = {
            "modern_sqlite_read_benchmark", "modern_sqlite_read_diagnostics",
            "modern_sqlite_index_benchmark", "modern_sqlite_index_diagnostics",
            "modern_sqlite_order_by_benchmark", "modern_sqlite_order_by_diagnostics",
            "modern_sqlite_distinct_compound_benchmark",
            "modern_sqlite_distinct_compound_diagnostics",
            "modern_sqlite_aggregate_benchmark", "modern_sqlite_aggregate_diagnostics",
            "modern_sqlite_write_benchmark", "modern_sqlite_write_diagnostics",
            "modern_sqlite_benchmark_sqlite_shared",
            "modern_sqlite_btree_writer_sqlite_compatibility",
            "modern_sqlite_transaction_sqlite_compatibility",
            "modern_sqlite_write_session_sqlite_compatibility",
            "modern_sqlite_write_pager_sqlite_compatibility",
            "modern_sqlite_rollback_journal_fixture",
        }
        expected |= {"modern_sqlite_preparation_benchmark", "modern_sqlite_preparation_diagnostics"}
        actual = json.loads(
            (REPOSITORY_ROOT / "project/verification-policy.json").read_text()
        )["native_targets"]
        self.assertEqual(expected, set(actual))
        self.assertEqual(len(expected), len(actual))

    def test_ci_executes_the_preparation_phase_and_isolation_contract(self) -> None:
        workflow = STANDARD_CI_WORKFLOW.read_text(encoding="utf-8")
        patterns = re.findall(r"-R '([^']+)'", workflow)
        self.assertTrue(any(
            re.fullmatch(pattern, "performance.preparation_benchmark_contract")
            for pattern in patterns
        ))


if __name__ == "__main__":
    unittest.main()
