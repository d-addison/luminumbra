#!/usr/bin/env python3
"""Reproduce host load for the load-sensitive Python tests of #1902, deterministically.

Two tests failed only on a loaded host (load average 60-70) and passed on rerun:

* the acceptance custody restart case, whose crashing child missed a fixed 12 s
  deadline (TimeoutExpired);
* the RmlUi descendant containment check, which read a killed process state once and
  saw it still runnable (tools/ci/test_rmlui_source.py, OwnedCommandLifetime
  test_descendant_that_exits_after_the_check_starts_is_accepted_as_a_zombie,
  reproduces that one with a descendant that exits after a fixed delay).

Saturating a shared host with CPU burners would make the check itself the problem.
Instead the custody case's child sleeps before it starts, which is what a starved
scheduler does to it, for longer than the nominal deadline:

* at the nominal deadline (scale 1) the case must FAIL with TimeoutExpired, which
  proves the starvation is real and that the deadline, not the code under test, is
  what a loaded host trips over;
* with the documented scale the same case must PASS.
"""
from __future__ import annotations

import importlib.util
import os
import re
import subprocess
import sys
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ACCEPTANCE = ROOT / "tools/ci/test_check_acceptance_matrix.py"
CASE = "AcceptanceCustodyTests.test_restart_reacquires_enrolled_partial_output_and_pending_files_case_3"
SCALE_VARIABLE = "LUMINUMBRA_TEST_TIMEOUT_SCALE"
STARVE_VARIABLE = "LUMINUMBRA_TEST_CHILD_STARVE"
# Longer than the nominal 12 s child deadline, shorter than the scaled one (120 s).
STARVE_SECONDS = 14
# Hang guard for the two case runs; ordinary runs finish in well under a minute.
HANG_GUARD = 300
# Suites whose child processes missed a fixed deadline on a loaded host after #1902 (a 2 s
# YAML parser child, a 10 s CMake configure). Every child wait in them goes through
# child_timeout() so LUMINUMBRA_TEST_TIMEOUT_SCALE reaches it.
SCALED_CHILD_SUITES = (
    ROOT / "tools/ci/test_check_workflow_trusted_checkout.py",
    ROOT / "tools/ci/test_first_party_exceptions.py",
)
LITERAL_TIMEOUT = re.compile(r"\btimeout\s*=\s*[0-9]")


def load_acceptance():
    spec = importlib.util.spec_from_file_location("acceptance_load_check", ACCEPTANCE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_suite(path):
    spec = importlib.util.spec_from_file_location("load_sensitive_" + path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def start_case(scale):
    environment = dict(os.environ)
    environment.pop(SCALE_VARIABLE, None)
    if scale is not None:
        environment[SCALE_VARIABLE] = scale
    environment[STARVE_VARIABLE] = str(STARVE_SECONDS)
    return subprocess.Popen([sys.executable, "-I", "-B", str(ACCEPTANCE), CASE], cwd=ROOT, env=environment,
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True)


class StarvedCustodyChild(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Both runs sleep, so overlap them: the class costs one starvation, not two.
        cls.nominal, cls.scaled = start_case(None), start_case("10")
        cls.addClassCleanup(cls.nominal.kill)
        cls.addClassCleanup(cls.scaled.kill)
        cls.nominal_output = cls.nominal.communicate(timeout=HANG_GUARD)[0]
        cls.scaled_output = cls.scaled.communicate(timeout=HANG_GUARD)[0]

    def test_nominal_deadline_is_starved_out(self):
        self.assertNotEqual(self.nominal.returncode, 0, self.nominal_output)
        self.assertIn("TimeoutExpired", self.nominal_output)

    def test_scaled_deadline_survives_the_same_starvation(self):
        self.assertEqual(self.scaled.returncode, 0, self.scaled_output)
        self.assertIn("Ran 1 test", self.scaled_output)


class ChildDeadlineKnob(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.module = load_acceptance()

    def deadline(self, value):
        return self.module._child_deadline({} if value is None else {SCALE_VARIABLE: value})

    def test_default_is_the_nominal_deadline_the_partition_budgets_use(self):
        self.assertEqual(self.deadline(None), self.module._CHILD_TIMEOUT)
        self.assertEqual(self.deadline(""), self.module._CHILD_TIMEOUT)
        self.assertEqual(self.module._CHILD_TIMEOUT, 12)

    def test_scale_multiplies_the_nominal_deadline(self):
        self.assertEqual(self.deadline("10"), 120)
        self.assertEqual(self.deadline(" 2.5 "), 30)

    def test_deadline_has_a_hard_cap(self):
        self.assertEqual(self.deadline("1000000"), self.module._CHILD_DEADLINE_CAP)

    def test_unusable_scales_are_refused(self):
        for value in ("0", "0.5", "-3", "abc", "nan", "inf", "-inf"):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, SCALE_VARIABLE):
                self.deadline(value)


class ScaledChildSuites(unittest.TestCase):
    def test_no_child_wait_uses_a_fixed_deadline(self):
        for path in SCALED_CHILD_SUITES:
            text = path.read_text(encoding="utf-8")
            with self.subTest(suite=path.name):
                fixed = [number for number, line in enumerate(text.splitlines(), 1)
                         if LITERAL_TIMEOUT.search(line)]
                self.assertEqual(fixed, [], f"{path.name}: fixed child deadline; use child_timeout()")
                self.assertIn("timeout=child_timeout(", text)

    def test_each_suite_scales_and_caps_like_the_acceptance_knob(self):
        for path in SCALED_CHILD_SUITES:
            module = load_suite(path)
            with self.subTest(suite=path.name):
                self.assertEqual(module.child_timeout(2, {}), 2)
                self.assertEqual(module.child_timeout(2, {SCALE_VARIABLE: ""}), 2)
                self.assertEqual(module.child_timeout(2, {SCALE_VARIABLE: "10"}), 20)
                self.assertEqual(module.child_timeout(10, {SCALE_VARIABLE: "1000000"}), 600)
                for value in ("0", "0.5", "-3", "abc", "nan", "inf"):
                    with self.assertRaisesRegex(ValueError, SCALE_VARIABLE):
                        module.child_timeout(2, {SCALE_VARIABLE: value})


class ShaderScanCostClock(unittest.TestCase):
    """The naming suite's linear-scan bound must count CPU time, not time spent waiting for a CPU."""

    def test_time_waiting_for_a_cpu_does_not_count_against_the_bound(self):
        naming = load_suite(ROOT / "tools/ci/test_check_naming.py")
        case = naming.ShaderScanCostTests("test_reused_layout_close_does_not_rematch_the_same_suffix")
        # Sleeping stands in for a starved scheduler: the scan is not running, the clock is.
        stall = case.BOUND_SECONDS + 0.3
        result, seconds = case.timed(lambda text: time.sleep(stall) or text, "x")
        self.assertEqual(result, "x")
        self.assertLess(seconds, case.BOUND_SECONDS)

    def test_cpu_spent_in_the_scan_still_counts(self):
        naming = load_suite(ROOT / "tools/ci/test_check_naming.py")
        case = naming.ShaderScanCostTests("test_reused_layout_close_does_not_rematch_the_same_suffix")

        def spin(text):
            end = time.process_time() + 0.2
            while time.process_time() < end:
                pass
            return text

        _result, seconds = case.timed(spin, "x")
        self.assertGreaterEqual(seconds, 0.2)


if __name__ == "__main__":
    unittest.main()
