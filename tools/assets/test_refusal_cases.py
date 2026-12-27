"""Local counterexamples for the turntable contract and structured authoring findings."""

from contextlib import redirect_stderr, redirect_stdout
from copy import deepcopy
from dataclasses import replace
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kit_turntable
import refusal_cases as runner


def capture():
    stats = {"min": 0.1, "mean": 0.3, "max": 0.6}
    frames = [
        dict(rig=rig, elevation=elevation, azimuth=azimuth, coverage=0.02, covered_pixels=2,
             luminance=stats, saturation=stats, specular_peak=0.2)
        for rig, elevation, azimuth in kit_turntable.VIEWS
    ]
    return {"width": 10, "frames": frames}


class TurntableCases(unittest.TestCase):
    def test_each_required_view_at_the_coverage_boundary(self):
        good = capture()
        original = deepcopy(good)
        pairs = runner.run_turntable(good)
        self.assertEqual(good, original)
        self.assertTrue(pairs)
        for i, (pair, frame) in enumerate(zip(pairs, original["frames"], strict=True)):
            with self.subTest(index=i):
                self.assertEqual(pair["path"], ["frames", i])
                self.assertEqual(pair["baseline"], [])
                (finding,) = pair["mutation"]
                self.assertEqual(finding["severity"], "error")
                self.assertEqual(finding["rule_id"], "turntable.missing_view")
                self.assertEqual(finding["location"], {
                    key: frame[key] for key in ("rig", "elevation", "azimuth")
                })

    def test_rejects_empty_incomplete_and_invalid_baselines(self):
        good = capture()
        for frames in ([], good["frames"][1:]):
            with self.subTest(frames=len(frames)), self.assertRaisesRegex(ValueError, "baseline"):
                runner.run_turntable(dict(good, frames=frames))
        good["frames"][0]["coverage"] = 0
        with self.assertRaisesRegex(ValueError, "baseline.*invalid frame coverage"):
            runner.run_turntable(good)

    def test_missing_location_is_observed_independently(self):
        good = capture()
        second = good["frames"][1]
        wrong = {key: second[key] for key in ("rig", "elevation", "azimuth")}
        case = runner.Case(("frames", 0), "turntable.missing_view", wrong)
        with self.assertRaisesRegex(ValueError, "frames.*expected only.*azimuth.*got"):
            runner.run_cases(good, runner.turntable_findings, [case])

    def test_incomparable_sequences_are_not_single_omissions(self):
        frames = capture()["frames"]
        for bad in ([frames[1], frames[0], *frames[2:]], [*frames[:-1], frames[0]],
                    frames[2:], [frames[1], frames[0], *frames[3:]]):
            with self.subTest(length=len(bad)), self.assertRaisesRegex(ValueError, "incomparable"):
                runner.turntable_findings({"width": 10, "frames": bad})

    def test_production_check_must_reject_the_mutation_for_the_right_reason(self):
        for response, reason in (
            (None, "accepted"),
            (ValueError("invalid frame coverage"), "invalid frame coverage"),
        ):
            with (
                self.subTest(reason=reason),
                patch.object(kit_turntable, "check_frames", side_effect=[None, response]),
                self.assertRaisesRegex(ValueError, f"frames.*{reason}"),
            ):
                runner.run_turntable(capture())

    def test_cli_reads_only_and_reports_a_bad_baseline_with_its_path(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "part.json"
            original = json.dumps(capture()).encode()
            path.write_bytes(original)
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(runner.main([str(path)]), 0)
            self.assertEqual(path.read_bytes(), original)
            self.assertEqual(json.loads(out.getvalue())[0]["path"], ["frames", 0])

            path.write_text('{"width": 10, "frames": []}', encoding="utf-8")
            err = io.StringIO()
            with redirect_stderr(err):
                self.assertEqual(runner.main([str(path)]), 1)
            self.assertIn(str(path), err.getvalue())
            self.assertIn("baseline", err.getvalue())


class StructuredCases(unittest.TestCase):
    def setUp(self):
        self.good = {"items": [{"id": "sample"}]}
        self.case = runner.Case(("items", 0, "id"), "id.required", {"item": 0})
        self.error = {"severity": "error", "rule_id": "id.required",
                      "location": {"item": 0}, "message": "Missing identifier"}

    def test_empty_case_iterable_is_not_a_pass(self):
        with self.assertRaisesRegex(ValueError, "at least one"):
            runner.run_cases(self.good, lambda doc: [], iter(()))

    def test_baseline_with_the_expected_error_still_fails(self):
        with self.assertRaisesRegex(ValueError, "baseline.*id.required"):
            runner.run_cases(self.good, lambda doc: [self.error], [self.case])

    def test_wrong_rule_location_severity_and_extra_findings_fail(self):
        other = dict(self.error, rule_id="id.format")
        for findings in ([other], [dict(self.error, location={"item": 1})],
                         [dict(self.error, location={"item": False})],
                         [dict(self.error, severity="warning")], [self.error, other]):
            with self.subTest(findings=findings):
                def check(doc):
                    return [] if "id" in doc["items"][0] else findings

                with self.assertRaisesRegex(ValueError, "items.*expected only.*id.required.*got"):
                    runner.run_cases(self.good, check, [self.case])

    def test_unstructured_results_are_not_findings(self):
        for result in (None, {}, ["id.required"]):
            with self.subTest(result=result), self.assertRaisesRegex(ValueError, "structured"):
                runner.run_cases(self.good, lambda doc: result, [self.case])

    def test_invalid_edits_and_missing_expectations_fail(self):
        for change, reason in (
            ({"path": ()}, "edit path"),
            ({"path": ("missing",)}, "missing field"),
            ({"path": ("items", -1)}, "list index"),
            ({"path": ("items", False)}, "list index"),
            ({"replacement": "sample"}, "unchanged"),
            ({"rule_id": " "}, "rule_id"),
            ({"location": {}}, "location"),
        ):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, reason):
                runner.run_cases(self.good, lambda doc: [], [replace(self.case, **change)])

    def test_each_edit_and_checker_get_isolated_data(self):
        item = self.good["items"][0]
        self.good["items"].append(item)
        original = deepcopy(self.good)

        def check(doc):
            items = doc.pop("items")
            return [dict(self.error, location={"item": i}) for i, entry in enumerate(items)
                    if not entry.get("id")]

        blank = runner.Case(("items", 1, "id"), "id.required", {"item": 1}, replacement="")
        pairs = runner.run_cases(self.good, check, [self.case, blank])
        self.assertEqual(self.good, original)
        self.assertEqual(pairs[0]["mutation"], [self.error])
        self.assertEqual(pairs[1]["mutation"], [dict(self.error, location={"item": 1})])


if __name__ == "__main__":
    unittest.main()
