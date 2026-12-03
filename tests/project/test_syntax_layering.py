import pathlib
import re
import unittest


class SyntaxLayeringTest(unittest.TestCase):
    def test_ast_header_depends_only_on_completed_lower_layers(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        header = (root / "include/modern_sqlite/syntax/ast.hpp").read_text(
            encoding="utf-8"
        )
        includes = set(
            re.findall(r'^#include "([^"]+)"', header, flags=re.MULTILINE)
        )
        self.assertSetEqual(
            {
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/text/text.hpp",
            },
            includes,
        )

    def test_parser_header_depends_only_on_syntax_prerequisites(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        header = (root / "include/modern_sqlite/syntax/parser.hpp").read_text(
            encoding="utf-8"
        )
        includes = set(
            re.findall(r'^#include "([^"]+)"', header, flags=re.MULTILINE)
        )
        self.assertSetEqual(
            {
                "modern_sqlite/syntax/ast.hpp",
                "modern_sqlite/syntax/lexer.hpp",
            },
            includes,
        )

    def test_sources_do_not_reach_into_upper_or_storage_layers(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        syntax_dir = root / "src/syntax"
        sources = sorted(
            list(syntax_dir.glob("*.cpp")) + list(syntax_dir.glob("*.hpp"))
        )
        self.assertTrue(sources)
        forbidden_prefixes = (
            "modern_sqlite/api/",
            "modern_sqlite/binder/",
            "modern_sqlite/bytecode/",
            "modern_sqlite/catalog/",
            "modern_sqlite/diagnostics/",
            "modern_sqlite/format/",
            "modern_sqlite/lowering/",
            "modern_sqlite/optimizer/",
            "modern_sqlite/pager/",
            "modern_sqlite/planner/",
            "modern_sqlite/platform/",
            "modern_sqlite/runtime/",
            "modern_sqlite/session/",
            "modern_sqlite/storage/",
            "modern_sqlite/temporary_storage/",
            "modern_sqlite/transaction/",
            "modern_sqlite/vm/",
            "../api/",
            "../binder/",
            "../bytecode/",
            "../catalog/",
            "../diagnostics/",
            "../format/",
            "../lowering/",
            "../optimizer/",
            "../pager/",
            "../planner/",
            "../platform/",
            "../runtime/",
            "../session/",
            "../storage/",
            "../temporary_storage/",
            "../transaction/",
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
