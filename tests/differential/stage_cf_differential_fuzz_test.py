#!/usr/bin/env python3
"""Live differential fuzzer comparing Modern SQLite against Python's sqlite3 across Stage C-F."""

from __future__ import annotations

import argparse
import ctypes
import math
import os
import random
import sqlite3
import sys
import tempfile
from pathlib import Path

SQLITE_OK = 0
SQLITE_ROW = 100
SQLITE_DONE = 101
SQLITE_INTEGER = 1
SQLITE_FLOAT = 2
SQLITE_TEXT = 3
SQLITE_BLOB = 4
SQLITE_NULL = 5


class ModernConn:
    def __init__(self, lib: ctypes.CDLL, path: str) -> None:
        self._lib = lib
        self._db = ctypes.c_void_p()
        rc = self._lib.sqlite3_open(path.encode("utf-8"), ctypes.byref(self._db))
        if rc != SQLITE_OK:
            raise RuntimeError(f"sqlite3_open({path!r}) failed with rc={rc}")

    def execute(self, sql: str) -> tuple[bool, object]:
        raw = sql.encode("utf-8")
        stmt = ctypes.c_void_p()
        tail = ctypes.c_char_p()
        rc = self._lib.sqlite3_prepare_v2(
            self._db, raw, len(raw), ctypes.byref(stmt), ctypes.byref(tail)
        )
        if rc != SQLITE_OK:
            err = self._lib.sqlite3_errmsg(self._db).decode("utf-8", errors="replace")
            return False, f"prepare({rc}): {err}"
        if not stmt.value:
            return True, []
        rows: list[tuple[object, ...]] = []
        ncols = self._lib.sqlite3_column_count(stmt)
        while True:
            rc = self._lib.sqlite3_step(stmt)
            if rc == SQLITE_ROW:
                row: list[object] = []
                for c in range(ncols):
                    col_type = self._lib.sqlite3_column_type(stmt, c)
                    if col_type == SQLITE_NULL:
                        row.append(None)
                    elif col_type == SQLITE_INTEGER:
                        row.append(int(self._lib.sqlite3_column_int64(stmt, c)))
                    elif col_type == SQLITE_FLOAT:
                        row.append(float(self._lib.sqlite3_column_double(stmt, c)))
                    elif col_type == SQLITE_TEXT:
                        n = self._lib.sqlite3_column_bytes(stmt, c)
                        p = self._lib.sqlite3_column_text(stmt, c)
                        raw_bytes = ctypes.string_at(p, n) if (p and n > 0) else b""
                        row.append(raw_bytes.decode("utf-8", errors="surrogateescape"))
                    elif col_type == SQLITE_BLOB:
                        n = self._lib.sqlite3_column_bytes(stmt, c)
                        p = self._lib.sqlite3_column_blob(stmt, c)
                        row.append(ctypes.string_at(p, n) if (p and n > 0) else b"")
                rows.append(tuple(row))
            elif rc == SQLITE_DONE:
                break
            else:
                err = self._lib.sqlite3_errmsg(self._db).decode("utf-8", errors="replace")
                self._lib.sqlite3_finalize(stmt)
                return False, f"step({rc}): {err}"
        frc = self._lib.sqlite3_finalize(stmt)
        if frc != SQLITE_OK:
            err = self._lib.sqlite3_errmsg(self._db).decode("utf-8", errors="replace")
            return False, f"finalize({frc}): {err}"
        return True, rows

    def close(self) -> None:
        if self._db.value:
            rc = self._lib.sqlite3_close(self._db)
            self._db = ctypes.c_void_p()
            if rc != SQLITE_OK:
                raise RuntimeError(f"sqlite3_close failed with rc={rc}")


def load_modern_library(path: Path) -> ctypes.CDLL:
    lib = ctypes.CDLL(str(path.resolve()))
    lib.sqlite3_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
    lib.sqlite3_open.restype = ctypes.c_int
    lib.sqlite3_close.argtypes = [ctypes.c_void_p]
    lib.sqlite3_close.restype = ctypes.c_int
    lib.sqlite3_prepare_v2.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.sqlite3_prepare_v2.restype = ctypes.c_int
    lib.sqlite3_step.argtypes = [ctypes.c_void_p]
    lib.sqlite3_step.restype = ctypes.c_int
    lib.sqlite3_finalize.argtypes = [ctypes.c_void_p]
    lib.sqlite3_finalize.restype = ctypes.c_int
    lib.sqlite3_column_count.argtypes = [ctypes.c_void_p]
    lib.sqlite3_column_count.restype = ctypes.c_int
    lib.sqlite3_column_type.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_type.restype = ctypes.c_int
    lib.sqlite3_column_int64.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_int64.restype = ctypes.c_int64
    lib.sqlite3_column_double.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_double.restype = ctypes.c_double
    lib.sqlite3_column_text.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_text.restype = ctypes.c_void_p
    lib.sqlite3_column_blob.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_blob.restype = ctypes.c_void_p
    lib.sqlite3_column_bytes.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.sqlite3_column_bytes.restype = ctypes.c_int
    lib.sqlite3_errmsg.argtypes = [ctypes.c_void_p]
    lib.sqlite3_errmsg.restype = ctypes.c_char_p
    return lib


def ref_execute(con: sqlite3.Connection, sql: str) -> tuple[bool, object]:
    try:
        cur = con.execute(sql)
        return True, cur.fetchall()
    except Exception as exc:
        return False, str(exc)


def values_equal(a: object, b: object, float_tol: float = 1e-6) -> bool:
    if type(a) is not type(b):
        return False
    if isinstance(a, float) and isinstance(b, float):
        if math.isnan(a) and math.isnan(b):
            return True
        if math.isinf(a) or math.isinf(b):
            return a == b
        return abs(a - b) <= float_tol * max(1.0, abs(a), abs(b))
    return a == b


def rows_equal(ra: object, rb: object, float_tol: float = 1e-6) -> bool:
    if not isinstance(ra, list) or not isinstance(rb, list) or len(ra) != len(rb):
        return False
    for row_a, row_b in zip(ra, rb):
        if len(row_a) != len(row_b):
            return False
        if not all(values_equal(va, vb, float_tol) for va, vb in zip(row_a, row_b)):
            return False
    return True


def run_pair(
    mcon: ModernConn,
    rcon: sqlite3.Connection,
    sql: str,
    suite: str,
    float_tol: float = 1e-6,
) -> str | None:
    mok, mres = mcon.execute(sql)
    rok, rres = ref_execute(rcon, sql)
    if mok != rok:
        return (
            f"[{suite}] ACCEPT/REJECT DIVERGENCE on SQL:\n  {sql}\n"
            f"  modern=({mok}, {mres})\n  sqlite=({rok}, {rres})"
        )
    if mok and not rows_equal(mres, rres, float_tol):
        return (
            f"[{suite}] ROW DIVERGENCE on SQL:\n  {sql}\n"
            f"  modern={mres}\n  sqlite={rres}"
        )
    return None


def fuzz_expr_partial_update_from(lib: ctypes.CDLL, seed: int, ops: int) -> str | None:
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory() as tmp:
        mcon = ModernConn(lib, os.path.join(tmp, "m.db"))
        rcon = sqlite3.connect(os.path.join(tmp, "r.db"), isolation_level=None)
        try:
            setup = [
                "CREATE TABLE items(id INTEGER PRIMARY KEY, grp TEXT, name TEXT, val INT, tag TEXT)",
                "CREATE INDEX idx_lower_name ON items(lower(name))",
                "CREATE INDEX idx_val_expr ON items(abs(val) + 1) WHERE val IS NOT NULL AND val > -50",
                "CREATE UNIQUE INDEX idx_grp_tag ON items(grp, lower(tag)) WHERE tag IS NOT NULL",
                "CREATE TABLE wr(k1 TEXT, k2 INT, score INT, label TEXT, PRIMARY KEY(k1, k2)) WITHOUT ROWID",
                "CREATE INDEX idx_wr_expr ON wr(lower(label), score * 2) WHERE score >= 0",
                "CREATE TABLE deltas(target_id INT, delta INT, new_tag TEXT, new_name TEXT)",
            ]
            for s in setup:
                err = run_pair(mcon, rcon, s, f"expr_upd_{seed}")
                if err:
                    return err

            names = ["Alice", "bob", "ALICE", "charlie_%", "d!%e", None, ""]
            grps = ["g1", "g2", "g3", None]
            tags = ["t1", "T2", "t3", "t4", None]

            for _ in range(ops):
                op = rng.choices(
                    ["ins", "upd", "upd_from", "del", "wr", "sel", "sp"],
                    weights=[22, 16, 18, 8, 14, 18, 4],
                )[0]
                if op == "ins":
                    i = rng.randint(1, 20)
                    g, n, v, t = (
                        rng.choice(grps),
                        rng.choice(names),
                        rng.choice([None, -60, -10, 0, 10, 42]),
                        rng.choice(tags),
                    )
                    act = rng.choice(["", "OR IGNORE ", "OR REPLACE "])
                    sql = (
                        f"INSERT {act}INTO items VALUES ({i}, "
                        f"{'NULL' if g is None else repr(g)}, "
                        f"{'NULL' if n is None else repr(n)}, "
                        f"{'NULL' if v is None else v}, "
                        f"{'NULL' if t is None else repr(t)})"
                    )
                elif op == "upd":
                    v, n = rng.choice([None, -60, 0, 7, 42]), rng.choice(names)
                    lo = rng.randint(1, 14)
                    hi = lo + rng.randint(0, 6)
                    sql = (
                        f"UPDATE OR IGNORE items SET (val, name) = "
                        f"({'NULL' if v is None else v}, {'NULL' if n is None else repr(n)}) "
                        f"WHERE id BETWEEN {lo} AND {hi}"
                    )
                elif op == "upd_from":
                    err = run_pair(mcon, rcon, "DELETE FROM deltas", f"expr_upd_{seed}")
                    if err:
                        return err
                    for _ in range(rng.randint(1, 4)):
                        tid = rng.randint(1, 20)
                        dl = rng.choice([-15, 0, 5, 15, None])
                        nt, nn = rng.choice(tags), rng.choice(names)
                        ins_d = (
                            f"INSERT INTO deltas VALUES ({tid}, {'NULL' if dl is None else dl}, "
                            f"{'NULL' if nt is None else repr(nt)}, {'NULL' if nn is None else repr(nn)})"
                        )
                        err = run_pair(mcon, rcon, ins_d, f"expr_upd_{seed}")
                        if err:
                            return err
                    sql = (
                        "UPDATE OR IGNORE items AS dst "
                        "SET (val, tag) = (coalesce(dst.val, 0) + coalesce(src.s, 0), coalesce(src.mt, dst.tag)) "
                        "FROM (SELECT target_id, sum(delta) AS s, min(new_tag) AS mt "
                        "      FROM deltas GROUP BY target_id) AS src "
                        "WHERE dst.id = src.target_id"
                    )
                elif op == "del":
                    v = rng.choice([-10, 0, 10, 42])
                    sql = f"DELETE FROM items WHERE val IS NOT NULL AND abs(val) + 1 = {abs(v) + 1}"
                elif op == "wr":
                    k1 = rng.choice(["a", "b", "c"])
                    k2 = rng.randint(1, 5)
                    sc = rng.choice([-5, 0, 10, None])
                    lb = rng.choice(["X", "y", None])
                    sql = (
                        f"INSERT INTO wr VALUES ('{k1}', {k2}, {'NULL' if sc is None else sc}, "
                        f"{'NULL' if lb is None else repr(lb)}) "
                        "ON CONFLICT(k1, k2) DO UPDATE SET score = coalesce(excluded.score, wr.score), "
                        "label = coalesce(excluded.label, wr.label)"
                    )
                elif op == "sp":
                    for part in [
                        "SAVEPOINT s1",
                        "INSERT OR IGNORE INTO items VALUES (99, 'g1', 'Tmp', 55, 't1')",
                        "ROLLBACK TO s1",
                        "RELEASE s1",
                    ]:
                        err = run_pair(mcon, rcon, part, f"expr_upd_{seed}")
                        if err:
                            return err
                    continue
                else:
                    sql = rng.choice([
                        "SELECT id, name, val FROM items WHERE lower(name) = 'alice' ORDER BY id",
                        "SELECT id, name FROM items WHERE name LIKE '%!%%' ESCAPE '!' ORDER BY id",
                        "SELECT k1, k2, score * 2 FROM wr WHERE score >= 0 ORDER BY lower(label), score * 2, k1, k2",
                        "SELECT id, concat_ws('|', grp, name, val) FROM items ORDER BY id",
                    ])
                err = run_pair(mcon, rcon, sql, f"expr_upd_{seed}")
                if err:
                    return err

            for check in [
                "SELECT id, grp, name, val, tag FROM items ORDER BY id",
                "SELECT k1, k2, score, label FROM wr ORDER BY k1, k2",
                "PRAGMA integrity_check",
            ]:
                err = run_pair(mcon, rcon, check, f"expr_upd_{seed}")
                if err:
                    return err
        finally:
            mcon.close()
            rcon.close()
    return None


def fuzz_fts5_and_external_triggers(lib: ctypes.CDLL, seed: int, ops: int) -> str | None:
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory() as tmp:
        mpath = os.path.join(tmp, "m_fts.db")
        rpath = os.path.join(tmp, "r_fts.db")
        mcon = ModernConn(lib, mpath)
        rcon = sqlite3.connect(rpath, isolation_level=None)
        try:
            setup = [
                "CREATE TEMP TABLE temp_note(k INT)",
                "CREATE TABLE articles(id INTEGER PRIMARY KEY, title TEXT, body TEXT)",
                "CREATE VIRTUAL TABLE articles_fts USING fts5(title, body, content='articles', content_rowid='id', prefix='2')",
                "CREATE TRIGGER art_ai AFTER INSERT ON articles BEGIN INSERT INTO articles_fts(rowid, title, body) VALUES (NEW.id, NEW.title, NEW.body); END",
                "CREATE TRIGGER art_ad AFTER DELETE ON articles BEGIN INSERT INTO articles_fts(articles_fts, rowid, title, body) VALUES ('delete', OLD.id, OLD.title, OLD.body); END",
                "CREATE TRIGGER art_au AFTER UPDATE ON articles BEGIN INSERT INTO articles_fts(articles_fts, rowid, title, body) VALUES ('delete', OLD.id, OLD.title, OLD.body); INSERT INTO articles_fts(rowid, title, body) VALUES (NEW.id, NEW.title, NEW.body); END",
                "CREATE TABLE mirror(id INTEGER PRIMARY KEY, txt TEXT)",
                "CREATE VIRTUAL TABLE mirror_fts USING fts5(txt)",
                "CREATE TRIGGER mir_ai AFTER INSERT ON mirror BEGIN INSERT INTO mirror_fts(rowid, txt) VALUES (NEW.id, NEW.txt); END",
                "CREATE TRIGGER mir_au AFTER UPDATE ON mirror BEGIN UPDATE mirror_fts SET txt = NEW.txt WHERE rowid = OLD.id; END",
                "CREATE TRIGGER mir_ad AFTER DELETE ON mirror BEGIN DELETE FROM mirror_fts WHERE rowid = OLD.id; END",
            ]
            for s in setup:
                err = run_pair(mcon, rcon, s, f"fts5_trig_{seed}")
                if err:
                    return err

            vocab = ["alpha", "beta", "gamma", "delta", "sqlite", "modern", "search", "engine", "index", "query"]
            for _ in range(ops):
                op = rng.choices(["ins", "upd", "del", "q", "cmd", "tx", "mir"], weights=[24, 14, 10, 30, 8, 6, 8])[0]
                if op == "ins":
                    rid = rng.randint(1, 30)
                    t = " ".join(rng.choices(vocab, k=rng.randint(1, 3)))
                    b = " ".join(rng.choices(vocab, k=rng.randint(4, 14)))
                    sql = f"INSERT OR IGNORE INTO articles VALUES ({rid}, '{t}', '{b}')"
                elif op == "upd":
                    rid = rng.randint(1, 30)
                    b = " ".join(rng.choices(vocab, k=rng.randint(4, 14)))
                    sql = f"UPDATE articles SET body = '{b}' WHERE id = {rid}"
                elif op == "del":
                    rid = rng.randint(1, 30)
                    sql = f"DELETE FROM articles WHERE id = {rid}"
                elif op == "cmd":
                    c = rng.choice(["optimize", "integrity-check"])
                    sql = f"INSERT INTO articles_fts(articles_fts) VALUES ('{c}')"
                elif op == "tx":
                    rid = rng.randint(40, 50)
                    for part in [
                        "BEGIN",
                        f"INSERT OR IGNORE INTO articles VALUES ({rid}, 'tx', 'alpha beta gamma delta')",
                        "SAVEPOINT sp_fts",
                        f"UPDATE articles SET body = 'omega sqlite engine' WHERE id = {rid}",
                        "ROLLBACK TO sp_fts",
                        "RELEASE sp_fts",
                        "COMMIT",
                    ]:
                        err = run_pair(mcon, rcon, part, f"fts5_trig_{seed}")
                        if err:
                            return err
                    continue
                elif op == "mir":
                    rid = rng.randint(1, 10)
                    w = " ".join(rng.choices(vocab, k=3))
                    for part in [
                        f"INSERT OR IGNORE INTO mirror VALUES ({rid}, '{w}')",
                        f"UPDATE mirror SET txt = '{w} extra' WHERE id = {rid}",
                        "SELECT rowid, txt FROM mirror_fts ORDER BY rowid",
                    ]:
                        err = run_pair(mcon, rcon, part, f"fts5_trig_{seed}")
                        if err:
                            return err
                    continue
                else:
                    w1, w2 = rng.sample(vocab, 2)
                    q = rng.choice([w1, f"{w1} AND {w2}", f"{w1} OR {w2}", f"{w1[:2]}*", f"NEAR({w1} {w2}, 3)"])
                    sql = (
                        f"SELECT rowid, title, snippet(articles_fts, 1, '<', '>', '...', 4) "
                        f"FROM articles_fts WHERE articles_fts MATCH '{q}' ORDER BY rowid"
                    )
                err = run_pair(mcon, rcon, sql, f"fts5_trig_{seed}")
                if err:
                    return err
        finally:
            mcon.close()
            rcon.close()

        # Cross-engine verification: open Modern SQLite's FTS5 DB directly in upstream SQLite!
        up = sqlite3.connect(mpath)
        ref = sqlite3.connect(rpath)
        try:
            if up.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
                return f"[fts5_trig_{seed}] upstream PRAGMA integrity_check failed"
            up.execute("INSERT INTO articles_fts(articles_fts) VALUES ('integrity-check')")
            up_rows = up.execute("SELECT rowid, title, body FROM articles_fts ORDER BY rowid").fetchall()
            ref_rows = ref.execute("SELECT rowid, title, body FROM articles_fts ORDER BY rowid").fetchall()
            if up_rows != ref_rows:
                return f"[fts5_trig_{seed}] cross-engine FTS5 row mismatch"
        finally:
            up.close()
            ref.close()
    return None


def fuzz_json_math_pragma_windows(lib: ctypes.CDLL, seed: int) -> str | None:
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory() as tmp:
        mcon = ModernConn(lib, os.path.join(tmp, "m_misc.db"))
        rcon = sqlite3.connect(os.path.join(tmp, "r_misc.db"), isolation_level=None)
        try:
            stmts = [
                "CREATE TEMP TABLE tt(k INT PRIMARY KEY, v TEXT)",
                "SELECT schema, name, type FROM pragma_table_list WHERE schema = 'temp' ORDER BY name",
                "WITH RECURSIVE r(n) AS (SELECT 1 UNION SELECT 2 UNION ALL SELECT n+3 FROM r WHERE n < 15 UNION SELECT n*2 FROM r WHERE n < 10) SELECT n FROM r ORDER BY n",
                "SELECT ceil(-2.3), floor(2.3), trunc(-2.9), pow(2, 10), mod(-17, 5), sqrt(81), sqrt(-1), concat_ws('-', 'a', NULL, 'b', 3), hex(unhex('48-65-6c-6c-6f', '-'))",
                "SELECT json('{a: 1, b: ''hi'', c: +2, d: .5, e: 5., f: 0x10, g: [1,2,], /*c*/ h: true}')",
            ]
            for s in stmts:
                err = run_pair(mcon, rcon, s, f"misc_{seed}")
                if err:
                    return err

            # Random JSONB json_valid flags 4/8/12/15 parity
            base = bytearray(rcon.execute("SELECT jsonb('{\"a\":1,\"b\":[true,null,\"hi\",-3.5]}')").fetchone()[0])
            for i in range(400):
                if i < 200:
                    b = bytearray(base)
                    for _ in range(rng.randint(1, 3)):
                        b[rng.randrange(len(b))] = rng.randrange(256)
                    blob = bytes(b)
                else:
                    blob = rng.randbytes(rng.randint(0, 24))
                hx = blob.hex()
                for fl in (4, 8, 12, 15):
                    err = run_pair(mcon, rcon, f"SELECT json_valid(X'{hx}', {fl})", f"jsonb_{seed}")
                    if err:
                        return err
        finally:
            mcon.close()
            rcon.close()
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description="Stage C-F live differential fuzzer")
    parser.add_argument("--library", type=Path, required=True, help="Path to libmodern_sqlite3 shared library")
    parser.add_argument("--seeds", type=int, default=10, help="Number of randomized seeds per workload")
    parser.add_argument("--ops", type=int, default=120, help="Operations per seed")
    args = parser.parse_args()

    lib = load_modern_library(args.library)
    for seed in range(1, args.seeds + 1):
        for fn in (
            lambda s=seed: fuzz_expr_partial_update_from(lib, s, args.ops),
            lambda s=seed: fuzz_fts5_and_external_triggers(lib, s, args.ops),
        ):
            err = fn()
            if err:
                print(err, file=sys.stderr)
                return 1
    err = fuzz_json_math_pragma_windows(lib, 2026)
    if err:
        print(err, file=sys.stderr)
        return 1

    print(
        f"Stage C-F differential fuzzing passed: "
        f"{args.seeds}x{args.ops} expr/partial/UPDATE..FROM/WITHOUT ROWID/LIKE ESCAPE, "
        f"{args.seeds}x{args.ops} FTS5 binary LSM + external triggers + upstream SQLite {sqlite3.sqlite_version} interop, "
        f"JSON5/JSONB/math/recursive/pragma_table_list."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
