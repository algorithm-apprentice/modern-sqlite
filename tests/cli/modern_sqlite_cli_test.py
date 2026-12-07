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

        # 7. -cmd ".bail on" updates live shell bail state and stops before trailing SQL.
        bail_res = run_cli(
            binary,
            ["-cmd", ".bail on", ":memory:", "SELECT * FROM no_such_table;", "SELECT 999;"],
        )
        assert bail_res.returncode != 0, bail_res
        assert "999" not in bail_res.stdout, f"expected -cmd .bail on to stop early: {bail_res.stdout}"

        # 8. .databases emits clean output with zero stderr errors.
        dbs_res = run_cli(binary, [str(db), ".databases"])
        assert dbs_res.returncode == 0, dbs_res.stderr
        assert dbs_res.stderr == "", f"unexpected stderr from .databases: {dbs_res.stderr!r}"
        assert "main:" in dbs_res.stdout, dbs_res.stdout

        # 9. JSON mode handles +/-Inf floats and binary BLOBs without invalid JSON.
        json_edge = run_cli(
            binary,
            ["-json", ":memory:", "SELECT 9e999 AS pos_inf, -9e999 AS neg_inf, X'0001FF' AS raw_blob;"],
        )
        assert json_edge.returncode == 0, json_edge.stderr
        parsed_edge = json.loads(json_edge.stdout)
        assert len(parsed_edge) == 1
        assert parsed_edge[0]["pos_inf"] == float("inf")
        assert parsed_edge[0]["neg_inf"] == float("-inf")
        assert parsed_edge[0]["raw_blob"] == "\x00\x01\xff"

        # 10. .dump round-trips Inf/-Inf, embedded NUL text, generated columns,
        #     AUTOINCREMENT sqlite_sequence, and filtered table indexes/triggers.
        dump_src = pathlib.Path(td) / "dump_src.db"
        setup_dump = run_cli(
            binary,
            [
                str(dump_src),
                "CREATE TABLE auto_t(id INTEGER PRIMARY KEY AUTOINCREMENT, note TEXT, f REAL);"
                "INSERT INTO auto_t(id, note, f) VALUES (5, 'a'||char(0)||'b', 9e999), "
                "(6, 'cr'||char(13)||char(10)||'lf'||char(13)||'end', -9e999);"
                "CREATE INDEX idx_auto_note ON auto_t(note);"
                "CREATE TABLE log_t(msg TEXT);"
                "CREATE TRIGGER trg_auto AFTER INSERT ON auto_t BEGIN INSERT INTO log_t VALUES('ins'); END;"
                "CREATE TABLE gen_t(a INT, b INT GENERATED ALWAYS AS (a * 2) VIRTUAL, "
                "c INT GENERATED ALWAYS AS (a * 3) STORED);",
                "INSERT INTO gen_t(a) VALUES (7);",
                "INSERT INTO auto_t(id, note, f) VALUES (8, 'tmp', 0.0); DELETE FROM auto_t WHERE id = 8;",
            ],
        )
        assert setup_dump.returncode == 0, setup_dump.stderr

        full_dump = run_cli(binary, [str(dump_src), ".dump"])
        assert full_dump.returncode == 0, full_dump.stderr
        assert "sqlite_sequence" in full_dump.stdout, full_dump.stdout
        assert "9.0e999" in full_dump.stdout, full_dump.stdout
        assert "char(0)" in full_dump.stdout, full_dump.stdout
        assert "char(13)" in full_dump.stdout, full_dump.stdout
        assert "char(10)" in full_dump.stdout, full_dump.stdout

        dump_dst = pathlib.Path(td) / "dump_dst.db"
        restore_full = run_cli(binary, [str(dump_dst)], stdin_text=full_dump.stdout)
        assert restore_full.returncode == 0, f"restore failed: {restore_full.stderr}\n{full_dump.stdout}"

        verify_full = run_cli(
            binary,
            [
                str(dump_dst),
                "INSERT INTO auto_t(note, f) VALUES ('next', 1.0);"
                "SELECT id, hex(note), f FROM auto_t ORDER BY id;",
                "SELECT a, b, c FROM gen_t;",
            ],
        )
        assert verify_full.returncode == 0, verify_full.stderr
        lines = verify_full.stdout.splitlines()
        assert lines[0].startswith("5|610062|"), lines
        assert lines[1].startswith("6|63720D0A6C660D656E64|"), f"CR/LF corrupted on dump restore: {lines}"
        assert lines[2].startswith("9|6E657874|"), f"AUTOINCREMENT sequence not preserved: {lines}"
        assert lines[3] == "7|14|21", f"generated columns restore mismatch: {lines}"

        # Filtered .dump TABLE keeps attached index and trigger.
        filtered_dump = run_cli(binary, [str(dump_src), ".dump auto_t"])
        assert filtered_dump.returncode == 0, filtered_dump.stderr
        assert "CREATE INDEX idx_auto_note" in filtered_dump.stdout, filtered_dump.stdout
        assert "CREATE TRIGGER trg_auto" in filtered_dump.stdout, filtered_dump.stdout
        assert "CREATE TABLE gen_t" not in filtered_dump.stdout, filtered_dump.stdout

        # 11. Comment preceding a dot-command works cleanly, and non-bail multi-statement continues.
        comment_dot = run_cli(
            binary,
            [str(db)],
            stdin_text="-- leading SQL comment\n.tables\nSELECT bad_syntax(; SELECT 42;\n.quit\n",
        )
        assert "items" in comment_dot.stdout, comment_dot.stdout
        assert "42" in comment_dot.stdout, comment_dot.stdout

        # 12. .read recursion cap prevents stack overflow and native quoted paths preserve backslashes.
        self_read = pathlib.Path(td) / "loop.sql"
        self_read.write_text(f'.read "{str(self_read)}"\n', encoding="utf-8")
        loop_res = run_cli(binary, [":memory:"], stdin_text=f'.read "{str(self_read)}"\n')
        assert loop_res.returncode != 0
        assert "recursion depth" in loop_res.stderr, loop_res.stderr

        # 13. Invalid boolean toggles, missing option args, '--', custom CSV separator, and UTF-8 box alignment.
        bad_bool = run_cli(binary, [":memory:", ".headers maybe"])
        assert bad_bool.returncode != 0 and "invalid boolean" in bad_bool.stderr, bad_bool

        missing_arg = run_cli(binary, ["-separator"])
        assert missing_arg.returncode != 0 and "missing argument" in missing_arg.stderr, missing_arg

        csv_sep = run_cli(
            binary,
            ["-csv", "-separator", ";", ":memory:", "SELECT 'a;b', 'plain';"],
        )
        assert csv_sep.returncode == 0 and csv_sep.stdout.strip() == '"a;b";plain', csv_sep.stdout

        box_utf8 = run_cli(
            binary,
            ["-box", ":memory:", "SELECT 'h'||char(233)||'llo' AS col1, 'a'||char(10)||'b' AS col2;"],
        )
        assert box_utf8.returncode == 0, box_utf8.stderr
        box_lines = box_utf8.stdout.splitlines()
        borders = [line for line in box_lines if line.startswith("+")]
        assert len(borders) == 3 and len(set(borders)) == 1, box_utf8.stdout
        assert borders[0] == "+-------+------+", f"expected UTF-8 codepoint width 5 for héllo: {borders[0]}"
        assert "a b" in box_utf8.stdout, box_utf8.stdout

        # 14. '--' terminates option parsing so DB paths/args after '--' are not treated as flags.
        dash_db = pathlib.Path(td) / "-dash.db"
        dash_res = run_cli(binary, ["--", str(dash_db), "SELECT 77;"])
        assert dash_res.returncode == 0 and dash_res.stdout.strip() == "77", dash_res

        # 15. Failed CREATE TRIGGER in non-bail mode skips entire trigger atomically (no body execution or stray END commit).
        trg_fail = run_cli(
            binary,
            [
                ":memory:",
                "CREATE TABLE log(x INT); BEGIN;"
                "CREATE TRIGGER bad_trg AFTER INSERT ON no_such_table BEGIN "
                "INSERT INTO log VALUES (1); INSERT INTO log VALUES (2); END;"
                "SELECT count(*) FROM log; ROLLBACK;",
            ],
        )
        assert trg_fail.stdout.strip() == "0", f"failed trigger leaked body execution: {trg_fail.stdout!r} {trg_fail.stderr!r}"
        assert "cannot commit" not in trg_fail.stderr.lower(), trg_fail.stderr

        # 16. .tables/.indexes/.schema do not leak internal queries or Run Time when .echo/.timer are on.
        quiet_meta = run_cli(
            binary,
            [str(db)],
            stdin_text=".echo on\n.timer on\n.tables\n.schema items\n.quit\n",
        )
        assert quiet_meta.returncode == 0, quiet_meta.stderr
        assert "sqlite_schema" not in quiet_meta.stdout, quiet_meta.stdout
        assert "Run Time:" not in quiet_meta.stdout, quiet_meta.stdout

    return 0


if __name__ == "__main__":
    sys.exit(main())
