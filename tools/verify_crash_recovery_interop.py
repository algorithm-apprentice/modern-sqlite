#!/usr/bin/env python3
"""End-to-end OS multi-process crash-recovery + upstream SQLite 3.54.x interop verifier.

Spawns real OS `modern_sqlite_crash_worker` processes across WAL, WAL BEGIN CONCURRENT,
and rollback journal modes (DELETE, TRUNCATE, PERSIST), hard-kills writer processes
mid-flight via SIGKILL / TerminateProcess, and verifies every resulting database using
upstream Python sqlite3 (SQLite 3.54.x) `PRAGMA integrity_check` and durable receipt checks.
"""

from __future__ import annotations

import argparse
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def parse_version_tuple(raw: str) -> tuple[int, ...]:
    parts = [part.strip() for part in raw.split(".")]
    if not parts or any(not part.isdigit() for part in parts):
        raise ValueError(f"invalid version string: {raw!r}")
    return tuple(int(part) for part in parts)


def child_subprocess_env() -> dict[str, str]:
    # Strip LD_PRELOAD so preloading a pinned libsqlite3.so for the Python oracle
    # never leaks into the Modern SQLite worker child process.
    return {k: v for k, v in os.environ.items() if k != "LD_PRELOAD"}


def hard_kill(proc: subprocess.Popen[bytes]) -> None:
    if proc.poll() is not None:
        return
    proc.kill()
    proc.wait(timeout=15)


def wait_for_file(path: Path, timeout_s: float = 15.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if path.exists() and path.stat().st_size > 0:
            return
        time.sleep(0.005)
    raise TimeoutError(f"Timed out waiting for file: {path}")


def wait_for_any_file(paths: list[Path], timeout_s: float = 15.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if any(p.exists() and p.stat().st_size > 0 for p in paths):
            return
        time.sleep(0.005)
    raise TimeoutError(f"Timed out waiting for any receipt file in {paths}")


def init_db_upstream(db_path: Path, journal_mode: str) -> None:
    conn = sqlite3.connect(str(db_path))
    conn.execute(f"PRAGMA journal_mode = {journal_mode};")
    conn.execute("PRAGMA synchronous = FULL;")
    conn.executescript(
        """
        CREATE TABLE accounts(id INTEGER PRIMARY KEY, balance INTEGER NOT NULL);
        INSERT INTO accounts VALUES (1, 10000), (2, 10000), (3, 10000), (4, 10000);
        CREATE TABLE tx_log(
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            worker_id INTEGER NOT NULL,
            seq INTEGER NOT NULL,
            payload TEXT NOT NULL
        );
        CREATE INDEX idx_tx_worker_seq ON tx_log(worker_id, seq);
        CREATE TABLE shard_0(id INTEGER PRIMARY KEY, counter INTEGER NOT NULL);
        INSERT INTO shard_0 VALUES (1, 0);
        CREATE TABLE shard_1(id INTEGER PRIMARY KEY, counter INTEGER NOT NULL);
        INSERT INTO shard_1 VALUES (1, 0);
        CREATE TABLE shard_2(id INTEGER PRIMARY KEY, counter INTEGER NOT NULL);
        INSERT INTO shard_2 VALUES (1, 0);
        CREATE TABLE shard_3(id INTEGER PRIMARY KEY, counter INTEGER NOT NULL);
        INSERT INTO shard_3 VALUES (1, 0);
        """
    )
    conn.commit()
    conn.close()


def read_receipts(receipt_files: list[Path]) -> set[tuple[int, int]]:
    out: set[tuple[int, int]] = set()
    for rf in receipt_files:
        if not rf.exists():
            continue
        for line in rf.read_text(encoding="utf-8").splitlines():
            parts = line.split()
            if len(parts) == 2:
                out.add((int(parts[0]), int(parts[1])))
    return out


def verify_upstream(db_path: Path, receipt_files: list[Path], require_receipts: bool) -> int:
    conn = sqlite3.connect(str(db_path), timeout=10.0)
    try:
        ic = conn.execute("PRAGMA integrity_check;").fetchall()
        if ic != [("ok",)]:
            raise AssertionError(f"Upstream integrity_check failed on {db_path}: {ic}")
        total = conn.execute("SELECT sum(balance) FROM accounts;").fetchone()[0]
        if total != 40000:
            raise AssertionError(f"Balance conservation broken on {db_path}: {total} != 40000")
        db_pairs = set(conn.execute("SELECT worker_id, seq FROM tx_log;").fetchall())
        receipts = read_receipts(receipt_files)
        missing = receipts - db_pairs
        if missing:
            raise AssertionError(f"Lost durable committed transactions on {db_path}: {missing}")
        if require_receipts and not receipts:
            raise AssertionError(f"Expected >= 1 committed receipt on {db_path}")
        return len(receipts)
    finally:
        conn.close()


def run_wal_kill_case(worker: Path, tmp: Path, mode: str, label: str) -> None:
    db_path = tmp / f"{label}.db"
    init_db_upstream(db_path, "WAL")
    all_receipts: list[Path] = []
    child_env = child_subprocess_env()
    for wave in range(2):
        procs: list[subprocess.Popen[bytes]] = []
        ckpt: subprocess.Popen[bytes] | None = None
        try:
            readies: list[Path] = []
            wave_receipts: list[Path] = []
            for w in range(3):
                wid = wave * 10 + w
                rf = tmp / f"{label}_r_{wid}.txt"
                flag = tmp / f"{label}_ready_{wid}.flag"
                all_receipts.append(rf)
                wave_receipts.append(rf)
                readies.append(flag)
                procs.append(
                    subprocess.Popen(
                        [str(worker), mode, str(db_path), str(wid), str(rf), str(flag), "2000"],
                        env=child_env,
                    )
                )
            ckpt_flag = tmp / f"{label}_ckpt_{wave}.flag"
            ckpt = subprocess.Popen(
                [str(worker), "wal_checkpoint", str(db_path), "99", "-", str(ckpt_flag), "400"],
                env=child_env,
            )
            for flag in readies:
                wait_for_file(flag)
            wait_for_file(ckpt_flag)
            wait_for_any_file(wave_receipts)
            time.sleep(0.04)
            hard_kill(procs[0])
            time.sleep(0.03)
            hard_kill(ckpt)
            hard_kill(procs[1])
            time.sleep(0.03)
            hard_kill(procs[2])
        finally:
            if ckpt is not None:
                hard_kill(ckpt)
            for p in procs:
                hard_kill(p)

    verified = verify_upstream(db_path, all_receipts, require_receipts=True)
    print(f"[PASS] {label}: upstream SQLite {sqlite3.sqlite_version} integrity_check=ok, "
          f"{verified} durable commits verified, balance=40000")


def run_rollback_kill_case(worker: Path, tmp: Path, mode_sql: str, worker_mode: str) -> None:
    db_path = tmp / f"rb_{mode_sql.lower()}.db"
    init_db_upstream(db_path, mode_sql)
    flag = tmp / f"rb_{mode_sql.lower()}_ready.flag"
    child_env = child_subprocess_env()
    proc = subprocess.Popen(
        [str(worker), worker_mode, str(db_path), "1", "-", str(flag), "1"],
        env=child_env,
    )
    try:
        wait_for_file(flag)
    finally:
        hard_kill(proc)
    verify_upstream(db_path, [], require_receipts=False)
    conn = sqlite3.connect(str(db_path))
    try:
        rows = conn.execute("SELECT count(*) FROM tx_log;").fetchone()[0]
        if rows != 0:
            raise AssertionError(
                f"Uncommitted rows survived hot-journal recovery in {mode_sql}: {rows}"
            )
    finally:
        conn.close()
    print(f"[PASS] rollback_{mode_sql}: upstream SQLite {sqlite3.sqlite_version} hot-journal "
          f"recovery verified, integrity_check=ok, 0 leaked rows")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--worker", required=True, help="Path to modern_sqlite_crash_worker binary")
    parser.add_argument(
        "--min-sqlite-version",
        default=None,
        help="Minimum required Python sqlite3 oracle version (e.g. 3.54.0)",
    )
    args = parser.parse_args()
    worker = Path(args.worker).resolve()
    if not worker.exists():
        print(f"ERROR: worker not found: {worker}", file=sys.stderr)
        return 1
    if args.min_sqlite_version is not None:
        try:
            min_ver = parse_version_tuple(args.min_sqlite_version)
        except ValueError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 2
        if sqlite3.sqlite_version_info < min_ver:
            print(
                f"ERROR: Python sqlite3 oracle version {sqlite3.sqlite_version} is older than "
                f"required {args.min_sqlite_version}",
                file=sys.stderr,
            )
            return 2

    tmp = Path(tempfile.mkdtemp(prefix="modern_sqlite_crash_interop_"))
    try:
        print(f"Upstream SQLite version: {sqlite3.sqlite_version}")
        run_wal_kill_case(worker, tmp, "wal_transfer", "wal_immediate_kill")
        run_wal_kill_case(worker, tmp, "wal_concurrent", "wal_begin_concurrent_kill")
        run_rollback_kill_case(worker, tmp, "DELETE", "rollback_delete")
        run_rollback_kill_case(worker, tmp, "TRUNCATE", "rollback_truncate")
        run_rollback_kill_case(worker, tmp, "PERSIST", "rollback_persist")
        print("ALL 5 REAL OS CRASH-RECOVERY + UPSTREAM INTEROP CASES PASSED.")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
