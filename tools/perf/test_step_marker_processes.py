#!/usr/bin/env python3
"""Several processes appending step markers to ONE file must leave only whole lines.

core/StepMarker.h is compiled into a small writer (profkit/selftest/marker_writer.cpp); the test
starts several writers on one LUMINUMBRA_STEP_MARKERS file, then reads it with the strict reader and
by hand. It needs a C++ compiler (g++ or clang++); without one the tests are skipped, and the CI
log says so, because a skip is "not evaluated", never a pass.

`build_writer(include_root)` takes the directory that holds luminumbra_common/, so the same test can
be pointed at another revision of the header.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from profkit import steps  # noqa: E402

REPO = HERE.parent.parent
WRITER = HERE / "profkit" / "selftest" / "marker_writer.cpp"
PROCESSES = 6
LINES_PER_PROCESS = 4000


def build_writer(include_root: Path, out_dir: Path) -> tuple[Path | None, str]:
    compiler = shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        return None, "no C++ compiler (g++ or clang++) on this machine"
    binary = out_dir / "marker_writer"
    result = subprocess.run([compiler, "-O1", "-std=c++20", "-pthread", "-I", str(include_root), str(WRITER),
                             "-o", str(binary)], capture_output=True, text=True, encoding="utf-8")
    if result.returncode != 0:
        return None, "marker_writer did not build: " + result.stderr.strip()[-400:]
    return binary, compiler


def run_writers(binary: Path, marker_file: Path, processes: int = PROCESSES, lines: int = LINES_PER_PROCESS) -> None:
    env = dict(os.environ, LUMINUMBRA_STEP_MARKERS=str(marker_file))
    running = [subprocess.Popen([str(binary), str(lines), f"writer_{n}"], env=env) for n in range(processes)]
    for process in running:
        if process.wait() != 0:
            raise RuntimeError(f"marker_writer exited with {process.returncode}")


def damaged_lines(marker_file: Path) -> list[str]:
    """Lines that are not exactly `step<TAB>` + 7 whole fields (a by-hand check, independent of the reader)."""
    bad = []
    with open(marker_file, "r", encoding="utf-8", errors="replace", newline="") as handle:
        for raw in handle:
            fields = raw.rstrip("\n").split("\t")
            if not raw.endswith("\n") or len(fields) != 8 or fields[0] != "step" or not all(f.isdigit() for f in fields[1:3] + fields[4:]):
                bad.append(raw)
    return bad


class MarkerFileFromManyProcesses(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = Path(tempfile.mkdtemp(prefix="stepmarker-"))
        cls.binary, cls.note = build_writer(REPO / "src", cls.work)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    def setUp(self):
        if self.binary is None:
            self.skipTest("unevaluated: " + self.note)

    def test_every_line_is_whole(self):
        marker_file = self.work / "many.tsv"
        marker_file.unlink(missing_ok=True)
        run_writers(self.binary, marker_file)
        self.assertEqual(damaged_lines(marker_file)[:3], [])
        found, refused = steps.read_marker_file_checked(marker_file)
        self.assertEqual(refused, 0)
        self.assertEqual(len(found), PROCESSES * LINES_PER_PROCESS)
        # Every process wrote its own whole, in-order series.
        for n in range(PROCESSES):
            series = [step.index for step in found if step.label == f"writer_{n}"]
            self.assertEqual(series, [900_000_000 + k for k in range(1, LINES_PER_PROCESS + 1)])


class StrictReader(unittest.TestCase):
    GOOD = "step\t4242\t4243\tserver_tick\t17\t1000000\t1900000\t800000"

    def read(self, *lines):
        return steps.read_markers_checked(list(lines))

    def test_a_whole_line_is_kept(self):
        found, refused = self.read(self.GOOD)
        self.assertEqual((len(found), refused), (1, 0))

    def test_merged_digits_are_refused(self):
        torn = [
            "step\t42424243\t4243\tserver_tick\t17\t1000000\t1900000\t800000",   # pid with the next line's digits
            "step\t4242\t4243\tserver_tick\t17\t1000000\t1900000\t80000012345678",   # cpu far beyond the step
            "step\t4242\t4243\tserver_tick\t1700000000000000000000\t1000000\t1900000\t800000",   # index past 2^48
            "step\t4242\t4243\tserver_tick\t17\t1000000\t99999999999999999999\t800000",   # a step of 3000 years
            "step\t4242\t4243\tserver_t\x00ck\t17\t1000000\t1900000\t800000",   # damaged label
            "step\t4242\t4243\tserver_tick\t17\t1900000\t1000000\t800000",   # ends before it starts
            "step\t4242\t4243\tserver_tick\t17\t1000000\t1900000\t800000step\t1\t2\tx\t3\t4\t5\t6",   # two lines run together
        ]
        for line in torn:
            found, refused = self.read(line)
            self.assertEqual((len(found), refused), (0, 1), line)

    def test_counts_every_refused_line_and_keeps_the_rest(self):
        found, refused = self.read(self.GOOD, "garbage", "", "step\t1\t2", self.GOOD.replace("\t17\t", "\t18\t"))
        self.assertEqual([step.index for step in found], [17, 18])
        self.assertEqual(refused, 2)   # blank lines are not lines

    def test_a_real_line_with_cpu_a_little_over_wall_is_kept(self):
        # Seen in a real capture under load: cpu 872 us for a 777 us step.
        found, refused = self.read("step\t35746\t35746\tserver_tick\t278\t683917924932471\t683917925709808\t871980")
        self.assertEqual((len(found), refused), (1, 0))


if __name__ == "__main__":
    unittest.main()
