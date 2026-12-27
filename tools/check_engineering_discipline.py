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
MAX_PRODUCTION_FUNCTION_LINES = 500
MAX_TEST_CPP_LINES = 2500
MAX_TEST_HPP_LINES = 2200

# Explicitly exempted production functions allowed to exceed MAX_PRODUCTION_FUNCTION_LINES.
# Only true VM bytecode interpreter dispatch loops belong here.
FUNCTION_LINE_LIMIT_EXEMPTIONS: dict[tuple[str, str], str] = {
    (
        "src/vm/vm_fast_ops_exec.cpp",
        "TryRunFastOps",
    ): "VM fast-op bytecode interpreter dispatch loop",
}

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


_NS_DECL_RE = re.compile(r"^(?:inline\s+)?namespace\b")
_EXTERN_LINKAGE_RE = re.compile(r"^extern\b")
_TYPE_DEF_RE = re.compile(r"\b(?:struct|class|enum|union)\b")
_ATTR_RE = re.compile(r"\[\[[^\]]*\]\]")
_ALIGNAS_RE = re.compile(r"\balignas\s*\([^)]*\)")
_FUNC_NAME_RE = re.compile(
    r"(operator\s*(?:\(\)|\[\]|new\[\]|delete\[\]|new|delete|<=>|<<=|>>=|->\*|->|[+\-*/%^&|~!=<>]=?|&&|\|\||\+\+|--|,)"
    r"|[A-Za-z_~][A-Za-z0-9_]*)\s*$"
)
_CONTROL_KEYWORDS = frozenset({"if", "for", "while", "switch", "catch", "else", "do"})


def _strip_cpp_comments_and_strings(text: str) -> str:
    """Strip C++ comments, preprocessor lines, and string/char literals while preserving line numbers
    and safely skipping C++14/23 numeric digit separators like 50'000U or 0xFF'FF."""
    out: list[str] = []
    i = 0
    n = len(text)
    at_line_start = True
    while i < n:
        ch = text[i]
        # Preprocessor directive line (with optional backslash line continuations)
        if at_line_start and ch == "#":
            while i < n:
                if text[i] == "\\" and i + 1 < n and text[i + 1] == "\n":
                    out.append("\n")
                    i += 2
                    continue
                if text[i] == "\n":
                    out.append("\n")
                    i += 1
                    break
                i += 1
            at_line_start = True
            continue
        if ch == "\n":
            out.append("\n")
            at_line_start = True
            i += 1
            continue
        if ch not in (" ", "\t", "\r"):
            at_line_start = False
        # Line comment
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            out.append(" ")
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        # Block comment
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            out.append(" ")
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        # Raw string literal R"delim(...)delim"
        if ch == "R" and i + 1 < n and text[i + 1] == '"':
            j = i + 2
            while j < n and text[j] != "(" and text[j] != "\n":
                j += 1
            if j < n and text[j] == "(":
                delim = text[i + 2 : j]
                end_marker = f'){delim}"'
                end_pos = text.find(end_marker, j + 1)
                if end_pos != -1:
                    out.append(" ")
                    out.append("\n" * text[i : end_pos + len(end_marker)].count("\n"))
                    i = end_pos + len(end_marker)
                    continue
        # Numeric literal (pp-number): consume digit separators like 50'000U / 0xFF'FF / 1.5e+1'0
        if ch.isdigit() and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                if c in ("e", "E", "p", "P") and i + 1 < n and text[i + 1] in ("+", "-"):
                    out.append(c)
                    out.append(text[i + 1])
                    i += 2
                elif c.isalnum() or c in ("_", "'", "."):
                    out.append(c)
                    i += 1
                else:
                    break
            continue
        # Normal string or character literal
        if ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n:
                if text[i] == "\\":
                    if i + 1 < n and text[i + 1] == "\n":
                        out.append("\n")
                    i += 2
                elif text[i] == quote:
                    i += 1
                    break
                else:
                    if text[i] == "\n":
                        out.append("\n")
                    i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _strip_leading_templates(header: str) -> str:
    s = header.lstrip()
    while s.startswith("template"):
        rest = s[len("template") :].lstrip()
        if not rest.startswith("<"):
            break
        depth = 0
        end = -1
        for idx, ch in enumerate(rest):
            if ch == "<":
                depth += 1
            elif ch == ">":
                depth -= 1
                if depth == 0:
                    end = idx
                    break
        if end == -1:
            break
        s = rest[end + 1 :].lstrip()
    return s


def _classify_declaration_header(header: str) -> tuple[str, str]:
    """Classify the declaration header immediately before `{` at namespace/type scope.
    Returns (kind, fn_name) where kind is one of: 'ns', 'type', 'fn', 'block'."""
    h = _ATTR_RE.sub(" ", header)
    h = _ALIGNAS_RE.sub(" ", h)
    h = _strip_leading_templates(h).strip()
    if not h:
        return ("block", "")
    # Strip leading access specifiers (e.g. `public: void Foo()`)
    while True:
        m = re.match(r"^(?:public|private|protected)\s*:\s*", h)
        if not m:
            break
        h = _strip_leading_templates(h[m.end() :]).strip()
    if not h:
        return ("block", "")
    if _NS_DECL_RE.match(h) and "(" not in h:
        return ("ns", "")
    if _EXTERN_LINKAGE_RE.match(h) and "(" not in h:
        return ("ns", "")

    # Find top-level parentheses and check for top-level `=` before any `(`.
    paren_depth = 0
    angle_depth = 0
    first_open = -1
    matching_close = -1
    for idx, ch in enumerate(h):
        if ch == "(":
            if paren_depth == 0 and first_open == -1:
                first_open = idx
            paren_depth += 1
        elif ch == ")":
            if paren_depth > 0:
                paren_depth -= 1
                if paren_depth == 0 and matching_close == -1:
                    matching_close = idx
        elif paren_depth == 0:
            if ch == "<":
                angle_depth += 1
            elif ch == ">" and angle_depth > 0:
                angle_depth -= 1
            elif ch == "=" and first_open == -1 and angle_depth == 0:
                # Variable initializer like `const Foo x = { ... }` or `const auto fn = ...`
                return ("block", "")

    if first_open == -1 or matching_close == -1:
        if _TYPE_DEF_RE.search(h):
            return ("type", "")
        return ("block", "")

    prefix = h[:first_open].strip()
    # Reject control statements or variable initializers `Foo x(1){}`
    first_word_m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\b", prefix)
    if first_word_m and first_word_m.group(1) in _CONTROL_KEYWORDS:
        return ("block", "")

    # Check if there is a top-level `=` outside `(...)` (e.g. `auto f = Foo() { ... }` isn't valid,
    # while `int f(int a = {})` has `=` inside parens). Also handle `operator=` / `operator==`.
    # Reject class/struct definition where `(` only appeared in a base-class decltype(...)!
    if re.match(r"^(?:struct|class|enum|union)\b", prefix) and ":" in prefix:
        return ("type", "")

    # Strip trailing template arguments on function name like `Foo<T>(`
    name_prefix = prefix
    if name_prefix.endswith(">"):
        depth = 0
        for idx in range(len(name_prefix) - 1, -1, -1):
            if name_prefix[idx] == ">":
                depth += 1
            elif name_prefix[idx] == "<":
                depth -= 1
                if depth == 0:
                    name_prefix = name_prefix[:idx].rstrip()
                    break
    m = _FUNC_NAME_RE.search(name_prefix)
    fn_name = m.group(1) if m else "<unknown>"
    return ("fn", fn_name)


def check_production_function_line_limits(
    root: Path = ROOT,
    exemptions: dict[tuple[str, str], str] | None = None,
) -> list[str]:
    errors: list[str] = []
    allowed = FUNCTION_LINE_LIMIT_EXEMPTIONS if exemptions is None else exemptions
    src_dir = root / "src"
    if not src_dir.is_dir():
        return errors
    for path in sorted(src_dir.rglob("*.cpp")):
        rel = path.relative_to(root).as_posix()
        raw_text = path.read_text(encoding="utf-8")
        cleaned = _strip_cpp_comments_and_strings(raw_text)

        stack: list[str] = []
        fn_start: int | None = None
        fn_name = ""
        decl_chars: list[str] = []
        paren_depth = 0
        line_no = 1
        in_ctor_init = False
        n = len(cleaned)
        i = 0

        while i < n:
            ch = cleaned[i]
            if ch == "\n":
                line_no += 1
                if fn_start is None:
                    decl_chars.append(" ")
                i += 1
                continue

            if fn_start is not None:
                if ch == "{":
                    stack.append("block")
                elif ch == "}":
                    if stack:
                        popped = stack.pop()
                        if popped == "fn":
                            fn_lines = line_no - fn_start + 1
                            if (
                                fn_lines > MAX_PRODUCTION_FUNCTION_LINES
                                and (rel, fn_name) not in allowed
                            ):
                                errors.append(
                                    f"{rel}:{fn_start}: function '{fn_name}' is {fn_lines} lines, "
                                    f"exceeding the {MAX_PRODUCTION_FUNCTION_LINES}-line function limit"
                                )
                            fn_start = None
                            fn_name = ""
                            decl_chars.clear()
                            paren_depth = 0
                            in_ctor_init = False
                i += 1
                continue

            # Outside any function body: track declaration buffer when inside ns/type scopes.
            at_decl_scope = all(kind in ("ns", "type") for kind in stack)
            if ch == "(":
                paren_depth += 1
                if at_decl_scope:
                    decl_chars.append(ch)
            elif ch == ")":
                if paren_depth > 0:
                    paren_depth -= 1
                if at_decl_scope:
                    decl_chars.append(ch)
            elif ch == ":" and at_decl_scope and paren_depth == 0:
                # Distinguish `::` scope resolution from constructor member-initializer `:`
                prev_c = cleaned[i - 1] if i > 0 else ""
                next_c = cleaned[i + 1] if i + 1 < n else ""
                if prev_c != ":" and next_c != ":":
                    header_so_far = "".join(decl_chars).strip()
                    if header_so_far.endswith(")"):
                        in_ctor_init = True
                decl_chars.append(ch)
            elif ch == ";" and paren_depth == 0:
                decl_chars.clear()
                in_ctor_init = False
            elif ch == "{":
                if at_decl_scope and paren_depth > 0:
                    # Brace inside parameter list (e.g. default argument `= {}`)
                    stack.append("param_brace")
                    decl_chars.append(ch)
                elif at_decl_scope and in_ctor_init:
                    # Check whether this `{` is a member initializer `member_{...}` or the ctor body `{`.
                    tail = "".join(decl_chars).rstrip()
                    if tail and (tail[-1].isalnum() or tail[-1] == "_"):
                        stack.append("init_brace")
                        decl_chars.append(ch)
                    else:
                        kind, name = _classify_declaration_header("".join(decl_chars))
                        decl_chars.clear()
                        in_ctor_init = False
                        if kind == "fn":
                            fn_start = line_no
                            fn_name = name
                            stack.append("fn")
                        else:
                            stack.append(kind)
                elif at_decl_scope:
                    kind, name = _classify_declaration_header("".join(decl_chars))
                    decl_chars.clear()
                    in_ctor_init = False
                    if kind == "fn":
                        fn_start = line_no
                        fn_name = name
                        stack.append("fn")
                    else:
                        stack.append(kind)
                else:
                    stack.append("block")
            elif ch == "}":
                if stack:
                    popped = stack.pop()
                    if popped in ("param_brace", "init_brace"):
                        decl_chars.append(ch)
                    else:
                        decl_chars.clear()
                        paren_depth = 0
                        in_ctor_init = False
            else:
                if at_decl_scope:
                    decl_chars.append(ch)
            i += 1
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



_TRIVIAL_ERROR_WRAPPER_RE = re.compile(
    r"^[ \t]*(?:\[\[nodiscard\]\]\s+)?(?:static\s+)?(?:inline\s+)?(?:Error|Status)\s+"
    r"([A-Z][A-Za-z0-9_]*)\s*\([^)]*\)\s*(?:noexcept\s*)?\{\s*"
    r"return\s+(?:std::unexpected\()?Error::(?:Create|Make|[A-Z][a-zA-Z]+)\("
    r"(?:ErrorCode::[A-Za-z]+,\s*)?(?:[a-z_][a-zA-Z0-9_]*,\s*)?"
    r"(?:std::move\(|std::string\{)?[a-z_][a-zA-Z0-9_]*[\)\}]?\)\)?;\s*\}",
    re.MULTILINE,
)

_CANONICAL_HELPER_DUPLICATE_RE = re.compile(
    r"^[ \t]*(?:\[\[nodiscard\]\]\s+)?(?:static\s+)?(?:inline\s+)?(?:constexpr\s+)?"
    r"(?:bool|void|std::size_t|std::uint8_t|std::uint32_t|std::int64_t|"
    r"std::optional<std::uint8_t>|std::string|std::string_view)\s+"
    r"(AsciiEquals?NoCase|QuoteSqlIdent|QuoteDoubleSqlIdent|QuoteIdent|"
    r"AppendUtf8CodePoint|IsNumericAffinity|IsNumericIndexAffinity|"
    r"IsValidPageSize|LockingPage|HexDigit|HexNibble|IsHexDigit|"
    r"StripNumericUnderscores|EvaluateOrdering|IsBuiltinCollationPtr|"
    r"CountSqliteUtf8Chars|CountSqliteUtf8Characters|"
    r"AdvanceSqliteUtf8Char|AdvanceUtf8Character|"
    r"SliceSqliteSubstrPositive|FindSqliteInstrText)\s*\(",
    re.MULTILINE,
)

_BTREE_INSTRUMENTATION_IFDEF_RE = re.compile(
    r"^\s*#\s*(?:if|ifdef|ifndef)\b.*\bMODERN_SQLITE_ENABLE_INSTRUMENTATION\b",
    re.MULTILINE,
)

_CANONICAL_HELPER_OWNERS: dict[str, str] = {
    "AsciiEqualNoCase": "EqualAsciiCaseInsensitive in include/modern_sqlite/text/text.hpp",
    "AsciiEqualsNoCase": "EqualAsciiCaseInsensitive in include/modern_sqlite/text/text.hpp",
    "AppendUtf8CodePoint": "AppendUtf8CodePoint in include/modern_sqlite/text/text.hpp",
    "QuoteSqlIdent": "QuoteSqlIdentifier in include/modern_sqlite/catalog/catalog.hpp",
    "QuoteDoubleSqlIdent": "QuoteSqlIdentifier in include/modern_sqlite/catalog/catalog.hpp",
    "QuoteIdent": "QuoteSqlIdentifier in include/modern_sqlite/catalog/catalog.hpp",
    "IsNumericAffinity": "IsNumericAffinity in include/modern_sqlite/runtime/sql_value.hpp",
    "IsNumericIndexAffinity": "IsNumericAffinity in include/modern_sqlite/runtime/sql_value.hpp",
    "IsValidPageSize": "IsValidDatabasePageSize in include/modern_sqlite/storage/database_format.hpp",
    "LockingPage": "DatabaseLockingPage in include/modern_sqlite/storage/database_format.hpp",
    "HexDigit": "TryAsciiHexDigitValue in include/modern_sqlite/text/text.hpp",
    "HexNibble": "AsciiHexDigitValue in include/modern_sqlite/text/text.hpp",
    "IsHexDigit": "IsAsciiHexDigit in include/modern_sqlite/text/text.hpp",
    "StripNumericUnderscores": "StripNumericUnderscores in include/modern_sqlite/text/text.hpp",
    "EvaluateOrdering": "EvaluateSqlOrderingBool in include/modern_sqlite/runtime/sql_value.hpp",
    "IsBuiltinCollationPtr": "IsBuiltinCollation in include/modern_sqlite/runtime/collation.hpp",
    "CountSqliteUtf8Chars": "CountSqliteUtf8Chars in include/modern_sqlite/text/text.hpp",
    "CountSqliteUtf8Characters": "CountSqliteUtf8Chars in include/modern_sqlite/text/text.hpp",
    "AdvanceSqliteUtf8Char": "AdvanceSqliteUtf8Char in include/modern_sqlite/text/text.hpp",
    "AdvanceUtf8Character": "AdvanceSqliteUtf8Char in include/modern_sqlite/text/text.hpp",
    "SliceSqliteSubstrPositive": "SliceSqliteSubstrPositive in include/modern_sqlite/text/text.hpp",
    "FindSqliteInstrText": "FindSqliteInstrText in include/modern_sqlite/text/text.hpp",
}


def check_single_canonical_owners(root: Path = ROOT) -> list[str]:
    """Enforce single-canonical-owner rules across production .cpp and internal .hpp files."""
    errors: list[str] = []
    src_dir = root / "src"
    if not src_dir.exists():
        return errors

    for path in sorted(
        p for p in src_dir.rglob("*") if p.is_file() and p.suffix in {".cpp", ".hpp"}
    ):
        rel = path.relative_to(root).as_posix()
        raw = path.read_text(encoding="utf-8")
        cleaned = _strip_cpp_comments_and_strings(raw)

        for match in _TRIVIAL_ERROR_WRAPPER_RE.finditer(cleaned):
            line_no = cleaned[: match.start()].count("\n") + 1
            errors.append(
                f"{rel}:{line_no}: trivial Error forwarding wrapper `{match.group(1)}()` "
                "obscures std::source_location; call canonical `Error::*` factories directly"
            )

        for match in _CANONICAL_HELPER_DUPLICATE_RE.finditer(cleaned):
            line_no = cleaned[: match.start()].count("\n") + 1
            name = match.group(1)
            owner = _CANONICAL_HELPER_OWNERS.get(name, "its canonical header owner")
            errors.append(
                f"{rel}:{line_no}: duplicate per-TU helper `{name}()`; use {owner}"
            )

        if rel.startswith("src/storage/btree/"):
            for match in _BTREE_INSTRUMENTATION_IFDEF_RE.finditer(raw):
                line_no = raw[: match.start()].count("\n") + 1
                errors.append(
                    f"{rel}:{line_no}: use `if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0)` "
                    "instead of preprocessor `#if MODERN_SQLITE_ENABLE_INSTRUMENTATION` forks in B-tree storage"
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
    errors.extend(check_production_function_line_limits())
    errors.extend(check_test_tu_line_limits())
    errors.extend(check_architecture_dag())
    errors.extend(check_single_canonical_owners())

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
