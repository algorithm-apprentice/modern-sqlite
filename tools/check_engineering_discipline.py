#!/usr/bin/env python3

from __future__ import annotations

from functools import lru_cache
from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
BTREE_WRITER_TESTS = (
    ROOT / "tests/unit/storage/btree/writer_internal_test_support.hpp",
    ROOT / "tests/unit/storage/btree/writer_internal_test_support.cpp",
    ROOT / "tests/unit/storage/btree/writer_internal_cursors_and_bounds_test.cpp",
    ROOT / "tests/unit/storage/btree/writer_internal_dividers_and_roots_test.cpp",
    ROOT / "tests/unit/storage/btree/writer_internal_ownership_and_balance_test.cpp",
    ROOT / "tests/unit/storage/btree/writer_internal_oom_test.cpp",
)
MARKER = "BYTE_VECTOR_RESIZABLE_SCRATCH"
RAW_BYTE_VECTOR = "std::vector<std::byte>"
MAX_PRODUCTION_CPP_LINES = 2500
MAX_PRODUCTION_HPP_LINES = 2200
MAX_INTERNAL_HPP_LINES = 1200
MAX_TEST_CPP_LINES = 2500
MAX_TEST_HPP_LINES = 2200

# Acyclic CMake layer DAG matching docs/architecture.md and CMakeLists.txt.
# Each layer maps to the exact set of direct+transitive lower layers its sources/headers may include.
LAYER_ALLOWED_DEPS: dict[str, set[str]] = {
    "base": {"base", "instrumentation"},
    "instrumentation": {"instrumentation"},
    "platform": {"platform", "base", "instrumentation"},
    "runtime": {"runtime", "base", "instrumentation"},
    "syntax": {"syntax", "base"},
    "pager": {"pager", "base", "platform", "instrumentation"},
    "bytecode": {"bytecode", "base", "runtime"},
    "storage": {"storage", "base", "platform", "runtime", "pager", "instrumentation"},
    "diagnostics": {"diagnostics", "base", "platform", "runtime", "pager", "storage"},
    "planner": {"planner", "base", "runtime", "syntax", "pager", "storage", "instrumentation"},
    "lowering": {"lowering", "base", "runtime", "bytecode", "planner"},
    "vm": {"vm", "base", "runtime", "bytecode", "pager", "storage", "instrumentation"},
    "session": {
        "session",
        "base",
        "platform",
        "runtime",
        "syntax",
        "pager",
        "bytecode",
        "storage",
        "planner",
        "lowering",
        "vm",
        "instrumentation",
    },
    "api": {"api", "base", "platform", "runtime", "session"},
}

# Pure persistent-format modules that must NEVER perform filesystem/VFS I/O.
PURE_FORMAT_PATHS = (
    "include/modern_sqlite/storage/database_format.hpp",
    "src/storage/database_format.cpp",
    "include/modern_sqlite/storage/journal/wal_format.hpp",
    "src/storage/journal/wal_format.cpp",
    "include/modern_sqlite/format/record_codec.hpp",
    "src/format/record_codec.cpp",
    "src/format/record_codec_internal.hpp",
    "include/modern_sqlite/storage/btree/page.hpp",
    "src/storage/btree/page.cpp",
)

FORBIDDEN_PURE_FORMAT_SYSTEM_HEADERS = frozenset({
    "cstdio",
    "stdio.h",
    "fstream",
    "filesystem",
    "fcntl.h",
    "unistd.h",
    "windows.h",
    "io.h",
    "sys/stat.h",
    "sys/mman.h",
})

FORBIDDEN_PURE_FORMAT_PROJECT_FRAGMENTS = (
    "include/modern_sqlite/platform/",
    "src/platform/",
    "include/modern_sqlite/pager/",
    "src/pager/",
    "storage/journal/journal.hpp",
    "storage/journal/rollback_journal.hpp",
    "storage/journal/wal.hpp",
    "storage/btree/database.hpp",
    "storage/btree/writer.hpp",
)

INCLUDE_RE = re.compile(r'^\s*#\s*include\s+(?:"([^"]+)"|<(modern_sqlite/[^>]+)>)', re.MULTILINE)
SYSTEM_INCLUDE_RE = re.compile(r"^\s*#\s*include\s+<([^>]+)>", re.MULTILINE)
LAYER_SOURCE_SET_RE = re.compile(
    r"set\(\s*MODERN_SQLITE_(?P<layer>BASE|PLATFORM|RUNTIME|SYNTAX|PAGER|BYTECODE|STORAGE|DIAGNOSTICS|PLANNER|LOWERING|VM|SESSION)_SOURCES\s+(?P<body>[^)]+)\)",
    re.MULTILINE,
)
ADD_LIBRARY_RE = re.compile(
    r"add_library\(\s*(?P<target>\w+)\s+(?:STATIC|SHARED)\s+(?:EXCLUDE_FROM_ALL\s+)?(?P<body>[^)]+)\)",
    re.MULTILINE,
)


def extract_includes(text: str) -> list[str]:
    return [quoted or angled for quoted, angled in INCLUDE_RE.findall(text)]


@lru_cache(maxsize=None)
def _resolve_include_cached(
    root: Path, source_dir: Path | None, inc: str
) -> tuple[str | None, str | None]:
    if inc.startswith("modern_sqlite/"):
        candidate = (root / "include" / inc).resolve()
        try:
            rel = candidate.relative_to(root).as_posix()
        except ValueError:
            return None, f"include escapes repository root: {inc}"
        if not candidate.is_file():
            return None, f"unresolved modern_sqlite include: {inc}"
        return rel, None
    if inc == "sqlite3.h":
        candidate = (root / "include/modern_sqlite/api/sqlite3.h").resolve()
        if not candidate.is_file():
            return None, "unresolved sqlite3.h include"
        return candidate.relative_to(root).as_posix(), None
    assert source_dir is not None
    candidate = (source_dir / inc).resolve()
    try:
        rel = candidate.relative_to(root).as_posix()
    except ValueError:
        return None, f"include escapes repository root: {inc}"
    if candidate.is_file():
        return rel, None
    for base_dir in (root / "include", root / "src"):
        alt = (base_dir / inc).resolve()
        if alt.is_file():
            try:
                return alt.relative_to(root).as_posix(), None
            except ValueError:
                return None, f"include escapes repository root: {inc}"
    return None, f"unresolved local include: {inc}"


def resolve_include_target(source_path: Path, inc: str) -> tuple[str | None, str | None]:
    source_dir = None if (inc.startswith("modern_sqlite/") or inc == "sqlite3.h") else source_path.parent
    return _resolve_include_cached(ROOT, source_dir, inc)


def classify_layer(rel_posix: str) -> str | None:
    if rel_posix == "include/modern_sqlite/temporary_storage/options.hpp":
        return "base"
    if rel_posix in (
        "include/modern_sqlite/database.hpp",
        "include/modern_sqlite/connection_pool.hpp",
    ):
        return "api"
    parts = rel_posix.split("/")
    if parts[:2] == ["include", "modern_sqlite"]:
        sub = parts[2:]
    elif parts[0] == "src":
        sub = parts[1:]
    else:
        return None
    if not sub:
        return None
    head = sub[0]
    if head in ("base", "text"):
        return "base"
    if head in ("instrumentation", "platform", "runtime", "syntax", "bytecode", "diagnostics",
                "lowering", "vm", "session", "api"):
        return head
    if head == "pager":
        return "pager"
    if head == "storage":
        if len(sub) >= 2 and sub[1] == "btree":
            return "storage"
        return "pager"
    if head in ("format", "temporary_storage", "transaction"):
        return "storage"
    if head in ("catalog", "binder", "planner", "optimizer"):
        return "planner"
    return None


def collect_transitive_includes(start_rel: str) -> tuple[set[str], set[str], list[str]]:
    visited: set[str] = set()
    system_headers: set[str] = set()
    errors: list[str] = []
    stack = [start_rel]
    while stack:
        rel = stack.pop()
        if rel in visited:
            continue
        visited.add(rel)
        path = ROOT / rel
        if not path.is_file():
            errors.append(f"{rel}: file does not exist")
            continue
        text = path.read_text(encoding="utf-8")
        for sys_inc in SYSTEM_INCLUDE_RE.findall(text):
            if not sys_inc.startswith("modern_sqlite/"):
                system_headers.add(sys_inc.lower())
        for inc in extract_includes(text):
            target_rel, resolve_err = resolve_include_target(path, inc)
            if resolve_err is not None or target_rel is None:
                errors.append(f"{rel}: {resolve_err}")
                continue
            if target_rel not in visited:
                stack.append(target_rel)
    visited.discard(start_rel)
    return visited, system_headers, errors


def check_architecture_dag() -> list[str]:
    errors: list[str] = []
    scan_roots = (ROOT / "include/modern_sqlite", ROOT / "src")
    for scan_root in scan_roots:
        for path in sorted(scan_root.rglob("*")):
            if not path.is_file() or path.suffix not in {".h", ".hpp", ".cpp"}:
                continue
            rel = path.relative_to(ROOT).as_posix()
            src_layer = classify_layer(rel)
            if src_layer is None:
                errors.append(f"{rel}: unrecognized architecture layer")
                continue
            allowed = LAYER_ALLOWED_DEPS[src_layer]
            text = path.read_text(encoding="utf-8")
            for inc in extract_includes(text):
                target_rel, resolve_err = resolve_include_target(path, inc)
                if resolve_err is not None or target_rel is None:
                    errors.append(f"{rel}: {resolve_err}")
                    continue
                dst_layer = classify_layer(target_rel)
                if dst_layer is None:
                    errors.append(f"{rel}: include target has unrecognized layer: {inc}")
                    continue
                if dst_layer not in allowed:
                    errors.append(
                        f"{rel} (layer '{src_layer}') must not include {inc} "
                        f"(layer '{dst_layer}')"
                    )

    for rel in PURE_FORMAT_PATHS:
        path = ROOT / rel
        if not path.is_file():
            errors.append(f"{rel}: pure persistent-format file is missing")
            continue
        transitive_files, system_headers, walk_errors = collect_transitive_includes(rel)
        errors.extend(walk_errors)
        for dep in sorted(transitive_files):
            if "vfs" in dep.lower() or any(
                frag in dep for frag in FORBIDDEN_PURE_FORMAT_PROJECT_FRAGMENTS
            ):
                errors.append(
                    f"{rel}: pure persistent-format module transitively depends on I/O header {dep}"
                )
        for sys_hdr in sorted(system_headers):
            if sys_hdr in FORBIDDEN_PURE_FORMAT_SYSTEM_HEADERS:
                errors.append(
                    f"{rel}: pure persistent-format module transitively includes I/O system header <{sys_hdr}>"
                )

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    expected_cmake_layers = {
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
    }
    cmake_layer_sources: dict[str, set[str]] = {}
    for match in LAYER_SOURCE_SET_RE.finditer(cmake):
        layer = match.group("layer").lower()
        if layer in cmake_layer_sources:
            errors.append(f"CMakeLists.txt: duplicate MODERN_SQLITE_{layer.upper()}_SOURCES block")
            continue
        entries: set[str] = set()
        for token in match.group("body").split():
            if token == "${MODERN_SQLITE_PLATFORM_SOURCE}":
                entries.update({"src/platform/windows_vfs.cpp", "src/platform/posix_vfs.cpp"})
            else:
                entries.add(token)
        cmake_layer_sources[layer] = entries
        for entry in sorted(entries):
            actual_layer = classify_layer(entry)
            if actual_layer != layer:
                errors.append(
                    f"CMakeLists.txt: MODERN_SQLITE_{layer.upper()}_SOURCES contains "
                    f"{entry} (classified as '{actual_layer}')"
                )

    missing_sets = expected_cmake_layers - set(cmake_layer_sources.keys())
    if missing_sets:
        errors.append(
            f"CMakeLists.txt: missing MODERN_SQLITE_*_SOURCES blocks for {sorted(missing_sets)}"
        )

    non_layer_target_sources: dict[str, set[str]] = {}
    for match in ADD_LIBRARY_RE.finditer(cmake):
        target = match.group("target")
        non_layer_target_sources[target] = set(match.group("body").split())

    for path in sorted((ROOT / "src").rglob("*.cpp")):
        rel = path.relative_to(ROOT).as_posix()
        layer = classify_layer(rel)
        if layer == "api":
            if rel not in non_layer_target_sources.get("modern_sqlite_c_api", set()):
                errors.append(f"{rel}: missing from modern_sqlite_c_api target in CMakeLists.txt")
            if rel not in non_layer_target_sources.get("modern_sqlite_c_api_shared", set()):
                errors.append(
                    f"{rel}: missing from modern_sqlite_c_api_shared target in CMakeLists.txt"
                )
        elif layer == "instrumentation":
            if rel not in non_layer_target_sources.get("modern_sqlite_instrumentation", set()):
                errors.append(
                    f"{rel}: missing from modern_sqlite_instrumentation target in CMakeLists.txt"
                )
        elif layer is not None:
            if rel not in cmake_layer_sources.get(layer, set()):
                errors.append(
                    f"{rel}: missing from MODERN_SQLITE_{layer.upper()}_SOURCES in CMakeLists.txt"
                )

    return errors


def check_production_tu_line_limits(root: Path = ROOT) -> list[str]:
    errors: list[str] = []
    src_dir = root / "src"
    if src_dir.is_dir():
        for path in sorted(src_dir.rglob("*.cpp")):
            line_count = len(path.read_text(encoding="utf-8").splitlines())
            if line_count > MAX_PRODUCTION_CPP_LINES:
                errors.append(
                    f"{path.relative_to(root).as_posix()}: {line_count} lines exceeds "
                    f"the {MAX_PRODUCTION_CPP_LINES}-line translation unit limit"
                )
        for path in sorted(src_dir.rglob("*.hpp")):
            line_count = len(path.read_text(encoding="utf-8").splitlines())
            if line_count > MAX_INTERNAL_HPP_LINES:
                errors.append(
                    f"{path.relative_to(root).as_posix()}: {line_count} lines exceeds "
                    f"the {MAX_INTERNAL_HPP_LINES}-line internal header limit"
                )
    include_dir = root / "include/modern_sqlite"
    if include_dir.is_dir():
        for path in sorted(include_dir.rglob("*.hpp")):
            line_count = len(path.read_text(encoding="utf-8").splitlines())
            if line_count > MAX_PRODUCTION_HPP_LINES:
                errors.append(
                    f"{path.relative_to(root).as_posix()}: {line_count} lines exceeds "
                    f"the {MAX_PRODUCTION_HPP_LINES}-line header limit"
                )
    return errors


def check_test_tu_line_limits(root: Path = ROOT) -> list[str]:
    errors: list[str] = []
    tests_dir = root / "tests"
    if not tests_dir.is_dir():
        return errors
    for path in sorted(tests_dir.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix in (".cpp", ".c"):
            line_count = len(path.read_text(encoding="utf-8").splitlines())
            if line_count > MAX_TEST_CPP_LINES:
                errors.append(
                    f"{path.relative_to(root).as_posix()}: {line_count} lines exceeds "
                    f"the {MAX_TEST_CPP_LINES}-line test translation unit limit"
                )
        elif path.suffix in (".hpp", ".h"):
            line_count = len(path.read_text(encoding="utf-8").splitlines())
            if line_count > MAX_TEST_HPP_LINES:
                errors.append(
                    f"{path.relative_to(root).as_posix()}: {line_count} lines exceeds "
                    f"the {MAX_TEST_HPP_LINES}-line test header limit"
                )
    return errors


def check_byte_ownership(path: Path) -> list[str]:
    if not path.exists():
        return []

    errors: list[str] = []
    lines = path.read_text(encoding="utf-8").splitlines()
    for index, line in enumerate(lines):
        if RAW_BYTE_VECTOR not in line:
            continue
        previous = lines[index - 1] if index > 0 else ""
        if MARKER not in line and MARKER not in previous:
            errors.append(
                f"{path.relative_to(ROOT)}:{index + 1}: "
                "owned raw bytes must use ByteBuffer; "
                f"resize-required scratch needs {MARKER}"
            )
    return errors


def main() -> int:
    errors: list[str] = []
    for path in BTREE_WRITER_TESTS:
        errors.extend(check_byte_ownership(path))
    errors.extend(check_production_tu_line_limits())
    errors.extend(check_test_tu_line_limits())
    errors.extend(check_architecture_dag())

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    if "set(CMAKE_CXX_EXTENSIONS OFF)" not in cmake:
        errors.append("CMakeLists.txt: strict standard C++ extensions must be disabled")

    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1

    print("Engineering discipline checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
