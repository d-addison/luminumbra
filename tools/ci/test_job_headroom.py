#!/usr/bin/env python3
"""Deterministic job deadline regressions; no native commands or sleeping."""

import contextlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location("job_headroom", Path(__file__).with_name("job_headroom.py"))
headroom = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(headroom)


class JobHeadroomTests(unittest.TestCase):
    def test_slow_successful_capture_is_red(self):
        self.assertLessEqual(headroom.MAX_JOB_TIME_SHARE, 0.8)
        self.assertTrue(headroom.check(58 * 60 + 22, 60))
        self.assertTrue(headroom.check(48 * 60, 60))
        self.assertFalse(headroom.check(30 * 60, 60))

    def test_invalid_timing_fails_closed(self):
        for elapsed, timeout in ((-1, 60), (float('nan'), 60), (float('inf'), 60),
                                 (1, 0), (1, -60), (True, 60), (1, float('inf'))):
            with self.subTest(elapsed=elapsed, timeout=timeout), self.assertRaises(ValueError):
                headroom.check(elapsed, timeout)

    def test_final_check_fails_qualification_warns_routine_and_is_quiet_when_comfortable(self):
        with tempfile.TemporaryDirectory() as temporary:
            start = Path(temporary) / "start"
            start.write_text("1000", encoding="utf-8")
            for qualification in ("true", "false"):
                for elapsed in (30 * 60, 58 * 60 + 22):
                    with self.subTest(qualification=qualification, elapsed=elapsed):
                        output = io.StringIO()
                        with patch.object(headroom.time, "time", return_value=1000 + elapsed), contextlib.redirect_stderr(output):
                            code = headroom.main(["--start-file", str(start), "--timeout-minutes", "60",
                                                  "--qualification", qualification])
                        self.assertEqual(code, int(qualification == "true" and elapsed > 3000))
                        self.assertEqual(bool(output.getvalue()), elapsed > 3000)
                        if output.getvalue():
                            self.assertIn("::error::" if qualification == "true" else "::warning::", output.getvalue())
            start.unlink()
            for qualification in ("true", "false"):
                with contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(headroom.main(["--start-file", str(start), "--timeout-minutes", "60",
                                                    "--qualification", qualification]), int(qualification == "true"))


if __name__ == "__main__":
    unittest.main()
