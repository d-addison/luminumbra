#!/usr/bin/env python3
"""Tests for the moon-night family. Synthetic observations only; no client is launched."""

from __future__ import annotations

import copy
import json
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools" / "release"))

import native_batch as nb  # noqa: E402
import native_manifest as nm  # noqa: E402
import native_night as night  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402

LANE = "dry-win"
CAPTURE = f"{LANE}/night/moon-night-capture"
GTEST = f"{LANE}/night/moon-ground-material"
UNDEREXPOSED = ROOT / "test" / "rendering" / "fixtures" / "underexposed_moon.json"
CANDIDATE = "1" * 40

_FIXTURES = night.dry_fixtures()
_REPORT = night.synthetic_verdict()
_FILES = night.synthetic_capture_files(_REPORT)


def make_plan(*, references: bool = True, pairs: tuple = (), mode: str = "dry") -> np_.Plan:
    config = copy.deepcopy(_FIXTURES["inputs"]["families"]["night"])
    if not references:
        config.pop("day_references")
    if pairs:
        config["review_pairs"] = list(pairs)
    inputs = dict(copy.deepcopy(_FIXTURES["inputs"]), schema=np_.INPUTS_SCHEMA,
                  candidate=np_.ZERO_SHA if mode == "dry" else CANDIDATE)
    inputs["families"] = {"night": config}
    return np_.build_plan(inputs, mode=mode, families=("night",), required_families=())


def run_capture(plan: np_.Plan, files: dict[str, bytes]) -> tuple[dict, str]:
    """Observe and reduce the capture job; return its observations by name and its state."""
    job = next(item for item in plan.jobs if item.id == CAPTURE)
    document = np_.validate_observations(night.observe(job, files), job.id)
    state = night.reduce(plan, {job.id: document})["jobs"][job.id]
    return {entry["name"]: entry for entry in document["observations"]}, state


def with_report(report: dict, **overrides: bytes) -> dict[str, bytes]:
    files = dict(_FILES)
    files[night.VERDICT_PATH] = np_.canonical_bytes(report)
    files.update(overrides)
    return files


def underexposed_report() -> dict:
    """The recorded underexposed moon night laid over the synthetic sweep, with bright band lumas."""
    source = json.loads(UNDEREXPOSED.read_text(encoding="utf-8"))
    frames = night.synthetic_frames()
    for frame in frames:
        frame["sky_band_luma"] = 60.0
        frame["ground_band_luma"] = 60.0
    for index, record in zip((30, 47, 48, 66), source["frame_records"] * 4):
        frames[index]["mean_display_luma"] = record["mean_display_luma"]
    return night.synthetic_verdict(frames, verdict="fail")


class PlanTests(unittest.TestCase):
    def test_capture_job_is_the_release_day_capture(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == CAPTURE)
        _, smoke = night.release_modules()
        self.assertEqual(job.role, "client")
        self.assertEqual(job.timeout_seconds, 360)
        self.assertEqual(job.seed, 424242)
        argv = list(job.argv)
        for flag, value in (("--timelapse-frames", "97"), ("--timelapse-tod", "0"),
                            ("--timelapse-ticks", "60"), ("--timelapse-weather", "clear"),
                            ("--world-preset", "default")):
            self.assertEqual(argv[argv.index(flag) + 1], value, flag)
        self.assertEqual(argv[argv.index("--timelapse-daystep") + 1], str(1 / 96))
        self.assertNotIn("--scenario", argv)
        # Only the path values differ from the release smoke step.
        reference = smoke.step_arguments(1, Path("/d"), Path("/d/s"), Path("/r"), 360)
        self.assertEqual(len(argv) - 1, len(reference))
        proc.check_client_argv(argv, "client")
        self.assertEqual(job.attributes["bindings_environment"], {"LUMIN_MOON": "1"})

    def test_outputs_cover_every_frame_and_the_review_window(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == CAPTURE)
        paths = {output.path for output in job.outputs}
        for index in range(97):
            self.assertIn(f"work/timelapse/frame_{index:04d}.manifest.json", paths)
        for index in (30, 36, 42, 48, 54, 60, 66):
            self.assertIn(f"work/timelapse/frame_{index:04d}.ppm", paths)
        self.assertIn("work/verdict.json", paths)
        self.assertIn("work/artifacts/shutdown.json", paths)

    def test_gtest_job_binds_the_moonlit_ground_test(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == GTEST)
        self.assertEqual(job.role, "gtest")
        self.assertIn("--gtest_filter=" + night.MOON_GTEST, job.argv)

    def test_dry_fixtures_satisfy_the_family_contract(self):
        plan = make_plan()
        report = nb.check_dry_contracts(plan, {"night": _FIXTURES})["night"]
        self.assertTrue(report["ok"], report)
        self.assertEqual(set(report["positive"].values()), {"pass"})
        for name, state in report["broken"].items():
            self.assertNotEqual(state, "pass", name)

    def test_review_pairs_become_required_pair_ids(self):
        key = {"issue": 2202, "seed": 424242, "scene": "moon-night", "station": "frame_0048",
               "pose": [0.0, 70.0, 0.0], "fov": 70.0, "time": 48, "weather": "clear",
               "width": 3840, "height": 1600, "quality": "high", "platform": "windows"}
        plan = make_plan(pairs=(key,))
        job = next(item for item in plan.jobs if item.id == CAPTURE)
        self.assertEqual(job.attributes["required_pair_ids"], [night.native_images.pair_id(key)])


class MoonGateTests(unittest.TestCase):
    def test_moon_gate_cannot_be_replaced_by_ground_luma(self):
        """Red first: a ground-luma gate passes the recorded underexposed night; the family does not."""
        report = underexposed_report()
        night_frames = [f for f in report["frame_records"] if f["sun_elevation_degrees"] < -18.0]
        naive = min(f["ground_band_luma"] for f in night_frames) >= 35.0
        self.assertTrue(naive, "the replacement gate would have let the underexposed night through")
        plan = make_plan()
        by_name, state = run_capture(plan, with_report(report))
        self.assertEqual(state, "fail")
        self.assertEqual(by_name["moon_night_pass"]["value"], 0)
        self.assertAlmostEqual(by_name["moon_night_min_luma"]["value"], 23.085306730047485)
        # Passing material evidence on the native moonlit-ground test does not rescue it.
        gtest_document = np_.validate_observations(
            night.observe(next(j for j in plan.jobs if j.id == GTEST), {night.GTEST_PATH: night.synthetic_gtest()}),
            GTEST)
        self.assertEqual(night.gtest_state(gtest_document), "pass")
        self.assertEqual(np_.combine_states(["fail", "pass"]), "fail")

    def test_recorded_fixture_minimum_matches_the_recomputation(self):
        source = json.loads(UNDEREXPOSED.read_text(encoding="utf-8"))
        gates, _ = night.release_modules()
        moon = gates.recompute_moon_night(source["frame_records"])
        self.assertEqual(moon["status"], source["expected"]["status"])
        self.assertAlmostEqual(moon["measured"], source["expected"]["measured"])

    def test_missing_frame_48_fails(self):
        files = dict(_FILES)
        del files["work/timelapse/frame_0048.manifest.json"]
        by_name, state = run_capture(make_plan(), files)
        self.assertEqual(state, "fail")
        self.assertEqual(by_name["sidecars_present"]["value"], 96)
        self.assertEqual(by_name["frame_48_matches_record"]["value"], 0)

    def test_claimed_pass_over_altered_frame_records_fails(self):
        report = copy.deepcopy(_REPORT)
        report["frame_records"][48]["mean_display_luma"] = 10.0
        by_name, state = run_capture(make_plan(), with_report(report))
        self.assertEqual(state, "fail")
        self.assertEqual(by_name["moon_claim_matches"]["value"], 0)
        self.assertEqual(by_name["verdict_accepted"]["value"], 0)
        self.assertEqual(by_name["moon_night_pass"]["value"], 0)

    def test_claimed_pass_over_recomputed_failure_fails_even_when_claim_is_internally_consistent(self):
        report = underexposed_report()
        for check in report["checks"]:
            if check["id"] == "clear_moon_night_underexposed":
                check["status"] = "pass"
        report["verdict"] = "pass"
        by_name, state = run_capture(make_plan(), with_report(report))
        self.assertEqual(state, "fail")
        self.assertEqual(by_name["moon_claim_matches"]["value"], 0)

    def test_complete_passing_evidence_goes_to_review_without_before_images(self):
        by_name, state = run_capture(make_plan(references=False), _FILES)
        self.assertEqual(by_name["moon_night_pass"]["value"], 1)
        self.assertEqual(by_name["capture_matches_records"]["value"], 1)
        self.assertEqual(state, "pending_review")

    def test_no_qualifying_night_frame_is_blocked_not_pass(self):
        frames = night.synthetic_frames()
        for frame in frames:
            frame["sun_elevation_degrees"] = 10.0
        by_name, state = run_capture(make_plan(), with_report(night.synthetic_verdict(frames)))
        self.assertEqual(by_name["moon_night_min_luma"]["status"], "missing")
        self.assertEqual(state, "blocked")


class CaptureEvidenceTests(unittest.TestCase):
    def sidecar(self, index: int, **changes) -> dict[str, bytes]:
        path = f"work/timelapse/frame_{index:04d}.manifest.json"
        document = json.loads(_FILES[path])
        for key, value in changes.items():
            document[key] = value
        files = dict(_FILES)
        files[path] = np_.canonical_bytes(document)
        return files

    def test_clean_capture_passes_with_before_images(self):
        by_name, state = run_capture(make_plan(), _FILES)
        self.assertEqual(state, "pass")
        self.assertEqual(by_name["sidecars_present"]["value"], 97)
        self.assertEqual(by_name["review_frames_valid"]["value"], 7)

    def test_wrong_resolution_seed_status_and_tick_order_fail(self):
        for changes in ({"resolution": {"width": 1920, "height": 800}}, {"world_seed": "1"},
                        {"status": "incomplete"}, {"simulation_tick": 1}):
            with self.subTest(changes=changes):
                _, state = run_capture(make_plan(), self.sidecar(60, **changes))
                self.assertEqual(state, "fail")

    def test_build_identity_must_be_one_non_empty_value(self):
        _, state = run_capture(make_plan(), self.sidecar(10, build_id="another-build"))
        self.assertEqual(state, "fail")
        _, state = run_capture(make_plan(), self.sidecar(10, build_id=None))
        self.assertEqual(state, "fail")

    def test_truncated_review_frame_fails(self):
        files = dict(_FILES)
        files["work/timelapse/frame_0048.ppm"] = files["work/timelapse/frame_0048.ppm"][:-1]
        by_name, state = run_capture(make_plan(), files)
        self.assertEqual(by_name["review_frames_valid"]["value"], 6)
        self.assertEqual(state, "fail")

    def test_unclean_shutdown_fails_and_absent_shutdown_blocks(self):
        files = dict(_FILES)
        files[night.SHUTDOWN_PATH] = np_.canonical_bytes(
            {"schema": "luminumbra.shutdown.v1", "complete": True, "jobs_drained": False})
        self.assertEqual(run_capture(make_plan(), files)[1], "fail")
        del files[night.SHUTDOWN_PATH]
        self.assertEqual(run_capture(make_plan(), files)[1], "blocked")

    def test_absent_verdict_is_blocked(self):
        files = dict(_FILES)
        del files[night.VERDICT_PATH]
        self.assertEqual(run_capture(make_plan(), files)[1], "blocked")

    def test_wrong_engine_version_is_refused(self):
        report = night.synthetic_verdict(version="0.0.1")
        by_name, state = run_capture(make_plan(), with_report(report))
        self.assertEqual(by_name["verdict_accepted"]["value"], 0)
        self.assertEqual(state, "fail")

    def test_wrong_capture_size_in_the_records_is_refused(self):
        report = copy.deepcopy(_REPORT)
        report["frame_records"][3]["analysis_width"] = 960
        by_name, state = run_capture(make_plan(), with_report(report))
        self.assertEqual(state, "fail")
        self.assertEqual(by_name["verdict_accepted"]["value"], 0)

    def test_gtest_failure_and_wrong_test_fail(self):
        plan = make_plan()
        job = next(item for item in plan.jobs if item.id == GTEST)
        for raw in (night.synthetic_gtest(failures=1), night.synthetic_gtest("Other.Test")):
            document = np_.validate_observations(night.observe(job, {night.GTEST_PATH: raw}), GTEST)
            self.assertEqual(night.gtest_state(document), "fail")
        document = np_.validate_observations(night.observe(job, {}), GTEST)
        self.assertEqual(night.gtest_state(document), "blocked")


class PendingNeverPassTests(unittest.TestCase):
    def test_missing_before_image_yields_pending_never_pass(self):
        """Red first: dropping the references must not leave a pass; then the references restore it."""
        for references in (False,):
            _, state = run_capture(make_plan(references=references), _FILES)
            self.assertEqual(state, "pending_review")
        # A partial set of references is still pending.
        config = copy.deepcopy(_FIXTURES["inputs"])
        config["families"]["night"]["day_references"] = night.synthetic_references()[:-1]
        inputs = dict(config, schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        plan = np_.build_plan(inputs, mode="dry", families=("night",), required_families=())
        self.assertEqual(run_capture(plan, _FILES)[1], "pending_review")
        self.assertEqual(run_capture(make_plan(references=True), _FILES)[1], "pass")
        self.assertEqual(night.comparison_state(False), "pending_review")

    def test_issue_never_passes_while_the_comparison_is_pending(self):
        plan = make_plan(references=False, mode="native")
        job = next(item for item in plan.jobs if item.id == CAPTURE)
        files = with_report(night.synthetic_verdict(commit=CANDIDATE))
        document = np_.validate_observations(night.observe(job, files), CAPTURE)
        gtest = next(item for item in plan.jobs if item.id == GTEST)
        gtest_document = np_.validate_observations(
            night.observe(gtest, {night.GTEST_PATH: night.synthetic_gtest()}), GTEST)
        states = night.reduce(plan, {CAPTURE: document, GTEST: gtest_document})["jobs"]
        records = {job_id: {"state": state, "reason": "", "receipt_sha256": "0" * 64}
                   for job_id, state in states.items()}
        result = nm.issue_results(plan, records, [])["2202"]
        self.assertEqual(result["state"], "pending_review")
        self.assertFalse(result["passed"])

    def test_required_pair_that_is_absent_blocks_the_issue(self):
        key = {"issue": 2202, "seed": 424242, "scene": "moon-night", "station": "frame_0048",
               "pose": [0.0, 70.0, 0.0], "fov": 70.0, "time": 48, "weather": "clear",
               "width": 3840, "height": 1600, "quality": "high", "platform": "windows"}
        plan = make_plan(pairs=(key,), mode="native")
        states = {CAPTURE: "pass", GTEST: "pass"}
        records = {job_id: {"state": state, "reason": "", "receipt_sha256": "0" * 64}
                   for job_id, state in states.items()}
        result = nm.issue_results(plan, records, [])["2202"]
        self.assertEqual(result["state"], "blocked")
        self.assertEqual(result["missing_pairs"], [night.native_images.pair_id(key)])


if __name__ == "__main__":
    unittest.main()
