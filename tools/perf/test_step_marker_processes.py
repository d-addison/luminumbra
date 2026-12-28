#!/usr/bin/env python3
"""Several processes appending step markers to ONE file must leave only whole lines.

core/StepMarker.h is compiled into a small writer (profkit/selftest/marker_writer.cpp); the test
starts several writers on one LUMINUMBRA_STEP_MARKERS file, then reads it with the strict reader and
by hand. Only the writer tests need a compiler. A missing compiler skips them, and a compilation
error fails the suite.

`build_writer(include_root, out_dir)` takes the directory that holds luminumbra_common/, so the
same test can be pointed at another revision of the header.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from profkit import compare, record, report, runner, steps  # noqa: E402

REPO = HERE.parent.parent
WRITER = HERE / "profkit" / "selftest" / "marker_writer.cpp"
PROCESSES = 6
LINES_PER_PROCESS = 4000
GOOD = "step\t4242\t4243\tserver_tick\t17\t1000000\t1900000\t800000"


def build_writer(include_root: Path, out_dir: Path) -> tuple[Path | None, str]:
    binary = out_dir / ("marker_writer.exe" if os.name == "nt" else "marker_writer")
    compiler = shutil.which("g++") or shutil.which("clang++")
    if compiler:
        command = [compiler, "-O1", "-std=c++20", "-pthread", "-I", str(include_root),
                   str(WRITER), "-o", str(binary)]
    elif os.name == "nt" and (compiler := shutil.which("cl")):
        command = [compiler, "/nologo", "/std:c++20", "/EHsc", "/O1", "/W4", "/WX",
                   f"/I{include_root}", str(WRITER), f"/Fo{out_dir / 'marker_writer.obj'}",
                   f"/Fe{binary}"]
    else:
        return None, "no C++ compiler (g++, clang++ or MSVC) on this machine"
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                            errors="replace")
    if result.returncode != 0:
        raise RuntimeError(f"marker_writer did not build with {compiler}\n"
                           f"{result.stdout}{result.stderr}")
    return binary, compiler


def run_writers(binary: Path, marker_file: Path, processes: int = PROCESSES,
                lines: int = LINES_PER_PROCESS) -> None:
    env = dict(os.environ, LUMINUMBRA_STEP_MARKERS=str(marker_file))
    running = [subprocess.Popen([str(binary), str(lines), f"writer_{n}"], env=env)
               for n in range(processes)]
    for process in running:
        if process.wait() != 0:
            raise RuntimeError(f"marker_writer exited with {process.returncode}")


def damaged_lines(marker_file: Path) -> list[str]:
    """Check the prefix, seven whole fields and final newline independently of the reader."""
    bad = []
    with open(marker_file, "r", encoding="utf-8", errors="replace", newline="") as handle:
        for raw in handle:
            fields = raw.rstrip("\r\n").split("\t")
            if (not raw.endswith("\n") or len(fields) != 8 or fields[0] != "step"
                    or not all(f.isdigit() for f in fields[1:3] + fields[4:])):
                bad.append(raw)
    return bad


class WriterHarness(unittest.TestCase):
    def test_missing_compiler_allows_skip(self):
        with mock.patch.object(shutil, "which", return_value=None):
            binary, reason = build_writer(REPO / "src", HERE)
        self.assertIsNone(binary)
        self.assertIn("no C++ compiler", reason)

    def test_compiler_error_fails_with_diagnostics(self):
        failed = subprocess.CompletedProcess(["g++"], 1, stdout="", stderr="bad header")
        with (
            mock.patch.object(shutil, "which", return_value="g++"),
            mock.patch.object(subprocess, "run", return_value=failed),
            self.assertRaisesRegex(RuntimeError, "bad header"),
        ):
            build_writer(REPO / "src", HERE)


class MarkerFileFromManyProcesses(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = Path(tempfile.mkdtemp(prefix="stepmarker-"))
        cls.addClassCleanup(shutil.rmtree, cls.work, ignore_errors=True)
        cls.binary, note = build_writer(REPO / "src", cls.work)
        if cls.binary is None:
            raise unittest.SkipTest("unevaluated: " + note)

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

    def test_labels_round_trip_through_the_reader(self):
        marker_file = self.work / "labels.tsv"
        env = dict(os.environ, LUMINUMBRA_STEP_MARKERS=str(marker_file))
        for label in ("world tick\tA9_.:+-!", "", "x" * 65):
            subprocess.run([str(self.binary), "1", label], env=env, check=True)
        found, refused = steps.read_marker_file_checked(marker_file)
        self.assertEqual(refused, 0)
        self.assertEqual([step.label for step in found], ["world_tick_A9_.:+-_", "_", "x" * 64])

    if sys.platform == "linux":
        def test_short_append_stops_the_writer_without_a_retry(self):
            import resource

            def limit_file_size():
                resource.setrlimit(resource.RLIMIT_FSIZE, (4, 4))

            # The first write fits just "step". A retry or a second write would raise SIGXFSZ.
            marker_file = self.work / "short.tsv"
            env = dict(os.environ, LUMINUMBRA_STEP_MARKERS=str(marker_file))
            subprocess.run([str(self.binary), "2"], env=env, check=True,
                           preexec_fn=limit_file_size)
            self.assertEqual(marker_file.read_bytes(), b"step")
            self.assertEqual(steps.read_marker_file_checked(marker_file), ([], 1))


class StrictReader(unittest.TestCase):
    def read(self, *lines):
        return steps.read_markers_checked(list(lines))

    def test_a_whole_line_is_kept(self):
        found, refused = self.read(GOOD)
        self.assertEqual((len(found), refused), (1, 0))

    def test_file_requires_lf_or_crlf_even_after_plausible_cpu_digits(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "steps.tsv"
            for tail in (GOOD[:-3], GOOD, GOOD + "\r"):
                with self.subTest(tail=tail):
                    path.write_bytes(f"{GOOD}\r\n{GOOD}\n{tail}".encode())
                    found, refused = steps.read_marker_file_checked(path)
                    self.assertEqual([step.cpu_ns for step in found], [800_000, 800_000])
                    self.assertEqual(refused, 1)
                    self.assertEqual(damaged_lines(path), [tail])

    def test_restored_ticks_up_to_the_world_clock_limit(self):
        valid = [0, (1 << 48) + 1, (1 << 62) - 1]
        lines = [GOOD.replace("\t17\t", f"\t{tick}\t") for tick in [*valid, 1 << 62, -1]]
        found, refused = self.read(*lines)
        self.assertEqual([step.index for step in found], valid)
        self.assertEqual(refused, 2)

    def test_merged_digits_are_refused(self):
        torn = [
            GOOD.replace("4242", "42424243"),  # pid with the next line's digits
            GOOD + "12345678",  # CPU far beyond the step
            GOOD.replace("\t17\t", "\t1700000000000000000000\t"),  # index past the tick limit
            GOOD.replace("1900000", "99999999999999999999"),  # a step of 3000 years
            GOOD.replace("tick", "t\x00ck"),  # damaged label
            GOOD.replace("1000000\t1900000", "1900000\t1000000"),  # ends before it starts
            GOOD + "step\t1\t2\tx\t3\t4\t5\t6",  # two lines run together
        ]
        for line in torn:
            found, refused = self.read(line)
            self.assertEqual((len(found), refused), (0, 1), line)

    def test_counts_every_refused_line_and_keeps_the_rest(self):
        next_line = GOOD.replace("\t17\t", "\t18\t")
        found, refused = self.read(GOOD, "garbage", "", "step\t1\t2", next_line)
        self.assertEqual([step.index for step in found], [17, 18])
        self.assertEqual(refused, 2)   # blank lines are not lines

    def test_a_real_line_with_cpu_a_little_over_wall_is_kept(self):
        # Seen in a real capture under load: cpu 872 us for a 777 us step.
        found, refused = self.read(
            "step\t35746\t35746\tserver_tick\t278\t683917924932471\t683917925709808\t871980")
        self.assertEqual((len(found), refused), (1, 0))


class MarkerReporting(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        patcher = mock.patch.object(record, "environment")
        environment = patcher.start()
        self.addCleanup(patcher.stop)
        environment.git_stamp.return_value = {"commit": "fixture"}
        environment.binary_stamp.return_value = {}
        environment.machine_stamp.return_value = {"cpu": "fixture"}
        environment.LoadMeter.return_value.finish.return_value = {"cpus": 1}

    def imported(self, text, script=None):
        marker_file = self.work / "steps.tsv"
        marker_file.write_bytes(text.encode())
        return record.document_from_files("writer", script, marker_file, 500)

    def test_marker_only_report_warns_even_if_no_steps_survive(self):
        for prefix, kept in (("", 0), (GOOD + "\n", 1)):
            with self.subTest(kept=kept):
                document = self.imported(prefix + "damaged\nstep\t42\n")
                process = document["processes"][0]
                self.assertEqual(process["steps"]["count"], kept)
                self.assertEqual(process["steps"]["marker_lines_refused"], 2)
                warning, = process["warnings"]
                self.assertIn(f"2 refused, {kept} kept", warning)
                self.assertIn(f"WARNING: {warning}", report.render_text(document))

    def test_record_without_sampling_preserves_marker_warning(self):
        def start(name, argv, env, cwd, log, profiled):
            Path(env["LUMINUMBRA_STEP_MARKERS"]).write_bytes(f"{GOOD}\nbad\n".encode())
            return runner.Child(name, argv, mock.Mock(), 0, log, profiled,
                                target_pid=4242, returncode=0)

        with mock.patch.object(record, "runner") as processes:
            processes.start.side_effect = start
            processes.read_artifact.return_value = None
            processes.usage_dict.return_value = None
            document = record.record(
                "selftest-planted", out_dir=self.work, binaries={"planted": WRITER}, source=REPO,
                overrides={}, perf_path=None, keep_raw=False, build_type=None, compiler=None,
                profile=False)
        self.assertEqual(document["work"]["steps_counted"], 1)
        self.assertEqual(document["processes"][0]["steps"]["marker_lines_refused"], 1)
        self.assertIn("1 refused, 1 kept", report.render_text(document))

    def test_recorded_children_never_see_the_users_data_folders(self):
        user = self.work / "real-user"
        names = ("XDG_DATA_HOME", "XDG_CONFIG_HOME", "LOCALAPPDATA", "APPDATA")
        seen = []

        def start(name, argv, env, cwd, log, profiled):
            seen.append({key: env[key] for key in names})
            return runner.Child(name, argv, mock.Mock(), 0, log, profiled,
                                target_pid=4242, returncode=0)

        out = self.work / "out"
        with mock.patch.dict(os.environ, {key: str(user) for key in names}), \
                mock.patch.object(record, "runner") as processes:
            processes.start.side_effect = start
            processes.read_artifact.return_value = None
            processes.usage_dict.return_value = None
            record.record("selftest-planted", out_dir=out, binaries={"planted": WRITER},
                          source=REPO, overrides={}, perf_path=None, keep_raw=False,
                          build_type=None, compiler=None, profile=False)
        child, = seen
        for key in names:
            self.assertTrue(Path(child[key]).is_relative_to(out), key)
        self.assertFalse(user.exists())

    def test_comparison_retains_counts_and_warns_only_for_affected_build(self):
        clean = self.imported(GOOD + "\n")
        partial = self.imported(GOOD + "\nbad\n")
        damaged = self.imported("bad\nbad\n")
        self.assertNotIn("WARNING", report.render_text(clean))
        runs = {"A": [clean, clean], "B": [partial, damaged]}
        outcome = compare.run_pairs(2, lambda label, index: runs[label][index])
        document = compare.build_document(
            scenario="writer", builds={"A": {}, "B": {}}, measures=outcome["measures"],
            order=outcome["order"], min_effect=0.05, load={"quiet": True}, stamp={},
            work_equal=None)
        self.assertEqual([run["marker_lines_refused"] for run in document["runs"]["B"]], [1, 2])
        self.assertEqual(document["runs"]["B"][0]["primary"], 0.8)
        self.assertIsNone(document["runs"]["B"][1]["primary"])
        warning, = document["warnings"]
        self.assertIn("Build B", warning)
        self.assertIn("3 refused", warning)
        self.assertIn(f"WARNING: {warning}", compare.render_text(document))

    def test_sampled_report_keeps_its_marker_refusal_count(self):
        script = HERE / "testdata" / "profile" / "planted.script.txt"
        document = self.imported(GOOD + "\n" + GOOD[:-3], script)
        self.assertEqual(document["processes"][0]["profile"]["marker_lines_refused"], 1)
        self.assertIn("1 refused, 1 kept", report.render_text(document))
        self.assertEqual(compare.run_measures(document)["marker_lines_refused"], 1)


if __name__ == "__main__":
    unittest.main()
