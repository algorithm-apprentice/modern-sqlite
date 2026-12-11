import pathlib
import re
import unittest


class SessionLayeringTest(unittest.TestCase):
    def test_public_header_exposes_only_direct_session_contracts(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        expected_by_header = {
            "read_session.hpp": {
                "modern_sqlite/base/bytes.hpp",
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/platform/vfs.hpp",
                "modern_sqlite/runtime/result_column_metadata.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
                "modern_sqlite/temporary_storage/options.hpp",
                "modern_sqlite/text/text.hpp",
            },
            "write_session.hpp": {
                "modern_sqlite/base/bytes.hpp",
                "modern_sqlite/base/result.hpp",
                "modern_sqlite/platform/vfs.hpp",
                "modern_sqlite/runtime/collation.hpp",
                "modern_sqlite/runtime/function_registry.hpp",
                "modern_sqlite/runtime/result_column_metadata.hpp",
                "modern_sqlite/runtime/sql_value.hpp",
                "modern_sqlite/runtime/virtual_table.hpp",
                "modern_sqlite/temporary_storage/options.hpp",
                "modern_sqlite/text/text.hpp",
            },
        }
        for name, expected in expected_by_header.items():
            header = (
                root / f"include/modern_sqlite/session/{name}"
            ).read_text(encoding="utf-8")
            includes = set(
                re.findall(r'^#include "([^"]+)"', header, flags=re.MULTILINE)
            )
            self.assertSetEqual(expected, includes)

    def test_lower_layers_do_not_depend_on_session(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        top_level_api_headers = {
            (root / "include/modern_sqlite/database.hpp").resolve(),
            (root / "include/modern_sqlite/connection_pool.hpp").resolve(),
        }
        roots = (root / "include/modern_sqlite", root / "src")
        for source_root in roots:
            for path in source_root.rglob("*"):
                if path.suffix not in {".hpp", ".cpp"}:
                    continue
                if "session" in path.parts or "api" in path.parts or path.resolve() in top_level_api_headers:
                    continue
                text = path.read_text(encoding="utf-8")
                self.assertNotIn("modern_sqlite/session/", text, str(path))

    def test_session_source_does_not_reach_into_future_layers(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        session_dir = root / "src/session"
        for source in sorted(session_dir.iterdir()):
            if source.suffix not in {".hpp", ".cpp"}:
                continue
            includes = set(
                re.findall(
                    r'^#include "([^"]+)"',
                    source.read_text(encoding="utf-8"),
                    flags=re.MULTILINE,
                )
            )
            forbidden_prefixes = (
                "modern_sqlite/api/",
                "modern_sqlite/database.hpp",
                "modern_sqlite/connection_pool.hpp",
                "modern_sqlite/compatibility/",
                "modern_sqlite/diagnostics/",
                "modern_sqlite/performance/",
                "modern_sqlite/verification/",
            )
            for include in includes:
                self.assertFalse(include.startswith(forbidden_prefixes), f"{source}: {include}")


if __name__ == "__main__":
    unittest.main()
