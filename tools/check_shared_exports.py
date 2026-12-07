#!/usr/bin/env python3
"""Verify that the shared C API library exports exclusively public sqlite3_* symbols."""

from __future__ import annotations

import pathlib
import struct
import subprocess
import sys

ALLOWED_NON_API_EXACT = {
    "_init",
    "_fini",
    "_edata",
    "_end",
    "__bss_start",
    "__bss_start__",
    "__bss_end__",
    "__end__",
    "_GLOBAL_OFFSET_TABLE_",
    "__dso_handle",
    "__TMC_END__",
    "__gmon_start__",
}

ALLOWED_SANITIZER_PREFIXES = (
    "__asan_",
    "__ubsan_",
    "__sancov_",
    "__lsan_",
    "__tsan_",
    "__msan_",
    "__sanitizer_",
    "___asan_",
    "___ubsan_",
    "___sancov_",
    "___lsan_",
    "___tsan_",
    "___sanitizer_",
)


def list_pe_exports(path: pathlib.Path) -> list[str]:
    data = path.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise RuntimeError(f"not a PE image: {path}")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise RuntimeError(f"missing PE signature: {path}")
    coff_off = pe_off + 4
    num_sections = struct.unpack_from("<H", data, coff_off + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff_off + 16)[0]
    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    # DataDirectory[0] = Export Table RVA & Size
    dd_off = opt_off + (112 if magic == 0x20B else 96)
    exp_rva, exp_size = struct.unpack_from("<II", data, dd_off)
    if exp_rva == 0 or exp_size == 0:
        return []

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        off = sec_off + i * 40
        vsize, vrva, rsize, rptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((vrva, max(vsize, rsize), rptr))

    def rva_to_off(rva: int) -> int:
        for vrva, span, rptr in sections:
            if vrva <= rva < vrva + span:
                return rptr + (rva - vrva)
        raise RuntimeError(f"unmapped RVA 0x{rva:x}")

    exp_off = rva_to_off(exp_rva)
    num_names = struct.unpack_from("<I", data, exp_off + 24)[0]
    if num_names == 0:
        return []
    names_rva = struct.unpack_from("<I", data, exp_off + 32)[0]
    names_off = rva_to_off(names_rva)
    exports: list[str] = []
    for i in range(num_names):
        name_rva = struct.unpack_from("<I", data, names_off + i * 4)[0]
        s_off = rva_to_off(name_rva)
        end = data.index(b"\x00", s_off)
        exports.append(data[s_off:end].decode("ascii", errors="replace"))
    return exports


def list_unix_exports(path: pathlib.Path) -> list[str]:
    if sys.platform == "darwin":
        cmd = ["nm", "-gU", "--defined-only", str(path)]
    else:
        cmd = ["nm", "-D", "--defined-only", str(path)]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        if sys.platform == "darwin":
            # Fallback for macOS nm variants without --defined-only
            proc = subprocess.run(["nm", "-gU", str(path)], capture_output=True, text=True, check=True)
        else:
            raise subprocess.CalledProcessError(proc.returncode, cmd, proc.stdout, proc.stderr)
    exports: list[str] = []
    for line in proc.stdout.splitlines():
        parts = line.split()
        if not parts:
            continue
        sym = parts[-1]
        if sys.platform == "darwin" and sym.startswith("_"):
            sym = sym[1:]
        # Strip ELF version suffixes like @@Base
        sym = sym.split("@", 1)[0]
        if sym:
            exports.append(sym)
    return exports


def is_allowed_symbol(sym: str) -> bool:
    if sym.startswith("sqlite3_"):
        return True
    if sym in ALLOWED_NON_API_EXACT:
        return True
    return any(sym.startswith(prefix) for prefix in ALLOWED_SANITIZER_PREFIXES)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <shared-library-path>", file=sys.stderr)
        return 2
    lib_path = pathlib.Path(sys.argv[1])
    if not lib_path.is_file():
        print(f"shared library not found: {lib_path}", file=sys.stderr)
        return 2
    if lib_path.suffix.lower() == ".dll":
        exports = list_pe_exports(lib_path)
    else:
        exports = list_unix_exports(lib_path)

    sqlite3_syms = [s for s in exports if s.startswith("sqlite3_")]
    if len(sqlite3_syms) < 50:
        print(f"expected >= 50 sqlite3_* exports in {lib_path}, found {len(sqlite3_syms)}",
              file=sys.stderr)
        return 1

    leaked = sorted({s for s in exports if not is_allowed_symbol(s)})
    if leaked:
        preview = "\n  ".join(leaked[:30])
        print(
            f"shared C API library {lib_path} leaked {len(leaked)} non-public symbol(s):\n"
            f"  {preview}",
            file=sys.stderr,
        )
        return 1

    print(f"Verified {len(sqlite3_syms)} public sqlite3_* exports and 0 leaked symbols in {lib_path.name}.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
