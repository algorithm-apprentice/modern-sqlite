import fnmatch
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

from tools.check_engineering_discipline import (
    LAYER_ALLOWED_DEPS,
    MAX_INTERNAL_HPP_LINES,
    MAX_PRODUCTION_CPP_LINES,
    MAX_PRODUCTION_FUNCTION_LINES,
    MAX_PRODUCTION_HPP_LINES,
    MAX_TEST_CPP_LINES,
    MAX_TEST_HPP_LINES,
    PURE_FORMAT_PATHS,
    check_production_function_line_limits,
    check_production_tu_line_limits,
    check_test_tu_line_limits,
    check_single_canonical_owners,
)

ROOT = pathlib.Path(__file__).resolve().parents[2]
RUN_CLANG_FORMAT_CMAKE = ROOT / "cmake" / "RunClangFormat.cmake"


class TestTuLineLimitRatchetTest(unittest.TestCase):
    def test_repository_test_files_satisfy_line_limits(self) -> None:
        self.assertEqual([], check_test_tu_line_limits())

    def test_oversized_test_cpp_and_hpp_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            unit_dir = root / "tests" / "unit"
            unit_dir.mkdir(parents=True)
            (unit_dir / "too_big_test.cpp").write_text(
                "\n" * (MAX_TEST_CPP_LINES + 1), encoding="utf-8"
            )
            (unit_dir / "too_big_support.hpp").write_text(
                "\n" * (MAX_TEST_HPP_LINES + 1), encoding="utf-8"
            )
            (unit_dir / "ok_test.cpp").write_text("\n" * 100, encoding="utf-8")

            errors = check_test_tu_line_limits(root)
            self.assertEqual(2, len(errors), errors)
            self.assertTrue(any("too_big_test.cpp" in err for err in errors))
            self.assertTrue(any("too_big_support.hpp" in err for err in errors))


class ProductionHeaderLineLimitRatchetTest(unittest.TestCase):
    def test_repository_production_files_satisfy_line_limits(self) -> None:
        self.assertEqual([], check_production_tu_line_limits())

    def test_internal_header_ratchet_enforces_1200_line_ceiling(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            src_dir = root / "src" / "binder"
            inc_dir = root / "include" / "modern_sqlite" / "binder"
            src_dir.mkdir(parents=True)
            inc_dir.mkdir(parents=True)
            (src_dir / "ok_internal.hpp").write_text(
                "\n" * MAX_INTERNAL_HPP_LINES, encoding="utf-8"
            )
            (src_dir / "too_big_internal.hpp").write_text(
                "\n" * (MAX_INTERNAL_HPP_LINES + 1), encoding="utf-8"
            )
            (src_dir / "ok_tu.cpp").write_text(
                "\n" * MAX_PRODUCTION_CPP_LINES, encoding="utf-8"
            )
            (src_dir / "too_big_tu.cpp").write_text(
                "\n" * (MAX_PRODUCTION_CPP_LINES + 1), encoding="utf-8"
            )
            # Public API header up to MAX_PRODUCTION_HPP_LINES remains allowed.
            (inc_dir / "public_ok.hpp").write_text(
                "\n" * MAX_PRODUCTION_HPP_LINES, encoding="utf-8"
            )
            (inc_dir / "public_too_big.hpp").write_text(
                "\n" * (MAX_PRODUCTION_HPP_LINES + 1), encoding="utf-8"
            )

            errors = check_production_tu_line_limits(root)
            self.assertEqual(3, len(errors), errors)
            self.assertTrue(any("too_big_internal.hpp" in err for err in errors))
            self.assertTrue(any("too_big_tu.cpp" in err for err in errors))
            self.assertTrue(any("public_too_big.hpp" in err for err in errors))


class ProductionFunctionLineLimitRatchetTest(unittest.TestCase):
    def test_repository_production_functions_satisfy_line_limit(self) -> None:
        self.assertEqual([], check_production_function_line_limits())

    def test_live_repository_exemption_is_actively_exercised(self) -> None:
        # Without exemptions, TryRunFastOps MUST be caught (proving digit separators like 50'000U
        # do not corrupt brace scanning and the exemption is actively enforced).
        unexempted = check_production_function_line_limits(exemptions={})
        self.assertEqual(1, len(unexempted), unexempted)
        self.assertIn("src/vm/vm_fast_ops_exec.cpp", unexempted[0])
        self.assertIn("TryRunFastOps", unexempted[0])

    def test_function_ratchet_enforces_500_line_ceiling_and_cpp23_syntax(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            src_dir = root / "src" / "sample"
            src_dir.mkdir(parents=True)
            # Exact boundary: 500 lines (open + 498 body + close) passes; 501 lines fails.
            ok_body = "  ++x;\n" * (MAX_PRODUCTION_FUNCTION_LINES - 2)
            too_big_body = "  ++x;\n" * (MAX_PRODUCTION_FUNCTION_LINES - 1)
            code = (
                "namespace demo {\n"
                "int BoundaryOk(int x) {\n"
                f"{ok_body}"
                "}\n"
                "int TooBigWithDigitSepAndRawStr(int x = {}) {\n"
                "  constexpr unsigned kLimit = 50'000U + 1'000'000'000U;\n"
                '  const char* raw = R"SQL( } { )SQL";\n'
                "  (void)kLimit;\n"
                "  (void)raw;\n"
                + "  ++x;\n" * (MAX_PRODUCTION_FUNCTION_LINES - 5)
                + "}\n"
                "auto TooBigTrailingReturn(struct Tag* p) -> int\n"
                "{\n"
                "  (void)p;\n"
                + "  int x = 0;\n"
                + "  ++x;\n" * (MAX_PRODUCTION_FUNCTION_LINES - 3)
                + "}\n"
                "class Derived final :\n"
                "    public Base {\n"
                " public:\n"
                "  int TooBigMethod(int x) const & {\n"
                f"{too_big_body}"
                "  }\n"
                "};\n"
                "int ExemptedInterpreter(int x) {\n"
                f"{too_big_body}"
                "}\n"
                "}  // namespace demo\n"
                'extern "C" {\n'
                "int TooBigExternC(int x) {\n"
                f"{too_big_body}"
                "}\n"
                "}\n"
            )
            (src_dir / "sample.cpp").write_text(code, encoding="utf-8")

            errors = check_production_function_line_limits(
                root,
                exemptions={("src/sample/sample.cpp", "ExemptedInterpreter"): "test exemption"},
            )
            self.assertEqual(4, len(errors), errors)
            joined = "\n".join(errors)
            self.assertIn("TooBigWithDigitSepAndRawStr", joined)
            self.assertIn("TooBigTrailingReturn", joined)
            self.assertIn("TooBigMethod", joined)
            self.assertIn("TooBigExternC", joined)


class RunClangFormatScriptTest(unittest.TestCase):
    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["cmake", *args, "-P", str(RUN_CLANG_FORMAT_CMAKE)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            check=False,
        )

    def test_rejects_invalid_mode_and_empty_source_dir(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            bad_mode = self._run(
                "-DCLANG_FORMAT=clang-format",
                f"-DSOURCE_DIR={tmpdir}",
                "-DMODE=bogus",
            )
            self.assertNotEqual(0, bad_mode.returncode)
            self.assertIn("MODE=format or -DMODE=check", bad_mode.stderr)

            empty_dir = self._run(
                "-DCLANG_FORMAT=clang-format",
                f"-DSOURCE_DIR={tmpdir}",
                "-DMODE=check",
            )
            self.assertNotEqual(0, empty_dir.returncode)
            self.assertIn("found zero C/C++ files", empty_dir.stderr)

    def test_check_and_format_modes_work_on_temp_tree(self) -> None:
        clang_format = shutil.which("clang-format")
        if clang_format is None:
            self.skipTest("clang-format not found on PATH")
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            (root / ".clang-format").write_text(
                (ROOT / ".clang-format").read_text(encoding="utf-8"), encoding="utf-8"
            )
            src_dir = root / "src"
            src_dir.mkdir()
            sample = src_dir / "sample.cpp"
            sample.write_text("int   f(int a,int b){return a+b;}\n", encoding="utf-8")

            check_bad = self._run(
                f"-DCLANG_FORMAT={clang_format}",
                f"-DSOURCE_DIR={root}",
                "-DMODE=check",
            )
            self.assertNotEqual(0, check_bad.returncode)

            fmt = self._run(
                f"-DCLANG_FORMAT={clang_format}",
                f"-DSOURCE_DIR={root}",
                "-DMODE=format",
            )
            self.assertEqual(0, fmt.returncode, fmt.stderr)

            check_ok = self._run(
                f"-DCLANG_FORMAT={clang_format}",
                f"-DSOURCE_DIR={root}",
                "-DMODE=check",
            )
            self.assertEqual(0, check_ok.returncode, check_ok.stderr)

            rel_check = subprocess.run(
                [
                    "cmake",
                    f"-DCLANG_FORMAT={clang_format}",
                    "-DSOURCE_DIR=.",
                    "-DMODE=check",
                    "-P",
                    str(RUN_CLANG_FORMAT_CMAKE),
                ],
                cwd=root,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                check=False,
            )
            self.assertEqual(0, rel_check.returncode, rel_check.stderr)


class CodebaseMapAndToolsCatalogTest(unittest.TestCase):
    _REPO_PATH_RE = re.compile(
        r"`((?:include|src|tests|tools|cmake|docs|project|benchmarks)/[^`\s*{}]+|"
        r"CMakeLists\.txt|CMakePresets\.json|\.ignore|AGENTS\.md)`"
    )
    _BACKTICK_RE = re.compile(r"`([^`]+)`")

    @staticmethod
    def _matches_ignore_rule(rel_path: str, rule: str) -> bool:
        norm = rel_path.lstrip("/")
        if rule.endswith("/"):
            prefix = rule.lstrip("/")
            if "*" in prefix or "?" in prefix or "[" in prefix:
                parts = norm.split("/")
                for idx in range(1, len(parts)):
                    candidate = "/".join(parts[:idx]) + "/"
                    if fnmatch.fnmatchcase(candidate, prefix):
                        return True
                return False
            return norm.startswith(prefix) or f"/{prefix}" in f"/{norm}"
        pattern = rule.lstrip("/")
        if "/" in pattern:
            return fnmatch.fnmatchcase(norm, pattern)
        return fnmatch.fnmatchcase(pathlib.PurePosixPath(norm).name, pattern)

    def test_codebase_map_and_tools_readme_paths_exist(self) -> None:
        for doc_rel in ("docs/codebase-map.md", "tools/README.md"):
            doc_path = ROOT / doc_rel
            self.assertTrue(doc_path.is_file(), f"missing {doc_rel}")
            text = doc_path.read_text(encoding="utf-8")
            refs = sorted(set(self._REPO_PATH_RE.findall(text)))
            self.assertGreater(len(refs), 10, f"expected repo path references in {doc_rel}")
            missing = []
            for raw in refs:
                # Strip optional :Symbol suffix (e.g. src/vm/vm_fast_ops_exec.cpp:TryRunFastOps)
                path_part = raw.split(":", 1)[0]
                target = ROOT / path_part
                if not target.exists():
                    missing.append(raw)
            self.assertEqual([], missing, f"stale path references in {doc_rel}: {missing}")

    def test_codebase_map_layers_headers_and_pure_formats_match_discipline(self) -> None:
        text = (ROOT / "docs/codebase-map.md").read_text(encoding="utf-8")

        # 1. Every PURE_FORMAT_PATHS file must be documented in docs/codebase-map.md.
        for fmt_path in PURE_FORMAT_PATHS:
            self.assertIn(
                f"`{fmt_path}`",
                text,
                f"PURE_FORMAT_PATHS entry missing from docs/codebase-map.md: {fmt_path}",
            )

        # 2. Parse the 14-layer table and validate every layer, relative public header path,
        #    and bare .cpp/.hpp/.h filename in the key-files column.
        found_layers: set[str] = set()
        missing_rel_entries: list[str] = []
        for line in text.splitlines():
            if not line.startswith("| `"):
                continue
            cells = [c.strip() for c in line.strip().strip("|").split("|")]
            if len(cells) != 5:
                continue
            layer_match = self._BACKTICK_RE.fullmatch(cells[0])
            if not layer_match:
                continue
            layer = layer_match.group(1)
            if layer not in LAYER_ALLOWED_DEPS:
                continue
            found_layers.add(layer)

            # Column 3: paths relative to include/modern_sqlite/
            inc_dirs: list[pathlib.Path] = []
            for rel_inc in self._BACKTICK_RE.findall(cells[2]):
                target = ROOT / "include/modern_sqlite" / rel_inc
                if not target.exists():
                    missing_rel_entries.append(f"{layer}:include/modern_sqlite/{rel_inc}")
                elif target.is_dir():
                    inc_dirs.append(target)

            # Column 4: src/ directories or files
            src_dirs: list[pathlib.Path] = []
            for src_ref in self._BACKTICK_RE.findall(cells[3]):
                target = ROOT / src_ref
                if target.is_dir():
                    src_dirs.append(target)
                elif target.is_file():
                    src_dirs.append(target.parent)

            # Column 5: verify any bare *.cpp/*.hpp/*.h filenames resolve under this layer's dirs
            for token in self._BACKTICK_RE.findall(cells[4]):
                if "/" in token:
                    continue
                if token.endswith((".cpp", ".hpp", ".h")):
                    search_roots = src_dirs + inc_dirs
                    if not any((d / token).is_file() for d in search_roots):
                        missing_rel_entries.append(f"{layer}:bare:{token}")

        self.assertEqual(set(LAYER_ALLOWED_DEPS.keys()), found_layers)
        self.assertEqual([], missing_rel_entries, missing_rel_entries)

    def test_tools_readme_documents_every_tool_file(self) -> None:
        readme_text = (ROOT / "tools/README.md").read_text(encoding="utf-8")
        undocumented = []
        for entry in sorted((ROOT / "tools").iterdir()):
            if not entry.is_file() or entry.name in ("__init__.py", "README.md"):
                continue
            rel = f"tools/{entry.name}"
            if f"`{rel}`" not in readme_text:
                undocumented.append(rel)
        self.assertEqual([], undocumented, f"undocumented tools in tools/README.md: {undocumented}")

    def test_search_ignore_excludes_noise_without_hiding_source_trees(self) -> None:
        ignore_path = ROOT / ".ignore"
        self.assertTrue(ignore_path.is_file(), "missing .ignore")
        rules = [
            line.strip()
            for line in ignore_path.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.strip().startswith("#")
        ]

        expected_ignored = (
            "docs/adr/0045-existing-module-reference-alignment.md",
            "tests/fixtures/read_compatibility/sqlite-3.54.0-read-compatibility.db",
            "tests/fuzz/corpus/seed",
            "tests/sqllogictest/official/README.md",
            "tests/compatibility/read-oracle-v1.json",
            "tests/compatibility/read-corpus-v1.json",
            "benchmarks/read-baseline-v1/run-manifest.json",
            "benchmarks/preparation-baseline-v1.json",
        )
        for noisy in expected_ignored:
            self.assertTrue(
                any(self._matches_ignore_rule(noisy, rule) for rule in rules),
                f"expected .ignore to exclude noisy path: {noisy}",
            )

        must_remain_searchable = (
            "src/vm/vm.cpp",
            "include/modern_sqlite/database.hpp",
            "tools/check_engineering_discipline.py",
            "cmake/Format.cmake",
            "docs/codebase-map.md",
            "docs/architecture.md",
            "AGENTS.md",
            "tests/unit/vm/vm_test_support.cpp",
            "tests/compatibility/write_session_sqlite_compatibility.cpp",
            "tests/project/test_engineering_discipline.py",
            "tests/tools/ci_workflow_policy_test.py",
            "tests/performance/read_performance_tool_test.py",
            "benchmarks/read_performance.cpp",
        )
        for critical in must_remain_searchable:
            self.assertFalse(
                any(self._matches_ignore_rule(critical, rule) for rule in rules),
                f".ignore must NOT hide critical file: {critical}",
            )



class SingleCanonicalOwnerGuardTest(unittest.TestCase):
    def test_current_repository_passes_single_canonical_owner_guard(self) -> None:
        self.assertEqual([], check_single_canonical_owners())

    def test_rejects_trivial_error_wrapper_and_duplicate_canonical_helpers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            src = root / "src" / "example"
            src.mkdir(parents=True)
            (src / "bad.cpp").write_text(
                "namespace {\n"
                "[[nodiscard]] Error FooError(ErrorCode code, std::string msg) {\n"
                "  return Error::Create(code, std::move(msg));\n"
                "}\n"
                "[[nodiscard]] bool AsciiEqualNoCase(std::string_view a, std::string_view b) {\n"
                "  return false;\n"
                "}\n"
                "[[nodiscard]] std::string QuoteSqlIdent(std::string_view s) { return {}; }\n"
                "}  // namespace\n",
                encoding="utf-8",
            )
            violations = check_single_canonical_owners(root)
            self.assertEqual(3, len(violations), violations)
            joined = "\n".join(violations)
            self.assertIn("FooError()", joined)
            self.assertIn("AsciiEqualNoCase()", joined)
            self.assertIn("QuoteSqlIdent()", joined)

    def test_allows_domain_formatting_error_helper_and_comments(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            src = root / "src" / "example"
            src.mkdir(parents=True)
            (src / "good.cpp").write_text(
                "// Error Bad(ErrorCode c, std::string m) { return Error::Create(c, std::move(m)); }\n"
                "[[nodiscard]] Error DomainError(std::string detail) {\n"
                '  return Error::Create(ErrorCode::Corruption, "prefix: " + std::move(detail));\n'
                "}\n",
                encoding="utf-8",
            )
            self.assertEqual([], check_single_canonical_owners(root))

    def test_rejects_trivial_error_and_status_wrappers_in_internal_headers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            src = root / "src" / "example"
            src.mkdir(parents=True)
            (src / "bad_internal.hpp").write_text(
                "namespace modern_sqlite::detail {\n"
                "[[nodiscard]] inline Error Misuse(std::string_view msg) noexcept {\n"
                "  return Error::Misuse(msg);\n"
                "}\n"
                "[[nodiscard]] inline Status BadStatus(std::string_view msg) {\n"
                "  return std::unexpected(Error::Create(ErrorCode::Misuse, std::string{msg}));\n"
                "}\n"
                "}  // namespace modern_sqlite::detail\n",
                encoding="utf-8",
            )
            violations = check_single_canonical_owners(root)
            self.assertEqual(2, len(violations), violations)
            joined = "\n".join(violations)
            self.assertIn("bad_internal.hpp", joined)
            self.assertIn("Misuse()", joined)
            self.assertIn("BadStatus()", joined)

    def test_rejects_btree_preprocessor_instrumentation_forks_but_allows_if_constexpr(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            btree = root / "src" / "storage" / "btree"
            btree.mkdir(parents=True)
            (btree / "bad.cpp").write_text(
                "#if MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0\n"
                "int fast() { return 1; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            (btree / "good.cpp").write_text(
                "int fast() {\n"
                "  if constexpr (MODERN_SQLITE_ENABLE_INSTRUMENTATION == 0) { return 1; }\n"
                "  return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            violations = check_single_canonical_owners(root)
            self.assertEqual(1, len(violations), violations)
            self.assertIn("src/storage/btree/bad.cpp:1:", violations[0])
            self.assertIn("if constexpr", violations[0])


if __name__ == "__main__":
    unittest.main()
