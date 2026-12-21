#!/usr/bin/env python3

import argparse
import contextlib
import pathlib
import sqlite3
import subprocess
import tempfile
import unittest


def parse_arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=pathlib.Path, required=True)
    return parser.parse_args()


class PgoTrainerCliTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.arguments = parse_arguments()

    def run_trainer(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.arguments.binary), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            check=False,
        )

    def test_help_prints_usage_and_succeeds(self) -> None:
        completed = self.run_trainer("--help")
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertIn("modern_sqlite_pgo_trainer", completed.stdout)

    def test_quick_default_temp_path_succeeds(self) -> None:
        completed = self.run_trainer("--quick")
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertIn("PGO training complete: scale=3", completed.stdout)

    def test_quick_wal_run_cleans_up_database_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            db_path = pathlib.Path(tmpdir) / "train.db"
            completed = self.run_trainer("--quick", "--db", str(db_path))
            self.assertEqual(0, completed.returncode, completed.stderr)
            self.assertIn("PGO training complete: scale=3", completed.stdout)
            self.assertFalse(db_path.exists())
            self.assertFalse(pathlib.Path(f"{db_path}-wal").exists())
            self.assertFalse(pathlib.Path(f"{db_path}-shm").exists())

    def test_keep_db_preserves_database_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            db_path = pathlib.Path(tmpdir) / "kept.db"
            completed = self.run_trainer("--quick", "--keep-db", "--db", str(db_path))
            self.assertEqual(0, completed.returncode, completed.stderr)
            self.assertTrue(db_path.exists())
            self.assertGreater(db_path.stat().st_size, 0)
            with contextlib.closing(sqlite3.connect(str(db_path))) as conn:
                objects = {
                    row[0]
                    for row in conn.execute("SELECT name FROM sqlite_master").fetchall()
                }
            for expected in (
                "accounts",
                "kv_store",
                "jsonb_docs",
                "docs_fts",
                "idx_accounts_lower_name",
                "idx_accounts_high_bal",
                "idx_kv_grp_val",
            ):
                self.assertIn(expected, objects)

    def test_quick_in_memory_run_succeeds(self) -> None:
        completed = self.run_trainer("--quick", "--db", ":memory:")
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertIn("PGO training complete: scale=3", completed.stdout)

    def test_invalid_arguments_return_nonzero(self) -> None:
        for bad_args in (
            ("--unknown-flag",),
            ("--db",),
            ("--db", ""),
            ("--scale",),
            ("--scale", "0"),
            ("--scale", "-1"),
            ("--scale", "1001"),
            ("--scale", "abc"),
        ):
            with self.subTest(args=bad_args):
                completed = self.run_trainer(*bad_args)
                self.assertEqual(2, completed.returncode)
                self.assertIn("error:", completed.stderr)


if __name__ == "__main__":
    unittest.main(argv=[__file__])
