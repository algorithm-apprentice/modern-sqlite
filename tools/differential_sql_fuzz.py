#!/usr/bin/env python3
"""Modern SQLite 3.54 differential SQL fuzzer against live Python sqlite3.

Generates randomized workloads covering modern SQLite 3.54 features not present in
the 2008 sqllogictest corpus (window functions, CTEs, RIGHT/FULL/parenthesized
joins, mixed storage classes & collations, UPSERT/RETURNING, foreign keys,
triggers, savepoints, REINDEX, INDEXED BY/NOT INDEXED, STRICT, generated
columns, JSON1/JSON5), executes each against live sqlite3 to produce an exact
oracle sqllogictest script, and verifies 100% agreement in Modern SQLite.
"""

from __future__ import annotations

import argparse
import math
import os
import pathlib
import random
import sqlite3
import subprocess
import sys
import tempfile


def parse_version_tuple(raw: str) -> tuple[int, ...]:
    parts = [part.strip() for part in raw.split(".")]
    if not parts or any(not part.isdigit() for part in parts):
        raise ValueError(f"invalid version string: {raw!r}")
    return tuple(int(part) for part in parts)


def child_subprocess_env() -> dict[str, str]:
    # Strip LD_PRELOAD so preloading a pinned libsqlite3.so for the Python oracle
    # never leaks into the Modern SQLite runner child process.
    return {k: v for k, v in os.environ.items() if k != "LD_PRELOAD"}


def sql_lit(val: object) -> str:
    if val is None:
        return "NULL"
    if isinstance(val, bytes):
        return "X'" + val.hex() + "'"
    if isinstance(val, str):
        return "'" + val.replace("'", "''") + "'"
    return str(val)


def fmt_cell(con: sqlite3.Connection, val: object) -> str:
    if val is None:
        return "NULL"
    if isinstance(val, bytes):
        text = val.decode("latin1")
    elif isinstance(val, float):
        if math.isnan(val) or math.isinf(val):
            return "NULL"
        text = con.execute("SELECT CAST(? AS TEXT)", (val,)).fetchone()[0]
    else:
        text = str(val)
    if text == "":
        return "(empty)"
    return "".join(ch if 0x20 <= ord(ch) <= 0x7E else "@" for ch in text)


def run_oracle_and_diff(
    runner: pathlib.Path, name: str, items: list[tuple[str, str, str]]
) -> bool:
    con = sqlite3.connect(":memory:")
    lines: list[str] = []
    for kind, sql, sort_mode in items:
        try:
            cur = con.execute(sql)
            rows = cur.fetchall() if cur.description else None
            if kind == "stmt" and (rows is None or len(cur.description) == 0):
                lines.extend(["statement ok", sql, ""])
            else:
                ncols = len(cur.description)
                lines.extend([f"query {'T' * ncols} {sort_mode}", sql, "----"])
                fmt_rows = [[fmt_cell(con, c) for c in row] for row in rows]
                if sort_mode == "rowsort":
                    fmt_rows.sort()
                for row in fmt_rows:
                    lines.extend(row)
                lines.append("")
        except Exception as exc:
            lines.extend([f"# sqlite3 err: {exc}", "statement error", sql, ""])

    with tempfile.NamedTemporaryFile(
        "w", suffix=".test", delete=False, encoding="utf-8"
    ) as tf:
        tf.write("\n".join(lines))
        tmp_path = pathlib.Path(tf.name)
    try:
        proc = subprocess.run(
            [str(runner), "--file", str(tmp_path)],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
            env=child_subprocess_env(),
        )
    finally:
        tmp_path.unlink(missing_ok=True)
    print(f"[{name:28s}] rc={proc.returncode} {proc.stdout.strip()}")
    if proc.returncode != 0:
        for line in proc.stderr.splitlines()[:40]:
            print(f"  {line}", file=sys.stderr)
    return proc.returncode == 0


def build_window_suite(rng: random.Random, count: int) -> list[tuple[str, str, str]]:
    items: list[tuple[str, str, str]] = [
        (
            "stmt",
            "CREATE TABLE t1(id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE, c REAL)",
            "nosort",
        ),
        ("stmt", "CREATE INDEX idx_t1_a ON t1(a)", "nosort"),
    ]
    for i in range(1, 26):
        a = rng.choice([None, -5, 0, 1, 2, 3, 5, 10])
        b = rng.choice([None, "", "Alpha", "alpha", "Beta", "BETA ", "gamma"])
        c = rng.choice([None, -2.5, 0.0, 1.5, 3.25])
        items.append(
            (
                "stmt",
                f"INSERT INTO t1 VALUES({i}, {sql_lit(a)}, {sql_lit(b)}, {sql_lit(c)})",
                "nosort",
            )
        )
    win_funcs = [
        "ROW_NUMBER()",
        "RANK()",
        "DENSE_RANK()",
        "NTILE(3)",
        "PERCENT_RANK()",
        "CUME_DIST()",
        "SUM(a)",
        "COUNT(*)",
        "COUNT(a)",
        "MIN(a)",
        "MAX(a)",
        "TOTAL(a)",
        "SUM(a) FILTER (WHERE id % 2 = 0)",
        "COUNT(b) FILTER (WHERE a IS NOT NULL)",
        "LAG(a, 1, -99)",
        "LEAD(a, 2, -88)",
        "FIRST_VALUE(a)",
        "LAST_VALUE(a)",
        "NTH_VALUE(a, 2)",
    ]
    parts = ["", "PARTITION BY a", "PARTITION BY b", "PARTITION BY a % 3"]
    ords = [
        "",
        "ORDER BY id",
        "ORDER BY a ASC, id ASC",
        "ORDER BY a DESC NULLS LAST, id ASC",
        "ORDER BY b COLLATE NOCASE, id",
    ]
    frames = [
        "",
        "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW",
        "ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING",
        "ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING",
        "ROWS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING",
        "ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING EXCLUDE CURRENT ROW",
        "ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE TIES",
        "ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE GROUP",
        "RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW",
        "RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE GROUP",
        "RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE TIES",
        "GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING",
        "GROUPS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE TIES",
    ]
    rank_fns = {
        "ROW_NUMBER()",
        "RANK()",
        "DENSE_RANK()",
        "NTILE(3)",
        "PERCENT_RANK()",
        "CUME_DIST()",
    }
    for _ in range(count):
        fn = rng.choice(win_funcs)
        p = rng.choice(parts)
        o = rng.choice(ords)
        fr = rng.choice(frames) if o else ""
        if fn in rank_fns or fn.startswith(("LAG", "LEAD")):
            fr = ""
            if not o:
                o = "ORDER BY id"
        over = " ".join(x for x in (p, o, fr) if x)
        items.append(
            ("query", f"SELECT id, {fn} OVER ({over}) AS w FROM t1 ORDER BY id", "nosort")
        )
    return items


def build_mixed_types_suite(rng: random.Random, count: int) -> list[tuple[str, str, str]]:
    items: list[tuple[str, str, str]] = [
        (
            "stmt",
            "CREATE TABLE m1(id INTEGER PRIMARY KEY, k, v TEXT COLLATE NOCASE, r TEXT COLLATE RTRIM)",
            "nosort",
        ),
        (
            "stmt",
            "CREATE TABLE m2(id INTEGER PRIMARY KEY, k, v TEXT COLLATE NOCASE, r TEXT COLLATE RTRIM)",
            "nosort",
        ),
        ("stmt", "CREATE TABLE m3(k, tag TEXT)", "nosort"),
        ("stmt", "CREATE INDEX idx_m1_k ON m1(k)", "nosort"),
        ("stmt", "CREATE INDEX idx_m1_kv ON m1(k DESC, v ASC)", "nosort"),
        ("stmt", "CREATE INDEX idx_m1_r ON m1(r)", "nosort"),
        ("stmt", "CREATE INDEX idx_m2_k ON m2(k)", "nosort"),
        ("stmt", "CREATE VIEW v_m1_in AS SELECT id, k, v FROM m1 WHERE k IN (0, 1, 'a', NULL)", "nosort"),
    ]
    vals = [
        None, 0, -1, 1, 2, -9223372036854775808, 9223372036854775807,
        0.0, 1.0, 1.5, -1.5, "0", "1", "1.0", "a", "A", "a ", "A  ", "b", "",
        b"", b"\x00\x01", b"a",
    ]
    for i in range(1, 41):
        k = rng.choice(vals)
        v = rng.choice([None, "", "a", "A", "a ", "b", "B", "ab", "AB"])
        r = rng.choice([None, "", "x", "x ", "x   ", "X", "y "])
        items.append(
            ("stmt", f"INSERT INTO m1 VALUES({i}, {sql_lit(k)}, {sql_lit(v)}, {sql_lit(r)})", "nosort")
        )
    for i in range(1, 31):
        k = rng.choice(vals)
        v = rng.choice([None, "", "a", "A", "b", "B"])
        r = rng.choice([None, "x", "x  ", "X", "y"])
        items.append(
            ("stmt", f"INSERT INTO m2 VALUES({i}, {sql_lit(k)}, {sql_lit(v)}, {sql_lit(r)})", "nosort")
        )
    for _ in range(15):
        items.append(
            ("stmt", f"INSERT INTO m3 VALUES({sql_lit(rng.choice(vals))}, {sql_lit(rng.choice([None, 'p', 'q']))})", "nosort")
        )

    probes = [None, 0, 1, 1.0, "1", "a", "A", "x", "x  ", b"a"]
    ops = ["=", "!=", "<", "<=", ">", ">=", "IS", "IS NOT"]
    for _ in range(count):
        kind = rng.choice(["scan", "join", "paren_join", "group", "distinct", "between", "in", "setop", "corr", "view"])
        if kind == "scan":
            op = rng.choice(ops)
            p = sql_lit(rng.choice(probes))
            col = rng.choice(["k", "v", "r"])
            hint = rng.choice(["", "NOT INDEXED", "INDEXED BY idx_m1_k", "INDEXED BY idx_m1_kv", "INDEXED BY idx_m1_r"])
            order = rng.choice(["", "ORDER BY k ASC, id ASC", "ORDER BY k DESC NULLS FIRST, id", "ORDER BY v ASC NULLS LAST, id"])
            lim = rng.choice(["", "LIMIT 5", "LIMIT 5 OFFSET 3"])
            sm = "nosort" if order else "rowsort"
            items.append(("query", f"SELECT id, typeof(k), k, v, r FROM m1 {hint} WHERE {col} {op} {p} {order} {lim}", sm))
        elif kind == "join":
            j = rng.choice(["INNER JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])
            op = rng.choice(["=", "IS"])
            items.append(("query", f"SELECT m1.id, m2.id, typeof(m1.k), typeof(m2.k) FROM m1 {j} m2 ON m1.k {op} m2.k", "rowsort"))
        elif kind == "paren_join":
            j1 = rng.choice(["INNER JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])
            j2 = rng.choice(["INNER JOIN", "LEFT JOIN"])
            items.append(("query", f"SELECT m1.id, m2.id, m3.tag FROM m1 {j1} (m2 {j2} m3 ON m2.k = m3.k) ON m1.k = m2.k", "rowsort"))
        elif kind == "group":
            c = rng.choice(["k", "v", "r"])
            items.append(("query", f"SELECT {c}, typeof({c}), COUNT(*), COUNT(k), MIN(id), MAX(id) FROM m1 GROUP BY {c}", "rowsort"))
        elif kind == "distinct":
            c = rng.choice(["k", "v", "r", "k, v"])
            items.append(("query", f"SELECT DISTINCT {c} FROM m1", "rowsort"))
        elif kind == "between":
            a, b = sql_lit(rng.choice(probes)), sql_lit(rng.choice(probes))
            neg = rng.choice(["", "NOT "])
            items.append(("query", f"SELECT id, k FROM m1 WHERE k {neg}BETWEEN {a} AND {b}", "rowsort"))
        elif kind == "in":
            neg = rng.choice(["", "NOT "])
            sub = rng.choice(["(SELECT k FROM m2)", "(SELECT k FROM m2 WHERE k IS NOT NULL)", "(0, 1, '1', NULL)", "()"])
            items.append(("query", f"SELECT id, k FROM m1 WHERE k {neg}IN {sub}", "rowsort"))
        elif kind == "setop":
            op = rng.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
            c = rng.choice(["k", "v", "r"])
            items.append(("query", f"SELECT {c} FROM m1 {op} SELECT {c} FROM m2", "rowsort"))
        elif kind == "view":
            items.append(("query", "SELECT v_m1_in.id, m2.id FROM v_m1_in LEFT JOIN m2 ON v_m1_in.k = m2.k", "rowsort"))
        else:
            items.append(
                (
                    "query",
                    "SELECT m1.id, (SELECT COUNT(*) FROM m2 WHERE m2.k = m1.k), "
                    "EXISTS(SELECT 1 FROM m2 WHERE m2.r = m1.r) FROM m1",
                    "rowsort",
                )
            )
    return items


def build_stateful_dml_suite(rng: random.Random, steps: int) -> list[tuple[str, str, str]]:
    items: list[tuple[str, str, str]] = [
        ("stmt", "PRAGMA foreign_keys = ON", "nosort"),
        ("stmt", "CREATE TABLE p(id INTEGER PRIMARY KEY, code TEXT UNIQUE COLLATE NOCASE, n INT CHECK(n >= 0))", "nosort"),
        ("stmt", "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INT REFERENCES p(id) ON DELETE SET NULL ON UPDATE CASCADE, tag TEXT, val INT DEFAULT 1)", "nosort"),
        ("stmt", "CREATE TABLE log(seq INTEGER PRIMARY KEY AUTOINCREMENT, ev TEXT)", "nosort"),
        ("stmt", "CREATE INDEX idx_c_pid ON c(pid)", "nosort"),
        ("stmt", "CREATE INDEX idx_c_tag ON c(tag COLLATE NOCASE)", "nosort"),
        ("stmt", "CREATE TRIGGER tr_p_bi BEFORE INSERT ON p WHEN NEW.n = 999 BEGIN SELECT RAISE(ABORT, 'blocked999'); END", "nosort"),
        ("stmt", "CREATE TRIGGER tr_p_ai AFTER INSERT ON p BEGIN INSERT INTO log(ev) VALUES('p+:' || NEW.id || ':' || NEW.code); END", "nosort"),
        ("stmt", "CREATE TRIGGER tr_p_au AFTER UPDATE OF code ON p BEGIN INSERT INTO log(ev) VALUES('pu:' || OLD.code || '->' || NEW.code); END", "nosort"),
        ("stmt", "CREATE TRIGGER tr_c_ad AFTER DELETE ON c BEGIN INSERT INTO log(ev) VALUES('c-:' || OLD.id); END", "nosort"),
    ]
    codes = ["aa", "AA", "bb", "BB", "cc", "dd", "ee", "ff"]
    sp_depth = 0
    for _ in range(steps):
        act = rng.choice([
            "ins_p", "ins_p_conflict", "upsert_p", "upd_p", "del_p",
            "ins_c", "upd_c", "del_c", "sp_open", "sp_close", "reindex",
        ])
        if act == "ins_p":
            items.append(("stmt", f"INSERT INTO p VALUES({rng.randint(1, 8)}, {sql_lit(rng.choice(codes))}, {rng.choice([-1, 0, 1, 5, 10, 999])})", "nosort"))
        elif act == "ins_p_conflict":
            conf = rng.choice(["OR IGNORE", "OR REPLACE", "OR ABORT"])
            items.append(("stmt", f"INSERT {conf} INTO p VALUES({rng.randint(1, 8)}, {sql_lit(rng.choice(codes))}, {rng.choice([0, 2, 7, -1])})", "nosort"))
        elif act == "upsert_p":
            pid, code, n = rng.randint(1, 8), rng.choice(codes), rng.choice([1, 3, 8])
            if rng.random() < 0.5:
                items.append(("stmt", f"INSERT INTO p VALUES({pid}, {sql_lit(code)}, {n}) ON CONFLICT(id) DO UPDATE SET n = p.n + excluded.n WHERE excluded.n > 0 RETURNING id, code, n", "rowsort"))
            else:
                items.append(("stmt", f"INSERT INTO p VALUES({pid}, {sql_lit(code)}, {n}) ON CONFLICT(code) DO NOTHING RETURNING id, code", "rowsort"))
        elif act == "upd_p":
            pid = rng.randint(1, 8)
            if rng.random() < 0.4:
                items.append(("stmt", f"UPDATE p SET id = id + 10 WHERE id = {pid}", "nosort"))
            else:
                items.append(("stmt", f"UPDATE p SET code = {sql_lit(rng.choice(codes))}, n = n + 1 WHERE id = {pid}", "nosort"))
        elif act == "del_p":
            items.append(("stmt", f"DELETE FROM p WHERE id = {rng.randint(1, 18)}", "nosort"))
        elif act == "ins_c":
            pid = rng.choice([None, 1, 2, 3, 4, 5, 11, 12, 99])
            items.append(("stmt", f"INSERT INTO c VALUES({rng.randint(1, 15)}, {sql_lit(pid)}, {sql_lit(rng.choice([None, 't1', 'T1', 't2']))}, {rng.randint(0, 20)})", "nosort"))
        elif act == "upd_c":
            items.append(("stmt", f"UPDATE c SET val = val + 2 WHERE id = {rng.randint(1, 15)} RETURNING id, pid, val", "rowsort"))
        elif act == "del_c":
            items.append(("stmt", f"DELETE FROM c WHERE id = {rng.randint(1, 15)} RETURNING id, tag", "rowsort"))
        elif act == "sp_open" and sp_depth < 3:
            sp_depth += 1
            items.append(("stmt", f"SAVEPOINT sp{sp_depth}", "nosort"))
        elif act == "sp_close" and sp_depth > 0:
            if rng.random() < 0.5:
                items.append(("stmt", f"ROLLBACK TO sp{sp_depth}", "nosort"))
            items.append(("stmt", f"RELEASE sp{sp_depth}", "nosort"))
            sp_depth -= 1
        elif act == "reindex":
            tgt = rng.choice(["", "NOCASE", "p", "c", "idx_c_pid", "idx_c_tag"])
            items.append(("stmt", f"REINDEX {tgt}".strip(), "nosort"))

    while sp_depth > 0:
        items.append(("stmt", f"RELEASE sp{sp_depth}", "nosort"))
        sp_depth -= 1

    items.extend([
        ("query", "SELECT id, code, n FROM p ORDER BY id", "nosort"),
        ("query", "SELECT id, pid, tag, val FROM c ORDER BY id", "nosort"),
        ("query", "SELECT id, pid FROM c INDEXED BY idx_c_pid ORDER BY pid, id", "nosort"),
        ("query", "SELECT id, tag FROM c INDEXED BY idx_c_tag ORDER BY tag COLLATE NOCASE, id", "nosort"),
        ("query", "SELECT seq, ev FROM log ORDER BY seq", "nosort"),
        ("query", "PRAGMA integrity_check", "nosort"),
        ("query", "PRAGMA foreign_key_check", "rowsort"),
    ])
    return items


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    parser.add_argument("--seeds", type=int, default=3, help="Number of random seeds per suite")
    parser.add_argument("--queries-per-seed", type=int, default=300)
    parser.add_argument(
        "--min-sqlite-version",
        default=None,
        help="Minimum required Python sqlite3 oracle version (e.g. 3.54.0)",
    )
    args = parser.parse_args()

    if not args.runner.is_file():
        print(f"error: runner not found: {args.runner}", file=sys.stderr)
        return 2

    if args.min_sqlite_version is not None:
        try:
            min_ver = parse_version_tuple(args.min_sqlite_version)
        except ValueError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        if sqlite3.sqlite_version_info < min_ver:
            print(
                f"error: Python sqlite3 oracle version {sqlite3.sqlite_version} is older than "
                f"required {args.min_sqlite_version}",
                file=sys.stderr,
            )
            return 2

    print(f"Differential fuzz oracle: SQLite {sqlite3.sqlite_version}")
    all_ok = True
    for idx in range(args.seeds):
        seed = 20261205 + idx * 101
        rng = random.Random(seed)
        all_ok &= run_oracle_and_diff(
            args.runner, f"windows_seed_{seed}", build_window_suite(rng, args.queries_per_seed)
        )
        all_ok &= run_oracle_and_diff(
            args.runner, f"mixed_types_seed_{seed}", build_mixed_types_suite(rng, args.queries_per_seed)
        )
        all_ok &= run_oracle_and_diff(
            args.runner, f"stateful_dml_seed_{seed}", build_stateful_dml_suite(rng, 150)
        )
    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
