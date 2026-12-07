#!/usr/bin/env python3
"""End-to-end CLI tests for the modern-sqlite interactive/batch shell."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import tempfile


def run_cli(binary: str, args: list[str], stdin_text: str | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [binary, *args],
        input=stdin_text,
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=False,
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parsed = parser.parse_args()
    binary = parsed.binary

    # 1. Version & help flags.
    ver = run_cli(binary, ["-version"])
    assert ver.returncode == 0 and "3.54.0" in ver.stdout, f"version failed: {ver}"
    hlp = run_cli(binary, ["-help"])
    assert hlp.returncode == 0 and "Usage: modern-sqlite" in hlp.stdout, f"help failed: {hlp}"

    with tempfile.TemporaryDirectory() as td:
        db = pathlib.Path(td) / "cli_test.db"

        # 2. Populate DB via trailing SQL and query in JSON mode.
        r = run_cli(
            binary,
            [
                "-json",
                str(db),
                "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, score REAL);"
                "INSERT INTO items VALUES (1, 'alpha', 9.5), (2, NULL, 4.0);"
                "SELECT id, name, score FROM items ORDER BY id;",
            ],
        )
        assert r.returncode == 0, f"json query failed: {r.stderr}"
        data = json.loads(r.stdout)
        assert data == [
            {"id": 1, "name": "alpha", "score": 9.5},
            {"id": 2, "name": None, "score": 4},
        ], f"unexpected json output: {data}"

        # 3. CSV + header + nullvalue + box + column modes.
        csv_res = run_cli(
            binary,
            ["-csv", "-header", "-nullvalue", "N/A", str(db), "SELECT id, name FROM items ORDER BY id;"],
        )
        assert csv_res.returncode == 0, csv_res.stderr
        assert csv_res.stdout.splitlines() == ["id,name", "1,alpha", "2,N/A"], csv_res.stdout

        box_res = run_cli(binary, ["-box", str(db), "SELECT id, name FROM items WHERE id = 1;"])
        assert box_res.returncode == 0, box_res.stderr
        assert "+----+" in box_res.stdout and "alpha" in box_res.stdout, box_res.stdout

        # 4. Multi-line stdin + dot commands (.tables, .schema, .mode, .dump, .read).
        script_file = pathlib.Path(td) / "extra.sql"
        script_file.write_text("INSERT INTO items VALUES (3, 'gamma', 7.25);\n", encoding="utf-8")

        stdin_script = "\n".join(
            [
                ".tables",
                ".schema items",
                f".read \"{script_file.as_posix()}\"",
                ".mode list",
                ".separator :",
                "SELECT id, name",
                "FROM items",
                "WHERE id = 3;",
                ".quit",
            ]
        ) + "\n"
        pipe_res = run_cli(binary, [str(db)], stdin_text=stdin_script)
        assert pipe_res.returncode == 0, pipe_res.stderr
        assert "items" in pipe_res.stdout
        assert "CREATE TABLE items" in pipe_res.stdout
        assert "3:gamma" in pipe_res.stdout

        # 5. .dump round-trip into a brand-new database.
        dump_res = run_cli(binary, [str(db), ".dump"])
        assert dump_res.returncode == 0, dump_res.stderr
        assert "BEGIN TRANSACTION;" in dump_res.stdout and "COMMIT;" in dump_res.stdout

        db2 = pathlib.Path(td) / "restored.db"
        restore_res = run_cli(binary, [str(db2)], stdin_text=dump_res.stdout)
        assert restore_res.returncode == 0, restore_res.stderr
        check_res = run_cli(binary, [str(db2), "SELECT count(*) FROM items;"])
        assert check_res.returncode == 0 and check_res.stdout.strip() == "3", check_res.stdout

        # 6. -readonly rejects writes and -bail returns non-zero exit code.
        ro_res = run_cli(binary, ["-readonly", "-bail", str(db), "INSERT INTO items VALUES (9, 'x', 1);"])
        assert ro_res.returncode != 0, "expected readonly write to fail"

    return 0


if __name__ == "__main__":
    sys.exit(main())
