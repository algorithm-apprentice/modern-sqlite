#!/usr/bin/env python3
"""Verify installed modern_sqlite prefix as an external consumer.

Performs five independent checks against a relocated copy of an install prefix
(staged either from `--build-dir` via `cmake --install` or from `--install-prefix`):

1. Cross-platform structural & relocatability verification of `modern-sqlite.pc`
   (verifying `${pcfiledir}` expands to the relocated prefix, libdir, and includedir even on
   Windows where `pkg-config` may not be installed).
2. External CMake consumer (`examples/`) built with `find_package(modern_sqlite CONFIG REQUIRED)`
   verifying both strict C++23 (`modern_sqlite::modern_sqlite`) and strict C11
   (`modern_sqlite::c_api_shared` / `modern_sqlite::c_api`) compilation, linking, and execution.
3. Pure C-only CMake consumer (`project(... LANGUAGES C)`) verifying `modern_sqlite::c_api_shared`
   requires no C++ toolchain when the shared C API library is installed.
4. External `pkg-config modern-sqlite` C11 consumer build and run on Unix (asserting
   `pkg-config --variable=prefix modern-sqlite` matches the relocated prefix).
5. Standalone self-containment compilation of every installed public header under
   `<prefix>/include/modern_sqlite/` using only `-I<prefix>/include` (strict C++23 for all headers
   and strict C11 for all `.h` headers).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXAMPLES_DIR = ROOT / "examples"


def run_checked(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    label: str = "",
) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd is not None else None,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        header = f"[{label}] " if label else ""
        sys.stderr.write(f"{header}command failed (rc={proc.returncode}): {' '.join(cmd)}\n")
        if proc.stdout:
            sys.stderr.write(f"--- stdout ---\n{proc.stdout}\n")
        if proc.stderr:
            sys.stderr.write(f"--- stderr ---\n{proc.stderr}\n")
        raise RuntimeError(f"{header}command failed with exit code {proc.returncode}")
    return proc


def read_cmake_cache(cache_path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    if not cache_path.is_file():
        return values
    for raw_line in cache_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("//") or "=" not in line:
            continue
        lhs, rhs = line.split("=", 1)
        if ":" in lhs:
            key = lhs.split(":", 1)[0]
            values[key] = rhs
    return values


def is_msvc_compiler(compiler: str) -> bool:
    name = Path(compiler).name.lower()
    return name in {"cl", "cl.exe"}


def find_pc_file(prefix: Path) -> Path | None:
    matches = sorted(prefix.rglob("modern-sqlite.pc"))
    return matches[0] if matches else None


def discover_libdirs(prefix: Path) -> list[Path]:
    dirs: list[Path] = []
    pc_file = find_pc_file(prefix)
    if pc_file is not None and pc_file.parent.name == "pkgconfig":
        dirs.append(pc_file.parent.parent)
    for candidate in ("lib", "lib64"):
        p = prefix / candidate
        if p.is_dir() and p not in dirs:
            dirs.append(p)
    return dirs


def verify_pc_file_structure(prefix: Path) -> None:
    pc_file = find_pc_file(prefix)
    if pc_file is None:
        raise RuntimeError(f"modern-sqlite.pc not found under {prefix}")

    variables: dict[str, str] = {"pcfiledir": pc_file.parent.as_posix()}
    for raw_line in pc_file.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" in line and ":" not in line.split("=", 1)[0]:
            key, val = line.split("=", 1)
            variables[key.strip()] = val.strip()

    raw_prefix = variables.get("prefix", "")
    if "${pcfiledir}/.." not in raw_prefix:
        raise RuntimeError(
            f"modern-sqlite.pc prefix is not relocatable via ${{pcfiledir}}: {raw_prefix!r}"
        )

    def _expand(value: str) -> str:
        result = value
        for _ in range(8):
            changed = False
            for k, v in variables.items():
                token = f"${{{k}}}"
                if token in result:
                    result = result.replace(token, v)
                    changed = True
            if not changed:
                break
        return result

    resolved_prefix = Path(_expand(raw_prefix)).resolve()
    expected_prefix = prefix.resolve()
    if resolved_prefix != expected_prefix:
        raise RuntimeError(
            f"modern-sqlite.pc expanded prefix {resolved_prefix} != relocated prefix {expected_prefix}"
        )

    resolved_libdir = Path(_expand(variables.get("libdir", ""))).resolve()
    resolved_includedir = Path(_expand(variables.get("includedir", ""))).resolve()
    if not resolved_libdir.is_dir():
        raise RuntimeError(f"modern-sqlite.pc expanded libdir does not exist: {resolved_libdir}")
    if not (resolved_includedir / "modern_sqlite" / "api" / "sqlite3.h").is_file():
        raise RuntimeError(
            f"modern-sqlite.pc expanded includedir missing sqlite3.h: {resolved_includedir}"
        )
    print(f"  [PASS] modern-sqlite.pc relocatable structure verified ({raw_prefix})")


def runtime_env_for_prefix(prefix: Path) -> dict[str, str]:
    env = os.environ.copy()
    is_win = platform.system() == "Windows"
    if is_win:
        extra = [str(prefix / "bin")] + [str(d) for d in discover_libdirs(prefix)]
        env["PATH"] = os.pathsep.join(extra + [env.get("PATH", "")])
    elif platform.system() == "Darwin":
        libdirs = [str(d) for d in discover_libdirs(prefix)]
        existing = env.get("DYLD_LIBRARY_PATH", "")
        if libdirs:
            joined = ":".join(libdirs)
            env["DYLD_LIBRARY_PATH"] = f"{joined}:{existing}" if existing else joined
    else:
        libdirs = [str(d) for d in discover_libdirs(prefix)]
        existing = env.get("LD_LIBRARY_PATH", "")
        if libdirs:
            joined = ":".join(libdirs)
            env["LD_LIBRARY_PATH"] = f"{joined}:{existing}" if existing else joined
    return env


def locate_built_executable(build_dir: Path, target: str, build_type: str) -> Path:
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    direct = build_dir / f"{target}{exe_suffix}"
    if direct.is_file():
        return direct
    multi = build_dir / build_type / f"{target}{exe_suffix}"
    if multi.is_file():
        return multi
    raise RuntimeError(f"Built executable not found: {direct} or {multi}")


def verify_cmake_examples(
    prefix: Path,
    work_dir: Path,
    *,
    build_type: str,
    c_compiler: str | None,
    cxx_compiler: str | None,
    generator: str | None,
) -> tuple[str, str]:
    build_dir = work_dir / "examples-build"
    cfg_cmd = [
        "cmake",
        "-S",
        str(EXAMPLES_DIR),
        "-B",
        str(build_dir),
        f"-DCMAKE_PREFIX_PATH={prefix}",
        f"-DCMAKE_BUILD_TYPE={build_type}",
    ]
    if generator:
        cfg_cmd.extend(["-G", generator])
    if c_compiler:
        cfg_cmd.append(f"-DCMAKE_C_COMPILER={c_compiler}")
    if cxx_compiler:
        cfg_cmd.append(f"-DCMAKE_CXX_COMPILER={cxx_compiler}")

    run_checked(cfg_cmd, label="examples-configure")
    run_checked(
        ["cmake", "--build", str(build_dir), "--config", build_type, "--parallel"],
        label="examples-build",
    )

    env = runtime_env_for_prefix(prefix)
    for target, expected in (
        ("cpp23_embedded_quickstart", "cpp23_embedded_quickstart: ok"),
        ("c11_embedded_quickstart", "c11_embedded_quickstart: ok"),
    ):
        binary = locate_built_executable(build_dir, target, build_type)
        proc = run_checked([str(binary)], env=env, label=f"examples-run:{target}")
        if expected not in proc.stdout:
            raise RuntimeError(
                f"Expected '{expected}' in {target} stdout, got: {proc.stdout!r}"
            )
        print(f"  [PASS] find_package example {target}: {proc.stdout.strip()}")

    cache = read_cmake_cache(build_dir / "CMakeCache.txt")
    resolved_c = c_compiler or cache.get("CMAKE_C_COMPILER", "")
    resolved_cxx = cxx_compiler or cache.get("CMAKE_CXX_COMPILER", "")
    if not resolved_c or not resolved_cxx:
        raise RuntimeError("Failed to determine C/C++ compilers from examples CMakeCache.txt")
    return resolved_c, resolved_cxx


def verify_pure_c_cmake_consumer(
    prefix: Path,
    work_dir: Path,
    *,
    build_type: str,
    c_compiler: str,
    generator: str | None,
) -> None:
    targets_files = list(prefix.rglob("modern_sqliteTargets.cmake"))
    if not targets_files:
        raise RuntimeError(f"modern_sqliteTargets.cmake not found under {prefix}")
    if "modern_sqlite::c_api_shared" not in targets_files[0].read_text(encoding="utf-8"):
        print("  [SKIP] pure C-only CMake consumer skipped (shared C API not installed)")
        return

    src_dir = work_dir / "c-only-src"
    build_dir = work_dir / "c-only-build"
    src_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(EXAMPLES_DIR / "c11_embedded_quickstart.c", src_dir / "main.c")
    (src_dir / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(modern_sqlite_c_only LANGUAGES C)\n"
        "find_package(modern_sqlite CONFIG REQUIRED)\n"
        "add_executable(c_only_app main.c)\n"
        "target_link_libraries(c_only_app PRIVATE modern_sqlite::c_api_shared)\n"
        "set_target_properties(c_only_app PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)\n",
        encoding="utf-8",
    )
    cfg_cmd = [
        "cmake",
        "-S",
        str(src_dir),
        "-B",
        str(build_dir),
        f"-DCMAKE_PREFIX_PATH={prefix}",
        f"-DCMAKE_BUILD_TYPE={build_type}",
        f"-DCMAKE_C_COMPILER={c_compiler}",
    ]
    if generator:
        cfg_cmd.extend(["-G", generator])

    run_checked(cfg_cmd, label="c-only-configure")
    run_checked(
        ["cmake", "--build", str(build_dir), "--config", build_type, "--parallel"],
        label="c-only-build",
    )
    binary = locate_built_executable(build_dir, "c_only_app", build_type)
    proc = run_checked([str(binary)], env=runtime_env_for_prefix(prefix), label="c-only-run")
    if "c11_embedded_quickstart: ok" not in proc.stdout:
        raise RuntimeError(f"Unexpected pure C consumer stdout: {proc.stdout!r}")
    print(f"  [PASS] pure C-only find_package consumer: {proc.stdout.strip()}")


def verify_pkg_config(
    prefix: Path,
    work_dir: Path,
    c_compiler: str,
    *,
    require_pkg_config: bool,
) -> None:
    if platform.system() == "Windows" or is_msvc_compiler(c_compiler):
        print("  [SKIP] pkg-config check skipped on Windows")
        return
    pkg_config = shutil.which("pkg-config")
    if not pkg_config:
        if require_pkg_config:
            raise RuntimeError("pkg-config binary not found on PATH (--require-pkg-config set)")
        print("  [SKIP] pkg-config binary not found on PATH")
        return

    pc_file = find_pc_file(prefix)
    if pc_file is None:
        raise RuntimeError(f"modern-sqlite.pc not found under {prefix}")

    env = runtime_env_for_prefix(prefix)
    existing_pc = env.get("PKG_CONFIG_PATH", "")
    pc_dir = str(pc_file.parent)
    env["PKG_CONFIG_PATH"] = f"{pc_dir}{os.pathsep}{existing_pc}" if existing_pc else pc_dir

    pc_prefix_raw = run_checked(
        [pkg_config, "--variable=prefix", "modern-sqlite"],
        env=env,
        label="pkg-config-prefix",
    ).stdout.strip()
    if Path(pc_prefix_raw).resolve() != prefix.resolve():
        raise RuntimeError(
            f"pkg-config --variable=prefix returned {pc_prefix_raw!r}, expected {prefix.resolve()}"
        )

    cflags = shlex.split(
        run_checked([pkg_config, "--cflags", "modern-sqlite"], env=env, label="pkg-config-cflags").stdout
    )
    libs = shlex.split(
        run_checked([pkg_config, "--libs", "modern-sqlite"], env=env, label="pkg-config-libs").stdout
    )
    out_bin = work_dir / "pkg_config_c11_quickstart"
    cmd = [c_compiler, "-std=c11", str(EXAMPLES_DIR / "c11_embedded_quickstart.c")]
    cmd.extend(cflags)
    cmd.extend(libs)
    for libdir in discover_libdirs(prefix):
        cmd.append(f"-Wl,-rpath,{libdir}")
    cmd.extend(["-o", str(out_bin)])
    run_checked(cmd, env=env, label="pkg-config-build")
    proc = run_checked([str(out_bin)], env=env, label="pkg-config-run")
    if "c11_embedded_quickstart: ok" not in proc.stdout:
        raise RuntimeError(f"Unexpected pkg-config example stdout: {proc.stdout!r}")
    print(f"  [PASS] pkg-config C11 example (relocated): {proc.stdout.strip()}")


def select_msvc_cxx23_flag(cxx_compiler: str, scratch: Path) -> str:
    probe_cpp = scratch / "probe_cxx23.cpp"
    probe_obj = scratch / "probe_cxx23.obj"
    probe_cpp.write_text(
        "#include <expected>\n"
        "static_assert(_MSVC_LANG >= 202302L);\n"
        "int probe() { return 0; }\n",
        encoding="utf-8",
    )
    for flag in ("/std:c++23", "/std:c++23preview"):
        proc = subprocess.run(
            [cxx_compiler, "/nologo", "/c", "/EHsc", flag, f"/Fo{probe_obj}", str(probe_cpp)],
            capture_output=True,
            text=True,
            check=False,
        )
        combined = proc.stdout + proc.stderr
        if proc.returncode == 0 and "D9002" not in combined:
            return flag
    return "/std:c++latest"


def verify_standalone_headers(
    prefix: Path,
    work_dir: Path,
    c_compiler: str,
    cxx_compiler: str,
) -> None:
    include_root = prefix / "include"
    ms_include = include_root / "modern_sqlite"
    if not ms_include.is_dir():
        raise RuntimeError(f"Installed headers directory missing: {ms_include}")

    is_win = platform.system() == "Windows"
    use_msvc_cxx = is_msvc_compiler(cxx_compiler)
    use_msvc_c = is_msvc_compiler(c_compiler)
    headers = sorted(p for p in ms_include.rglob("*") if p.is_file() and p.suffix in {".h", ".hpp"})
    if not headers:
        raise RuntimeError(f"No headers found under {ms_include}")

    scratch = work_dir / "header-checks"
    scratch.mkdir(parents=True, exist_ok=True)
    msvc_cxx23_flag = select_msvc_cxx23_flag(cxx_compiler, scratch) if use_msvc_cxx else ""
    jobs: list[tuple[str, list[str]]] = []

    for idx, header in enumerate(headers):
        rel = header.relative_to(include_root).as_posix()
        if is_win and rel == "modern_sqlite/platform/posix_vfs.hpp":
            continue
        if not is_win and rel == "modern_sqlite/platform/windows_vfs.hpp":
            continue

        cxx_tu = scratch / f"hdr_{idx}.cpp"
        cxx_tu.write_text(
            f"#include <{rel}>\nint modern_sqlite_hdr_check_{idx}(void) {{ return 0; }}\n",
            encoding="utf-8",
        )
        if use_msvc_cxx:
            cxx_obj = scratch / f"hdr_{idx}.obj"
            cxx_cmd = [
                cxx_compiler,
                "/nologo",
                "/c",
                msvc_cxx23_flag,
                "/EHsc",
                "/W4",
                "/WX",
                "/permissive-",
                "/Zc:__cplusplus",
                "/utf-8",
                "/DNOMINMAX",
                "/DWIN32_LEAN_AND_MEAN",
                f"/I{include_root}",
                f"/Fo{cxx_obj}",
                str(cxx_tu),
            ]
        else:
            cxx_cmd = [
                cxx_compiler,
                "-std=c++23",
                "-fsyntax-only",
                "-Wall",
                "-Wextra",
                "-Wpedantic",
                "-Werror",
                f"-I{include_root}",
                str(cxx_tu),
            ]
            if is_win:
                cxx_cmd.extend(["-DNOMINMAX", "-DWIN32_LEAN_AND_MEAN"])
        jobs.append((f"C++23:{rel}", cxx_cmd))

        if header.suffix == ".h":
            c_tu = scratch / f"hdr_{idx}.c"
            c_tu.write_text(
                f"#include <{rel}>\nint modern_sqlite_c_hdr_check_{idx}(void) {{ return 0; }}\n",
                encoding="utf-8",
            )
            if use_msvc_c:
                c_obj = scratch / f"hdr_{idx}_c.obj"
                c_cmd = [
                    c_compiler,
                    "/nologo",
                    "/c",
                    "/TC",
                    "/std:c11",
                    "/W4",
                    "/WX",
                    f"/I{include_root}",
                    f"/Fo{c_obj}",
                    str(c_tu),
                ]
            else:
                c_cmd = [
                    c_compiler,
                    "-std=c11",
                    "-fsyntax-only",
                    "-Wall",
                    "-Wextra",
                    "-Wpedantic",
                    "-Werror",
                    f"-I{include_root}",
                    str(c_tu),
                ]
            jobs.append((f"C11:{rel}", c_cmd))

    def _compile(item: tuple[str, list[str]]) -> str:
        label, cmd = item
        run_checked(cmd, label=label)
        return label

    max_workers = min(8, max(1, os.cpu_count() or 2))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        futures = [pool.submit(_compile, job) for job in jobs]
        for fut in futures:
            fut.result()

    print(f"  [PASS] standalone header self-containment: {len(jobs)} checks passed (0 warnings)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--build-dir", type=Path, help="Existing CMake build directory to install")
    group.add_argument("--install-prefix", type=Path, help="Already-installed prefix directory")
    parser.add_argument("--build-type", default=None, help="Consumer CMake build type (auto-detected)")
    parser.add_argument("--c-compiler", default=None, help="Explicit C compiler path")
    parser.add_argument("--cxx-compiler", default=None, help="Explicit C++ compiler path")
    parser.add_argument("--generator", default="Ninja" if shutil.which("ninja") else None)
    parser.add_argument("--skip-pkg-config", action="store_true")
    parser.add_argument("--require-pkg-config", action="store_true")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="modern-sqlite-consumer-") as tmp:
        work_dir = Path(tmp)
        c_compiler = args.c_compiler
        cxx_compiler = args.cxx_compiler
        build_type = args.build_type

        if args.build_dir is not None:
            build_dir = args.build_dir.resolve()
            cache = read_cmake_cache(build_dir / "CMakeCache.txt")
            if c_compiler is None:
                c_compiler = cache.get("CMAKE_C_COMPILER")
            if cxx_compiler is None:
                cxx_compiler = cache.get("CMAKE_CXX_COMPILER")
            if build_type is None:
                build_type = cache.get("CMAKE_BUILD_TYPE") or "Release"
            staged = work_dir / "staged-install"
            run_checked(
                [
                    "cmake",
                    "--install",
                    str(build_dir),
                    "--config",
                    build_type,
                    "--prefix",
                    str(staged),
                ],
                label="cmake-install",
            )
            prefix = work_dir / "relocated-install"
            shutil.move(str(staged), str(prefix))
            print(f"  [PASS] cmake --install + relocation succeeded into {prefix}")
        else:
            if build_type is None:
                build_type = "Release"
            prefix = work_dir / "relocated-install"
            shutil.copytree(args.install_prefix.resolve(), prefix, symlinks=True)
            print(f"  [PASS] copied install prefix to relocated path {prefix}")

        if c_compiler is None and cxx_compiler and is_msvc_compiler(cxx_compiler):
            c_compiler = cxx_compiler

        verify_pc_file_structure(prefix)

        resolved_c, resolved_cxx = verify_cmake_examples(
            prefix,
            work_dir,
            build_type=build_type,
            c_compiler=c_compiler,
            cxx_compiler=cxx_compiler,
            generator=args.generator,
        )
        verify_pure_c_cmake_consumer(
            prefix,
            work_dir,
            build_type=build_type,
            c_compiler=resolved_c,
            generator=args.generator,
        )
        if not args.skip_pkg_config:
            verify_pkg_config(
                prefix,
                work_dir,
                resolved_c,
                require_pkg_config=args.require_pkg_config,
            )
        verify_standalone_headers(prefix, work_dir, resolved_c, resolved_cxx)

    print("All install-tree consumer and standalone header checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
