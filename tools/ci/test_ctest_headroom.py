#!/usr/bin/env python3
"""CTest timeout headroom contracts, including captured Windows results."""

import ast
import contextlib
import importlib.util
import io
import json
import os
import re
import runpy
from pathlib import Path
import tempfile
import unittest
from unittest import mock


LOADER = importlib.util.spec_from_file_location("ctest_headroom", Path(__file__).with_name("ctest_headroom.py"))
M = importlib.util.module_from_spec(LOADER)
LOADER.loader.exec_module(M)


def inventory(*tests):
    return {"kind": "ctestInfo", "version": {"major": 1, "minor": 0},
            "backtraceGraph": {"commands": [], "files": [], "nodes": []}, "tests": list(tests)}


def test_entry(name, timeout=None):
    return {"name": name, "properties": [] if timeout is None else [{"name": "TIMEOUT", "value": timeout}]}


class HeadroomTests(unittest.TestCase):
    def run_cli(self, root, lines, *options, tests=None, actions=None):
        log, metadata = root / "results.log", root / "tests.json"
        log.write_text("\n".join(lines) + "\n", encoding="utf-8")
        metadata.write_text(json.dumps(inventory(*(tests or [test_entry("a", 10)]))), encoding="utf-8")
        args = ["--log", str(log), "--inventory", str(metadata), "--default-timeout", "10", *options]
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": actions or ""}), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = M.main(args)
        return code, out.getvalue(), err.getvalue()

    def test_warning_boundaries_and_exit_status(self):
        with tempfile.TemporaryDirectory() as directory:
            for seconds, warning, code in ((5.99, False, 0), (6, True, 0), (6.01, True, 0), (8, False, 1)):
                with self.subTest(seconds=seconds):
                    result, out, err = self.run_cli(Path(directory), [f"Test #1: a ... Passed {seconds} sec"])
                    self.assertEqual(result, code)
                    expected = f"ctest_headroom: WARN a: {seconds:.2f}s / 10s ({seconds * 10:.1f}%)"
                    self.assertEqual((out + err).splitlines(), [expected] if warning else
                                     (["ctest_headroom: a: 8.00s / 10s (80.0%) Passed"] if code else []))
            code, out, err = self.run_cli(Path(directory),
                                          ["Test #1: a ... Passed 6 sec\r", "Test #2: b ... Passed 7.99 sec\r"],
                                          tests=[test_entry("a", 10), test_entry("b", 10)], actions="true")
            self.assertEqual(code, 0)
            self.assertEqual(err, "")
            self.assertEqual(out.splitlines(), [
                "ctest_headroom: WARN a: 6.00s / 10s (60.0%)",
                "::warning::ctest_headroom: WARN a: 6.00s / 10s (60.0%25)",
                "ctest_headroom: WARN b: 7.99s / 10s (79.9%)",
                "::warning::ctest_headroom: WARN b: 7.99s / 10s (79.9%25)"])

    def test_annotations_only_under_github_actions_and_escape_data(self):
        with tempfile.TemporaryDirectory() as directory:
            for actions in (None, "false", "TRUE", "true"):
                with self.subTest(actions=actions):
                    code, out, err = self.run_cli(Path(directory), ["Test #1: a% ... Passed 6 sec"],
                                                  tests=[test_entry("a%", 10)], actions=actions)
                    self.assertEqual(code, 0)
                    self.assertIn("ctest_headroom: WARN a%: 6.00s / 10s (60.0%)", out + err)
                    annotations = [line for line in out.splitlines() if line.startswith("::warning::")]
                    self.assertEqual(annotations, ["::warning::ctest_headroom: WARN a%25: 6.00s / 10s (60.0%25)"]
                                     if actions == "true" else [])

    def test_custom_warning_ratio_and_timeout_refusal(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(self.run_cli(root, ["Test #1: a ... Passed 5 sec"], "--warn-ratio", "0.5"),
                             (0, "ctest_headroom: WARN a: 5.00s / 10s (50.0%)\n", ""))
            self.assertEqual(self.run_cli(root, ["Test #1: a ... Passed 6 sec"], "--warn-ratio", "0.7"),
                             (0, "", ""))
            self.assertEqual(self.run_cli(root, ["Test #1: a ... Passed 0 sec"], "--warn-ratio", "1e-308",
                                          tests=[test_entry("a", 1e-308)]), (0, "", ""))
            code, out, err = self.run_cli(root, ["Test #1: a ... ***Timeout 6 sec"], actions="true")
            self.assertEqual(code, 1)
            self.assertEqual(out.splitlines(), ["ctest_headroom: WARN a: 6.00s / 10s (60.0%)",
                                               "::warning::ctest_headroom: WARN a: 6.00s / 10s (60.0%25)"])
            self.assertIn("ctest_headroom: a: 6.00s / 10s (60.0%) ***Timeout", err)

    def test_invalid_warning_ratios_refuse_before_writing(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / "timings.json"
            for ratio in ("0", "-1", "0.8", "0.9", "nan", "inf", "-inf", "1e999", "invalid"):
                with self.subTest(ratio=ratio):
                    code, _, err = self.run_cli(root, ["Test #1: a ... Passed 1 sec"],
                                                "--warn-ratio=" + ratio, "--timings-json", str(output))
                    self.assertEqual(code, 1)
                    self.assertIn("--warn-ratio must be finite, greater than 0, and less than 0.8", err)
                    self.assertFalse(output.exists())

    def test_timings_json_content_and_order_independent_of_log_order(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / "timings.json"
            lines = ["Test #1: z ... Passed 0 sec", "Test #2: a ... Failed 6 sec",
                     "Test #3: a ... Passed 2 sec", "Test #4: a ... Passed 1 sec", "Test #5: z ... Passed -0 sec"]
            expected = [{"name": "a", "status": "Failed", "seconds": 6.0, "timeout": 10.0, "ratio": 0.6},
                        {"name": "a", "status": "Passed", "seconds": 1.0, "timeout": 10.0, "ratio": 0.1},
                        {"name": "a", "status": "Passed", "seconds": 2.0, "timeout": 10.0, "ratio": 0.2},
                        {"name": "z", "status": "Passed", "seconds": 0.0, "timeout": 20, "ratio": 0.0},
                        {"name": "z", "status": "Passed", "seconds": 0.0, "timeout": 20, "ratio": 0.0}]
            snapshots = []
            for ordered in (lines, list(reversed(lines))):
                code, _, _ = self.run_cli(root, ordered, "--timings-json", str(output),
                                          tests=[test_entry("z", 20), test_entry("a")])
                self.assertEqual(code, 0)
                snapshots.append(output.read_bytes())
                self.assertEqual(json.loads(snapshots[-1]), expected)
            self.assertEqual(snapshots, [(json.dumps(expected, indent=2, sort_keys=True) + "\n").encode("utf-8")] * 2)

    def test_timings_json_survives_refusal_and_partial_input(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / "timings.json"
            cases = (("Test #2: a ... ***Timeout 1 sec", "a", "***Timeout", 10, 0.1),
                     ("Test #2: a ... Passed 8 sec", "a", "Passed", 10, 0.8),
                     ("Test #2: unknown ... Passed 1 sec", "unknown", "Passed", None, None),
                     ("Test #2: a ... Passed", None, None, None, None),
                     ("Test #2: a ... Passed nan sec", None, None, None, None),
                     ("Test #2: a ... Passed -1 sec", None, None, None, None),
                     ("Test #2: a ... Passed invalid sec", None, None, None, None))
            for line, name, status, timeout, ratio in cases:
                with self.subTest(line=line):
                    code, _, _ = self.run_cli(root, ["Test #1: a ... Passed 1 sec", line],
                                              "--timings-json", str(output))
                    self.assertEqual(code, 1)
                    expected = [{"name": "a", "status": "Passed", "seconds": 1.0, "timeout": 10, "ratio": 0.1}]
                    if name:
                        expected.append({"name": name, "status": status, "seconds": 8.0 if ratio == 0.8 else 1.0,
                                         "timeout": timeout, "ratio": ratio})
                    self.assertCountEqual(json.loads(output.read_text(encoding="utf-8")), expected)

    def test_timings_json_empty_input_and_write_failures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / "timings.json"
            code, _, err = self.run_cli(root, [], "--timings-json", str(output))
            self.assertEqual(code, 1)
            self.assertIn("no CTest result lines", err)
            self.assertEqual(output.read_text(encoding="utf-8"), "[]\n")
            for path in (root, root / "missing" / "timings.json"):
                with self.subTest(path=path):
                    code, _, err = self.run_cli(root, ["Test #1: a ... Passed 1 sec"], "--timings-json", str(path))
                    self.assertEqual(code, 1)
                    self.assertIn("ctest_headroom:", err)
            for operation in ("write", "__exit__"):
                with self.subTest(operation=operation):
                    stream = mock.MagicMock()
                    stream.__enter__.return_value = stream
                    getattr(stream, operation).side_effect = OSError("output failure")
                    with mock.patch.object(M, "output_text", return_value=stream):
                        code, _, err = self.run_cli(root, [], "--timings-json", str(output))
                    self.assertEqual(code, 1)
                    self.assertIn("output failure", err)
            output.write_text("existing content", encoding="utf-8")
            native_stat = M.os.fstat
            calls = 0
            def nonregular_output(descriptor):
                nonlocal calls
                calls += 1
                return mock.Mock(st_mode=M.stat.S_IFIFO) if calls == 3 else native_stat(descriptor)
            with mock.patch.object(M.os, "fstat", side_effect=nonregular_output):
                code, _, err = self.run_cli(root, ["Test #1: a ... Passed 1 sec"], "--timings-json", str(output))
            self.assertEqual(code, 1)
            self.assertIn("nonregular output file", err)
            self.assertEqual(output.read_text(encoding="utf-8"), "existing content")

    def test_timings_json_input_failures_and_nonfinite_ratio(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / "timings.json"
            for error in (PermissionError("unreadable"), UnicodeError("bad encoding")):
                with self.subTest(error=error), mock.patch.object(M, "input_text", side_effect=error):
                    code, _, err = self.run_cli(root, [], "--timings-json", str(output))
                    self.assertEqual(code, 1)
                    self.assertIn(str(error), err)
                    self.assertEqual(output.read_text(encoding="utf-8"), "[]\n")
            code, _, err = self.run_cli(root, ["Test #1: a ... Passed 1e308 sec"],
                                        "--timings-json", str(output), tests=[test_entry("a", 1e-308)])
            self.assertEqual(code, 1)
            self.assertIn("nonfinite CTest duration ratio", err)
            self.assertEqual(output.read_text(encoding="utf-8"), "[]\n")
    def test_public_tree_has_at_least_eight_registered_scans(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        entries = re.findall(
            r"NAME AcceptanceMatrixPublicTreeContract(\d+)\s+COMMAND(.*?)\)", cmake, re.S)
        source = ast.parse((root / "tools/ci/test_check_acceptance_matrix.py").read_text(encoding="utf-8"))
        counts = [ast.literal_eval(node.value) for node in source.body if isinstance(node, ast.Assign)
                  and any(isinstance(target, ast.Name) and target.id == "_PUBLIC_TREE_PARTITIONS"
                          for target in node.targets)]
        self.assertGreaterEqual(len(entries), 8)
        self.assertEqual(counts, [len(entries)])
        self.assertEqual([int(number) for number, _ in entries], list(range(1, len(entries) + 1)))
        for number, command in entries:
            self.assertIn(f"AcceptanceMatrixPublicTreeTests.test_partition_{int(number) - 1}", command)

    def test_active_region_scan_filters_before_reading_and_fixtures_stay_small(self):
        root = Path(__file__).resolve().parents[2]
        contract = runpy.run_path(str(root / "tools/perf/test_active_region_scale.py"))
        with mock.patch("subprocess.run", return_value=mock.Mock(returncode=0, stdout="")) as launch:
            contract["seam_candidates"](root, ("needle",))
        command = launch.call_args.args[0]
        paths = command[command.index("--") + 1:]
        expected = {f":(glob){top}/**/*{suffix}" for top in ("src", "tools", "test")
                    for suffix in (".h", ".hpp", ".cpp", ".cc", ".inl")}
        self.assertEqual(set(paths), expected, "filter non-C++ files before git reads their contents")
        rows = contract["runs"]()
        self.assertLessEqual(len(rows), 4)
        self.assertLessEqual(max(row["records"] for row in rows), 32)
        self.assertLessEqual(contract["sample"]()["chunks_requested"], 4)

    def test_real_msvc_results_report_every_slow_test_and_timeout(self):
        # Captured CTest result fields, including the CI timestamp and CRLF.
        lines = [
            "2026-12-07T12:00:52.6088806Z 4132/4151 Test  #309: RmlUiSourceCommandContract "
            + "." * 213 + "***Timeout  60.12 sec\r\n",
            "2026-12-07T12:06:20.2087741Z 4140/4151 Test  #317: "
            "LocalRmlUiRecipe_worker_refuses_invalid_tidy_receipts "
            + "." * 186 + "   Passed   52.09 sec\r\n",
        ]
        names = ("RmlUiSourceCommandContract", "LocalRmlUiRecipe_worker_refuses_invalid_tidy_receipts")
        result = M.check(lines, M.timeout_map(inventory(*(test_entry(name, 60) for name in names)), 180))
        self.assertEqual(len(result), 2)
        self.assertTrue(all(name in result[index] for index, name in enumerate(names)))
        self.assertIn("100.2%", result[0])
        self.assertIn("86.8%", result[1])

    def test_exact_threshold_failed_results_and_short_timeouts(self):
        lines = ["1/4 Test #1: below ... Passed 7.99 sec\n",
                 "2/4 Test #2: boundary ... Passed 8 sec\n",
                 "3/4 Test #3: failed ... ***Failed 9.0 sec\n",
                 "4/4 Test #4: expired ... ***Timeout 0.01 sec\n"]
        results = M.check(lines, dict.fromkeys(("below", "boundary", "failed", "expired"), 10))
        self.assertEqual([line.split(":")[0] for line in results], ["boundary", "failed", "expired"])
        self.assertEqual(M.check(["Test #1: healthy ... Failed 1 sec"], {"healthy": 10}), [])
        self.assertEqual(M.check(["Test #1: name with spaces ... Passed 8 sec"], {"name with spaces": 10}),
                         ["name with spaces: 8.00s / 10s (80.0%) Passed"])

    def test_defaults_are_shared_with_every_runner_profile(self):
        for profile, expected in (("msvc", 180), ("ucrt64", 360), ("gcc", 180), ("asan", 300)):
            with self.subTest(profile=profile):
                default = M.profile_timeout(profile)
                self.assertEqual(default, expected)
                self.assertEqual(M.timeout_map(inventory(test_entry("implicit"), test_entry("explicit", 60)), default),
                                 {"implicit": default, "explicit": 60})

    def test_missing_unknown_duplicate_and_invalid_metadata_fail_closed(self):
        for document in ({}, inventory(), inventory({}), inventory(test_entry("a"), test_entry("a")),
                         inventory({"name": "a", "properties": None}),
                         inventory({"name": "a", "properties": [{}]}),
                         inventory({"name": "a", "properties": [{"name": "TIMEOUT", "value": 2}] * 2})):
            with self.subTest(document=document), self.assertRaises(ValueError):
                M.timeout_map(document, 180)
        for timeout in (0, -1, True, "60", None, float("nan"), float("inf"), 10 ** 1000):
            with self.subTest(timeout=timeout):
                with self.assertRaises(ValueError):
                    M.timeout_map(inventory(test_entry("a", timeout) if timeout is not None else
                                          {"name": "a", "properties": [{"name": "TIMEOUT", "value": None}]}), 180)
                with self.assertRaises(ValueError):
                    M.timeout_map(inventory(test_entry("a")), timeout)
        self.assertEqual(M.check(["Test #1: absent ... Passed 1 sec"], {"other": 60}),
                         ["absent: missing timeout metadata"])

    def test_empty_partial_and_nonfinite_logs_refuse(self):
        for lines in ([], ["Start 1: a"], ["Test #1: a ... Passed nan sec"],
                      ["Test #1: a ... Passed -1 sec"], ["Test #1: a ... Passed inf sec"],
                      ["Test #1: a ... Passed unknown sec"],
                      ["Test #1: a ... Passed 1 sec", "Test #2: a ... Passed"]):
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                M.check(lines, {"a": 60})

    def test_cli_is_quiet_after_and_refuses_missing_or_partial_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log, metadata = root / "results.log", root / "tests.json"
            metadata.write_text("\ufeff" + json.dumps(inventory(test_entry("a", 60))), encoding="utf-8")
            args = ["--log", str(log), "--inventory", str(metadata), "--profile", "msvc"]
            def run():
                out, err = io.StringIO(), io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    code = M.main(args)
                return code, out.getvalue(), err.getvalue()
            self.assertEqual(run()[0], 1)
            log.write_text("\ufeffTest #1: a ... Passed 29.99 sec\n", encoding="utf-8")
            self.assertEqual(run(), (0, "", ""))
            log.write_text("Test #1: a ... Passed 48 sec\n", encoding="utf-8")
            self.assertEqual(run()[0], 1)
            self.assertIn("80.0%", run()[2])
            metadata.write_text("{partial", encoding="utf-8")
            self.assertEqual(run()[0], 1)
            metadata.write_text('{"tests":[],"tests":[]}', encoding="utf-8")
            self.assertEqual(run()[0], 1)
            self.assertIn("duplicate JSON key", run()[2])

    def test_cli_refuses_nonregular_and_unreadable_inputs_before_reading(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log, metadata = root / "results.log", root / "tests.json"
            log.write_text("Test #1: a ... Passed 1 sec", encoding="utf-8")
            metadata.write_text(json.dumps(inventory(test_entry("a", 60))), encoding="utf-8")
            args = ["--log", str(log), "--inventory", str(metadata), "--default-timeout", "180"]
            native_stat = M.os.fstat
            for target in (1, 2):
                calls = 0
                def nonregular(descriptor):
                    nonlocal calls
                    calls += 1
                    return mock.Mock(st_mode=M.stat.S_IFIFO) if calls == target else native_stat(descriptor)
                with self.subTest(target=target), mock.patch.object(M.os, "fstat", side_effect=nonregular), \
                        contextlib.redirect_stderr(io.StringIO()) as output:
                    self.assertEqual(M.main(args), 1)
                    self.assertIn("nonregular input file", output.getvalue())
            with mock.patch.object(M.os, "open", side_effect=PermissionError("unreadable")), \
                    contextlib.redirect_stderr(io.StringIO()) as output:
                self.assertEqual(M.main(args), 1)
                self.assertIn("unreadable", output.getvalue())


if __name__ == "__main__":
    unittest.main()
