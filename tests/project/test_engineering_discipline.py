import pathlib
import shutil
import subprocess
import tempfile
import unittest

from tools.check_engineering_discipline import (
    MAX_INTERNAL_HPP_LINES,
    MAX_PRODUCTION_CPP_LINES,
    MAX_PRODUCTION_FUNCTION_LINES,
    MAX_PRODUCTION_HPP_LINES,
    MAX_TEST_CPP_LINES,
    MAX_TEST_HPP_LINES,
    check_production_function_line_limits,
    check_production_tu_line_limits,
    check_test_tu_line_limits,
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


if __name__ == "__main__":
    unittest.main()
