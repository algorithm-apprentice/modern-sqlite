import ast
import pathlib
import re
import sys
import unittest


class VerificationLayeringTest(unittest.TestCase):
    def setUp(self) -> None:
        self.root = pathlib.Path(__file__).resolve().parents[2]

    @staticmethod
    def quoted_includes(path: pathlib.Path) -> set[str]:
        return set(
            re.findall(
                r'^#include "([^"]+)"',
                path.read_text(encoding="utf-8"),
                flags=re.MULTILINE,
            )
        )

    def test_trace_runner_uses_only_public_application_contracts(self) -> None:
        includes = self.quoted_includes(
            self.root / "tools/modern_sqlite_read_trace.cpp"
        )
        self.assertSetEqual(
            {
                "console_io.hpp",
                "modern_sqlite/base/bytes.hpp",
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
                "modern_sqlite/session/read_session.hpp",
                "modern_sqlite/text/text.hpp",
            },
            includes,
        )
        for include in includes:
            self.assertFalse(include.startswith("src/"), include)
        self.assertFalse(self.quoted_includes(self.root / "tools/console_io.hpp"))

    def test_production_sources_do_not_depend_on_verification_tools(self) -> None:
        forbidden_everywhere = (
            "read_compatibility",
            "libFuzzer",
            "LLVMFuzzer",
            "tests/fuzz",
            "MODERN_SQLITE_PINNED_SQLITE",
            "sqlite3.c",
        )
        api_roots = (
            (self.root / "include/modern_sqlite/api").resolve(),
            (self.root / "src/api").resolve(),
        )
        for source_root in (
            self.root / "include/modern_sqlite",
            self.root / "src",
        ):
            for path in source_root.rglob("*"):
                if path.suffix not in {".h", ".hpp", ".cpp"}:
                    continue
                resolved = path.resolve()
                in_api_layer = any(
                    resolved.is_relative_to(api_root) for api_root in api_roots
                )
                text = path.read_text(encoding="utf-8")
                for token in forbidden_everywhere:
                    self.assertNotIn(token, text, f"{path}: {token}")
                if not in_api_layer:
                    self.assertNotIn("sqlite3", text, f"{path}: sqlite3")

    def test_oracle_tool_uses_only_the_python_standard_library(self) -> None:
        tool = self.root / "tools/read_compatibility.py"
        tree = ast.parse(tool.read_text(encoding="utf-8"), filename=str(tool))
        imported: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                imported.update(alias.name.split(".", 1)[0] for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.level == 0:
                if node.module is not None:
                    imported.add(node.module.split(".", 1)[0])

        self.assertNotIn("sqlite3", imported)
        self.assertTrue(imported)
        for module in imported:
            self.assertIn(module, sys.stdlib_module_names, module)

    def test_performance_tool_uses_only_standard_library_and_local_tools(
        self,
    ) -> None:
        tool = self.root / "tools/read_performance.py"
        tree = ast.parse(tool.read_text(encoding="utf-8"), filename=str(tool))
        imported: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                imported.update(alias.name.split(".", 1)[0] for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.level == 0:
                if node.module is not None:
                    imported.add(node.module.split(".", 1)[0])

        self.assertTrue(imported)
        for module in imported:
            self.assertTrue(
                module in {"read_compatibility", "tools"}
                or module in sys.stdlib_module_names,
                module,
            )

    def test_write_performance_tool_uses_only_standard_library_and_local_tools(
        self,
    ) -> None:
        for filename in ("write_performance.py", "write_performance_v2.py"):
            with self.subTest(filename=filename):
                tool = self.root / "tools" / filename
                tree = ast.parse(
                    tool.read_text(encoding="utf-8"),
                    filename=str(tool),
                )
                imported: set[str] = set()
                for node in ast.walk(tree):
                    if isinstance(node, ast.Import):
                        imported.update(
                            alias.name.split(".", 1)[0]
                            for alias in node.names
                        )
                    elif isinstance(node, ast.ImportFrom) and node.level == 0:
                        if node.module is not None:
                            imported.add(node.module.split(".", 1)[0])

                self.assertTrue(imported)
                for module in imported:
                    self.assertTrue(
                        module in {"read_performance", "tools"}
                        or module in sys.stdlib_module_names,
                        module,
                    )

    def test_fuzz_entry_sources_use_only_the_public_session_boundary(self) -> None:
        read_allowed = {
            "read_fuzz.hpp",
            "../support/private_database.hpp",
            "modern_sqlite/session/read_session.hpp",
            "modern_sqlite/text/text.hpp",
        }
        for relative in (
            "tests/fuzz/read_sql_fuzz.cpp",
            "tests/fuzz/database_image_fuzz.cpp",
        ):
            includes = self.quoted_includes(self.root / relative)
            self.assertTrue(
                includes.issubset(read_allowed), (relative, includes)
            )
            for include in includes:
                self.assertFalse(include.startswith("src/"), (relative, include))

        write_allowed = {
            "write_fuzz.hpp",
            "../support/private_database.hpp",
            "modern_sqlite/session/write_session.hpp",
            "modern_sqlite/text/text.hpp",
        }
        for relative in (
            "tests/fuzz/write_sql_fuzz.cpp",
            "tests/fuzz/write_database_image_fuzz.cpp",
        ):
            includes = self.quoted_includes(self.root / relative)
            self.assertTrue(
                includes.issubset(write_allowed), (relative, includes)
            )
            for include in includes:
                self.assertFalse(include.startswith("src/"), (relative, include))

        fixture_allowed = {
            "windows_fuzz_database.hpp",
            "modern_sqlite/platform/native_vfs.hpp",
            "windows_handle.hpp",
        }
        for relative in (
            "tests/support/private_database.hpp",
            "tests/support/windows_fuzz_database.hpp",
            "tests/support/windows_handle.hpp",
        ):
            includes = self.quoted_includes(self.root / relative)
            self.assertTrue(includes.issubset(fixture_allowed), (relative, includes))

    def test_ordinary_engine_target_has_no_fuzzer_runtime_flags(self) -> None:
        cmake = (self.root / "CMakeLists.txt").read_text(encoding="utf-8")
        ordinary_begin = cmake.index("function(modern_sqlite_add_layer_library target_name)")
        fuzz_begin = cmake.index("if(MODERN_SQLITE_BUILD_FUZZERS)")
        ordinary = cmake[ordinary_begin:fuzz_begin]

        self.assertIn("ALIAS modern_sqlite::modern_sqlite", ordinary)
        self.assertIn("SOURCES ${MODERN_SQLITE_SESSION_SOURCES}", ordinary)
        self.assertNotIn("-fsanitize=fuzzer", ordinary)
        self.assertNotIn("sqlite3", ordinary)
        self.assertIn(
            "target_link_libraries(\n  modern_sqlite_read_trace\n  PRIVATE\n"
            "    modern_sqlite::modern_sqlite\n)",
            cmake,
        )

    def test_write_crash_harness_uses_public_session_and_test_vfs(self) -> None:
        includes = self.quoted_includes(
            self.root
            / "tests/compatibility/write_session_crash_harness.cpp"
        )
        self.assertSetEqual(
            {
                "modern_sqlite/base/bytes.hpp",
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
                "modern_sqlite/session/write_session.hpp",
                "modern_sqlite/text/text.hpp",
                "tests/compatibility/write_session_crash_harness.hpp",
                "tests/unit/pager/write_pager_test_support.hpp",
            },
            includes,
        )
        for include in includes:
            self.assertFalse(include.startswith("src/"), include)


if __name__ == "__main__":
    unittest.main()
