import pathlib
import re
import unittest

from tools.check_engineering_discipline import (
    LAYER_ALLOWED_DEPS,
    check_architecture_dag,
    collect_transitive_includes,
)


class ArchitectureDagTest(unittest.TestCase):
    def _assert_acyclic(self, graph: dict[str, set[str]]) -> None:
        visited: dict[str, int] = {}

        def dfs(node: str) -> None:
            visited[node] = 1
            for dep in graph.get(node, set()):
                if dep == node:
                    continue
                state = visited.get(dep, 0)
                self.assertNotEqual(state, 1, f"cycle detected involving {node} -> {dep}")
                if state == 0:
                    dfs(dep)
            visited[node] = 2

        for node in graph:
            if visited.get(node, 0) == 0:
                dfs(node)

    def test_include_graph_and_source_registration_match_layer_dag(self) -> None:
        self.assertEqual([], check_architecture_dag())

    def test_policy_layer_dag_is_strictly_acyclic(self) -> None:
        self._assert_acyclic(LAYER_ALLOWED_DEPS)

    def test_cmake_layer_targets_form_acyclic_dag_matching_policy(self) -> None:
        root = pathlib.Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")

        block_re = re.compile(
            r"modern_sqlite_add_layer_library\(\s*"
            r"(?P<target>\w+)\s+"
            r"ALIAS\s+modern_sqlite::(?P<alias>\w+)\s+"
            r"SOURCES\s+\$\{(?P<sources>\w+)\}"
            r"(?:\s+PUBLIC_DEPS\s+(?P<deps>[^)]+))?\s*\)",
            re.MULTILINE,
        )
        alias_to_layer = {
            "modern_sqlite": "session",
        }
        graph: dict[str, set[str]] = {}
        target_names: dict[str, str] = {}
        for match in block_re.finditer(cmake):
            alias = match.group("alias")
            layer = alias_to_layer.get(alias, alias)
            sources = match.group("sources")
            self.assertEqual(
                f"MODERN_SQLITE_{layer.upper()}_SOURCES",
                sources,
                f"CMake layer '{layer}' must use MODERN_SQLITE_{layer.upper()}_SOURCES",
            )
            raw_deps = match.group("deps") or ""
            deps = {
                alias_to_layer.get(d, d)
                for d in re.findall(r"modern_sqlite::(\w+)", raw_deps)
            }
            graph[layer] = deps
            target_names[layer] = match.group("target")

        expected_layers = {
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
        self.assertSetEqual(expected_layers, set(graph.keys()))

        # Verify every CMake edge is permitted by LAYER_ALLOWED_DEPS (the umbrella
        # `modern_sqlite` target also links `diagnostics` for backwards-compatible
        # consumers, while `src/session` sources remain prohibited from including it).
        for layer, deps in graph.items():
            self.assertNotIn(layer, deps, f"self-dependency on {layer}")
            allowed = set(LAYER_ALLOWED_DEPS[layer])
            if layer == "session":
                allowed.add("diagnostics")
            self.assertTrue(
                deps.issubset(allowed),
                f"CMake layer '{layer}' links disallowed deps: {deps - allowed}",
            )

        self._assert_acyclic(graph)

        # Verify MODERN_SQLITE_ENGINE_SOURCES and MODERN_SQLITE_LOWER_LAYER_TARGETS completeness.
        engine_match = re.search(
            r"set\(\s*MODERN_SQLITE_ENGINE_SOURCES\s+(?P<body>[^)]+)\)",
            cmake,
            re.MULTILINE,
        )
        self.assertIsNotNone(engine_match)
        engine_vars = set(re.findall(r"\$\{(\w+)\}", engine_match.group("body")))
        self.assertSetEqual(
            {f"MODERN_SQLITE_{layer.upper()}_SOURCES" for layer in expected_layers},
            engine_vars,
        )

        lower_match = re.search(
            r"set\(\s*MODERN_SQLITE_LOWER_LAYER_TARGETS\s+(?P<body>[^)]+)\)",
            cmake,
            re.MULTILINE,
        )
        self.assertIsNotNone(lower_match)
        lower_targets = set(lower_match.group("body").split())
        self.assertSetEqual(
            {target_names[layer] for layer in expected_layers - {"session"}},
            lower_targets,
        )

    def test_session_public_headers_transitively_exclude_bytecode_and_storage_internals(self) -> None:
        forbidden_fragments = (
            "include/modern_sqlite/bytecode/",
            "include/modern_sqlite/format/",
            "include/modern_sqlite/pager/",
            "include/modern_sqlite/storage/",
            "include/modern_sqlite/temporary_storage/temporary_storage.hpp",
        )
        for header_rel in (
            "include/modern_sqlite/session/read_session.hpp",
            "include/modern_sqlite/session/write_session.hpp",
        ):
            transitive, _system_headers, errors = collect_transitive_includes(header_rel)
            self.assertEqual([], errors)
            for dep in sorted(transitive):
                for fragment in forbidden_fragments:
                    self.assertNotIn(
                        fragment,
                        dep,
                        f"{header_rel} transitively pulls forbidden header {dep}",
                    )


if __name__ == "__main__":
    unittest.main()
