import pathlib
import tempfile
import unittest

from tools.check_engineering_discipline import (
    MAX_TEST_CPP_LINES,
    MAX_TEST_HPP_LINES,
    check_test_tu_line_limits,
)


class TestTuLineLimitRatchetTest(unittest.TestCase):
    def test_repository_test_files_satisfy_line_limits(self) -> None:
        self.assertEqual([], check_test_tu_line_limits())

    def test_oversized_test_cpp_and_hpp_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            unit_dir = root / "tests" / "unit"
            unit_dir.mkdir(parents=True)
            (unit_dir / "too_big_test.cpp").write_text(
                "\n" * (MAX_TEST_CPP_LINES + 1), encoding="utf-8"
            )
            (unit_dir / "too_big_support.hpp").write_text(
                "\n" * (MAX_TEST_HPP_LINES + 1), encoding="utf-8"
            )
            (unit_dir / "ok_test.cpp").write_text("\n" * 100, encoding="utf-8")

            errors = check_test_tu_line_limits(root)
            self.assertEqual(2, len(errors), errors)
            self.assertTrue(any("too_big_test.cpp" in err for err in errors))
            self.assertTrue(any("too_big_support.hpp" in err for err in errors))


if __name__ == "__main__":
    unittest.main()
