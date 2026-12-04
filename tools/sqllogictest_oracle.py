#!/usr/bin/env python3
"""Differential SQLite oracle verifier and corpus generator for sqllogictest (.test) files."""

from __future__ import annotations

import argparse
import hashlib
import math
import pathlib
import random
import sqlite3
import sys


def split_sql_statements(sql: str) -> list[str]:
    stmts: list[str] = []
    buf: list[str] = []
    for line in sql.splitlines(keepends=True):
        buf.append(line)
        candidate = "".join(buf)
        if sqlite3.complete_statement(candidate):
            if candidate.strip():
                stmts.append(candidate)
            buf = []
    tail = "".join(buf).strip()
    if tail:
        stmts.append(tail)
    return stmts


def format_cell(val: object, col_type: str) -> str:
    if val is None:
        return "NULL"
    if col_type == "I":
        if isinstance(val, bool):
            return "1" if val else "0"
        if isinstance(val, int):
            return str(val)
        if isinstance(val, float):
            return str(int(val))
        try:
            return str(int(val))
        except (ValueError, TypeError):
            try:
                return str(int(float(str(val))))
            except (ValueError, TypeError):
                return "0"
    if col_type == "R":
        try:
            f = float(val)  # type: ignore[arg-type]
        except (ValueError, TypeError):
            f = 0.0
        if math.isnan(f):
            return "NULL"
        if f == 0.0:
            f = 0.0
        return f"{f:.3f}"
    # 'T'
    if isinstance(val, bytes):
        raw = val
    else:
        raw = str(val).encode("utf-8")
    if len(raw) == 0:
        return "(empty)"
    return "".join(chr(b) if 0x20 <= b <= 0x7E else "@" for b in raw)


def hash_values(values: list[str]) -> str:
    h = hashlib.md5()
    for v in values:
        h.update(v.encode("utf-8"))
        h.update(b"\n")
    return h.hexdigest()


def run_query_sqlite(
    con: sqlite3.Connection, sql: str, col_types: str, sort_mode: str
) -> list[str]:
    cur = con.execute(sql)
    raw_rows = cur.fetchall()
    rows: list[list[str]] = []
    for raw_row in raw_rows:
        if len(raw_row) != len(col_types):
            raise RuntimeError(
                f"column count mismatch for {sql!r}: expected {len(col_types)}, got {len(raw_row)}"
            )
        rows.append(
            [format_cell(raw_row[i], col_types[i]) for i in range(len(col_types))]
        )
    if sort_mode == "rowsort":
        rows.sort()
    flat = [cell for row in rows for cell in row]
    if sort_mode == "valuesort":
        flat.sort()
    return flat


def verify_test_file(path: pathlib.Path, target: str = "sqlite") -> tuple[int, int, list[str]]:
    con = sqlite3.connect(":memory:")
    con.isolation_level = None
    lines = path.read_text(encoding="utf-8").splitlines()
    idx = 0
    skip = False
    stmts = 0
    queries = 0
    failures: list[str] = []
    labels: dict[str, tuple[int, str]] = {}

    while idx < len(lines):
        stripped = lines[idx].strip()
        if not stripped:
            skip = False
            idx += 1
            continue
        if stripped.startswith("#"):
            idx += 1
            continue
        toks = stripped.split()
        directive = toks[0]
        if directive == "halt":
            if skip:
                skip = False
                idx += 1
                continue
            break
        if directive == "hash-threshold":
            skip = False
            idx += 1
            continue
        if directive == "onlyif":
            if len(toks) >= 2 and toks[1].lower() != target.lower():
                skip = True
            idx += 1
            continue
        if directive == "skipif":
            if len(toks) >= 2 and toks[1].lower() == target.lower():
                skip = True
            idx += 1
            continue

        rec_line = idx + 1
        if directive == "statement":
            if len(toks) < 2 or toks[1] not in ("ok", "error"):
                failures.append(f"{path.name}:{rec_line}: invalid statement directive: {stripped}")
                idx += 1
                skip = False
                continue
            expect_ok = toks[1] == "ok"
            idx += 1
            sql_lines: list[str] = []
            while idx < len(lines) and lines[idx].strip():
                sql_lines.append(lines[idx])
                idx += 1
            if idx < len(lines):
                idx += 1
            sql = "\n".join(sql_lines)
            if skip:
                skip = False
                continue
            stmts += 1
            try:
                for sub_sql in split_sql_statements(sql):
                    con.execute(sub_sql).fetchall()
                ok = True
                err = ""
            except Exception as exc:  # noqa: BLE001
                ok = False
                err = str(exc)
            if expect_ok and not ok:
                failures.append(f"{path.name}:{rec_line}: expected ok, got {err} | {sql}")
            elif not expect_ok and ok:
                failures.append(f"{path.name}:{rec_line}: expected error, succeeded | {sql}")
            continue

        if directive == "query":
            col_types = toks[1] if len(toks) >= 2 else ""
            sort_mode = "nosort"
            label = ""
            if len(toks) >= 3:
                if toks[2] in ("nosort", "rowsort", "valuesort"):
                    sort_mode = toks[2]
                else:
                    label = toks[2]
            if len(toks) >= 4:
                label = toks[3]
            idx += 1
            sql_lines = []
            has_sep = False
            while idx < len(lines):
                if lines[idx].strip() == "----":
                    has_sep = True
                    idx += 1
                    break
                if not lines[idx].strip():
                    idx += 1
                    break
                sql_lines.append(lines[idx])
                idx += 1
            exp_lines: list[str] = []
            if has_sep:
                while idx < len(lines) and lines[idx] != "":
                    exp_lines.append(lines[idx])
                    idx += 1
                if idx < len(lines):
                    idx += 1
            sql = "\n".join(sql_lines)
            if skip:
                skip = False
                continue
            queries += 1
            try:
                actual = run_query_sqlite(con, sql, col_types, sort_mode)
            except Exception as exc:  # noqa: BLE001
                failures.append(f"{path.name}:{rec_line}: query error {exc} | {sql}")
                continue
            digest = hash_values(actual)
            if has_sep:
                if (
                    len(exp_lines) == 1
                    and len(exp_lines[0].split()) == 5
                    and exp_lines[0].split()[1:4] == ["values", "hashing", "to"]
                ):
                    parts = exp_lines[0].split()
                    exp_cnt = int(parts[0])
                    exp_md5 = parts[4].lower()
                    if len(actual) != exp_cnt or digest != exp_md5:
                        failures.append(
                            f"{path.name}:{rec_line}: hash mismatch exp=({exp_cnt},{exp_md5}) "
                            f"got=({len(actual)},{digest}) | {sql}"
                        )
                elif actual != exp_lines:
                    failures.append(
                        f"{path.name}:{rec_line}: value mismatch exp={exp_lines[:5]} "
                        f"got={actual[:5]} | {sql}"
                    )
            if label:
                if label not in labels:
                    labels[label] = (len(actual), digest)
                elif labels[label] != (len(actual), digest):
                    failures.append(f"{path.name}:{rec_line}: label {label} mismatch | {sql}")
            continue

        skip = False
        idx += 1

    con.close()
    return stmts, queries, failures


class ScriptBuilder:
    """Executes records against real SQLite 3.54.1 and emits a verified .test script."""

    def __init__(self, title: str, hash_threshold: int = 8) -> None:
        self.con = sqlite3.connect(":memory:")
        self.con.isolation_level = None
        self.hash_threshold = hash_threshold
        self.out: list[str] = [
            f"# {title}",
            f"# Oracle-verified against SQLite {sqlite3.sqlite_version}",
            f"hash-threshold {hash_threshold}",
            "",
        ]

    def stmt_ok(self, sql: str) -> None:
        self.con.execute(sql).fetchall()
        self.out.extend(["statement ok", sql.strip(), ""])

    def stmt_err(self, sql: str) -> None:
        try:
            self.con.execute(sql).fetchall()
        except Exception:  # noqa: BLE001
            self.out.extend(["statement error", sql.strip(), ""])
            return
        raise RuntimeError(f"Expected SQLite error, but succeeded: {sql}")

    def query(
        self,
        sql: str,
        col_types: str,
        sort_mode: str = "nosort",
        label: str = "",
        force_hash: bool = False,
    ) -> None:
        values = run_query_sqlite(self.con, sql, col_types, sort_mode)
        header = f"query {col_types} {sort_mode}" + (f" {label}" if label else "")
        self.out.append(header)
        self.out.append(sql.strip())
        self.out.append("----")
        if force_hash or len(values) > self.hash_threshold:
            self.out.append(f"{len(values)} values hashing to {hash_values(values)}")
        else:
            self.out.extend(values)
        self.out.append("")

    def write(self, path: pathlib.Path) -> None:
        self.con.close()
        path.write_text("\n".join(self.out), encoding="utf-8", newline="\n")


def generate_corpus(out_dir: pathlib.Path) -> list[pathlib.Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    generated: list[pathlib.Path] = []

    # 01: Expressions, NULL 3VL, arithmetic, CAST, affinity, collations, scalar functions
    b = ScriptBuilder("01: Expressions, NULL 3VL, Affinities, Collations, and Scalar Functions")
    b.stmt_ok("CREATE TABLE expr_t(id INTEGER PRIMARY KEY, i INT, r REAL, t TEXT, n ANY);")
    b.stmt_ok(
        "INSERT INTO expr_t VALUES "
        "(1, 10, 2.5, 'Alpha', NULL), "
        "(2, -5, -0.5, 'alpha', 0), "
        "(3, 0, 0.0, 'BETA  ', '42'), "
        "(4, NULL, 100.25, '', 3.14), "
        "(5, 9223372036854775807, 1e-3, 'gamma_1', 'hello');"
    )
    for sql, ct, sm in [
        ("SELECT id, i + 1, i - 3, i * 2, i / 3, i % 3 FROM expr_t WHERE id <= 4 ORDER BY id", "IIIIII", "nosort"),
        ("SELECT 9223372036854775807 + 1, -9223372036854775808 - 1", "RR", "nosort"),
        ("SELECT 1/0, 1.0/0.0, 1%0, NULL + 1, NULL || 'x'", "TTTTT", "nosort"),
        ("SELECT id, (i > 0) AND (r > 0), (i > 0) OR (r > 0), NOT (i > 0) FROM expr_t ORDER BY id", "IIII", "nosort"),
        ("SELECT id, i IS NULL, i IS NOT NULL, i IS 0, i IS NOT 0, (i > 0) IS TRUE, (i > 0) IS FALSE FROM expr_t ORDER BY id", "IIIIIII", "nosort"),
        ("SELECT id, CASE WHEN i IS NULL THEN 'nil' WHEN i > 0 THEN 'pos' WHEN i < 0 THEN 'neg' ELSE 'zero' END FROM expr_t ORDER BY id", "IT", "nosort"),
        ("SELECT id, IIF(i > 0, 'yes', 'no'), COALESCE(i, n, -99), NULLIF(i, 0) FROM expr_t ORDER BY id", "ITTI", "nosort"),
        ("SELECT id, CAST(t AS INT), CAST(r AS INT), CAST(i AS REAL), CAST(i AS TEXT) FROM expr_t ORDER BY id", "IIIRT", "nosort"),
        ("SELECT id FROM expr_t WHERE i BETWEEN -5 AND 10 ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE i NOT BETWEEN -5 AND 0 ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE i IN (10, -5, NULL) ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE i NOT IN (10, -5, NULL) ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE i NOT IN (10, -5) ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE t LIKE 'a%' ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE t GLOB 'a*' ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE t = 'alpha' COLLATE BINARY ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE t = 'alpha' COLLATE NOCASE ORDER BY id", "I", "nosort"),
        ("SELECT id FROM expr_t WHERE t = 'BETA' COLLATE RTRIM ORDER BY id", "I", "nosort"),
        ("SELECT lower(t), upper(t), length(t), trim(t), substr(t, 2, 3), instr(t, 'a'), replace(t, 'a', 'X') FROM expr_t ORDER BY id", "TTITTTT", "nosort"),
        ("SELECT abs(i), sign(i), round(r, 1), typeof(n), hex(X'0A1B') FROM expr_t WHERE id <= 4 ORDER BY id", "IIRTT", "nosort"),
        ("SELECT unicode('A'), char(65, 66, 67), quote('a''b'), quote(NULL), quote(12)", "TTTTT", "nosort"),
    ]:
        b.query(sql, ct, sm)
    p = out_dir / "01_select_expressions.test"
    b.write(p)
    generated.append(p)

    # 02: Joins (INNER/CROSS/LEFT/RIGHT/FULL/NATURAL/USING), subqueries, compounds
    b = ScriptBuilder("02: Joins, Subqueries, and Compound Queries")
    b.stmt_ok("CREATE TABLE a(k INT, av TEXT);")
    b.stmt_ok("CREATE TABLE b(k INT, bv TEXT);")
    b.stmt_ok("CREATE TABLE c(k INT, cv TEXT);")
    b.stmt_ok("INSERT INTO a VALUES (1,'a1'),(2,'a2'),(2,'a2b'),(3,'a3'),(NULL,'anull');")
    b.stmt_ok("INSERT INTO b VALUES (2,'b2'),(3,'b3'),(4,'b4'),(NULL,'bnull');")
    b.stmt_ok("INSERT INTO c VALUES (1,'c1'),(3,'c3'),(5,'c5');")
    for sql, ct, sm in [
        ("SELECT a.k, a.av, b.bv FROM a INNER JOIN b ON a.k = b.k", "ITT", "rowsort"),
        ("SELECT a.k, a.av, b.bv FROM a LEFT JOIN b ON a.k = b.k", "ITT", "rowsort"),
        ("SELECT a.k, a.av, b.k, b.bv FROM a RIGHT JOIN b ON a.k = b.k", "ITIT", "rowsort"),
        ("SELECT a.k, a.av, b.k, b.bv FROM a FULL OUTER JOIN b ON a.k = b.k", "ITIT", "rowsort"),
        ("SELECT k, av, bv FROM a NATURAL JOIN b", "ITT", "rowsort"),
        ("SELECT k, av, bv FROM a LEFT JOIN b USING(k)", "ITT", "rowsort"),
        ("SELECT a.k, b.bv, c.cv FROM a LEFT JOIN b ON a.k = b.k LEFT JOIN c ON a.k = c.k", "ITT", "rowsort"),
        ("SELECT a.k, a.av FROM a WHERE EXISTS (SELECT 1 FROM b WHERE b.k = a.k)", "IT", "rowsort"),
        ("SELECT a.k, a.av FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.k = a.k)", "IT", "rowsort"),
        ("SELECT a.k, a.av FROM a WHERE a.k IN (SELECT b.k FROM b)", "IT", "rowsort"),
        ("SELECT a.k, a.av FROM a WHERE a.k NOT IN (SELECT b.k FROM b WHERE b.k IS NOT NULL)", "IT", "rowsort"),
        ("SELECT a.k, (SELECT count(*) FROM b WHERE b.k = a.k) FROM a ORDER BY a.k, a.av", "II", "nosort"),
        ("SELECT k FROM a UNION SELECT k FROM b ORDER BY 1", "I", "nosort"),
        ("SELECT k FROM a UNION ALL SELECT k FROM b ORDER BY 1", "I", "nosort"),
        ("SELECT k FROM a INTERSECT SELECT k FROM b ORDER BY 1", "I", "nosort"),
        ("SELECT k FROM a EXCEPT SELECT k FROM b ORDER BY 1", "I", "nosort"),
        ("SELECT k FROM (SELECT k FROM a UNION SELECT k FROM c) WHERE k IS NOT NULL ORDER BY k DESC LIMIT 3 OFFSET 1", "I", "nosort"),
    ]:
        b.query(sql, ct, sm)
    p = out_dir / "02_joins_and_subqueries.test"
    b.write(p)
    generated.append(p)

    # 03: Aggregates, GROUP BY, HAVING, FILTER, ORDER BY in aggregates, DISTINCT
    b = ScriptBuilder("03: Aggregates, GROUP BY, HAVING, FILTER, and Ordered Aggregates")
    b.stmt_ok("CREATE TABLE sales(dept TEXT, emp TEXT, amt INT, bonus REAL);")
    b.stmt_ok(
        "INSERT INTO sales VALUES "
        "('eng','alice',100,10.5),('eng','bob',200,NULL),('eng','carol',250,20.0),"
        "('ops','dave',50,5.0),('ops','eve',NULL,NULL),('hr','frank',150,15.5),"
        "(NULL,'ghost',10,1.0);"
    )
    for sql, ct, sm in [
        ("SELECT count(*), count(amt), count(DISTINCT amt), sum(amt), total(amt), avg(amt), min(amt), max(amt) FROM sales", "IIIIIRII", "nosort"),
        ("SELECT count(*), count(amt), sum(amt), total(amt), avg(amt), min(amt), max(amt) FROM sales WHERE 0", "IIIRIII", "nosort"),
        ("SELECT dept, count(*), sum(amt), round(avg(amt), 2) FROM sales GROUP BY dept ORDER BY dept", "TIIR", "nosort"),
        ("SELECT dept, sum(amt) FROM sales GROUP BY dept HAVING count(*) >= 2 ORDER BY dept", "TI", "nosort"),
        ("SELECT dept, group_concat(emp, ',' ORDER BY emp) FROM sales GROUP BY dept ORDER BY dept", "TT", "nosort"),
        ("SELECT dept, string_agg(emp, '|' ORDER BY amt DESC, emp ASC) FROM sales WHERE dept IS NOT NULL GROUP BY dept ORDER BY dept", "TT", "nosort"),
        ("SELECT dept, count(*) FILTER (WHERE amt >= 100), sum(amt) FILTER (WHERE bonus IS NOT NULL) FROM sales GROUP BY dept ORDER BY dept", "TII", "nosort"),
        ("SELECT dept, emp, max(amt) FROM sales WHERE dept IS NOT NULL GROUP BY dept ORDER BY dept", "TTI", "nosort"),
        ("SELECT sum(DISTINCT amt), group_concat(DISTINCT dept ORDER BY dept) FROM sales", "IT", "nosort"),
        ("SELECT count(*) FROM sales HAVING sum(amt) > 500", "I", "nosort"),
        ("SELECT count(*) FROM sales HAVING sum(amt) > 99999", "I", "nosort"),
    ]:
        b.query(sql, ct, sm)
    p = out_dir / "03_aggregates_and_groupby.test"
    b.write(p)
    generated.append(p)

    # 04: Window functions, frames, EXCLUDE, named WINDOWs
    b = ScriptBuilder("04: Window Functions, Frames, EXCLUDE, and Named WINDOW Clauses")
    b.stmt_ok("CREATE TABLE w(p TEXT, k INT, v INT);")
    b.stmt_ok(
        "INSERT INTO w VALUES "
        "('a',1,10),('a',2,20),('a',2,30),('a',4,40),"
        "('b',1,5),('b',3,15),('b',5,NULL);"
    )
    for sql, ct, sm in [
        ("SELECT p, k, v, row_number() OVER w1, rank() OVER w1, dense_rank() OVER w1, ntile(2) OVER w1 FROM w WINDOW w1 AS (PARTITION BY p ORDER BY k, v) ORDER BY p, k, v", "TIIIIII", "nosort"),
        ("SELECT p, k, round(percent_rank() OVER (PARTITION BY p ORDER BY k), 3), round(cume_dist() OVER (PARTITION BY p ORDER BY k), 3) FROM w ORDER BY p, k, v", "TIRR", "nosort"),
        ("SELECT p, k, v, lag(v, 1, -1) OVER (PARTITION BY p ORDER BY k, v), lead(v, 1, -1) OVER (PARTITION BY p ORDER BY k, v) FROM w ORDER BY p, k, v", "TIIII", "nosort"),
        ("SELECT p, k, v, first_value(v) OVER w1, last_value(v) OVER w1, nth_value(v, 2) OVER w1 FROM w WINDOW w1 AS (PARTITION BY p ORDER BY k, v ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) ORDER BY p, k, v", "TIIIII", "nosort"),
        ("SELECT p, k, v, sum(v) OVER (PARTITION BY p ORDER BY k, v ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING), sum(v) OVER (PARTITION BY p ORDER BY k RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM w ORDER BY p, k, v", "TIIII", "nosort"),
        ("SELECT p, k, v, sum(v) OVER (PARTITION BY p ORDER BY k GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM w ORDER BY p, k, v", "TIII", "nosort"),
        ("SELECT k, v, sum(v) OVER (ORDER BY k, v ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW), sum(v) OVER (ORDER BY k RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE GROUP) FROM w WHERE p = 'a' ORDER BY k, v", "IIII", "nosort"),
        ("SELECT k, v, sum(v) FILTER (WHERE v >= 20) OVER (ORDER BY k, v) FROM w WHERE p = 'a' ORDER BY k, v", "III", "nosort"),
    ]:
        b.query(sql, ct, sm)
    p = out_dir / "04_window_functions.test"
    b.write(p)
    generated.append(p)

    # 05: CTEs & WITH RECURSIVE
    b = ScriptBuilder("05: Common Table Expressions and WITH RECURSIVE")
    b.stmt_ok("CREATE TABLE edges(src INT, dst INT);")
    b.stmt_ok("INSERT INTO edges VALUES (1,2),(2,3),(3,4),(2,5),(5,3),(4,2);")
    for sql, ct, sm in [
        ("WITH c(x) AS (SELECT 10 UNION ALL SELECT 20) SELECT sum(x), count(*) FROM c", "II", "nosort"),
        ("WITH a AS MATERIALIZED (SELECT 1 AS x), b AS NOT MATERIALIZED (SELECT x + 5 AS y FROM a) SELECT y FROM b", "I", "nosort"),
        ("WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt WHERE x < 10) SELECT x FROM cnt", "I", "nosort"),
        ("WITH RECURSIVE fib(n, a, b) AS (SELECT 0, 0, 1 UNION ALL SELECT n+1, b, a+b FROM fib WHERE n < 10) SELECT n, a FROM fib", "II", "nosort"),
        ("WITH RECURSIVE reach(node) AS (SELECT 1 UNION SELECT e.dst FROM reach r JOIN edges e ON e.src = r.node) SELECT node FROM reach ORDER BY node", "I", "nosort"),
        ("WITH RECURSIVE fact(n, f) AS (SELECT 1, 1 UNION ALL SELECT n+1, f*(n+1) FROM fact WHERE n < 8) SELECT n, f FROM fact ORDER BY n", "II", "nosort"),
    ]:
        b.query(sql, ct, sm)
    p = out_dir / "05_cte_and_recursive.test"
    b.write(p)
    generated.append(p)

    # 06: DML, Constraints, Conflict Resolution, UPSERT, RETURNING, Generated Columns, STRICT
    b = ScriptBuilder("06: DML, Constraints, Conflict Clauses, UPSERT, RETURNING, Generated, STRICT")
    b.stmt_ok(
        "CREATE TABLE items("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, "
        "sku TEXT UNIQUE NOT NULL, "
        "qty INT NOT NULL DEFAULT 1 CHECK(qty >= 0), "
        "price INT NOT NULL DEFAULT 10, "
        "total INT GENERATED ALWAYS AS (qty * price) STORED, "
        "label TEXT GENERATED ALWAYS AS (sku || ':' || qty) VIRTUAL"
        ");"
    )
    b.stmt_ok("INSERT INTO items(sku, qty, price) VALUES ('a', 2, 50), ('b', 3, 20);")
    b.stmt_err("INSERT INTO items(sku, qty, price) VALUES ('a', 1, 10);")
    b.stmt_err("INSERT INTO items(sku, qty, price) VALUES ('c', -1, 10);")
    b.stmt_err("INSERT INTO items(sku, qty, price) VALUES (NULL, 1, 10);")
    b.stmt_ok("INSERT OR IGNORE INTO items(sku, qty, price) VALUES ('a', 99, 99), ('c', 4, 25);")
    b.stmt_ok("INSERT OR REPLACE INTO items(sku, qty, price) VALUES ('b', 5, 30);")
    b.query("SELECT sku, qty, total, label FROM items ORDER BY sku", "TIIT", "nosort")
    b.query(
        "INSERT INTO items(sku, qty, price) VALUES ('a', 10, 50), ('d', 2, 15) "
        "ON CONFLICT(sku) DO UPDATE SET qty = items.qty + excluded.qty WHERE excluded.qty > 5 "
        "RETURNING sku, qty, total",
        "TII",
        "rowsort",
    )
    b.query(
        "INSERT INTO items(sku, qty, price) VALUES ('a', 1, 1) "
        "ON CONFLICT(sku) DO NOTHING RETURNING sku",
        "T",
        "nosort",
    )
    b.query(
        "UPDATE items SET price = price + 5 WHERE sku IN ('a', 'c') RETURNING sku, price, total",
        "TII",
        "rowsort",
    )
    b.query("DELETE FROM items WHERE sku = 'd' RETURNING sku, qty", "TI", "nosort")
    b.query("SELECT sku, qty, price, total, label FROM items ORDER BY sku", "TIIIT", "nosort")

    # STRICT table enforcement
    b.stmt_ok("CREATE TABLE strict_t(id INT PRIMARY KEY, name TEXT NOT NULL, score REAL, raw ANY) STRICT;")
    b.stmt_ok("INSERT INTO strict_t VALUES (1, 'ok', 9.5, X'CAFE'), (2, 'num', 3, 'text');")
    b.stmt_err("INSERT INTO strict_t VALUES ('not_int', 'bad', 1.0, 0);")
    b.stmt_err("INSERT INTO strict_t VALUES (3, 'bad', 'not_real', 0);")
    b.query("SELECT id, name, score, typeof(raw) FROM strict_t ORDER BY id", "ITRT", "nosort")
    p = out_dir / "06_dml_constraints_upsert_returning.test"
    b.write(p)
    generated.append(p)

    # 07: DDL, CTAS, ALTER TABLE, Views, Triggers, Foreign Keys
    b = ScriptBuilder("07: DDL, CTAS, ALTER TABLE, Views, Triggers, and Foreign Keys")
    b.stmt_ok("PRAGMA foreign_keys = ON;")
    b.stmt_ok("CREATE TABLE parents(pid INTEGER PRIMARY KEY, pname TEXT);")
    b.stmt_ok(
        "CREATE TABLE children("
        "cid INTEGER PRIMARY KEY, "
        "pid INT REFERENCES parents(pid) ON DELETE CASCADE ON UPDATE CASCADE, "
        "val INT"
        ");"
    )
    b.stmt_ok("CREATE TABLE audit(msg TEXT);")
    b.stmt_ok(
        "CREATE TRIGGER tr_child_ins AFTER INSERT ON children WHEN NEW.val > 0 BEGIN "
        "INSERT INTO audit VALUES ('ins:' || NEW.cid || ':' || NEW.val); END;"
    )
    b.stmt_ok(
        "CREATE TRIGGER tr_child_guard BEFORE UPDATE ON children WHEN NEW.val < 0 BEGIN "
        "SELECT RAISE(ABORT, 'negative val forbidden'); END;"
    )
    b.stmt_ok("INSERT INTO parents VALUES (1, 'p1'), (2, 'p2');")
    b.stmt_ok("INSERT INTO children VALUES (10, 1, 5), (11, 1, 0), (12, 2, 7);")
    b.stmt_err("INSERT INTO children VALUES (13, 999, 1);")
    b.stmt_err("UPDATE children SET val = -5 WHERE cid = 10;")
    b.stmt_ok("UPDATE parents SET pid = 20 WHERE pid = 2;")
    b.stmt_ok("DELETE FROM parents WHERE pid = 1;")
    b.query("SELECT cid, pid, val FROM children ORDER BY cid", "III", "nosort")
    b.query("SELECT msg FROM audit ORDER BY rowid", "T", "nosort")

    # Views, CTAS, ALTER TABLE, DROP
    b.stmt_ok("CREATE VIEW v_active AS SELECT p.pname, c.val FROM parents p JOIN children c ON p.pid = c.pid;")
    b.query("SELECT pname, val FROM v_active", "TI", "nosort")
    b.stmt_ok("CREATE TABLE snap AS SELECT pid, pname FROM parents;")
    b.stmt_ok("ALTER TABLE snap ADD COLUMN extra INT DEFAULT 7;")
    b.stmt_ok("ALTER TABLE snap RENAME COLUMN pname TO title;")
    b.stmt_ok("ALTER TABLE snap RENAME TO snap2;")
    b.query("SELECT pid, title, extra FROM snap2", "ITI", "nosort")
    b.stmt_ok("ALTER TABLE snap2 DROP COLUMN extra;")
    b.query("SELECT pid, title FROM snap2", "IT", "nosort")
    b.stmt_ok("DROP VIEW v_active;")
    b.stmt_ok("DROP TABLE snap2;")
    b.stmt_err("SELECT * FROM snap2;")
    p = out_dir / "07_ddl_views_triggers_fk.test"
    b.write(p)
    generated.append(p)

    # 08: Transactions, Savepoints, Indexes, ANALYZE, PRAGMAs
    b = ScriptBuilder("08: Transactions, Savepoints, Indexes, ANALYZE, and PRAGMAs")
    b.stmt_ok("CREATE TABLE kv(k TEXT COLLATE NOCASE, n INT, v TEXT);")
    b.stmt_ok("CREATE INDEX idx_kv_k_n ON kv(k COLLATE NOCASE, n DESC);")
    b.stmt_ok("BEGIN;")
    b.stmt_ok("INSERT INTO kv VALUES ('Alpha', 1, 'v1'), ('beta', 2, 'v2');")
    b.stmt_ok("SAVEPOINT sp1;")
    b.stmt_ok("INSERT INTO kv VALUES ('ALPHA', 3, 'v3');")
    b.stmt_ok("SAVEPOINT sp2;")
    b.stmt_ok("DELETE FROM kv WHERE k = 'beta';")
    b.stmt_ok("ROLLBACK TO sp2;")
    b.stmt_ok("RELEASE sp1;")
    b.stmt_ok("COMMIT;")
    b.stmt_ok("BEGIN;")
    b.stmt_ok("DELETE FROM kv;")
    b.stmt_ok("ROLLBACK;")
    b.stmt_ok("ANALYZE;")
    b.query("SELECT k, n, v FROM kv WHERE k = 'alpha' ORDER BY n DESC", "TIT", "nosort")
    b.query("SELECT count(*) FROM kv", "I", "nosort")
    b.stmt_ok("PRAGMA user_version = 42;")
    b.query("PRAGMA user_version", "I", "nosort")
    b.query("PRAGMA integrity_check", "T", "nosort")
    b.query("PRAGMA table_info('kv')", "ITTIIT", "nosort")
    b.query("PRAGMA index_info('idx_kv_k_n')", "IIT", "nosort")
    # 40-step deterministic transaction + nested savepoint + rollback stress
    b.stmt_ok("CREATE TABLE tx(k INT PRIMARY KEY, v INT);")
    tx_rng = random.Random(20261206)
    for step in range(40):
        k = tx_rng.randint(1, 15)
        v = tx_rng.randint(-50, 50)
        b.stmt_ok("BEGIN;")
        b.stmt_ok(f"INSERT OR REPLACE INTO tx VALUES ({k}, {v});")
        b.stmt_ok("SAVEPOINT s1;")
        b.stmt_ok(f"UPDATE tx SET v = v + 7 WHERE k % 2 = {step % 2};")
        if step % 3 == 0:
            b.stmt_ok("ROLLBACK TO s1;")
        b.stmt_ok("RELEASE s1;")
        if step % 4 == 0:
            b.stmt_ok("ROLLBACK;")
        else:
            b.stmt_ok("COMMIT;")
    b.query("SELECT k, v FROM tx ORDER BY k", "II", "nosort")
    b.query("PRAGMA integrity_check", "T", "nosort")
    p = out_dir / "08_transactions_indexes_pragmas.test"
    b.write(p)
    generated.append(p)

    # 09: JSON1 Extension and json_each / json_tree TVFs
    b = ScriptBuilder("09: JSON1 Extension and json_each / json_tree TVFs")
    b.stmt_ok("CREATE TABLE docs(id INT, body TEXT CHECK((body ->> 'ok') IS NOT NULL), kind TEXT GENERATED ALWAYS AS (body ->> 'kind') STORED);")
    b.stmt_ok(
        "INSERT INTO docs(id, body) VALUES "
        "(1, '{\"ok\":1,\"kind\":\"a\",\"nums\":[10,20,30]}'), "
        "(2, '{\"ok\":1,\"kind\":\"b\",\"nums\":[40,50]}');"
    )
    b.query("SELECT id, kind, body -> 'nums' ->> -1 FROM docs ORDER BY id", "ITI", "nosort")
    b.query("SELECT d.id, e.key, e.value FROM docs d, json_each(d.body, '$.nums') e ORDER BY d.id, e.key", "III", "nosort")
    b.query("SELECT fullkey, type, atom FROM json_tree('{\"a\":1,\"b\":[2,3]}') ORDER BY id", "TTT", "nosort")
    b.query("SELECT json_group_array(json_object('id', id, 'k', kind)) FROM docs", "T", "nosort")
    b.query("SELECT json_group_array(id ORDER BY id DESC) FROM docs", "T", "nosort")
    b.query("SELECT json_group_object(kind, id) FROM docs", "T", "nosort")
    b.query("SELECT json_error_position('{\"a\":1}'), json_error_position('{\"a\": }')", "II", "nosort")
    b.query("SELECT json_set('{\"a\":1}', '$.b.c', json_array(2, 3))", "T", "nosort")
    b.query("SELECT json_patch('{\"a\":1,\"b\":2}', '{\"b\":null,\"c\":3}')", "T", "nosort")
    b.query("SELECT json_valid('{a: 1, b: [2,]}', 2), json_valid('{a: 1}', 1)", "II", "nosort")
    b.query("SELECT json_extract('{\"a.b\":[7,8,9]}', '$.\"a.b\"[#-1]'), json_type('{\"x\":true}', '$.x'), json_array_length('[1,2,3,4]')", "ITI", "nosort")
    b.query("SELECT json_remove('[0,1,2,3]', '$[1]', '$[1]'), json_array_insert('[1,3]', '$[1]', 2)", "TT", "nosort")
    p = out_dir / "09_json1_and_tvfs.test"
    b.write(p)
    generated.append(p)

    # 10: Classic sqllogictest-style multi-table relational stress suite (350+ queries!)
    b = ScriptBuilder("10: Deterministic Relational Stress Suite (sqllogictest style)", hash_threshold=8)
    rng = random.Random(20261205)
    b.stmt_ok("CREATE TABLE t1(a INT, b INT, c INT, d INT, e INT);")
    b.stmt_ok("CREATE TABLE t2(a INT, b INT, c INT, d INT, e INT);")
    b.stmt_ok("CREATE INDEX i1a ON t1(a);")
    b.stmt_ok("CREATE INDEX i1bc ON t1(b, c);")
    b.stmt_ok("CREATE INDEX i2a ON t2(a, d DESC);")

    def rand_val() -> str:
        r = rng.random()
        if r < 0.12:
            return "NULL"
        return str(rng.randint(-15, 30))

    for tbl, nrows in (("t1", 40), ("t2", 35)):
        vals = [f"({', '.join(rand_val() for _ in range(5))})" for _ in range(nrows)]
        b.stmt_ok(f"INSERT INTO {tbl} VALUES {', '.join(vals)};")
    b.stmt_ok("ANALYZE;")

    cols = ["a", "b", "c", "d", "e"]
    cmp_ops = ["=", "<>", "<", "<=", ">", ">="]

    def rand_pred(prefix: str = "") -> str:
        c1 = prefix + rng.choice(cols)
        c2 = prefix + rng.choice(cols)
        k = rng.randint(0, 7)
        if k == 0:
            return f"{c1} {rng.choice(cmp_ops)} {rng.randint(-10, 25)}"
        if k == 1:
            return f"{c1} {rng.choice(cmp_ops)} {c2}"
        if k == 2:
            lo = rng.randint(-12, 10)
            hi = lo + rng.randint(1, 15)
            neg = "NOT " if rng.random() < 0.35 else ""
            return f"{c1} {neg}BETWEEN {lo} AND {hi}"
        if k == 3:
            items = [str(rng.randint(-10, 25)) for _ in range(rng.randint(2, 4))]
            if rng.random() < 0.25:
                items.append("NULL")
            neg = "NOT " if rng.random() < 0.35 else ""
            return f"{c1} {neg}IN ({', '.join(items)})"
        if k == 4:
            return f"{c1} IS {'NOT ' if rng.random() < 0.5 else ''}NULL"
        if k == 5:
            return f"({c1} + {c2}) {rng.choice(cmp_ops)} {rng.randint(-10, 30)}"
        if k == 6:
            return f"coalesce({c1}, {rng.randint(-5, 5)}) {rng.choice(cmp_ops)} {rng.randint(-5, 20)}"
        return f"CASE WHEN {c1} > 0 THEN {c1} ELSE -{c1} END > {rng.randint(0, 15)}"

    # 120 single-table multi-predicate queries (nosort/rowsort/valuesort)
    for i in range(120):
        n_preds = rng.randint(1, 3)
        parts = [rand_pred() for _ in range(n_preds)]
        cond = parts[0]
        for part in parts[1:]:
            op = rng.choice(["AND", "OR"])
            cond = f"({cond} {op} {part})"
        if rng.random() < 0.2:
            cond = f"NOT ({cond})"
        sel_cols = rng.sample(cols, k=rng.randint(1, 3))
        distinct = "DISTINCT " if rng.random() < 0.25 else ""
        sm = "rowsort" if len(sel_cols) > 1 else "valuesort"
        b.query(f"SELECT {distinct}{', '.join(sel_cols)} FROM t1 WHERE {cond}", "I" * len(sel_cols), sm)

    # 80 aggregate & GROUP BY & HAVING queries
    for i in range(80):
        gcol = rng.choice(cols)
        acol = rng.choice(cols)
        pred = rand_pred()
        kind = i % 4
        if kind == 0:
            b.query(
                f"SELECT {gcol}, count(*), count({acol}), sum({acol}), min({acol}), max({acol}) "
                f"FROM t1 WHERE {pred} GROUP BY {gcol}",
                "IIIIII",
                "rowsort",
            )
        elif kind == 1:
            b.query(
                f"SELECT {gcol}, round(avg({acol}), 3), total({acol}) "
                f"FROM t1 GROUP BY {gcol} HAVING count(*) >= {rng.randint(1, 3)}",
                "IRR",
                "rowsort",
            )
        elif kind == 2:
            b.query(
                f"SELECT count(*), count(DISTINCT {acol}), sum(DISTINCT {acol}) FROM t1 WHERE {pred}",
                "III",
                "nosort",
            )
        else:
            b.query(
                f"SELECT {gcol}, sum({acol}) FILTER (WHERE {rand_pred()}) FROM t1 GROUP BY {gcol}",
                "II",
                "rowsort",
            )

    # 80 join & subquery & compound queries across t1 and t2
    for i in range(80):
        kind = i % 5
        c1, c2 = rng.choice(cols), rng.choice(cols)
        if kind == 0:
            b.query(
                f"SELECT t1.a, t1.{c1}, t2.{c2} FROM t1 INNER JOIN t2 ON t1.a = t2.a "
                f"WHERE {rand_pred('t1.')} AND {rand_pred('t2.')}",
                "III",
                "rowsort",
            )
        elif kind == 1:
            b.query(
                f"SELECT t1.a, t1.{c1}, t2.{c2} FROM t1 LEFT JOIN t2 ON t1.a = t2.a AND {rand_pred('t2.')} "
                f"WHERE {rand_pred('t1.')}",
                "III",
                "rowsort",
            )
        elif kind == 2:
            b.query(
                f"SELECT t1.a, t1.{c1} FROM t1 WHERE EXISTS (SELECT 1 FROM t2 WHERE t2.a = t1.a AND {rand_pred('t2.')})",
                "II",
                "rowsort",
            )
        elif kind == 3:
            b.query(
                f"SELECT t1.a, (SELECT max(t2.{c2}) FROM t2 WHERE t2.b <= t1.b) FROM t1 WHERE {rand_pred('t1.')}",
                "II",
                "rowsort",
            )
        else:
            op = rng.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
            b.query(
                f"SELECT {c1}, {c2} FROM t1 WHERE {rand_pred()} {op} SELECT {c1}, {c2} FROM t2 WHERE {rand_pred()}",
                "II",
                "rowsort",
            )

    # 40 expression / CASE / window queries
    for i in range(40):
        c1, c2, c3 = rng.sample(cols, 3)
        if i % 2 == 0:
            b.query(
                f"SELECT a, sum({c1}) OVER (PARTITION BY ({c2} % 3) ORDER BY a, b, c, d, e "
                f"ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM t1 WHERE a IS NOT NULL",
                "II",
                "rowsort",
            )
        else:
            b.query(
                f"SELECT coalesce({c1}, {c2}, 0) + CASE WHEN {c3} > 0 THEN 1 WHEN {c3} < 0 THEN -1 ELSE 0 END "
                f"FROM t1 WHERE {rand_pred()}",
                "I",
                "valuesort",
            )

    p = out_dir / "10_sqllogictest_random_stress.test"
    b.write(p)
    generated.append(p)

    # 11: Multi-way joins, collations, NULLS FIRST/LAST, LIKE/GLOB, 3VL, and deterministic windows
    b = ScriptBuilder(
        "11: Multi-way Joins, Collations, NULLS FIRST/LAST, LIKE/GLOB, and Windows",
        hash_threshold=8,
    )
    rng11 = random.Random(99991)
    b.stmt_ok("CREATE TABLE t1(a INT, b INT, c TEXT, d REAL, e INT);")
    b.stmt_ok("CREATE TABLE t2(a INT, b INT, c TEXT, d REAL, e INT);")
    b.stmt_ok("CREATE TABLE t3(a INT, b INT, c TEXT);")
    b.stmt_ok("CREATE INDEX i1_a ON t1(a);")
    b.stmt_ok("CREATE INDEX i1_bc ON t1(b DESC, c COLLATE NOCASE);")
    b.stmt_ok("CREATE INDEX i2_ab ON t2(a, b);")
    b.stmt_ok("CREATE INDEX i3_a ON t3(a);")

    texts11 = [
        "'alpha'", "'Alpha'", "'beta'", "'BETA  '", "''",
        "'a_b'", "'a%b'", "'0'", "'10'", "'-5'", "NULL",
    ]

    def rint11() -> str:
        return "NULL" if rng11.random() < 0.15 else str(rng11.randint(-12, 20))

    def rreal11() -> str:
        if rng11.random() < 0.15:
            return "NULL"
        return str(rng11.choice([-10.5, -1.0, -0.0, 0.0, 0.5, 1.0, 2.25, 15.75]))

    for tbl, n in (("t1", 35), ("t2", 30)):
        rows11 = [f"({rint11()}, {rint11()}, {rng11.choice(texts11)}, {rreal11()}, {rint11()})" for _ in range(n)]
        b.stmt_ok(f"INSERT INTO {tbl} VALUES {', '.join(rows11)};")
    rows3 = [f"({rint11()}, {rint11()}, {rng11.choice(texts11)})" for _ in range(25)]
    b.stmt_ok(f"INSERT INTO t3 VALUES {', '.join(rows3)};")
    b.stmt_ok("ANALYZE;")

    icols11 = ["a", "b", "e"]
    ops11 = ["=", "<>", "<", "<=", ">", ">=", "IS", "IS NOT"]

    def pred11(pfx: str = "") -> str:
        k = rng11.randint(0, 11)
        ic = pfx + rng11.choice(icols11)
        ic2 = pfx + rng11.choice(icols11)
        tc = pfx + "c"
        dc = pfx + "d"
        if k == 0:
            return f"{ic} {rng11.choice(ops11)} {rng11.choice([str(rng11.randint(-10, 20)), 'NULL'])}"
        if k == 1:
            return f"{ic} {rng11.choice(ops11)} {ic2}"
        if k == 2:
            return f"{dc} {rng11.choice(ops11[:6])} {rng11.choice(['-5.0', '0.0', '1.0', '2.5', '10.0'])}"
        if k == 3:
            coll = rng11.choice(["BINARY", "NOCASE", "RTRIM"])
            return f"{tc} {rng11.choice(['=', '<>', '<', '>'])} {rng11.choice(texts11[:-1])} COLLATE {coll}"
        if k == 4:
            lo = rng11.randint(-10, 5)
            hi = lo + rng11.randint(0, 12)
            return f"{ic} {'NOT ' if rng11.random() < 0.4 else ''}BETWEEN {lo} AND {hi}"
        if k == 5:
            vals = [rng11.choice([str(rng11.randint(-8, 15)), "NULL"]) for _ in range(rng11.randint(1, 4))]
            return f"{ic} {'NOT ' if rng11.random() < 0.4 else ''}IN ({', '.join(vals)})"
        if k == 6:
            pat = rng11.choice(["'a%'", "'%a%'", "'_l%'", "'b_ta%'", "'%'"])
            return f"{tc} {'NOT ' if rng11.random() < 0.3 else ''}LIKE {pat}"
        if k == 7:
            pat = rng11.choice(["'a*'", "'*a*'", "'[aA]*'", "'?l*'"])
            return f"{tc} {'NOT ' if rng11.random() < 0.3 else ''}GLOB {pat}"
        if k == 8:
            return f"({ic} + coalesce({ic2}, 0)) {rng11.choice(ops11[:6])} {rng11.randint(-10, 25)}"
        if k == 9:
            return f"abs({ic}) >= {rng11.randint(0, 10)}"
        if k == 10:
            return f"({ic} > 0) IS {'NOT ' if rng11.random() < 0.5 else ''}{rng11.choice(['TRUE', 'FALSE', 'NULL'])}"
        return f"NULLIF({ic}, {rng11.randint(-5, 10)}) IS {'NOT ' if rng11.random() < 0.5 else ''}NULL"

    for _ in range(150):
        cond = f"({pred11()} {rng11.choice(['AND', 'OR'])} {pred11()})"
        if rng11.random() < 0.25:
            cond = f"NOT {cond}"
        order = f"ORDER BY {rng11.choice(['a', 'b', 'c', 'd', 'e'])} {rng11.choice(['ASC', 'DESC'])} {rng11.choice(['', 'NULLS FIRST', 'NULLS LAST'])}, a, b, c, d, e"
        lim = f" LIMIT {rng11.randint(1, 15)} OFFSET {rng11.randint(0, 5)}" if rng11.random() < 0.3 else ""
        dist = "DISTINCT " if rng11.random() < 0.2 else ""
        b.query(f"SELECT {dist}a, b, c, d, e FROM t1 WHERE {cond} {order}{lim}", "IITRI", "nosort")

    for i in range(150):
        kind = i % 5
        if kind == 0:
            b.query(
                f"SELECT t1.a, t2.b, t3.c FROM t1 JOIN t2 ON t1.a = t2.a LEFT JOIN t3 ON t2.b = t3.b WHERE {pred11('t1.')}",
                "IIT", "rowsort",
            )
        elif kind == 1:
            b.query(
                f"SELECT t1.a, t1.c, t2.a, t2.c FROM t1 FULL OUTER JOIN t2 ON t1.a = t2.a AND {pred11('t2.')} WHERE {pred11('t1.')} OR t1.a IS NULL",
                "ITIT", "rowsort",
            )
        elif kind == 2:
            b.query(
                f"SELECT t1.a, t2.b FROM t1 RIGHT JOIN t2 ON t1.a = t2.a AND {pred11('t1.')}",
                "II", "rowsort",
            )
        elif kind == 3:
            b.query(
                f"SELECT t1.a, t1.b FROM t1 WHERE t1.a {'NOT ' if rng11.random()<0.4 else ''}IN (SELECT t2.a FROM t2 WHERE {pred11('t2.')})",
                "II", "rowsort",
            )
        else:
            b.query(
                f"SELECT t1.a, t1.b FROM t1 WHERE {'NOT ' if rng11.random()<0.4 else ''}EXISTS (SELECT 1 FROM t2 WHERE t2.b = t1.b AND {pred11('t2.')})",
                "II", "rowsort",
            )

    for i in range(100):
        kind = i % 5
        gc = rng11.choice(["a", "b", "c", "e"])
        gt = "T" if gc == "c" else "I"
        ac = rng11.choice(icols11)
        if kind == 0:
            b.query(
                f"SELECT {gc}, count(*), count(DISTINCT {ac}), sum({ac}), min({ac}), max({ac}) FROM t1 WHERE {pred11()} GROUP BY {gc} HAVING count(*) >= {rng11.randint(1, 2)}",
                gt + "IIIII", "rowsort",
            )
        elif kind == 1:
            b.query(
                f"SELECT {gc}, group_concat(c, ',' ORDER BY a, b, c) FROM t1 WHERE {pred11()} GROUP BY {gc}",
                gt + "T", "rowsort",
            )
        elif kind == 2:
            b.query(
                f"SELECT {gc}, sum({ac}) FILTER (WHERE {pred11()}), count(*) FILTER (WHERE {pred11()}) FROM t1 GROUP BY {gc}",
                gt + "II", "rowsort",
            )
        elif kind == 3:
            b.query(
                f"SELECT a, b, row_number() OVER w, sum(e) OVER (PARTITION BY {gc} ORDER BY a, b, c, d, e ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM t1 WHERE {pred11()} WINDOW w AS (PARTITION BY {gc} ORDER BY a, b, c, d, e)",
                "IIII", "rowsort",
            )
        else:
            op = rng11.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
            b.query(
                f"SELECT a, c FROM t1 WHERE {pred11()} {op} SELECT a, c FROM t2 WHERE {pred11()}",
                "IT", "rowsort",
            )

    p = out_dir / "11_sqllogictest_multiway_and_collations.test"
    b.write(p)
    generated.append(p)
    return generated


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="sqllogictest SQLite oracle tool")
    parser.add_argument("--generate-corpus", type=pathlib.Path, help="Generate oracle-verified corpus into dir")
    parser.add_argument("--verify", type=pathlib.Path, help="Verify .test file or directory against SQLite")
    args = parser.parse_args(argv)

    if args.generate_corpus is not None:
        files = generate_corpus(args.generate_corpus)
        print(f"Generated {len(files)} oracle-verified .test files in {args.generate_corpus} (SQLite {sqlite3.sqlite_version})")

    if args.verify is not None:
        paths: list[pathlib.Path] = (
            sorted(args.verify.glob("*.test")) if args.verify.is_dir() else [args.verify]
        )
        total_stmts = 0
        total_queries = 0
        all_failures: list[str] = []
        for p in paths:
            s, q, fails = verify_test_file(p)
            total_stmts += s
            total_queries += q
            all_failures.extend(fails)
        print(
            f"SQLite {sqlite3.sqlite_version} oracle verification: files={len(paths)} "
            f"statements={total_stmts} queries={total_queries} failures={len(all_failures)}"
        )
        for fail in all_failures[:20]:
            print("  FAIL:", fail)
        return 0 if not all_failures else 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
