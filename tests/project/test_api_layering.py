import pathlib
import re
import unittest


class ApiLayeringTest(unittest.TestCase):
    def test_c_api_header_is_pure_c_without_engine_includes(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        header = (root / "include/modern_sqlite/api/sqlite3.h").read_text(
            encoding="utf-8"
        )
        quoted = set(re.findall(r'^#include "([^"]+)"', header, flags=re.MULTILINE))
        self.assertEqual(set(), quoted)
        angled = set(re.findall(r"^#include <([^>]+)>", header, flags=re.MULTILINE))
        self.assertSetEqual({"stdarg.h", "stddef.h", "stdint.h"}, angled)

    def test_api_sources_depend_only_on_public_session_and_runtime_contracts(
        self,
    ) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        api_dir = root / "src/api"
        allowed_prefixes = (
            "modern_sqlite/api/",
            "modern_sqlite/base/",
            "modern_sqlite/platform/",
            "modern_sqlite/runtime/",
            "modern_sqlite/session/",
            "modern_sqlite/text/",
        )
        local_headers = {p.name for p in api_dir.iterdir() if p.suffix == ".hpp"}
        for source in sorted(api_dir.iterdir()):
            if source.suffix not in {".hpp", ".cpp"}:
                continue
            includes = set(
                re.findall(
                    r'^#include "([^"]+)"',
                    source.read_text(encoding="utf-8"),
                    flags=re.MULTILINE,
                )
            )
            for include in includes:
                if include in local_headers:
                    continue
                self.assertTrue(
                    include.startswith(allowed_prefixes),
                    f"{source}: forbidden include {include}",
                )


if __name__ == "__main__":
    unittest.main()
