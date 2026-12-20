import json
import pathlib
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[2]
OPTIMIZATION_CMAKE = (ROOT / "cmake" / "Optimization.cmake").as_posix()


def run_synthetic_cmake(
    cmake_body: str, extra_args: list[str] | None = None
) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = pathlib.Path(tmpdir)
        src = tmp / "src"
        bld = tmp / "bld"
        src.mkdir()
        (src / "CMakeLists.txt").write_text(cmake_body, encoding="utf-8")
        cmd = ["cmake", "-G", "Ninja", "-S", str(src), "-B", str(bld), *(extra_args or [])]
        return subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            check=False,
        )


def make_probe_project(
    *,
    compiler_id: str = "GNU",
    is_msvc: bool = False,
    is_mingw: bool = False,
    build_type: str = "Release",
    lto: bool = False,
    pgo_mode: str = "OFF",
    pgo_dir: str = "${CMAKE_BINARY_DIR}/pgo-profiles",
    coverage: bool = False,
    asan: bool = False,
    clang_tidy: bool = False,
    print_state: bool = False,
) -> str:
    return (
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(OptimizationProbe NONE)\n"
        f"set(CMAKE_CXX_COMPILER_ID \"{compiler_id}\")\n"
        f"set(MSVC {'TRUE' if is_msvc else 'FALSE'})\n"
        f"set(MINGW {'TRUE' if is_mingw else 'FALSE'})\n"
        f"set(CMAKE_BUILD_TYPE \"{build_type}\")\n"
        f"set(MODERN_SQLITE_ENABLE_LTO {'ON' if lto else 'OFF'})\n"
        f"set(MODERN_SQLITE_PGO_MODE \"{pgo_mode}\")\n"
        f"set(MODERN_SQLITE_PGO_PROFILE_DIR \"{pgo_dir}\")\n"
        f"set(MODERN_SQLITE_ENABLE_COVERAGE {'ON' if coverage else 'OFF'})\n"
        f"set(MODERN_SQLITE_ENABLE_ASAN {'ON' if asan else 'OFF'})\n"
        "set(MODERN_SQLITE_ENABLE_UBSAN OFF)\n"
        "set(MODERN_SQLITE_ENABLE_TSAN OFF)\n"
        f"set(MODERN_SQLITE_ENABLE_CLANG_TIDY {'ON' if clang_tidy else 'OFF'})\n"
        f"include([==[{OPTIMIZATION_CMAKE}]==])\n"
        "modern_sqlite_configure_optimization()\n"
        + (
            'message(STATUS "PROBE_PGO_MODE=${_MODERN_SQLITE_PGO_MODE}")\n'
            'message(STATUS "PROBE_PGO_DIR=${_MODERN_SQLITE_PGO_DIR}")\n'
            if print_state
            else ""
        )
    )


class BuildOptimizationPresetsTest(unittest.TestCase):
    def test_lto_and_pgo_presets_are_well_formed(self) -> None:
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
        configure = {p["name"]: p for p in presets["configurePresets"]}
        build = {p["name"]: p for p in presets["buildPresets"]}
        test = {p["name"]: p for p in presets["testPresets"]}

        self.assertIn("release-lto", configure)
        self.assertEqual(
            "ON", configure["release-lto"]["cacheVariables"]["MODERN_SQLITE_ENABLE_LTO"]
        )
        self.assertEqual("release-lto", build["release-lto"]["configurePreset"])
        self.assertEqual("release-lto", test["release-lto"]["configurePreset"])

        self.assertIn("release-pgo-generate", configure)
        self.assertIn("release-pgo-use", configure)
        self.assertEqual(
            configure["release-pgo-generate"]["binaryDir"],
            configure["release-pgo-use"]["binaryDir"],
            "PGO generate and use presets must share binaryDir so GCC .gcda paths match",
        )
        self.assertEqual(
            "GENERATE",
            configure["release-pgo-generate"]["cacheVariables"]["MODERN_SQLITE_PGO_MODE"],
        )
        self.assertEqual(
            "USE",
            configure["release-pgo-use"]["cacheVariables"]["MODERN_SQLITE_PGO_MODE"],
        )
        self.assertIn("modern_sqlite_pgo_trainer", build["release-pgo-generate"]["targets"])
        self.assertEqual("release-pgo-use", build["release-pgo-use"]["configurePreset"])
        self.assertEqual("release-pgo-use", test["release-pgo-use"]["configurePreset"])

    def test_default_build_leaves_optimization_disabled(self) -> None:
        res = run_synthetic_cmake(make_probe_project(print_state=True))
        self.assertEqual(0, res.returncode, res.stderr)
        self.assertIn("PROBE_PGO_MODE=OFF", res.stdout)
        self.assertIn("PROBE_PGO_DIR=", res.stdout)

    def test_invalid_pgo_mode_is_rejected(self) -> None:
        res = run_synthetic_cmake(make_probe_project(pgo_mode="BOGUS"))
        self.assertNotEqual(0, res.returncode)
        self.assertIn("Invalid MODERN_SQLITE_PGO_MODE='BOGUS'", res.stderr)

    def test_empty_profile_dir_is_rejected_for_pgo(self) -> None:
        for mode in ("GENERATE", "USE"):
            with self.subTest(mode=mode):
                res = run_synthetic_cmake(make_probe_project(pgo_mode=mode, pgo_dir=""))
                self.assertNotEqual(0, res.returncode)
                self.assertIn("MODERN_SQLITE_PGO_PROFILE_DIR must not be empty", res.stderr)

    def test_relative_profile_dir_is_normalized_to_binary_dir(self) -> None:
        res = run_synthetic_cmake(
            make_probe_project(
                compiler_id="MSVC",
                is_msvc=True,
                pgo_mode="GENERATE",
                pgo_dir="rel/profiles",
                print_state=True,
            )
        )
        self.assertEqual(0, res.returncode, res.stderr)
        self.assertIn("/bld/rel/profiles", res.stdout)

    def test_conflict_guards_reject_lto_and_pgo_with_analysis_modes(self) -> None:
        cases = [
            ("lto+coverage", dict(lto=True, coverage=True), "COVERAGE"),
            ("lto+asan", dict(lto=True, asan=True), "sanitizers"),
            ("lto+clang_tidy", dict(lto=True, clang_tidy=True), "CLANG_TIDY"),
            ("pgo+coverage", dict(pgo_mode="GENERATE", coverage=True), "COVERAGE"),
            ("pgo+asan", dict(pgo_mode="GENERATE", asan=True), "sanitizers"),
            ("pgo+clang_tidy", dict(pgo_mode="GENERATE", clang_tidy=True), "CLANG_TIDY"),
        ]
        for label, kwargs, expected_msg in cases:
            with self.subTest(case=label):
                res = run_synthetic_cmake(make_probe_project(**kwargs))
                self.assertNotEqual(0, res.returncode)
                self.assertIn(expected_msg, res.stderr)

    def test_msvc_debug_and_lowercase_debug_reject_lto_and_pgo(self) -> None:
        for build_type in ("Debug", "debug"):
            for kwargs in (dict(lto=True), dict(pgo_mode="GENERATE")):
                with self.subTest(build_type=build_type, kwargs=kwargs):
                    res = run_synthetic_cmake(
                        make_probe_project(
                            compiler_id="MSVC",
                            is_msvc=True,
                            build_type=build_type,
                            **kwargs,
                        )
                    )
                    self.assertNotEqual(0, res.returncode)
                    self.assertIn(
                        "require Release or RelWithDebInfo on MSVC",
                        " ".join(res.stderr.split()),
                    )

    def test_mingw_gcc_lto_is_rejected_with_actionable_message(self) -> None:
        res = run_synthetic_cmake(make_probe_project(compiler_id="GNU", is_mingw=True, lto=True))
        self.assertNotEqual(0, res.returncode)
        self.assertIn("PR93967", res.stderr)

    def test_pgo_use_without_profiles_is_rejected_for_all_compilers(self) -> None:
        cases = [
            ("MSVC", dict(compiler_id="MSVC", is_msvc=True), "modern_sqlite_exe.pgd"),
            ("GCC", dict(compiler_id="GNU"), "no .gcda files"),
            ("Clang", dict(compiler_id="Clang"), "default.profdata"),
        ]
        for label, kwargs, expected_msg in cases:
            with self.subTest(compiler=label):
                res = run_synthetic_cmake(make_probe_project(pgo_mode="USE", **kwargs))
                self.assertNotEqual(0, res.returncode)
                self.assertIn(expected_msg, res.stderr)

    def test_optimization_module_protects_installed_exports(self) -> None:
        cmake = (ROOT / "cmake/Optimization.cmake").read_text(encoding="utf-8")
        self.assertIn("$<BUILD_INTERFACE:", cmake)
        self.assertIn("$<$<NOT:$<CONFIG:Debug>>:", cmake)


if __name__ == "__main__":
    unittest.main()
