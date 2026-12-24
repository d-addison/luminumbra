#!/usr/bin/env python3
"""Device-free checks for the one-command evidence runner."""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import native_evidence as evidence


def every_input(temporary):
    values = {}
    for names, _, _ in evidence.PLANS.values():
        for name in names:
            values[name] = str(temporary / name)
    values.update(runtime=str(temporary), candidate="c" * 40)
    return values


class Temporary(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.temporary = Path(directory.name).resolve()


class Plans(Temporary):
    def test_every_plan_builds_and_every_tool_script_exists(self):
        for key, (_, build, remaining) in evidence.PLANS.items():
            steps = build(self.temporary / "out", every_input(self.temporary))
            self.assertTrue(steps and remaining, key)
            self.assertEqual(len(steps), len({s.name for s in steps}), key)
            for step in steps:
                for part in step.argv or []:
                    if isinstance(part, str) and part.startswith(str(evidence.ROOT / "tools")):
                        self.assertTrue(Path(part).is_file(), part)

    def test_every_client_launch_is_hidden_and_silent(self):
        inputs = every_input(self.temporary)
        launches = 0
        for _, build, _ in evidence.PLANS.values():
            for step in build(self.temporary / "out", inputs):
                if step.argv and step.argv[0] in (inputs["client"], inputs["qa-client"]):
                    launches += 1
                    self.assertIn("--hidden-window", step.argv)
                    self.assertIn("--no-audio", step.argv)
        self.assertEqual(launches, 6)

    def test_review_reads_what_record_wrote(self):
        inputs = every_input(self.temporary)
        record = evidence.matrix_record(self.temporary / "run", inputs)[1].argv
        inputs["captured"] = str(self.temporary / "run")
        review = evidence.matrix_review(self.temporary / "later", inputs)[0].argv
        for option in ("--out-dir", "--build-manifest", "--client", "--expected-revision"):
            self.assertEqual(record[record.index(option) + 1], review[review.index(option) + 1])

    def test_region_hashes_must_agree_across_worker_counts(self):
        cells = []
        for index in range(3):
            cell = self.temporary / str(index)
            cell.mkdir()
            (cell / "moving.json").write_text('{"world_hash": "aa"}', encoding="utf-8")
            (cell / "replay.json").write_text('{"end_world_hash": "bb"}', encoding="utf-8")
            cells.append(cell)
        evidence.compare_region_cells({"enabled": cells})
        (cells[2] / "replay.json").write_text('{"end_world_hash": "cc"}', encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "end_world_hash differs"):
            evidence.compare_region_cells({"enabled": cells})


class Execution(Temporary):
    def run_steps(self, *steps):
        receipt = {"steps": []}
        code = evidence.execute(steps, self.temporary, receipt, self.temporary)
        self.assertEqual(receipt, json.loads((self.temporary / evidence.RECEIPT).read_bytes()))
        return code, receipt

    def step(self, name, source):
        return evidence.Step(name, [sys.executable, "-c", source])

    def test_first_failure_stops_the_run(self):
        code, receipt = self.run_steps(self.step("a", "pass"), self.step("b", "raise SystemExit(3)"),
                                       self.step("c", "pass"))
        self.assertEqual((code, receipt["status"]), (1, "failed"))
        self.assertEqual([(s["name"], s["exit_code"]) for s in receipt["steps"]],
                         [("a", 0), ("b", 3)])

    def test_missing_artifact_fails_instead_of_passing(self):
        step = evidence.Step("check", [sys.executable, "-c", "pass",
                                       evidence.only(self.temporary, "absent.json")])
        code, receipt = self.run_steps(step)
        self.assertEqual(code, 1)
        self.assertIn("found 0", receipt["steps"][0]["error"])

    def test_all_steps_passing_is_recorded(self):
        code, receipt = self.run_steps(self.step("a", "pass"))
        self.assertEqual((code, receipt["status"]), (0, "commands-passed"))


class Refusals(Temporary):
    def setUp(self):
        super().setUp()
        self.worker = self.temporary / "worker"
        self.worker.write_bytes(b"x")

    def main(self, *args):
        stream = io.StringIO()
        with contextlib.redirect_stderr(stream), contextlib.redirect_stdout(stream):
            return evidence.main(list(args)), stream.getvalue()

    def recovery(self, out, *extra):
        return self.main("508", "--lane", "linux", "--out", str(out),
                         "--input", f"worker={self.worker}", *extra)

    def test_missing_input_and_wrong_lane_are_refused(self):
        code, text = self.main("508", "--lane", "linux", "--out", str(self.temporary / "o"))
        self.assertEqual(code, 2)
        self.assertIn("missing inputs ['worker']", text)
        code, text = self.main("508", "--lane", "gpu", "--out", str(self.temporary / "o"))
        self.assertEqual(code, 2)
        self.assertIn("has lanes ['linux']", text)

    def test_output_inside_checkout_is_refused(self):
        code, text = self.recovery(evidence.ROOT / "never-created")
        self.assertEqual(code, 2)
        self.assertIn("outside the checkout", text)

    def test_dirty_or_moved_checkout_is_refused(self):
        for answers in (["a" * 40, " M file"], ["b" * 40, ""]):
            with mock.patch.object(evidence, "git", side_effect=answers):
                code, text = self.recovery(self.temporary / "o", "--candidate", "a" * 40)
            self.assertEqual(code, 2)
            self.assertIn("clean and at --candidate", text)
        self.assertFalse((self.temporary / "o").exists())

    def test_dry_run_creates_nothing(self):
        code, text = self.recovery(self.temporary / "o", "--dry-run")
        self.assertEqual(code, 0)
        self.assertIn("--require-linux-model", text)
        self.assertFalse((self.temporary / "o").exists())


if __name__ == "__main__":
    unittest.main()
