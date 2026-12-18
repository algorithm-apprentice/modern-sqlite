import pathlib
import re
import unittest


class BytecodeLayeringTest(unittest.TestCase):
    def test_public_header_depends_only_on_direct_contracts(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        expected_includes = {
            "include/modern_sqlite/bytecode/descriptors.hpp": {
                "modern_sqlite/runtime/sql_value.hpp",
            },
            "include/modern_sqlite/bytecode/instructions.hpp": {
                "modern_sqlite/bytecode/descriptors.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
            },
            "include/modern_sqlite/bytecode/program.hpp": {
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/bytecode/descriptors.hpp",
                "modern_sqlite/bytecode/instructions.hpp",
                "modern_sqlite/runtime/result_column_metadata.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
            },
        }
        for rel_path, expected in expected_includes.items():
            header = (root / rel_path).read_text(encoding="utf-8")
            includes = set(
                re.findall(r'^#include "([^"]+)"', header, flags=re.MULTILINE)
            )
            self.assertSetEqual(expected, includes, rel_path)

    def test_source_does_not_reach_into_upper_or_storage_layers(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        bytecode_dir = root / "src/bytecode"
        sources = sorted(
            list(bytecode_dir.glob("*.cpp")) + list(bytecode_dir.glob("*.hpp"))
        )
        self.assertTrue(sources)
        forbidden_prefixes = (
            "modern_sqlite/api/",
            "modern_sqlite/binder/",
            "modern_sqlite/catalog/",
            "modern_sqlite/diagnostics/",
            "modern_sqlite/format/",
            "modern_sqlite/pager/",
            "modern_sqlite/planner/",
            "modern_sqlite/platform/",
            "modern_sqlite/session/",
            "modern_sqlite/storage/",
            "modern_sqlite/syntax/",
            "modern_sqlite/vm/",
            "../api/",
            "../binder/",
            "../catalog/",
            "../diagnostics/",
            "../format/",
            "../pager/",
            "../planner/",
            "../platform/",
            "../session/",
            "../storage/",
            "../syntax/",
            "../vm/",
        )
        for source_path in sources:
            source = source_path.read_text(encoding="utf-8")
            includes = set(
                re.findall(r'^#include "([^"]+)"', source, flags=re.MULTILINE)
            )
            for include in includes:
                self.assertFalse(
                    include.startswith(forbidden_prefixes),
                    f"{source_path.name}: {include}",
                )


if __name__ == "__main__":
    unittest.main()
