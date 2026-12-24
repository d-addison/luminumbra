#!/usr/bin/env python3
"""Offline release prerequisite regressions with isolated Git fixtures."""

from __future__ import annotations

import contextlib
import copy
import hashlib
import io
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_release_gates as gate
from test_native_smoke import smoke_record


ROOT = Path(__file__).resolve().parents[2]
REPOSITORY = "owner/repository"
REPOSITORY_ID = "123456"
VERSION = "9.8.7"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
RECORD_PATH = f"docs/release-gates/v{VERSION}.json"
EXPECTED_IDS = (
    "required-ci-strict-promotion", "final-revision-native-manual",
    "ucrt64-120-second-guard", "server-load-qualification", "paired-performance-gates",
    "owner-native-windows-smoke",
)


def record(commit: str = COMMIT) -> dict:
    return {"schema_version": 1, "version": VERSION, "qualified_commit": commit,
            "gates": [{"id": name, "status": "passed",
                       "evidence": f"{commit} https://github.com/owner/repository/actions/runs/123"}
                      for name in EXPECTED_IDS]}


def rules(*contexts: str) -> list:
    return [{"ruleset_id": 1, "type": "required_status_checks", "parameters": {
        "strict_required_status_checks_policy": True,
        "required_status_checks": [{"context": name} for name in contexts],
    }}]


def requirements(*names: str) -> tuple:
    return tuple((name, None) for name in names)


def branch(*contexts: str, enabled: bool = True, level: str = "everyone",
           checks: list | None = None) -> dict:
    return {"protected": True, "protection": {"enabled": enabled,
            "required_status_checks": {"enforcement_level": level,
                                       "contexts": list(contexts),
                                       "checks": [] if checks is None else checks}}}


def rule_stream(*response_pages: list | dict, links: tuple[str, ...] = (), newline: str = "\n") -> bytes:
    responses = []
    for index, page in enumerate(response_pages):
        headers = ["HTTP/2.0 200 OK", "Content-Type: application/json"]
        if links and links[index]:
            headers.append(f"Link: {links[index]}")
        responses.append(newline.join(headers) + newline * 2 + json.dumps(page))
    return newline.join(responses).encode()


def rule_link(page: int, relation: str) -> str:
    return (f'<https://api.github.com/repos/owner/repository/rules/branches/main?per_page=100&page={page}>'
            f'; rel="{relation}"')


def run(run_id: int = 1, name: str = "Linux", **fields) -> dict:
    return dict({"id": run_id, "name": name, "head_sha": COMMIT,
                 "status": "completed", "conclusion": "success"}, **fields)


def pages(*runs: dict) -> list:
    return [{"total_count": len(runs), "check_runs": list(runs)}]


def status(status_id: int = 1, context: str = "Linux", **fields) -> dict:
    return dict({"id": status_id, "context": context, "state": "success",
                 "created_at": "2000-01-01T00:00:00Z", "creator": {"id": 99}}, **fields)


def status_link(page: int, relation: str, commit: str = COMMIT) -> str:
    return (f'<https://api.github.com/repos/owner/repository/commits/{commit}/statuses?per_page=100&page={page}>'
            f'; rel="{relation}"')


def check_link(page: int, relation: str) -> str:
    return status_link(page, relation).replace("/statuses?", "/check-runs?filter=all&")


def repository_id_link(link: str, repository_id: str = REPOSITORY_ID) -> str:
    return link.replace(f"/repos/{REPOSITORY}/", f"/repositories/{repository_id}/")


def verdict(commit: str = COMMIT, version: str = VERSION) -> dict:
    """A passing native report with the engine writer's complete structure."""
    frame = {"simulation_tick": 1, "sun_elevation_degrees": 10.0,
             "moon_illumination": 1.0, "cloud_coverage": 0.0, "storm_intensity": 0.0,
             "rain_intensity": 0.0, "wind_strength": 0.0, "wind_direction_degrees": 0.0,
             "weather_intensity": 0.0, "mean_display_luma": 60.0, "ground_band_luma": None,
             "sky_band_luma": None, "horizon_row_step_excess": None,
             "horizon_bright_band_excess": None, "horizon_band_unsupported": False,
             "horizon_band_unjudged": False,
             "horizon_glow": {
                 "judged": True, "excess_rgb": [0.0, 0.0, 0.0], "excess_luma": 0.0,
                 "chroma_ratio": 0.0, "peak_column_fraction": 0.0},
             "water_mesh_horizon": None, "frame_health": "healthy",
             "frame_health_flags": {"anomalous": False, "likely_black_frame": False,
                                    "likely_unlit": False, "likely_blown": False,
                                    "likely_edge_black_wedge": False,
                                    "likely_bright_specks": False},
             "analysis_width": 1920, "analysis_height": 800,
             "edge_black": {"pixels": 0, "fraction": 0.0, "bbox": [0, 0, 0, 0], "ring_luma": 0.0,
                            "touches": {"left": False, "right": False, "top": False,
                                        "bottom": False}},
             "bright_specks": {"count": 0, "per_megapixel": 0.0, "brightest_luma": 0.0,
                               "precipitation_particles": 0, "evaluated": True}}
    quantities = ("wind_strength", "wind_direction_degrees", "cloud_coverage", "weather_intensity")
    values = ((0.8, 0.40), (60.0, 35.0),
              ({key: {"p90": 0.0, "exceedances": 0} for key in quantities},
               dict(zip(quantities, (1.0, 90.0, 0.5, 1.0)))), (0, 0), (0, 0), (0, 0))
    report = {"schema": "luminumbra.verdict.v1", "engine_version": version, "git_sha": commit[:12],
            "rules_revision": 0, "mode": "timelapse", "weather_pin": "none", "frames": 4,
            "frame_records": [dict(copy.deepcopy(frame), simulation_tick=tick,
                                   sun_elevation_degrees=elevation, mean_display_luma=luma)
                              for tick, (elevation, luma) in enumerate(
                                  ((2, 75), (-5, 60), (-19, 60), (-20, 60)), 1)],
            "verdict": "pass",
            "checks": [{"id": name, "measured": measured, "limit": limit,
                        "status": "pass", "detail": "within limit"}
                       for name, (measured, limit) in zip(
                           ("twilight_cliff", "clear_moon_night_underexposed",
                            "weather_churn", "frame_health", "edge_black_wedge",
                            "bright_specks"), values)]}
    for defect in report["checks"][4:]:
        defect["detail"] = "no flagged frames"


    # Hand-computed oracle: one setting passage with luma 60/75, no ground
    # samples, constant clear weather, and three zero weather deltas.
    weather = {key: 0.0 for key in ("cloud_coverage", "weather_intensity",
                                  "storm_intensity", "rain_intensity")}
    report["checks"][0].update(
        weather_pin="none", weather_eligible=True, ground_band_ratio=None,
        ground_band_below_limit=None, sky_band_ratio=None, sky_band_below_limit=None,
        failed_layers=[], passages=[{
            "direction": "setting", "first_frame": 0, "last_frame": 3,
            "whole_frame_ratio": 0.8, "ground_band_ratio": None, "sky_band_ratio": None,
            "weather_eligible": True, "weather_ineligible_reason": None,
            "weather_plus2": dict(weather), "weather_minus5": dict(weather)}])
    report["checks"][1].update(sky_band_min_luma=None, ground_band_min_luma=None)
    # A passing night capture has measured horizon input, even when no excess exists.
    report["checks"].append({
        "id": "predawn_glow", "measured": 0.0, "limit": 2.0, "status": "pass",
        "detail": "within limit", "achromatic_frames": 0, "max_chroma_ratio": 0.0,
        "first_flagged_frame": None})
    return report


def sync_defect_flags(frames: list) -> None:
    """Re-derive the weather-dependent speck fields, as the engine writer does."""
    for frame in frames:
        specks = frame["bright_specks"]
        specks["evaluated"] = (frame["weather_intensity"] <= 0 and frame["rain_intensity"] <= 0
                               and frame["storm_intensity"] <= 0
                               and frame["analysis_width"] > 0 and frame["analysis_height"] > 0
                               and specks["precipitation_particles"] == 0)
        frame["frame_health_flags"]["likely_bright_specks"] = (
            specks["evaluated"] and specks["per_megapixel"] >= 8.0)
        frame["frame_health_flags"]["likely_edge_black_wedge"] = frame["edge_black"]["pixels"] != 0


def derive_checks(report: dict) -> None:
    """Independent fixture builder; never calls validator recomputation.

    Partition by nonzero slopes, then locate crossings by scanning adjacent
    pairs. Tests also pin its results to hand-computed constants below.
    """
    frames = report["frame_records"]
    report["frames"] = len(frames)
    sync_defect_flags(frames)
    # Band checks exist only when some frame carries their input; rebuild them below.
    optional_ids = ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band",
                    "water_above_horizon", "water_near_vertical")
    report["checks"] = [c for c in report["checks"] if c["id"] not in optional_ids]
    twilight, moon, churn, health, edge_check, speck_check = report["checks"]
    def clear(frame):
        return (frame["cloud_coverage"] < .6 and frame["storm_intensity"] == 0
                and frame["rain_intensity"] == 0)
    edges = [0]
    previous = 0
    for i in range(1, len(frames)):
        difference = frames[i]["sun_elevation_degrees"] - frames[i - 1]["sun_elevation_degrees"]
        sign = (difference > 0) - (difference < 0)
        if sign:
            if previous and sign != previous:
                edges.append(i - 1)
            previous = sign
    edges.append(len(frames) - 1)
    passages = []
    for first, last in zip(edges, edges[1:]):
        elevations = [frames[i]["sun_elevation_degrees"] for i in range(first, last + 1)]
        if min(elevations) > -5 or max(elevations) < 2:
            continue
        def point(target):
            for i in range(first, last):
                a, b = frames[i]["sun_elevation_degrees"], frames[i + 1]["sun_elevation_degrees"]
                if a != b and min(a, b) <= target <= max(a, b):
                    return i, (target - a) / (b - a)
            raise AssertionError("fixture passage has no crossing")
        plus, minus = point(2), point(-5)
        def sample(point, field):
            i, weight = point
            a, b = frames[i][field], frames[i + 1][field]
            return a + weight * (b - a)
        def ratio(field):
            upper = sample(plus, field)
            return sample(minus, field) / upper if upper > 0 else 0.0
        reason = None
        if not all(clear(f) for f in frames[first:last + 1]):
            reason = "cloud coverage >= 0.6 or storm/rain > 0"
        window = frames[min(plus[0], minus[0]):max(plus[0], minus[0]) + 2]
        for field, text in (("cloud_coverage", "cloud coverage"),
                            ("weather_intensity", "weather intensity")):
            values = [f[field] for f in window]
            if reason is None and max(values) > min(values) + .20:
                reason = text + " change exceeds 0.20"
        weather_fields = ("cloud_coverage", "weather_intensity", "storm_intensity", "rain_intensity")
        ground = (ratio("ground_band_luma")
                  if all(f["ground_band_luma"] is not None for f in frames[first:last + 1]) else None)
        sky = (ratio("sky_band_luma")
               if all(f["sky_band_luma"] is not None for f in frames[first:last + 1]) else None)
        passages.append(dict(
            direction="rising" if elevations[-1] > elevations[0] else "setting",
            first_frame=first, last_frame=last, whole_frame_ratio=ratio("mean_display_luma"),
            ground_band_ratio=ground, sky_band_ratio=sky, weather_eligible=reason is None,
            weather_ineligible_reason=reason,
            weather_plus2={field: sample(plus, field) for field in weather_fields},
            weather_minus5={field: sample(minus, field) for field in weather_fields}))
    eligible = [p for p in passages if p["weather_eligible"]]
    minimum = min((p["whole_frame_ratio"] for p in eligible), default=None)
    grounds = [p["ground_band_ratio"] for p in eligible]
    ground = min(grounds) if grounds and None not in grounds else None
    skies = [p["sky_band_ratio"] for p in eligible]
    sky = min(skies) if skies and None not in skies else None
    layers = []
    if minimum is not None:
        for layer, value in (("whole_frame", minimum), ("ground_band", ground), ("sky_band", sky)):
            if value is not None and value < .4:
                layers.append(layer)
    twilight.update(measured=minimum, weather_pin=report["weather_pin"],
                    status=("fail" if minimum is not None and minimum < .4 else
                            "unmeasured" if not eligible or len(eligible) != len(passages) else "pass"),
                    weather_eligible=(len(eligible) == len(passages)) if passages else None,
                    ground_band_ratio=ground, ground_band_below_limit=ground < .4 if ground is not None else None,
                    sky_band_ratio=sky, sky_band_below_limit=sky < .4 if sky is not None else None,
                    failed_layers=layers if minimum is not None else None,
                    passages=passages)
    night = [f["mean_display_luma"] for f in frames if f["sun_elevation_degrees"] < -18
             and f["moon_illumination"] >= .9 and clear(f)]
    qualifying = [f for f in frames if f["sun_elevation_degrees"] < -18
                  and f["moon_illumination"] >= .9 and clear(f)]
    def night_band(field):
        values = [f[field] for f in qualifying]
        return min(values) if values and None not in values else None
    moon.update(measured=min(night) if night else None,
                status="unmeasured" if not night else "fail" if min(night) < 35 else "pass",
                sky_band_min_luma=night_band("sky_band_luma"),
                ground_band_min_luma=night_band("ground_band_luma"))
    failed = False
    for field, limit in churn["limit"].items():
        rates = []
        for a, b in zip(frames, frames[1:]):
            delta = b[field] - a[field]
            if field == "wind_direction_degrees":
                delta = (delta + 180) % 360 - 180
            rates.append(abs(delta) * 1800 / (b["simulation_tick"] - a["simulation_tick"]))
        if not rates:
            churn["measured"][field] = None
            continue
        ordered = sorted(rates)
        position = (len(ordered) - 1) * .9
        lower = math.floor(position)
        upper = math.ceil(position)
        p90 = ordered[lower] + (ordered[upper] - ordered[lower]) * (position - lower)
        count = sum(r > limit for r in rates)
        churn["measured"][field] = dict(p90=p90, exceedances=count)
        failed |= p90 > limit and count >= 3
    churn["status"] = "unmeasured" if len(frames) < 2 else "fail" if failed else "pass"
    health["measured"] = sum(f["frame_health_flags"]["anomalous"] for f in frames)
    health["status"] = "fail" if health["measured"] else "pass"

    # Band checks, written from the SkyBandMetrics.h/WaterMeshAudit.h definitions.
    def entry(name, measured, limit, status, **extras):
        return dict(id=name, measured=measured, limit=limit, status=status,
                    detail="within limit", **extras)
    def verdict_of(value, limit, complete=True):
        # A measured excess fails; otherwise every applicable (night) frame must be sampled.
        # An unsupported-dimension night frame carries no sample, so it is never complete.
        return ("fail" if value is not None and value > limit
                else "unmeasured" if value is None or not complete else "pass")
    optional = []
    night_frames = [(i, f) for i, f in enumerate(frames) if f["sun_elevation_degrees"] < -18]
    # Coverage flags owe all horizon checks. Daylight frames supply inputs without
    # contributing night samples.
    owed = any(f["horizon_band_unsupported"] or f["horizon_band_unjudged"] for f in frames)
    if owed or any(f["horizon_glow"] is not None for f in frames):
        judged = [(i, f["horizon_glow"]) for i, f in night_frames
                  if f["horizon_glow"] is not None and f["horizon_glow"]["judged"]]
        flagged = [(i, g) for i, g in judged if g["excess_luma"] > 2.0]
        top = max((g["excess_luma"] for _, g in judged), default=None)
        status = verdict_of(top, 2.0, len(judged) == len(night_frames))
        optional.append(entry(
            "predawn_glow", None if status == "unmeasured" else top, 2.0, status,
            achromatic_frames=sum(g["chroma_ratio"] <= .35 for _, g in flagged),
            max_chroma_ratio=max((g["chroma_ratio"] for _, g in judged), default=None) if judged else None,
            first_flagged_frame=flagged[0][0] if flagged else None))
    if owed or any(f["horizon_row_step_excess"] is not None
                   or f["horizon_bright_band_excess"] is not None for f in frames):
        steps = [f["horizon_row_step_excess"] for _, f in night_frames
                 if f["horizon_row_step_excess"] is not None]
        bands = [f["horizon_bright_band_excess"] for _, f in night_frames
                 if f["horizon_bright_band_excess"] is not None]
        top = max(steps, default=None)
        status = verdict_of(top, .75, len(steps) == len(night_frames))
        optional.append(entry("night_horizon_row_step", None if status == "unmeasured" else top, .75, status,
                              bright_band_max_excess=max(bands, default=None)))
        top = max(bands, default=None)
        status = verdict_of(top, 10.0, len(bands) == len(night_frames))
        optional.append(entry("night_horizon_bright_band", None if status == "unmeasured" else top, 10.0,
                              status))
    meshes = [f["water_mesh_horizon"] for f in frames if f["water_mesh_horizon"] is not None]
    if meshes:
        tilted = max(m["tilted_above_horizon_triangles"] for m in meshes)
        vertical = max(m["near_vertical_triangles"] for m in meshes)
        unaudited = any(m["unaudited_chunks"] for m in meshes) or len(meshes) != len(frames)
        for name, count, extras in (
                ("water_above_horizon", tilted, dict(max_above_horizon_triangles=max(
                    m["above_horizon_triangles"] for m in meshes))),
                ("water_near_vertical", vertical, {})):
            status = "fail" if count else "unmeasured" if unaudited else "pass"
            optional.append(entry(name, None if status == "unmeasured" else count, 0, status, **extras))
    # The two defect checks are required in every mode; a count of flagged frames.
    for check, flag, dry_only in ((edge_check, "likely_edge_black_wedge", False),
                                  (speck_check, "likely_bright_specks", True)):
        judged = [f for f in frames if f["analysis_width"] > 0 and f["analysis_height"] > 0
                  and (f["bright_specks"]["evaluated"] or not dry_only)]
        flagged = sum(f["frame_health_flags"][flag] for f in judged)
        check.update(measured=flagged if judged else None, limit=0,
                     status="unmeasured" if not judged else "fail" if flagged else "pass")
    report["checks"] = [twilight, moon, churn, *optional, health, edge_check, speck_check]


class RecordTests(unittest.TestCase):
    def test_native_verdict_requires_calibrated_capture_size(self):
        report = verdict()
        for frame in report["frame_records"]:
            frame.update(analysis_width=1920, analysis_height=800)
        self.validate(report)
        for mode in ("timelapse", "survey"):
            sized = copy.deepcopy(report)
            if mode == "survey":
                sized["mode"] = mode
                sized["checks"] = [check for check in sized["checks"]
                                   if check["id"] in gate.VERDICT_REQUIRED_CHECK_IDS[mode]]
            # All frames must match, including the last frame after earlier valid ones.
            for indices in (range(sized["frames"]), [sized["frames"] - 1]):
                wrong = copy.deepcopy(sized)
                for index in indices:
                    wrong["frame_records"][index].update(analysis_width=1028, analysis_height=749)
                with self.subTest(mode=mode, indices=list(indices)):
                    self.refuse(wrong, "capture size.*3840x1600.*1028x749")
            # 12-10: a full-size analysis image is impossible at 3840x1600 (the engine halves it).
            full = copy.deepcopy(sized)
            for frame in full["frame_records"]:
                frame.update(analysis_width=3840, analysis_height=1600)
            with self.subTest(mode=mode, analysis="full-size"):
                self.refuse(full, "capture size.*3840x1600.*analysis 1920x800.*got analysis 3840x1600")

    def test_capture_size_constant_matches_engine(self):
        source = (ROOT / "src/luminumbra_client/core/RuntimeScenarioConfig.h").read_text(encoding="utf-8")
        engine_size = tuple(int(re.search(rf"kCapturePinned{axis}\s*=\s*(\d+);", source)[1])
                            for axis in ("Width", "Height"))
        self.assertEqual(gate.NATIVE_VERDICT_CAPTURE_SIZE, (3840, 1600))
        self.assertEqual(gate.NATIVE_VERDICT_CAPTURE_SIZE, engine_size)

    def test_analysis_size_matches_engine_downsample(self):
        # 12-10: a WSLg capture at a correct 3840x1600 framebuffer reported analysis 1920x800 and the gate
        # refused it, because it compared the analysis size with the capture size.
        header = (ROOT / "src/luminumbra_client/rendering/FrameHealth.h").read_text(encoding="utf-8")
        source = (ROOT / "src/luminumbra_client/rendering/FrameHealth.cpp").read_text(encoding="utf-8")
        constants = {name: int(re.search(rf"static constexpr int {name} = (\d+);", header)[1])
                     for name in ("analysis_reference_height", "downsample_rounding_height")}
        self.assertEqual(gate.FRAME_HEALTH_ANALYSIS_REFERENCE_HEIGHT, constants["analysis_reference_height"])
        self.assertEqual(gate.FRAME_HEALTH_DOWNSAMPLE_ROUNDING_HEIGHT, constants["downsample_rounding_height"])
        # The engine formula must still be the one the gate mirrors.
        formula = re.sub(r"\s+", "", source[source.index("AnalysisImage Downsample("):][:600])
        for fragment in ("(static_cast<std::size_t>(height)+FrameHealthThresholds::downsample_rounding_height)/"
                         "FrameHealthThresholds::analysis_reference_height",
                         "image.width=static_cast<int>(static_cast<std::size_t>(width)/factor);",
                         "image.height=static_cast<int>(static_cast<std::size_t>(height)/factor);"):
            self.assertIn(fragment, formula)
        self.assertEqual(gate.NATIVE_VERDICT_ANALYSIS_SIZE, (1920, 800))
        self.assertEqual(gate.native_analysis_size(1028, 749), (1028, 749))

    def test_revision_bound_evidence_supports_runs_artifacts_and_comments(self):
        for name in EXPECTED_IDS:
            for location in ("https://github.com/owner/repository/actions/runs/123",
                             "https://github.com/owner/repository/actions/runs/123/artifacts/456",
                             "https://github.com/owner/repository/issues/123#issuecomment-456"):
                value = record()
                index = EXPECTED_IDS.index(name)
                value["gates"][index]["evidence"] = f"{COMMIT} {location}"
                with self.subTest(name=name, location=location):
                    self.assertEqual(gate.validate_record(value, VERSION), COMMIT)

    def test_every_gate_refuses_local_evidence_paths_with_clear_message(self):
        for index, name in enumerate(EXPECTED_IDS):
            for extension in ("json", "md", "txt", "log"):
                value = record()
                location = f"docs/release-evidence/{COMMIT}/{name}.{extension}"
                value["gates"][index]["evidence"] = f"{COMMIT} {location}"
                with self.subTest(name=name, extension=extension):
                    with self.assertRaisesRegex(
                            gate.GateError,
                            f"evidence record location must be a supported HTTPS URL: {name}"):
                        gate.validate_record(value, VERSION)

    def test_every_gate_refuses_placeholders_wrong_revision_and_nonconcrete_locations(self):
        for index, name in enumerate(EXPECTED_IDS):
            location = "https://github.com/owner/repository/actions/runs/123"
            for evidence in ("issue #123", "\x54ODO", "pending", "passed", COMMIT,
                             f"{'f' * 40} {location}", f"{COMMIT[:8]} {location}",
                             f"{COMMIT} docs/release-evidence/{'f' * 40}/{name}.json",
                             f"{COMMIT} docs/release-evidence/{COMMIT}/other.json",
                             f"{COMMIT} docs/release-evidence/{COMMIT}/../{name}.json",
                             f"{COMMIT} issue #123", f"{COMMIT} <artifact URL>",
                             f"{COMMIT} https://github.com/owner/repository/issues/123",
                             f"{COMMIT} https://github.com/owner/repository/actions/runs/0",
                             f"{COMMIT} https://github.com/owner/repository/actions/runs/\x54ODO",
                             f"{COMMIT} http://github.com/owner/repository/actions/runs/123",
                             f"{COMMIT} https://github.com/owner/repository/actions/runs/123 extra"):
                value = record()
                value["gates"][index]["evidence"] = evidence
                with self.subTest(name=name, evidence=evidence), self.assertRaises(gate.GateError):
                    gate.validate_record(value, VERSION)

    def test_post_publication_verification_cannot_enter_record(self):
        self.assertNotIn("independent-release-verification", gate.GATE_IDS)
        value = record()
        value["gates"].insert(5, {"id": "independent-release-verification", "status": "passed",
                                  "evidence": f"{COMMIT} https://github.com/owner/repository/actions/runs/123"})
        with self.assertRaises(gate.GateError):
            gate.validate_record(value, VERSION)

    def test_fixed_gate_order_and_valid_evidence(self):
        self.assertEqual(gate.GATE_IDS, EXPECTED_IDS)
        self.assertEqual(gate.validate_record(record(), VERSION), COMMIT)
        value = record(COMMIT.upper())
        value["gates"][0]["evidence"] = f" {COMMIT.upper()} https://github.com/owner/repository/actions/runs/123 \n"
        self.assertEqual(gate.validate_record(value, VERSION), COMMIT)

    def test_record_shape_is_exact(self):
        for value in (None, True, [], "0", {}, dict(record(), extra=0)):
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.validate_record(value, VERSION)
        for key in record():
            value = record()
            del value[key]
            with self.subTest(key=key), self.assertRaises(gate.GateError):
                gate.validate_record(value, VERSION)

    def test_schema_and_version_types_and_mismatch(self):
        for key, values in (("schema_version", (True, False, "1", 1.0, 0, 2, None)),
                            ("version", (None, 0, True, "v9.8.7", "9.8.6"))):
            for replacement in values:
                value = record()
                value[key] = replacement
                with self.subTest(key=key, value=replacement), self.assertRaises(gate.GateError):
                    gate.validate_record(value, VERSION)

    def test_qualified_commit_requires_full_hex(self):
        for value in (None, 0, True, "0", "a" * 39, "a" * 41, "g" * 40, COMMIT + "\n"):
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.validate_record(record(value), VERSION)

    def test_gate_membership_and_order_are_exact(self):
        valid = record()["gates"]
        for entries in (None, {}, valid[:-1], valid + [valid[0]],
                        [valid[1], valid[0], *valid[2:]], [valid[0], *valid[:-1]],
                        [dict(valid[0], id="unknown"), *valid[1:]],
                        [dict(valid[0], id="signed-publication"), *valid[1:]]):
            value = record()
            value["gates"] = entries
            with self.subTest(entries=entries), self.assertRaises(gate.GateError):
                gate.validate_record(value, VERSION)

    def test_every_gate_requires_passed_status_and_evidence(self):
        for index in range(len(EXPECTED_IDS)):
            for field, replacements in (("status", (None, True, 1, "pending", "failed", "PASSED", "")),
                                        ("evidence", (None, True, 1, [], "", " \t\n"))):
                for replacement in replacements:
                    value = record()
                    value["gates"][index][field] = replacement
                    with self.subTest(index=index, field=field, value=replacement):
                        with self.assertRaises(gate.GateError):
                            gate.validate_record(value, VERSION)

    def test_gate_entry_shape_and_id_type(self):
        first = record()["gates"][0]
        for entry in (None, [], 0, dict(first, extra=True), dict(first, id=1),
                      {key: value for key, value in first.items() if key != "evidence"}):
            value = record()
            value["gates"][0] = entry
            with self.subTest(entry=entry), self.assertRaises(gate.GateError):
                gate.validate_record(value, VERSION)

    def test_json_refuses_malformed_duplicate_nonfinite_and_deep_input(self):
        for data in (b"", b"0x", b"\xff", b'{"a":1,"a":2}',
                     b'{"gates":[{"status":1,"status":2}]}', b"NaN", b"Infinity",
                     b"-Infinity", b"[" * 2000 + b"]" * 2000):
            with self.subTest(data=data[:50]), self.assertRaises(gate.GateError):
                gate.parse_json(data, gate.RECORD_LIMIT)

    def test_json_size_checked_before_decoding_and_inclusive_boundary(self):
        self.assertEqual(gate.parse_json(b"{}", 2), {})
        value = gate.parse_json(b"0", 1)
        self.assertEqual(value, 0)
        with self.assertRaises(gate.GateError):
            gate.validate_record(value, VERSION)
        with mock.patch.object(gate.json, "loads") as loads:
            with self.assertRaises(gate.GateError):
                gate.parse_json(b"{} ", 2)
            loads.assert_not_called()

    def test_json_nesting_bound_ignores_escaped_string_contents(self):
        data = b"[" * gate.DEPTH_LIMIT + b"]" * gate.DEPTH_LIMIT
        self.assertIsInstance(gate.parse_json(data, gate.RECORD_LIMIT), list)
        value = {"brackets": '[{"' * 100 + "\\"}
        self.assertEqual(gate.parse_json(json.dumps(value).encode(), gate.RECORD_LIMIT), value)
        with mock.patch.object(gate.json, "loads", side_effect=RecursionError("nesting")):
            with self.assertRaises(gate.GateError):
                gate.parse_json(b"{}", 2)

    def test_bounded_file_and_stdin_reads(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input.json"
            path.write_bytes(b"{}   ")
            with self.assertRaises(gate.GateError):
                gate.read_json(str(path), 2)
        stream = mock.Mock(wraps=io.BytesIO(b"{}   "))
        with mock.patch.object(gate.sys, "stdin", mock.Mock(buffer=stream)):
            with self.assertRaises(gate.GateError):
                gate.read_json("-", 2)
        stream.read.assert_called_once_with(3)


    # Pre-release versions, the v0.3.2 gate record and native verdicts.

    def test_release_versions_accepted_and_rejected(self):
        for value in ("0.3.2", "10.20.30", "0.3.2-rc.1", "1.0.0-rc.12"):
            with self.subTest(value=value):
                version = gate.parse_release_version(value)
                self.assertEqual(version.text, value)
                self.assertEqual(version.is_prerelease, "-rc." in value)
        self.assertEqual(gate.parse_release_version("0.3.2-rc.4").core, "0.3.2")
        self.assertEqual(gate.parse_release_version("0.3.2-rc.4").prerelease, "rc.4")
        for value in ("", "0.3", "0.3.2.1", "v0.3.2", "01.3.2", "0.3.2-rc", "0.3.2-rc.0",
                      "0.3.2-rc.01", "0.3.2-rc.1.2", "0.3.2-beta.1", "0.3.2-RC.1",
                      "0.3.2+build", "0.3.2-rc.1+build", "0.3.2-", "0.3.2\n", " 0.3.2", 3, None):
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.parse_release_version(value)

    def test_dev_version_is_the_version_file_form_only(self):
        self.assertEqual(gate.parse_release_version("0.3.2-dev", "file").prerelease, "dev")
        self.assertEqual(gate.parse_release_version("0.3.2-rc.1", "file").prerelease, "rc.1")
        self.assertEqual(gate.parse_release_version("0.3.2", "file").prerelease, "")
        with self.assertRaisesRegex(gate.GateError, "development version"):
            gate.parse_release_version("0.3.2-dev")
        with self.assertRaisesRegex(gate.GateError, "development version"):
            gate.validate_record(record(), "9.8.7-dev")
        for value in ("0.3.2-beta.1", "0.3.2-dev.1", "0.3.2-devel"):
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.parse_release_version(value, "file")

    def test_record_accepts_release_candidate_version(self):
        value = record()
        value["version"] = "9.8.7-rc.2"
        self.assertEqual(gate.validate_record(value, "9.8.7-rc.2"), COMMIT)
        with self.assertRaisesRegex(gate.GateError, "does not match"):
            gate.validate_record(value, VERSION)
        value["version"] = "9.8.7-beta.1"
        with self.assertRaisesRegex(gate.GateError, "release version"):
            gate.validate_record(value, "9.8.7-beta.1")

    def test_binary_package_names_use_the_numeric_core(self):
        self.assertEqual(gate.binary_package_names("0.3.2"),
                         {"linux": "luminumbra-0.3.2-Linux-x86_64.tar.gz",
                          "windows": "luminumbra-0.3.2-Windows-AMD64.zip"})
        self.assertEqual(gate.binary_package_names("0.3.2-rc.1"),
                         gate.binary_package_names("0.3.2"))
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('"luminumbra-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}"',
                      cmake)

    def test_v032_gate_record_is_a_template_or_a_qualified_record(self):
        # Release records replace the pending template with the qualified record on main, and
        # the tag may change nothing outside the record, so both states must pass here.
        path = ROOT / "docs/release-gates/v0.3.2.json"
        value = gate.parse_json(path.read_bytes(), gate.RECORD_LIMIT)
        self.assertEqual(tuple(item["id"] for item in value["gates"]), gate.GATE_IDS)
        # The record names the engine version in VERSION until the release ships. After that
        # VERSION moves on to the next -dev and the record stays behind as the qualified record.
        version = gate.parse_release_version((ROOT / "VERSION").read_text(encoding="utf-8").strip(), "file")
        def numeric(core):
            return tuple(int(part) for part in core.split("."))
        if version.core != value["version"]:
            self.assertGreater(numeric(version.core), numeric(value["version"]))
            self.assertIsNotNone(value["qualified_commit"],
                                 "VERSION moved past a release whose record is still a template")
        if value["qualified_commit"] is None:
            # A pending template can never publish.
            gate.validate_record_template(value, "0.3.2")
            with self.assertRaises(gate.GateError):
                gate.validate_record(value, "0.3.2")
        else:
            self.assertEqual(gate.validate_record(value, "0.3.2"), value["qualified_commit"])
            with self.assertRaises(gate.GateError):
                gate.validate_record_template(value, "0.3.2")
        with self.assertRaises(gate.GateError):
            gate.validate_record_template(value, "0.3.3")

    def test_gate_record_template_refuses_unfinished_or_forged_content(self):
        base = gate.parse_json((ROOT / "docs/release-gates/v0.3.2.json").read_bytes(), gate.RECORD_LIMIT)
        for mutate in (
                lambda v: v.update(qualified_commit=COMMIT),
                lambda v: v["gates"][0].update(status="passed"),
                lambda v: v["gates"][1].update(evidence=f"{COMMIT} https://example.org"),
                lambda v: v["gates"].reverse(),
                lambda v: v["gates"].pop(),
                lambda v: v.update(extra=1),
                lambda v: v.update(schema_version=2)):
            value = copy.deepcopy(base)
            mutate(value)
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.validate_record_template(value, "0.3.2")

    def test_changelog_has_the_v032_heading(self):
        changelog = (ROOT / "CHANGELOG.md").read_text(encoding="utf-8")
        self.assertIn("\n## v0.3.2 \u2014 in preparation\n", changelog)
        self.assertLess(changelog.index("## v0.3.2 "), changelog.index("## v0.3.1 "))

    def check_verdicts(self, files: dict, commits=(COMMIT,), version=VERSION):
        with tempfile.TemporaryDirectory() as directory:
            for name, content in files.items():
                (Path(directory) / name).write_text(
                    content if type(content) is str else json.dumps(content), encoding="utf-8")
            return gate.validate_native_verdicts(directory, version, commits)

    def test_passing_native_verdicts_are_accepted(self):
        self.assertEqual(self.check_verdicts({"a.json": verdict(), "b.json": verdict(),
                                              "notes.txt": "ignored"}), ["a.json", "b.json"])
        survey = dict(verdict(), mode="survey", checks=verdict()["checks"][3:6])
        self.assertEqual(self.check_verdicts({"survey.json": survey}), ["survey.json"])
        # A build of the qualified commit is accepted when the tag commit adds only the record.
        other = "89abcdef" * 5
        self.assertEqual(self.check_verdicts({"a.json": verdict(other)}, (COMMIT, other)), ["a.json"])

    def test_native_verdict_structure_is_required(self):
        passing = verdict()
        checks = passing["checks"]
        cases = (
            ("missing id", {"checks": [{k: v for k, v in checks[0].items() if k != "id"}, *checks[1:]]}),
            ("duplicate id", {"checks": [*checks, checks[0]]}),
            ("missing weather_churn", {"checks": [c for c in checks if c["id"] != "weather_churn"]}),
            ("survey missing frame_health", {"mode": "survey", "checks": checks[:1]}),
            ("frame count", {"frame_records": passing["frame_records"][:-1]}),
            ("unknown mode", {"mode": "other"}),
            ("bool revision", {"rules_revision": True}),
            ("negative revision", {"rules_revision": -1}),
            ("missing revision", {"rules_revision": None}),
            ("invalid mode type", {"mode": []}),
            ("invalid records", {"frame_records": {}}),
            ("missing field", {"checks": [{k: v for k, v in checks[0].items() if k != "detail"}, *checks[1:]]}),
            ("extra field", {"checks": [dict(checks[0], extra=True), *checks[1:]]}),
            ("empty id", {"checks": [dict(checks[0], id=""), *checks[1:]]}),
            ("invalid id type", {"checks": [dict(checks[0], id=1), *checks[1:]]}),
            ("non-object check", {"checks": [None, *checks[1:]]}),
            ("empty checks", {"checks": []}),
            ("non-list checks", {"checks": {}}),
            ("unmeasured check", {"checks": [dict(checks[0], status="unmeasured"), *checks[1:]]}),
            ("failed check", {"checks": [dict(checks[0], status="fail"), *checks[1:]]}),
        )
        for label, overrides in cases:
            report = dict(passing, **overrides)
            with self.subTest(label=label), self.assertRaises(gate.GateError):
                self.check_verdicts({"a.json": report})

    def test_missing_native_verdicts_fail_closed(self):
        with self.assertRaisesRegex(gate.GateError, "required"):
            gate.validate_native_verdicts(None, VERSION, (COMMIT,))
        with self.assertRaisesRegex(gate.GateError, "unreadable.*nonexistent-verdict-directory"):
            gate.validate_native_verdicts("/nonexistent-verdict-directory", VERSION, (COMMIT,))
        with self.assertRaisesRegex(gate.GateError, "no .json"):
            self.check_verdicts({})
        with self.assertRaisesRegex(gate.GateError, "no .json"):
            self.check_verdicts({"verdict.txt": "pass"})

    def test_failing_or_foreign_native_verdicts_block_the_release(self):
        passing = verdict()
        for label, content in (
                ("fail", dict(passing, verdict="fail")),
                ("unmeasured", dict(passing, verdict="unmeasured")),
                ("missing verdict", {k: v for k, v in passing.items() if k != "verdict"}),
                ("failing check", dict(passing, checks=[{"id": "x", "status": "fail"}])),
                ("unmeasured check", dict(passing, checks=[{"id": "x", "status": "unmeasured"}])),
                ("no checks", dict(passing, checks=[])),
                ("other schema", dict(passing, schema="luminumbra.verdict.v2")),
                ("other engine", dict(passing, engine_version="9.8.6")),
                ("other commit", dict(passing, git_sha="f" * 12)),
                ("short sha", dict(passing, git_sha=COMMIT[:8])),
                ("unknown sha", dict(passing, git_sha="unknown")),
                ("no frames", dict(passing, frames=0)),
                ("not an object", [passing]),
                ("not json", "{"),
                ("duplicate key", '{"verdict": "pass", "verdict": "pass"}'),
                ("nan", '{"verdict": NaN}')):
            with self.subTest(label=label), self.assertRaises(gate.GateError):
                self.check_verdicts({"a.json": passing, "b.json": content})

    def test_one_failing_verdict_among_passing_ones_blocks(self):
        with self.assertRaisesRegex(gate.GateError, "b.json"):
            self.check_verdicts({"a.json": verdict(), "b.json": dict(verdict(), verdict="fail"),
                                 "c.json": verdict()})

    def test_symlinked_native_verdict_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "real.txt"
            target.write_text(json.dumps(verdict()), encoding="utf-8")
            link = Path(directory) / "link.json"
            try:
                link.symlink_to(target)
            except (OSError, NotImplementedError):
                self.skipTest("symlinks unavailable")
            with self.assertRaisesRegex(gate.GateError, "regular file"):
                gate.validate_native_verdicts(directory, VERSION, (COMMIT,))

    def validate(self, report):
        gate.validate_verdict(json.dumps(report).encode(), "capture.json", VERSION, (COMMIT,))

    def refuse(self, report, field=""):
        with self.assertRaisesRegex(gate.GateError, "native verdict capture.json.*" + field):
            self.validate(report)

    def test_frame_objects_and_exact_keys(self):
        for value in (None, "frame", [], {},
                      {k: v for k, v in verdict()["frame_records"][0].items() if k != "frame_health"},
                      dict(verdict()["frame_records"][0], extra=0)):
            report = verdict()
            report["frame_records"] = [value] * report["frames"]
            with self.subTest(value=value):
                self.refuse(report, "frame_records")

    def test_writer_defect_shapes_and_types(self):
        self.validate(verdict())
        paths = [("analysis_width",), ("analysis_height",), ("edge_black",), ("bright_specks",)]
        base = verdict()["frame_records"][0]
        paths += [(parent, key) for parent in ("edge_black", "bright_specks") for key in base[parent]]
        paths += [("edge_black", "touches", key) for key in base["edge_black"]["touches"]]
        for path in paths:
            wrong_bool = False if path == ("bright_specks", "evaluated") else True
            for value in (None, wrong_bool, "0", [], {}, -1, 1e309):
                report = verdict()
                target = report["frame_records"][0]
                for key in path[:-1]:
                    target = target[key]
                target[path[-1]] = value
                with self.subTest(path=path, value=value):
                    self.refuse(report)
        for path in ((), ("edge_black",), ("edge_black", "touches"), ("bright_specks",)):
            for extra in (False, True):
                report = verdict()
                target = report["frame_records"][0]
                for key in path:
                    target = target[key]
                if extra:
                    target["unknown"] = 0
                else:
                    del target[next(iter(target))]
                with self.subTest(path=path, extra=extra):
                    self.refuse(report)
        report = verdict()
        report["unknown"] = None
        self.refuse(report, "report fields")

    def test_writer_defect_metrics_and_bounds(self):
        self.validate(verdict())
        for width, height in ((1, 1), (2**31 - 1, 2**31 - 1)):
            report = verdict()
            report["frame_records"][0].update(analysis_width=width, analysis_height=height)
            report["frame_records"][0]["bright_specks"]["evaluated"] = width > 0 and height > 0
            # The engine codec accepts these sizes; release admission additionally requires
            # the calibrated size (covered by test_native_verdict_requires_calibrated_capture_size).
            gate.validate_frame_records(report["frame_records"], "timelapse", "capture.json")
            self.refuse(report, "capture size")
        # An empty analysis image is a valid record, but a frame never scanned leaves both
        # defect checks unmeasured rather than passing on the other frames alone.
        report = verdict()
        report["frame_records"][0].update(analysis_width=0, analysis_height=0)
        report["frame_records"][0]["bright_specks"]["evaluated"] = False
        self.assertEqual(gate.validate_frame_records(report["frame_records"], "timelapse", "capture.json"), 0)
        self.refuse(report, "without analysis pixels")
        changes = ({"analysis_width": 0}, {"analysis_height": 0}, {"analysis_width": 2**31},
                   {"analysis_height": 2**31}, {"edge_black": {"pixels": 6144001}},
                   {"edge_black": {"fraction": .01}}, {"edge_black": {"ring_luma": .1}},
                   {"edge_black": {"bbox": [0, 0, 0]}}, {"edge_black": {"bbox": [True, 0, 0, 0]}},
                   {"edge_black": {"bbox": [0, 0, 0, 2**31]}},
                   {"edge_black": {"bbox": [0, 0, 0, 1]}},
                   {"edge_black": {"touches": {"left": True, "right": False, "top": False, "bottom": False}}},
                   {"bright_specks": {"count": 6144001}}, {"bright_specks": {"per_megapixel": .01}},
                   {"bright_specks": {"brightest_luma": .6}},
                   {"bright_specks": {"count": 1, "per_megapixel": 1e6 / 1536000, "brightest_luma": .59}},
                   {"bright_specks": {"precipitation_particles": -1}},
                   {"bright_specks": {"precipitation_particles": True}},
                   {"bright_specks": {"precipitation_particles": 1.0}},
                   {"bright_specks": {"precipitation_particles": 2**64}})
        for change in changes:
            report = verdict()
            frame = report["frame_records"][0]
            for key, value in change.items():
                if type(value) is dict:
                    frame[key].update(value)
                else:
                    frame[key] = value
            with self.subTest(change=change):
                self.refuse(report)
        # ValidDefects accepts an edge component; the defect check must then fail.
        report = verdict()
        frame = report["frame_records"][0]
        edge = {"pixels": 128, "fraction": 128 / 1536000, "bbox": [0, 1, 15, 8], "ring_luma": .1,
                "touches": {"left": True, "right": False, "top": False, "bottom": False}}
        frame["edge_black"] = edge
        frame["frame_health_flags"]["likely_edge_black_wedge"] = True
        self.assertEqual(gate.validate_frame_records(report["frame_records"], "timelapse", "capture.json"), 0)
        self.refuse(report, "edge_black_wedge")
        for key, value in (("bbox", [1, 1, 4, 4]), ("bbox", [0, 1, 1, 2]),
                           ("bbox", [0, 1, 3840, 4]), ("fraction", .03), ("fraction", 1e-6),
                           ("fraction", .001), ("ring_luma", .09),
                           ("touches", dict(edge["touches"], top=True))):
            invalid = copy.deepcopy(report)
            invalid["frame_records"][0]["edge_black"][key] = value
            with self.subTest(key=key, value=value):
                self.refuse(invalid, "edge_black values are inconsistent")

    def test_empty_analysis_matches_native_defect_eligibility(self):
        report = verdict()
        frame = report["frame_records"][0]
        frame.update(analysis_width=0, analysis_height=0)
        frame["bright_specks"]["evaluated"] = False
        # The other three frames were scanned, but an unscanned applicable frame means both
        # defect checks are unmeasured, exactly as CaptureVerdict.cpp's DefectCheck reports.
        self.refuse(report, "edge_black_wedge.*without analysis pixels")
        checks = {check["id"]: check for check in report["checks"]}
        anomalous = 0
        with self.assertRaisesRegex(gate.GateError, "bright_specks.*without analysis pixels"):
            gate.validate_check_values(checks["bright_specks"], report["frame_records"], anomalous, "capture.json")
        # A frame with live precipitation is not a speck candidate, so an unscanned wet frame
        # leaves bright_specks measured (edge_black_wedge still applies to every frame).
        frame["bright_specks"]["precipitation_particles"] = 1
        gate.validate_check_values(checks["bright_specks"], report["frame_records"], anomalous, "capture.json")
        self.refuse(report, "edge_black_wedge.*without analysis pixels")
        frame["bright_specks"]["precipitation_particles"] = 0
        frame["bright_specks"]["evaluated"] = True
        self.refuse(report, "evaluated")
        for frame in report["frame_records"]:
            frame.update(analysis_width=0, analysis_height=0)
            frame["bright_specks"]["evaluated"] = False
        self.assertEqual(gate.validate_frame_records(report["frame_records"], "timelapse", "empty"), 0)
        # Both defect checks must be unmeasured when no frame was scanned.
        for identifier in ("edge_black_wedge", "bright_specks"):
            forged = copy.deepcopy(report)
            check = next(check for check in forged["checks"] if check["id"] == identifier)
            forged["checks"] = [check] + [other for other in forged["checks"] if other is not check]
            self.refuse(forged, identifier + ".*no evaluated frames")

    def test_writer_defect_checks_and_weather_eligibility(self):
        self.validate(verdict())
        report = verdict()
        frame = report["frame_records"][0]
        frame["bright_specks"].update(count=1, per_megapixel=1e6 / 1536000, brightest_luma=.6)
        self.validate(report)
        frame["bright_specks"].update(count=60, per_megapixel=60e6 / 1536000)
        self.refuse(report, "defect flags")
        frame["frame_health_flags"]["likely_bright_specks"] = True
        self.refuse(report, "bright_specks")
        for check in report["checks"]:
            if check["id"] == "bright_specks":
                check["measured"] = 1
        self.refuse(report, "bright_specks")
        # Live precipitation particles also make specks unmeasurable (rain drains first).
        draining = verdict()
        draining.update(mode="survey", checks=draining["checks"][3:6])
        draining["frame_records"][0]["bright_specks"]["precipitation_particles"] = 3
        self.refuse(draining, "evaluated")
        draining["frame_records"][0]["bright_specks"]["evaluated"] = False
        self.validate(draining)
        for field in ("weather_intensity", "rain_intensity", "storm_intensity"):
            wet = verdict()
            wet.update(mode="survey", checks=wet["checks"][3:6])
            wet["frame_records"][0][field] = .1
            self.refuse(wet, "evaluated")
            wet["frame_records"][0]["bright_specks"]["evaluated"] = False
            self.validate(wet)  # Other dry frames still evaluate specks.
            for record in wet["frame_records"]:
                record[field] = .1
                record["bright_specks"]["evaluated"] = False
            self.refuse(wet, "no evaluated frames")
        for flag in ("likely_edge_black_wedge", "likely_bright_specks"):
            report = verdict()
            report["frame_records"][0]["frame_health_flags"][flag] = True
            self.refuse(report, "defect flags")
        for index in (4, 5):
            report = verdict()
            report["checks"][index]["measured"] = 1
            self.refuse(report, "measured and limit do not match the frame records")

    def test_numeric_frame_fields_refuse_wrong_types_and_ranges(self):
        bounds = {"sun_elevation_degrees": (-90, 90), "moon_illumination": (0, 1),
                  "cloud_coverage": (0, 1), "storm_intensity": (0, 1), "rain_intensity": (0, 1),
                  "wind_strength": (0, 1), "wind_direction_degrees": (-360, 360),
                  "weather_intensity": (0, 1), "mean_display_luma": (0, 255)}
        for field, (low, high) in bounds.items():
            for value in (True, False, "0", None, [], {}, low - 1, high + 1, 1e309, 10 ** 400):
                report = verdict()
                report["frame_records"][0][field] = value
                with self.subTest(field=field, value=value):
                    self.refuse(report)
            for value in (low, high):
                report = verdict()
                report["frame_records"][0][field] = value
                sync_defect_flags(report["frame_records"])
                self.assertEqual(gate.validate_frame_records(report["frame_records"], "timelapse", "capture.json"), 0)
        for field, value in (("moon_illumination", 1.5), ("mean_display_luma", 300),
                             ("sun_elevation_degrees", 91), ("wind_direction_degrees", 361)):
            report = verdict()
            report["frame_records"][0][field] = value
            self.refuse(report, field)

    def test_tick_health_flags_and_frame_bound(self):
        cases = [("simulation_tick", value) for value in (-1, 0.5, True, "1", None, 1 << 64)]
        cases += [("frame_health", value) for value in (None, 1, [], "x" * 513)]
        flags = verdict()["frame_records"][0]["frame_health_flags"]
        cases += [("frame_health_flags", value) for value in (None, [], True, {},
                   {key: value for key, value in flags.items() if key != "anomalous"},
                   dict(flags, extra=False))]
        cases += [("frame_health_flags", dict(flags, **{key: value}))
                  for key in flags for value in (0, 1, "false", None, [], {})]
        for field, value in cases:
            report = verdict()
            report["frame_records"][0][field] = value
            with self.subTest(field=field, value=value):
                self.refuse(report, field)
        report = verdict()
        report["frame_records"][0].update(simulation_tick=0, frame_health="x" * 512)
        self.validate(report)

    def test_frame_health_bound_counts_native_utf8_bytes(self):
        for health in ("", "x" * 512, "é" * 256, "🌧" * 128):
            report = verdict()
            report["frame_records"][0]["frame_health"] = health
            with self.subTest(accepted=repr(health)):
                self.validate(report)
        for health in ("x" * 513, "é" * 256 + "x", "🌧" * 128 + "x", "\ud800", "\udfff"):
            report = verdict()
            report["frame_records"][0]["frame_health"] = health
            with self.subTest(refused=repr(health)):
                self.refuse(report, "frame_health.*UTF-8")

    def test_frame_count_cap_with_matching_record_count(self):
        report = verdict()
        report.update(mode="survey", checks=report["checks"][3:6], frames=10000)
        report["frame_records"] = [copy.deepcopy(report["frame_records"][0]) for _ in range(10000)]
        self.validate(report)
        report["frames"] = 10001
        report["frame_records"].append(copy.deepcopy(report["frame_records"][0]))
        self.refuse(report, "frames")

    def test_timelapse_ticks_increase_but_survey_ticks_need_not(self):
        for tick in (0, 1):
            report = verdict()
            report["frame_records"][1]["simulation_tick"] = tick
            self.refuse(report, "simulation_tick")
            report.update(mode="survey", checks=report["checks"][3:6])
            self.validate(report)
        report["frame_records"][0]["simulation_tick"] = (1 << 64) - 1
        self.validate(report)

    def test_check_values_must_be_numeric_and_engine_shaped(self):
        for index, check in enumerate(verdict()["checks"]):
            for field in ("measured", "limit"):
                for value in (None, "0", True, False, [], {}, float("nan"), float("inf")):
                    report = verdict()
                    report["checks"][index][field] = value
                    with self.subTest(check=check["id"], field=field, value=value):
                        self.refuse(report)
            report = verdict()
            report["checks"][index]["detail"] = None
            self.refuse(report, check["id"])

    def test_failing_measured_values_and_drifting_limits(self):
        for index, measured in ((0, 0.2), (1, 10.0), (3, 1)):
            report = verdict()
            report["checks"][index]["measured"] = measured
            with self.subTest(index=index):
                self.refuse(report, report["checks"][index]["id"])
        for index in (0, 1, 3):
            report = verdict()
            report["checks"][index]["limit"] = 5
            self.refuse(report, report["checks"][index]["id"])
        report = verdict()
        report["checks"][0]["limit"] = 0.0
        self.refuse(report, "twilight_cliff")
        for value in (-1, 256):
            report = verdict()
            report["checks"][1]["measured"] = value
            self.refuse(report, "clear_moon_night_underexposed")
        for value in (-1, 0.0):
            report = verdict()
            report["checks"][3]["measured"] = value
            self.refuse(report, "frame_health")
        for index in (0, 1):
            report = verdict()
            if index == 0:
                report["frame_records"][1]["mean_display_luma"] = 30.0
            else:
                report["frame_records"][2]["mean_display_luma"] = 35.0
            derive_checks(report)
            self.assertEqual(report["checks"][index]["measured"], report["checks"][index]["limit"])
            self.validate(report)

    def test_frame_health_count_matches_records(self):
        for measured in (0, 1):
            report = verdict()
            report["frame_records"][0]["frame_health_flags"]["anomalous"] = True
            report["checks"][3]["measured"] = measured
            self.refuse(report, "frame_health")

    def test_churn_recomputes_engine_rule_for_every_quantity(self):
        for key, limit in gate.CHURN_LIMITS.items():
            for p90, count, accepted in ((limit + 1, 3, False), (limit + 1, 2, False),
                                         (limit, 3, False), (0, 0, True)):
                report = verdict()
                report["checks"][2]["measured"][key] = {"p90": p90, "exceedances": count}
                with self.subTest(key=key, p90=p90, count=count):
                    if accepted:
                        self.validate(report)
                    else:
                        self.refuse(report, "weather_churn")
            for field, values in (("p90", (-1, None, True, "0", [], {}, float("nan"))),
                                  ("exceedances", (-1, 4, 0.5, True, None, "0", [], {}))):
                for value in values:
                    report = verdict()
                    report["checks"][2]["measured"][key][field] = value
                    self.refuse(report)
            for value in (None, [], {}, {"p90": 0}, {"exceedances": 0},
                          {"p90": 0, "exceedances": 0, "extra": 0}):
                report = verdict()
                report["checks"][2]["measured"][key] = value
                self.refuse(report, "weather_churn")
            for value in (None, True, "0", limit + 1):
                report = verdict()
                report["checks"][2]["limit"][key] = value
                self.refuse(report, "weather_churn")
        for field in ("measured", "limit"):
            for extra in (False, True):
                report = verdict()
                if extra:
                    report["checks"][2][field]["unknown"] = 0
                else:
                    del report["checks"][2][field]["wind_strength"]
                self.refuse(report, "weather_churn")

    def test_exact_check_set(self):
        for name in ("unknown", "run_complete"):
            report = verdict()
            report["checks"].append(dict(report["checks"][-1], id=name))
            self.refuse(report, name)
        report = verdict()
        report["checks"] = [check for check in report["checks"] if check["id"] != "bright_specks"]
        self.refuse(report, "missing required checks")
        report = verdict()
        report["mode"] = "survey"
        self.refuse(report, "twilight_cliff")

    def test_real_directory_required(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            file = root / "capture.json"
            file.write_text(json.dumps(verdict()), encoding="utf-8")
            with self.assertRaisesRegex(gate.GateError, "is not a directory"):
                gate.validate_native_verdicts(file, VERSION, (COMMIT,))
            link = root / "linked"
            try:
                link.symlink_to(root, target_is_directory=True)
            except (OSError, NotImplementedError):
                with mock.patch.object(gate.os, "lstat", return_value=mock.Mock(st_mode=0o120777)):
                    with self.assertRaisesRegex(gate.GateError, "not a symlink"):
                        gate.validate_native_verdicts(link, VERSION, (COMMIT,))
            else:
                with self.assertRaisesRegex(gate.GateError, "not a symlink"):
                    gate.validate_native_verdicts(link, VERSION, (COMMIT,))

    def test_file_mapping_bounds_and_sorted_names(self):
        data = json.dumps(verdict()).encode()
        self.assertEqual(gate.validate_verdict_files({"b.json": data, "a.json": data},
                                                   VERSION, (COMMIT,)), ["a.json", "b.json"])
        for files in ({}, {f"{index}.json": data for index in range(65)},
                      {"large.json": b" " * (gate.VERDICT_LIMIT + 1)}):
            with self.assertRaises(gate.GateError):
                gate.validate_verdict_files(files, VERSION, (COMMIT,))

    def test_directory_and_file_read_errors_fail_closed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "capture.json").write_text(json.dumps(verdict()), encoding="utf-8")
            for operation in ("scandir", "open", "fstat"):
                with self.subTest(operation=operation), mock.patch.object(
                        gate.os, operation, side_effect=OSError("unreadable")):
                    with self.assertRaisesRegex(gate.GateError, "unreadable"):
                        gate.read_verdict_directory(root)
            # Exercise the path-based fallback used when directory descriptors
            # are unavailable, without relying on DirEntry.stat on Windows.
            with mock.patch.object(gate.os, "supports_dir_fd", set()):
                self.assertEqual(list(gate.read_verdict_directory(root)), ["capture.json"])
                with mock.patch.object(gate.os, "fstat", return_value=os.lstat(root)):
                    with self.assertRaisesRegex(gate.GateError, "same regular file"):
                        gate.read_verdict_directory(root)
            original_lstat = os.lstat
            other_directory = os.lstat(root.parent)
            root_reads = 0
            def replaced_root(path, **kwargs):
                nonlocal root_reads
                if same_path(path, root):
                    root_reads += 1
                    if root_reads > 1:
                        return other_directory
                return original_lstat(path, **kwargs)
            with mock.patch.object(gate.os, "lstat", side_effect=replaced_root):
                with self.assertRaisesRegex(gate.GateError, "directory changed while reading"):
                    gate.read_verdict_directory(root)
            if os.open in os.supports_dir_fd and os.scandir in os.supports_fd:
                with mock.patch.object(gate.os, "fstat", return_value=other_directory):
                    with self.assertRaisesRegex(gate.GateError, "directory changed while opening"):
                        gate.read_verdict_directory(root)
            for index in range(gate.VERDICT_FILE_LIMIT):
                (root / f"{index}.json").write_bytes(b"{}")
            with self.assertRaisesRegex(gate.GateError, "too many files"):
                gate.read_verdict_directory(root)

    def test_directory_membership_change_during_read_is_refused(self):
        data = json.dumps(verdict()).encode()
        original = gate.read_verdict_file
        for fallback in (False, True):
            for change in ("added", "removed", "renamed"):
                with self.subTest(change=change, path_listing=fallback), \
                        tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    (root / "a.json").write_bytes(data)
                    (root / "b.json").write_bytes(data)
                    reads = []

                    def read_then_change(path_root, name, directory_fd):
                        result = original(path_root, name, directory_fd)
                        reads.append(name)
                        if len(reads) == 2:
                            if change == "added":
                                (root / "late.json").write_bytes(data)
                            elif change == "removed":
                                (root / "a.json").unlink()
                            else:
                                (root / "a.json").rename(root / "z.json")
                        return result

                    patches = [mock.patch.object(gate, "read_verdict_file", read_then_change)]
                    if fallback:
                        patches.append(mock.patch.object(gate.os, "supports_dir_fd", set()))
                    with contextlib.ExitStack() as stack:
                        for patch in patches:
                            stack.enter_context(patch)
                        with self.assertRaisesRegex(gate.GateError, "changed while reading"):
                            gate.validate_native_verdicts(root, VERSION, (COMMIT,))
                        self.assertEqual(reads, ["a.json", "b.json"])

    def test_directory_non_json_changes_during_read_are_ignored(self):
        data = json.dumps(verdict()).encode()
        original = gate.read_verdict_file
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a.json").write_bytes(data)

            def read_then_add_other(path_root, name, directory_fd):
                result = original(path_root, name, directory_fd)
                (root / "notes.txt").write_bytes(b"unrelated")
                return result

            with mock.patch.object(gate, "read_verdict_file", read_then_add_other):
                self.assertEqual(gate.validate_native_verdicts(root, VERSION, (COMMIT,)), ["a.json"])

    def test_verdict_directory_view_reads_one_file_per_lookup_without_caching(self):
        data = json.dumps(verdict()).encode()
        original = gate.read_verdict_file
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ("b.json", "a.json"):
                (root / name).write_bytes(data)
            reads = []

            def counting(path_root, name, directory_fd):
                reads.append(name)
                return original(path_root, name, directory_fd)

            with mock.patch.object(gate, "read_verdict_file", counting), \
                    gate.open_verdict_directory(root) as view:
                self.assertEqual(list(view), ["a.json", "b.json"])
                self.assertEqual(len(view), 2)
                self.assertIn("a.json", view)
                self.assertNotIn("c.json", view)
                self.assertEqual(reads, [])
                self.assertEqual(view["a.json"], data)
                self.assertEqual(view["a.json"], data)
                self.assertEqual(reads, ["a.json", "a.json"])
                with self.assertRaises(KeyError):
                    view["c.json"]
                view.verify_unchanged()

    def assert_frame_mismatch(self, report, index):
        sync_defect_flags(report["frame_records"])
        check = report["checks"].pop(index)
        report["checks"].insert(0, check)
        self.refuse(report, check["id"] + ".*does not match the frame records")

    def test_detectors_refuse_passing_claims_when_frames_fail(self):
        for index in (0, 1, 2):
            with self.subTest(index=index):
                report = verdict()
                if index == 0:
                    report["frame_records"][1]["mean_display_luma"] = 15.0
                    self.assertEqual(gate.recompute_twilight(report["frame_records"])["measured"], .2)
                elif index == 1:
                    report["frame_records"][2]["mean_display_luma"] = 10.0
                else:
                    for i, frame in enumerate(report["frame_records"]):
                        frame.update(wind_strength=float(i % 2), cloud_coverage=.1 * (i % 2))
                    result = gate.recompute_churn(report["frame_records"])
                    self.assertEqual(result["status"], "fail")
                    for field in ("wind_strength", "cloud_coverage"):
                        self.assertEqual(result["measured"][field]["exceedances"], 3)
                self.assert_frame_mismatch(report, index)

    def test_passing_measurements_must_match_records(self):
        for index, replacement in ((0, .9), (1, 61.0), (2, None)):
            with self.subTest(index=index):
                report = verdict()
                if index == 2:
                    report["checks"][2]["measured"]["wind_strength"]["p90"] = .1
                else:
                    report["checks"][index]["measured"] = replacement
                self.assert_frame_mismatch(report, index)

    def test_twilight_extras_types_shape_and_values_match(self):
        for field, replacement in (
                ("weather_eligible", False), ("weather_eligible", 1),
                ("ground_band_ratio", .8), ("ground_band_below_limit", False),
                ("passages", []), ("passages", {})):
            report = verdict()
            report["checks"][0][field] = replacement
            self.assert_frame_mismatch(report, 0)
        base_passage = verdict()["checks"][0]["passages"][0]
        mutations = {"direction": "rising", "first_frame": False, "last_frame": 3.0,
                     "whole_frame_ratio": .9, "ground_band_ratio": 0,
                     "weather_eligible": 1, "weather_ineligible_reason": "clear",
                     "weather_plus2": {}, "weather_minus5": {"cloud_coverage": .1}}
        for field, replacement in mutations.items():
            report = verdict()
            report["checks"][0]["passages"][0][field] = replacement
            with self.subTest(field=field):
                self.assert_frame_mismatch(report, 0)
        for field in base_passage:
            report = verdict()
            del report["checks"][0]["passages"][0][field]
            self.assert_frame_mismatch(report, 0)
        report = verdict()
        report["checks"][0]["passages"][0]["unknown"] = 0
        self.assert_frame_mismatch(report, 0)
        for point in ("weather_plus2", "weather_minus5"):
            for field in base_passage[point]:
                report = verdict()
                report["checks"][0]["passages"][0][point][field] = True
                self.assert_frame_mismatch(report, 0)

    def test_reported_status_cannot_hide_unmeasured_frames(self):
        for label, index in (("no passage", 0), ("cloudy", 0),
                             ("no moon night", 1), ("single frame", 2)):
            report = verdict()
            if label == "no passage":
                for frame in report["frame_records"]:
                    frame["sun_elevation_degrees"] = -20.0
            elif label == "cloudy":
                report["frame_records"][0]["cloud_coverage"] = .6
            elif label == "no moon night":
                for frame in report["frame_records"]:
                    frame["moon_illumination"] = .8
            else:
                report["frame_records"] = report["frame_records"][:1]
                report["frames"] = 1
            with self.subTest(label=label):
                self.assert_frame_mismatch(report, index)

    def test_float_tolerance_and_exact_status_boundaries(self):
        # Both absolute (<1) and relative (>1) tolerances, including churn p90.
        for index, magnitude in ((0, .8), (1, 60.0), (2, 0.0)):
            for offset, accepted in ((1e-12, True), (.99e-9, True), (1.01e-9, False)):
                report = verdict()
                delta = offset * max(1.0, magnitude)
                if index == 2:
                    report["checks"][2]["measured"]["wind_strength"]["p90"] += delta
                else:
                    report["checks"][index]["measured"] += delta
                with self.subTest(index=index, offset=offset):
                    if accepted:
                        self.validate(report)
                    else:
                        self.assert_frame_mismatch(report, index)
        for index in (0, 1):
            report = verdict()
            if index == 0:
                report["frame_records"][1]["mean_display_luma"] = 30.0 - 1e-12
                report["checks"][0]["measured"] = .4
            else:
                report["frame_records"][2]["mean_display_luma"] = 35.0 - 1e-12
                report["checks"][1]["measured"] = 35.0
            self.assert_frame_mismatch(report, index)

    def test_ground_band_optional_measurement_and_pass_rule(self):
        for ground, ratio, below in ((None, None, None), (60.0, .8, False),
                                    (15.0, .2, True), (0.0, 0.0, True)):
            report = verdict()
            for i, frame in enumerate(report["frame_records"]):
                frame["ground_band_luma"] = ground if i else (None if ground is None else 75.0)
            derive_checks(report)
            self.assertEqual(report["checks"][0]["ground_band_ratio"], ratio)
            self.assertIs(report["checks"][0]["ground_band_below_limit"], below)
            self.validate(report)  # Ground ratio is diagnostic; whole-frame luma decides status.
        report["frame_records"][0]["ground_band_luma"] = 0.0
        derive_checks(report)
        self.assertEqual(report["checks"][0]["ground_band_ratio"], 0.0)
        self.validate(report)
        # Missing ground anywhere in the passage, even outside the crossings.
        report["frame_records"][-1]["ground_band_luma"] = None
        derive_checks(report)
        self.assertIsNone(report["checks"][0]["ground_band_ratio"])
        self.validate(report)
        report = verdict()
        for frame in report["frame_records"]:
            frame["ground_band_luma"] = 60.0
        derive_checks(report)
        for field, replacement in (("ground_band_ratio", 1.1), ("ground_band_below_limit", 0)):
            tampered = copy.deepcopy(report)
            tampered["checks"][0][field] = replacement
            self.assert_frame_mismatch(tampered, 0)
        for offset, accepted in ((1e-12, True), (2e-9, False)):
            tampered = copy.deepcopy(report)
            tampered["checks"][0]["ground_band_ratio"] += offset
            tampered["checks"][0]["passages"][0]["ground_band_ratio"] += offset
            if accepted:
                self.validate(tampered)
            else:
                self.assert_frame_mismatch(tampered, 0)

    def test_real_engine_required_fields_and_weather_pin(self):
        for key in ("weather_pin", "weather_eligible", "ground_band_ratio",
                    "ground_band_below_limit", "passages"):
            report = verdict()
            del report["checks"][0][key]
            self.refuse(report, "twilight_cliff")
        for index in range(4):
            report = verdict()
            report["checks"][index]["extra"] = None
            self.refuse(report)
        for value in (True, False, "0", [], {}, -1, 256, float("nan"), float("inf"), 10 ** 400):
            report = verdict()
            report["frame_records"][0]["ground_band_luma"] = value
            self.refuse(report)
        report = verdict()
        del report["frame_records"][0]["ground_band_luma"]
        self.refuse(report, "frame_records")
        for value in (None, "rain", True, 0, [], {}):
            report = verdict()
            report["weather_pin"] = value
            self.refuse(report, "weather_pin")
        report = verdict()
        del report["weather_pin"]
        self.refuse(report, "weather_pin")
        for value in ("clear", None, True, [], {}):
            report = verdict()
            report["checks"][0]["weather_pin"] = value
            self.refuse(report, "twilight_cliff.*weather_pin")
        for pin in ("clear", "none"):
            report = verdict()
            report["weather_pin"] = report["checks"][0]["weather_pin"] = pin
            self.validate(report)
        for value in (0, 255):
            report = verdict()
            for frame in report["frame_records"]:
                frame["ground_band_luma"] = value
            derive_checks(report)
            self.validate(report)

    def multi_passage(self):
        report = verdict()
        report["frame_records"] = [dict(copy.deepcopy(report["frame_records"][0]),
                                        simulation_tick=i * 1800,
                                        sun_elevation_degrees=sun, mean_display_luma=luma)
                                   for i, (sun, luma) in enumerate(
                                       ((-20, 60), (-5, 60), (2, 75), (-5, 60), (-20, 60)))]
        derive_checks(report)
        return report

    def test_multi_passage_shares_turning_frame_and_weather_status(self):
        report = self.multi_passage()
        passages = report["checks"][0]["passages"]
        self.assertEqual([(p["direction"], p["first_frame"], p["last_frame"])
                          for p in passages], [("rising", 0, 2), ("setting", 2, 4)])
        self.assertEqual([p["whole_frame_ratio"] for p in passages], [.8, .8])
        self.validate(report)
        report["frame_records"][-1]["cloud_coverage"] = .6
        derive_checks(report)
        expected = gate.recompute_twilight(report["frame_records"])
        self.assertEqual(expected["measured"], .8)
        self.assertEqual(expected["status"], "unmeasured")
        self.assertFalse(expected["weather_eligible"])
        self.assertEqual([p["weather_eligible"] for p in expected["passages"]], [True, False])
        report["checks"][0]["status"] = "pass"
        self.assert_frame_mismatch(report, 0)
        # A failing eligible passage wins over another passage's ineligibility.
        report = self.multi_passage()
        report["frame_records"][1]["mean_display_luma"] = 15.0
        report["frame_records"][-1]["rain_intensity"] = .1
        self.assertEqual(gate.recompute_twilight(report["frame_records"])["status"], "fail")
        self.assert_frame_mismatch(report, 0)

    def test_twilight_interpolation_flat_slopes_skips_and_fallback(self):
        report = verdict()
        points = ((10, 100), (10, 100), (-10, 50), (-20, 60))
        for frame, (sun, luma) in zip(report["frame_records"], points):
            frame.update(sun_elevation_degrees=sun, mean_display_luma=luma)
        derive_checks(report)
        # +2 is 80; -5 is 62.5, interpolated in the same segment.
        self.assertEqual(report["checks"][0]["measured"], 62.5 / 80)
        self.validate(report)
        self.assertEqual(gate.crossing(report["frame_records"], 0, 0, 2.0), (0, 0.0))
        for points in ((-4, -20), (1, -20), (2, 2), (-5, -5), ()):
            frames = [dict(copy.deepcopy(verdict()["frame_records"][0]), sun_elevation_degrees=sun)
                      for sun in points]
            expected = gate.recompute_twilight(frames)
            self.assertIsNone(expected["measured"])
            self.assertIsNone(expected["weather_eligible"])
            self.assertEqual(expected["passages"], [])
            self.assertEqual(expected["status"], "unmeasured")
        report = verdict()
        report["frame_records"][0]["mean_display_luma"] = 0.0
        self.assertEqual(gate.recompute_twilight(report["frame_records"])["measured"], 0.0)
        self.assert_frame_mismatch(report, 0)

    def test_twilight_reversals_keep_partial_passages_separate_and_minimum(self):
        report = verdict()
        for frame, sun in zip(report["frame_records"], (2, 0, 1, -5)):
            frame["sun_elevation_degrees"] = sun
        result = gate.recompute_twilight(report["frame_records"])
        self.assertEqual(result["passages"], [])
        self.assertEqual(result["status"], "unmeasured")
        self.assert_frame_mismatch(report, 0)
        report = verdict()
        for frame, (sun, luma) in zip(report["frame_records"], ((3, 110), (-7, 60), (3, 220), (-19, 60))):
            frame.update(sun_elevation_degrees=sun, mean_display_luma=luma)
        derive_checks(report)
        # The setting passage gives 70/105, the rising passage 92/204;
        # the final setting passage is brighter than either.
        result = gate.recompute_twilight(report["frame_records"])
        self.assertAlmostEqual(result["measured"], 92.0 / 204.0)
        self.assertEqual([(p["first_frame"], p["last_frame"]) for p in result["passages"]],
                         [(0, 1), (1, 2), (2, 3)])
        self.validate(report)

    def test_twilight_weather_reasons_and_crossing_window(self):
        for field, value, reason in (
                ("cloud_coverage", .6, "cloud coverage >= 0.6 or storm/rain > 0"),
                ("storm_intensity", .01, "cloud coverage >= 0.6 or storm/rain > 0"),
                ("rain_intensity", .01, "cloud coverage >= 0.6 or storm/rain > 0"),
                ("cloud_coverage", .200001, "cloud coverage change exceeds 0.20"),
                ("weather_intensity", .200001, "weather intensity change exceeds 0.20")):
            report = verdict()
            report["frame_records"][1][field] = value
            expected = gate.recompute_twilight(report["frame_records"])
            self.assertEqual(expected["status"], "unmeasured")
            self.assertEqual(expected["passages"][0]["weather_ineligible_reason"], reason)
            self.assertIsNone(expected["measured"])
            self.assertIsNone(expected["ground_band_ratio"])
            self.assert_frame_mismatch(report, 0)
        for field in ("cloud_coverage", "weather_intensity"):
            report = verdict()
            for i, frame in enumerate(report["frame_records"]):
                frame["simulation_tick"] = i * 1800
            report["frame_records"][1][field] = .20
            report["frame_records"][-1][field] = .59  # Clear, outside crossing window.
            derive_checks(report)
            self.assertEqual(report["checks"][0]["status"], "pass")
            self.validate(report)
        # All passage frames must be Clear, including those outside the window.
        report["frame_records"][-1]["cloud_coverage"] = .6
        self.assert_frame_mismatch(report, 0)

    def test_original_underexposed_moon_matches_native_verdict(self):
        fixture = json.loads((ROOT / "test/rendering/fixtures/underexposed_moon.json")
                             .read_text(encoding="utf-8"))
        moon = gate.recompute_moon_night(fixture["frame_records"])
        self.assertEqual(moon["status"], "fail")
        self.assertEqual(moon, fixture["expected"])

    def test_moon_night_qualifiers_minimum_and_boundaries(self):
        frame = verdict()["frame_records"][2]
        for field, value, qualifies in (
                ("sun_elevation_degrees", -18.0, False),
                ("sun_elevation_degrees", -18.00001, True),
                ("moon_illumination", .9, True), ("moon_illumination", .899999, False),
                ("cloud_coverage", .6, False), ("cloud_coverage", .599999, True),
                ("storm_intensity", .01, False), ("rain_intensity", .01, False)):
            candidate = dict(frame, **{field: value})
            expected = gate.recompute_moon_night([candidate])
            self.assertEqual(expected["status"], "pass" if qualifies else "unmeasured")
            self.assertEqual(expected["measured"], 60.0 if qualifies else None)
            if not qualifies:
                report = verdict()
                for item in report["frame_records"]:
                    item[field] = value
                self.assert_frame_mismatch(report, 1)
        for luma, status in ((0.0, "fail"), (34.9999, "fail"), (35.0, "pass"), (255.0, "pass")):
            expected = gate.recompute_moon_night([dict(frame, mean_display_luma=luma)])
            self.assertEqual(expected, dict(measured=luma, status=status, sky_band_min_luma=None,
                                            ground_band_min_luma=None))
        self.assertEqual(gate.recompute_moon_night([]), dict(
            measured=None, status="unmeasured", sky_band_min_luma=None, ground_band_min_luma=None))
        self.assertEqual(gate.recompute_moon_night([dict(frame, mean_display_luma=50), frame])["measured"], 50.0)

    def test_churn_real_rate_boundaries_for_all_quantities(self):
        for field, bound in gate.CHURN_LIMITS.items():
            # Deltas at half-minute spacing: precisely bound or twice bound.
            for count in (2, 3):
                for rate_factor in (1, 2):
                    report = verdict()
                    amplitude = bound / 2 if rate_factor == 1 else bound
                    for i, frame in enumerate(report["frame_records"]):
                        frame["simulation_tick"] = i * 900
                        frame[field] = amplitude if i % 2 and i <= count else 0.0
                    if count == 2:
                        report["frame_records"][-1][field] = report["frame_records"][-2][field]
                    derive_checks(report)
                    measured = report["checks"][2]["measured"][field]
                    self.assertAlmostEqual(measured["p90"], bound * rate_factor)
                    self.assertEqual(measured["exceedances"], count if rate_factor == 2 else 0)
                    expected = gate.recompute_churn(report["frame_records"])
                    self.assertEqual(expected["status"], "fail" if count == 3 and rate_factor == 2 else "pass")
                    self.assertEqual(expected["measured"][field], measured)
                    # Isolate churn: extreme clouds can independently disqualify twilight.
                    report["checks"].insert(0, report["checks"].pop(2))
                    if count == 3 and rate_factor == 2:
                        report["checks"][0]["status"] = "pass"
                        self.refuse(report, "weather_churn.*does not match the frame records")
                    elif field in ("cloud_coverage", "weather_intensity"):
                        gate.validate_check_values(report["checks"][0], report["frame_records"], 0, "capture.json")
                    else:
                        self.validate(report)
        report = verdict()
        for frame, direction, tick in zip(report["frame_records"], (350, 10, 350, 10), (0, 900, 2700, 6300)):
            frame.update(wind_direction_degrees=direction, simulation_tick=tick)
        derive_checks(report)
        # Rates are 40, 20, 10: sorted index 1.8 gives 36 degrees/minute.
        self.assertEqual(report["checks"][2]["measured"]["wind_direction_degrees"], dict(p90=36.0, exceedances=0))
        self.validate(report)
        report["checks"][2]["measured"]["wind_direction_degrees"]["exceedances"] = False
        self.assert_frame_mismatch(report, 2)
        for frames in ([], report["frame_records"][:1]):
            self.assertEqual(gate.recompute_churn(frames),
                             dict(measured={field: None for field in gate.CHURN_LIMITS}, status="unmeasured"))

    def test_churn_three_exceedances_with_p90_at_bound_still_passes(self):
        for field, bound in gate.CHURN_LIMITS.items():
            report = verdict()
            base = report["frame_records"][0]
            tick = 0
            frames = []
            for i in range(32):
                if i:
                    tick += 450 if i <= 3 else 900
                frames.append(dict(copy.deepcopy(base), simulation_tick=tick,
                                   **{field: (bound / 2) * (i % 2)}))
            report["frame_records"] = frames
            derive_checks(report)
            check = report["checks"][2]
            self.assertEqual(check["measured"][field], dict(p90=bound, exceedances=3))
            self.assertEqual(gate.recompute_churn(frames)["status"], "pass")
            gate.validate_check_values(check, frames, 0, "capture.json")

    def test_twilight_crossing_weather_interpolates_every_field(self):
        report = verdict()
        for i, frame in enumerate(report["frame_records"]):
            frame.update(sun_elevation_degrees=(10, -10, -19, -20)[i],
                         ground_band_luma=(100, 50, 60, 60)[i],
                         cloud_coverage=.1 if i == 0 else .3,
                         weather_intensity=.2 if i == 0 else .4,
                         storm_intensity=.1 if i == 0 else .3,
                         rain_intensity=.3 if i == 0 else .5)
        expected = gate.recompute_twilight(report["frame_records"])
        passage = expected["passages"][0]
        for field, initial in (("cloud_coverage", .1), ("weather_intensity", .2),
                               ("storm_intensity", .1), ("rain_intensity", .3)):
            self.assertAlmostEqual(passage["weather_plus2"][field], initial + .2 * .4)
            self.assertAlmostEqual(passage["weather_minus5"][field], initial + .2 * .75)
        self.assertEqual(passage["ground_band_ratio"], 62.5 / 80.0)
        self.assertIsNone(expected["ground_band_ratio"])  # Ineligible ground is diagnostic only.
        self.assert_frame_mismatch(report, 0)

    def test_twilight_ground_aggregation_across_passages(self):
        report = self.multi_passage()
        for frame in report["frame_records"]:
            frame["ground_band_luma"] = 100.0
        report["frame_records"][1]["ground_band_luma"] = 50.0
        report["frame_records"][3]["ground_band_luma"] = 60.0
        derive_checks(report)
        self.assertEqual(report["checks"][0]["ground_band_ratio"], .5)
        self.validate(report)
        report["frame_records"][-1]["ground_band_luma"] = None
        derive_checks(report)
        self.assertIsNone(report["checks"][0]["ground_band_ratio"])
        self.validate(report)
        report["frame_records"][-1]["cloud_coverage"] = .6
        result = gate.recompute_twilight(report["frame_records"])
        self.assertEqual(result["ground_band_ratio"], .5)
        self.assertIs(result["ground_band_below_limit"], False)
        self.assertEqual(result["status"], "unmeasured")
        self.assert_frame_mismatch(report, 0)

    def test_engine_constants_have_not_drifted(self):
        source = ROOT / "src/luminumbra_client/rendering/CaptureVerdict.cpp"
        engine = source.read_text(encoding="utf-8")
        header = source.with_suffix(".h").read_text(encoding="utf-8")
        self.assertIn(f"minimum < {gate.TWILIGHT_LIMIT:.2f}", engine)
        self.assertIn(f"minimum < {gate.MOON_NIGHT_LIMIT:.1f}", engine)
        limits = ", ".join(f"{value:.1f}" for value in gate.CHURN_LIMITS.values())
        self.assertIn("constexpr std::array limits{" + limits + "}", engine)
        names = ", ".join(f'"{key}"' for key in gate.CHURN_LIMITS)
        self.assertIn(names, engine)
        self.assertIn(f"kMaxFrames = {gate.MAX_VERDICT_FRAMES};", header)
        for pin in ("low > -5.0 || high < 2.0", "Crossing(frames, first, last, 2.0)",
                    "Crossing(frames, first, last, -5.0)", "sun_elevation_degrees < -18.0",
                    "moon_illumination >= 0.9", "cloud_coverage < 0.6",
                    "kTwilightWeatherSpanMax = 0.20", "/ 1800.0", "* 0.9",
                    "exceedances >= 3", "360.0", "upper <= 0.0"):
            self.assertIn(pin, engine)


    # Hand-computed band oracle. Sun 2, -5, -19, -20 with whole-frame luma
    # 75, 60, 60, 60: the whole-frame twilight ratio is 60/75 = 0.8. Sky band
    # 100 -> 30 gives 0.3 (below the 0.40 layer limit); ground band 90 -> 60
    # gives 2/3. Night frames are indices 2 and 3.


    def defect_frame(self, edge=True, specks=True, **changes):
        """A valid flagged frame: 50 edge-black pixels on the left/top edges, one speck."""
        frame = copy.deepcopy(verdict()["frame_records"][0])
        frame.update(analysis_width=100, analysis_height=50)
        frame["edge_black"] = {"pixels": 50, "fraction": 0.01, "bbox": [0, 0, 9, 4],
                               "ring_luma": 0.2,
                               "touches": {"left": True, "right": False, "top": True,
                                           "bottom": False}}
        frame["bright_specks"] = {"count": 1, "per_megapixel": 200.0, "brightest_luma": 0.9,
                                  "precipitation_particles": 0, "evaluated": True}
        frame["frame_health_flags"].update(likely_edge_black_wedge=True, likely_bright_specks=True)
        if not edge:
            frame["edge_black"] = copy.deepcopy(verdict()["frame_records"][0]["edge_black"])
            frame["frame_health_flags"]["likely_edge_black_wedge"] = False
        if not specks:
            frame["bright_specks"] = copy.deepcopy(verdict()["frame_records"][0]["bright_specks"])
            frame["frame_health_flags"]["likely_bright_specks"] = False
        frame.update(changes)
        return frame

    def test_defect_frames_are_valid_but_their_checks_cannot_pass(self):
        frames = verdict()["frame_records"]
        for flagged in ("edge_black_wedge", "bright_specks"):
            report = verdict()
            report["frame_records"][1] = self.defect_frame(
                edge=flagged == "edge_black_wedge", specks=flagged == "bright_specks",
                simulation_tick=2, sun_elevation_degrees=-5, mean_display_luma=60)
            self.assertEqual(gate.validate_frame_records(
                report["frame_records"], "timelapse", "capture.json"), 0)
            derive_checks(report)
            check = next(c for c in report["checks"] if c["id"] == flagged)
            self.assertEqual((check["measured"], check["status"]), (1, "fail"))
            self.refuse(report, f"{flagged} is not 'pass'")
            # A pass claim over flagged frames is refused by the recomputation.
            check.update(measured=0, status="pass")
            self.refuse(report, f"{flagged}.*does not match the frame records")
        self.assertEqual(len(frames), 4)

    def test_wet_frames_do_not_judge_specks_and_all_wet_is_unmeasured(self):
        report = verdict()
        report["frame_records"][1] = self.defect_frame(
            simulation_tick=2, sun_elevation_degrees=-5, mean_display_luma=60,
            weather_intensity=0.15)
        report["frame_records"][1]["bright_specks"]["evaluated"] = False
        report["frame_records"][1]["frame_health_flags"]["likely_bright_specks"] = False
        report["frame_records"][1]["frame_health_flags"]["likely_edge_black_wedge"] = False
        report["frame_records"][1]["edge_black"] = verdict()["frame_records"][0]["edge_black"]
        report["frame_records"][1].update(analysis_width=1920, analysis_height=800)
        report["frame_records"][1]["bright_specks"]["per_megapixel"] = 1e6 / 1536000
        derive_checks(report)
        self.assertEqual(next(c for c in report["checks"] if c["id"] == "bright_specks")["measured"], 0)
        self.validate(report)
        for frame in report["frame_records"]:
            frame["weather_intensity"] = 0.15
        derive_checks(report)
        specks = next(c for c in report["checks"] if c["id"] == "bright_specks")
        self.assertEqual((specks["measured"], specks["status"]), (None, "unmeasured"))
        self.refuse(report, "bright_specks is not 'pass'")

    def test_defect_checks_are_required_in_both_modes_with_exact_values(self):
        for mode in ("timelapse", "survey"):
            for name in gate.DEFECT_CHECK_IDS:
                report = verdict()
                report["mode"] = mode
                if mode == "survey":
                    report["checks"] = report["checks"][3:6]
                report["checks"] = [c for c in report["checks"] if c["id"] != name]
                with self.subTest(mode=mode, missing=name):
                    self.refuse(report, f"missing required checks: {name}")
        for name in gate.DEFECT_CHECK_IDS:
            for field, value, message in (
                    ("measured", 1, "do not match"), ("measured", None, "do not match"),
                    ("measured", 0.0, "do not match"), ("measured", False, "do not match"),
                    ("limit", 1, "do not match"), ("limit", 0.0, "do not match"),
                    ("limit", None, "do not match"),
                    ("detail", "first flagged frame index 0", "detail must be"),
                    ("status", "fail", "is not 'pass'"), ("status", "unmeasured", "is not 'pass'"),
                    ("extra", 0, "exactly the engine check fields")):
                report = verdict()
                check = next(c for c in report["checks"] if c["id"] == name)
                check[field] = value
                with self.subTest(check=name, field=field, value=value):
                    self.refuse(report, message)
            report = verdict()
            del next(c for c in report["checks"] if c["id"] == name)["detail"]
            self.refuse(report, "exactly the engine check fields")

    def test_defect_fields_have_exact_keys_and_mirror_the_engine_bounds(self):
        good = self.defect_frame()
        for field in ("analysis_width", "analysis_height", "edge_black", "bright_specks"):
            report = verdict()
            del report["frame_records"][0][field]
            with self.subTest(deleted=field):
                self.refuse(report, "frame_records")
        for flag in ("likely_edge_black_wedge", "likely_bright_specks"):
            report = verdict()
            del report["frame_records"][0]["frame_health_flags"][flag]
            with self.subTest(deleted=flag):
                self.refuse(report, "frame_health_flags")
        edge, specks = good["edge_black"], good["bright_specks"]
        cases = {
            "analysis_width": (-1, 1.5, True, "1", None, 1 << 31, 0),
            "analysis_height": (-1, 1.5, True, "1", None, 1 << 31, 0),
            "edge_black": (None, "x", [], {}, dict(edge, extra=1), dict(edge, pixels=1.0),
                           dict(edge, pixels=-1), dict(edge, pixels=5001), dict(edge, pixels=True),
                           dict(edge, fraction=0.011), dict(edge, fraction=0.0),
                           dict(edge, fraction=0.03, pixels=150), dict(edge, ring_luma=0.05),
                           dict(edge, ring_luma=1.5), dict(edge, bbox=[0, 0, 9]),
                           dict(edge, bbox=[0, 0, 9, 4.0]), dict(edge, bbox=[0, 0, 100, 4]),
                           dict(edge, bbox=[0, 0, 9, 50]), dict(edge, bbox=[-1, 0, 9, 4]),
                           dict(edge, bbox=[0, 0, 3, 3]),
                           dict(edge, touches=dict(edge["touches"], right=True)),
                           dict(edge, touches={"left": True}),
                           dict(edge, touches=dict(edge["touches"], left=1)),
                           dict(edge, touches={k: False for k in edge["touches"]}),
                           dict(edge, pixels=0)),
            "bright_specks": (None, "x", [], {}, dict(specks, extra=1), dict(specks, count=1.0),
                              dict(specks, count=5001), dict(specks, count=-1),
                              dict(specks, per_megapixel=199.0), dict(specks, per_megapixel=-1.0),
                              dict(specks, per_megapixel=2e6), dict(specks, brightest_luma=0.5),
                              dict(specks, brightest_luma=1.5), dict(specks, evaluated=1),
                              dict(specks, evaluated=False),
                              dict(specks, count=0, per_megapixel=0.0)),
        }
        for field, values in cases.items():
            for value in values:
                report = verdict()
                report["frame_records"][0] = self.defect_frame()
                report["frame_records"][0][field] = value
                with self.subTest(field=field, value=value):
                    self.refuse(report, "frame_records")
        for flag, value in (("likely_edge_black_wedge", False), ("likely_bright_specks", False)):
            report = verdict()
            report["frame_records"][0] = self.defect_frame()
            report["frame_records"][0]["frame_health_flags"][flag] = value
            with self.subTest(flag=flag):
                self.refuse(report, "defect flags do not match")
        # An unflagged frame must carry no edge pixels and no flags.
        for flag in ("likely_edge_black_wedge", "likely_bright_specks"):
            report = verdict()
            report["frame_records"][0]["frame_health_flags"][flag] = True
            with self.subTest(unflagged=flag):
                self.refuse(report, "frame_records")
        # A zero-sized analysis image is allowed only when both sides are zero and nothing is counted.
        empty = verdict()["frame_records"][0]
        empty.update(analysis_width=0, analysis_height=0)
        empty["bright_specks"]["evaluated"] = False
        self.assertEqual(gate.validate_frame_records([empty], "timelapse", "capture.json"), 0)
        empty["analysis_height"] = 5
        with self.assertRaisesRegex(gate.GateError, "exceed the analysis image"):
            gate.validate_frame_records([empty], "timelapse", "capture.json")
        empty["analysis_height"] = 0
        empty["bright_specks"] = dict(empty["bright_specks"], count=1, brightest_luma=0.9)
        with self.assertRaisesRegex(gate.GateError, "exceed the analysis image"):
            gate.validate_frame_records([empty], "timelapse", "capture.json")

    def test_new_band_fields_must_match_engine_source_constants(self):
        engine = (ROOT / "src/luminumbra_client/rendering/CaptureVerdict.cpp").read_text(encoding="utf-8")
        sky = (ROOT / "src/luminumbra_client/rendering/SkyBandMetrics.h").read_text(encoding="utf-8")
        water = (ROOT / "src/luminumbra_client/rendering/WaterMeshAudit.h").read_text(encoding="utf-8")
        health = (ROOT / "src/luminumbra_client/rendering/FrameHealth.h").read_text(encoding="utf-8")
        for name, value in (("edge_black_min_fraction", gate.EDGE_BLACK_MIN_FRACTION),
                            ("edge_black_max_fraction", gate.EDGE_BLACK_MAX_FRACTION),
                            ("edge_black_min_ring_luma", gate.EDGE_BLACK_MIN_RING_LUMA),
                            ("speck_min_luma", gate.SPECK_MIN_LUMA),
                            ("speck_flag_per_megapixel", gate.SPECK_FLAG_PER_MEGAPIXEL)):
            match = re.search(rf"\b{name}\s*=\s*([0-9.e+-]+);", health)
            self.assertIsNotNone(match, name)
            self.assertEqual(float(match.group(1)), value, name)
        for text, pin in (
                (sky, f"kHorizonGlowMaxExcessLuma = {gate.HORIZON_GLOW_LIMIT};"),
                (sky, f"kHorizonGlowAchromaticMaxChroma = {gate.HORIZON_GLOW_ACHROMATIC_MAX_CHROMA};"),
                (sky, f"kHorizonRowStepMaxExcess = {gate.HORIZON_ROW_STEP_LIMIT};"),
                (sky, f"kHorizonBrightBandMaxExcess = {gate.HORIZON_BRIGHT_BAND_LIMIT};"),
                (sky, f"kSkyBandNightSunElevationDegrees = {gate.NIGHT_SUN_ELEVATION:.1f};"),
                (water, f"kWaterMaxTiltedAboveHorizonTriangles = {gate.WATER_TRIANGLE_LIMIT};"),
                (water, f"kWaterMaxNearVerticalTriangles = {gate.WATER_TRIANGLE_LIMIT};"),
                (engine, f"kTwilightLayerRatioMin = {gate.TWILIGHT_LAYER_LIMIT:.2f};")):
            self.assertIn(pin, text)

    # Deterministic drift detector: the key names the C++ writer emits are
    # extracted from CaptureVerdict.cpp and must equal the validator's sets.
    @staticmethod
    def brace_keys(text: str, opening: int) -> set[str]:
        """Names of the `{"name", value}` entries directly inside the brace list at `opening`."""
        assert text[opening] == "{"
        keys, depth, index, in_string = set(), 0, opening, False
        while index < len(text):
            char = text[index]
            if in_string:
                in_string = not (char == '"' and text[index - 1] != "\\")
            elif char == '"':
                in_string = True
            elif char == "{":
                depth += 1
                if depth == 2:
                    match = re.compile(r'\s*"(\w+)"\s*,').match(text, index + 1)
                    if match:
                        keys.add(match.group(1))
            elif char == "}":
                depth -= 1
                if depth == 0:
                    return keys
            index += 1
        raise AssertionError("unbalanced braces")

    @staticmethod
    def function_text(engine: str, signature: str, terminator: str) -> str:
        start = engine.index(signature)
        return engine[start:engine.index(terminator, start)]

    def engine_emitted_keys(self) -> dict:
        engine = (ROOT / "src/luminumbra_client/rendering/CaptureVerdict.cpp").read_text(encoding="utf-8")
        assignments = lambda text: set(re.findall(r'\bcheck\["(\w+)"\]\s*=', text))
        evaluate = self.function_text(engine, "CaptureVerdictResult CaptureVerdict::evaluate() const",
                                      "Json checks = Json::array();")
        push = evaluate.index("records.push_back(") + len("records.push_back(")
        frame = self.brace_keys(evaluate, push)
        frame |= set(re.findall(r'\brecord\["(\w+)"\]\s*=', evaluate))
        frame |= set(re.findall(r'\brecords\.back\(\)\["(\w+)"\]\s*=', evaluate))
        flags = evaluate.index('{"frame_health_flags",', push)
        nested = lambda marker: self.brace_keys(evaluate, evaluate.index("{", evaluate.index(marker)))
        twilight = self.function_text(engine, "Json Twilight(", "Json MoonNight(")
        passage = twilight[twilight.index("passages.push_back(") + len("passages.push_back("):]
        weather = self.function_text(engine, "Json CrossingWeather(", "std::string WeatherIneligibleReason")
        bands = self.function_text(engine, "void AppendBandChecks(", "Json Churn(")
        optional = {}
        starts = [(m.group(1), m.start()) for m in re.finditer(r'(?:Check|water_check)\(\s*"(\w+)"', bands)]
        for (name, begin), (_, end) in zip(starts, starts[1:] + [("", len(bands))]):
            optional[name] = assignments(bands[begin:end])
        return {
            "frame": frame,
            "flags": self.brace_keys(evaluate, evaluate.index("{", flags + 1)),
            "glow": nested('record["horizon_glow"] = {'),
            "water": nested('record["water_mesh_horizon"] = {'),
            "edge": nested('"edge_black",'),
            "touches": nested('"touches",'),
            "specks": nested('"bright_specks",'),
            "twilight": assignments(twilight),
            "passage": self.brace_keys(passage, passage.index("{")),
            "weather": set(re.findall(r'\{"(\w+)",\s*Interpolate', weather)),
            "moon": assignments(self.function_text(engine, "Json MoonNight(", "void AppendBandChecks(")),
            "optional": optional,
            "ids": set(re.findall(r'(?:Check|water_check)\(\s*"(\w+)"', engine)).union(
                *re.findall(r'Check\(\s*\w+\s*\?\s*"(\w+)"\s*:\s*"(\w+)"', engine)),
        }

    def test_validator_key_sets_equal_the_keys_the_engine_writer_emits(self):
        emitted = self.engine_emitted_keys()
        unset = frozenset()
        self.assertEqual(emitted["frame"], set(gate.FRAME_KEYS))
        self.assertEqual(emitted["flags"], set(gate.FRAME_HEALTH_FLAGS))
        self.assertEqual(emitted["glow"], set(getattr(gate, "HORIZON_GLOW_KEYS", unset)))
        self.assertEqual(emitted["water"], set(getattr(gate, "WATER_MESH_KEYS", unset)))
        self.assertEqual(emitted["edge"], set(getattr(gate, "EDGE_BLACK_KEYS", unset)))
        self.assertEqual(emitted["touches"], set(getattr(gate, "EDGE_TOUCH_KEYS", unset)))
        self.assertEqual(emitted["specks"], set(getattr(gate, "BRIGHT_SPECK_KEYS", unset)))
        self.assertEqual(emitted["twilight"], set(gate.TWILIGHT_EXTRA_KEYS))
        self.assertEqual(emitted["passage"], set(getattr(gate, "TWILIGHT_PASSAGE_KEYS", unset)))
        self.assertEqual(emitted["weather"], set(getattr(gate, "TWILIGHT_WEATHER_KEYS", unset)))
        self.assertEqual(emitted["moon"], set(getattr(gate, "MOON_NIGHT_EXTRA_KEYS", unset)))
        self.assertEqual(emitted["optional"],
                         {name: set(keys) for name, keys in
                          getattr(gate, "OPTIONAL_CHECK_EXTRA_KEYS", {}).items()})
        self.assertEqual(emitted["ids"] - {"run_complete"},
                         set(gate.VERDICT_REQUIRED_CHECK_IDS["timelapse"])
                         | set(getattr(gate, "OPTIONAL_CHECK_EXTRA_KEYS", {})))
        # Survey mode runs a subset of the checks the writer can emit.
        self.assertLessEqual(set(gate.VERDICT_REQUIRED_CHECK_IDS["survey"]), emitted["ids"])
        # The fixture builder emits what the validator accepts, key for key.
        report = self.band_report()
        frame = report["frame_records"][0]
        self.assertEqual(set(frame), set(gate.FRAME_KEYS))
        self.assertEqual(set(frame["frame_health_flags"]), set(gate.FRAME_HEALTH_FLAGS))
        self.assertEqual(set(frame["edge_black"]), emitted["edge"])
        self.assertEqual(set(frame["edge_black"]["touches"]), emitted["touches"])
        self.assertEqual(set(frame["bright_specks"]), emitted["specks"])
        self.assertEqual(set(self.by_id(report, "twilight_cliff")["passages"][0]),
                         set(getattr(gate, "TWILIGHT_PASSAGE_KEYS", unset)))
        self.assertEqual(set(self.by_id(report, "twilight_cliff")["passages"][0]["weather_plus2"]),
                         set(getattr(gate, "TWILIGHT_WEATHER_KEYS", unset)))

    def test_key_extractor_detects_added_and_removed_engine_keys(self):
        sample = '{{"a", 1}, {"b", {{"c", 2}}}, {"d", f(x)}}'
        self.assertEqual(self.brace_keys(sample, 0), {"a", "b", "d"})
        self.assertEqual(self.brace_keys(sample, sample.index('{{"c"') ), {"c"})
        self.assertEqual(self.brace_keys('{{"a", "}"}, {"b", 1}}', 0), {"a", "b"})


    # Hand-computed band oracle. Sun 2, -5, -19, -20 with whole-frame luma
    # 75, 60, 60, 60: the whole-frame twilight ratio is 60/75 = 0.8. Sky band
    # 100 -> 30 gives 0.3 (below the 0.40 layer limit); ground band 90 -> 60
    # gives 2/3. Night frames are indices 2 and 3.
    @staticmethod
    def band_report() -> dict:
        report = verdict()
        frames = report["frame_records"]
        for frame in frames:
            frame["horizon_glow"] = None
        for frame, sky, ground in zip(frames, (100.0, 30.0, 20.0, 10.0), (90.0, 60.0, 50.0, 40.0)):
            frame.update(sky_band_luma=sky, ground_band_luma=ground)
        glow = lambda luma, chroma, judged=True: {
            "judged": judged, "excess_rgb": [1.0, 2.0, 3.0], "excess_luma": luma,
            "chroma_ratio": chroma, "peak_column_fraction": 0.25}
        frames[0]["horizon_glow"] = glow(9.0, 0.1)   # daytime: never judged
        frames[2]["horizon_glow"] = glow(1.5, 0.2)
        frames[3]["horizon_glow"] = glow(1.9, 0.5)
        for index, (step, bright) in enumerate(((None, None), (9.0, 50.0), (0.3, 1.0), (0.6, 2.5))):
            frames[index].update(horizon_row_step_excess=step, horizon_bright_band_excess=bright)
        mesh = lambda above, tilted, vertical: {
            "above_horizon_triangles": above, "tilted_above_horizon_triangles": tilted,
            "near_vertical_triangles": vertical, "triangles": 10, "unaudited_chunks": 0}
        frames[0]["water_mesh_horizon"] = mesh(3, 0, 0)
        frames[1]["water_mesh_horizon"] = mesh(5, 0, 0)
        frames[2]["water_mesh_horizon"] = mesh(0, 0, 0)
        frames[3]["water_mesh_horizon"] = mesh(0, 0, 0)
        derive_checks(report)
        return report

    def by_id(self, report, name):
        return next(check for check in report["checks"] if check["id"] == name)

    def test_band_fixture_matches_hand_computed_oracle(self):
        report = self.band_report()
        self.assertEqual([c["id"] for c in report["checks"]], [
            "twilight_cliff", "clear_moon_night_underexposed", "weather_churn", "predawn_glow",
            "night_horizon_row_step", "night_horizon_bright_band", "water_above_horizon",
            "water_near_vertical", "frame_health", "edge_black_wedge", "bright_specks"])
        twilight = self.by_id(report, "twilight_cliff")
        self.assertAlmostEqual(twilight["measured"], 0.8)
        self.assertAlmostEqual(twilight["ground_band_ratio"], 2.0 / 3.0)
        self.assertIs(twilight["ground_band_below_limit"], False)
        self.assertAlmostEqual(twilight["sky_band_ratio"], 0.3)
        self.assertIs(twilight["sky_band_below_limit"], True)
        self.assertEqual(twilight["failed_layers"], ["sky_band"])
        self.assertAlmostEqual(twilight["passages"][0]["sky_band_ratio"], 0.3)
        moon = self.by_id(report, "clear_moon_night_underexposed")
        self.assertEqual((moon["sky_band_min_luma"], moon["ground_band_min_luma"]), (10.0, 40.0))
        glow = self.by_id(report, "predawn_glow")
        self.assertEqual((glow["measured"], glow["achromatic_frames"], glow["max_chroma_ratio"],
                          glow["first_flagged_frame"], glow["limit"], glow["status"]),
                         (1.9, 0, 0.5, None, 2.0, "pass"))
        step = self.by_id(report, "night_horizon_row_step")
        self.assertEqual((step["measured"], step["bright_band_max_excess"], step["limit"]),
                         (0.6, 2.5, 0.75))
        above = self.by_id(report, "water_above_horizon")
        self.assertEqual((above["measured"], above["max_above_horizon_triangles"], above["limit"]),
                         (0, 5, 0))
        self.assertEqual(self.by_id(report, "water_near_vertical")["measured"], 0)
        self.validate(report)

    def test_validator_recompute_agrees_with_band_fixture_and_layer_order(self):
        report = self.band_report()
        records = report["frame_records"]
        twilight = gate.recompute_twilight(records)
        for key in gate.TWILIGHT_EXTRA_KEYS - {"weather_pin", "passages"}:
            self.assertEqual(twilight[key], self.by_id(report, "twilight_cliff")[key], key)
        # Every layer failing is reported in the engine's order.
        for frame, luma in zip(records, (100.0, 20.0, 20.0, 20.0)):
            frame.update(mean_display_luma=luma, sky_band_luma=luma * 0.3, ground_band_luma=luma * 0.3)
        self.assertEqual(gate.recompute_twilight(records)["failed_layers"],
                         ["whole_frame", "ground_band", "sky_band"])
        records[0]["ground_band_luma"] = None
        self.assertEqual(gate.recompute_twilight(records)["failed_layers"],
                         ["whole_frame", "sky_band"])
        self.assertIsNone(gate.recompute_twilight([])["failed_layers"])
        self.assertEqual(sorted(gate.recompute_band_checks(self.band_report()["frame_records"])),
                         ["night_horizon_bright_band", "night_horizon_row_step", "predawn_glow",
                          "water_above_horizon", "water_near_vertical"])
        self.assertEqual(set(gate.recompute_band_checks(verdict()["frame_records"])), {"predawn_glow"})

    def test_band_checks_follow_the_frame_inputs_exactly(self):
        report = self.band_report()
        for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band",
                     "water_above_horizon", "water_near_vertical"):
            tampered = copy.deepcopy(report)
            tampered["checks"] = [c for c in tampered["checks"] if c["id"] != name]
            with self.subTest(missing=name):
                self.refuse(tampered, "band checks do not match the frame records")
        # Each conditional family is independently optional, and cannot be claimed without input.
        for field, names in (("horizon_glow", {"predawn_glow"}),
                             ("horizon_row_step_excess", {"night_horizon_row_step",
                                                          "night_horizon_bright_band"}),
                             ("water_mesh_horizon", {"water_above_horizon", "water_near_vertical"})):
            plain = self.band_report()
            copied = (field, "horizon_bright_band_excess") if field == "horizon_row_step_excess" else (field,)
            for frame in plain["frame_records"]:
                for key in copied:
                    frame[key] = None
            derive_checks(plain)
            initial_ids = {check["id"] for check in plain["checks"]}
            for name in names:
                forged = copy.deepcopy(plain)
                forged["checks"].insert(3, dict(self.by_id(report, name)))
                self.refuse(forged, "no input in the frame records|band checks")
            for frame, source in zip(plain["frame_records"], report["frame_records"]):
                for key in copied:
                    frame[key] = copy.deepcopy(source[key])
            derive_checks(plain)
            self.assertEqual({check["id"] for check in plain["checks"]} - initial_ids, names)
            self.validate(plain)
        survey = dict(report, mode="survey", checks=report["checks"][-3:])
        self.validate(dict(survey, frame_records=[
            dict(f, horizon_glow=None, horizon_row_step_excess=None,
                 horizon_bright_band_excess=None, water_mesh_horizon=None,
                 horizon_band_unjudged=f["sun_elevation_degrees"] < -18.0)
            for f in report["frame_records"]]))
        survey["checks"] = report["checks"][3:]
        self.refuse(survey, "unknown check id")
        duplicated = copy.deepcopy(report)
        duplicated["checks"].insert(4, copy.deepcopy(duplicated["checks"][3]))
        self.refuse(duplicated, "duplicate check id")

    def test_band_check_key_sets_values_and_statuses_are_tamper_proof(self):
        for name in ("twilight_cliff", "clear_moon_night_underexposed", "predawn_glow",
                     "night_horizon_row_step", "night_horizon_bright_band", "water_above_horizon",
                     "water_near_vertical"):
            base = self.by_id(self.band_report(), name)
            for key in sorted(set(base) - {"id", "detail"}):
                report = self.band_report()
                check = self.by_id(report, name)
                with self.subTest(check=name, deleted=key):
                    del check[key]
                    self.refuse(report, name + ".*exactly the engine check fields")
                original = base[key]
                for replacement in (None, True, "x", -1, 99.5, 7, [], {}, {"extra": 1}):
                    if replacement == original and type(replacement) is type(original):
                        continue
                    report = self.band_report()
                    self.by_id(report, name)[key] = replacement
                    with self.subTest(check=name, key=key, replacement=replacement):
                        self.refuse(report, name)
            report = self.band_report()
            self.by_id(report, name)["unexpected"] = 0
            with self.subTest(check=name, extra=True):
                self.refuse(report, name + ".*exactly the engine check fields")

    def test_twilight_layer_and_passage_tampering_is_refused(self):
        for key in ("sky_band_ratio", "sky_band_below_limit", "failed_layers"):
            for replacement in (None, True, False, 0.0, 0.31, ["sky_band", "sky_band"], ["ground_band"],
                                ["whole_frame", "sky_band"], "sky_band"):
                report = self.band_report()
                check = self.by_id(report, "twilight_cliff")
                if replacement == check[key] and type(replacement) is type(check[key]):
                    continue
                check[key] = replacement
                with self.subTest(key=key, replacement=replacement):
                    self.refuse(report, "twilight_cliff")
        for key in ("sky_band_ratio", "ground_band_ratio"):
            for replacement in (None, 0.0, 0.31, True):
                report = self.band_report()
                passage = self.by_id(report, "twilight_cliff")["passages"][0]
                if replacement == passage[key] and type(replacement) is type(passage[key]):
                    continue
                passage[key] = replacement
                with self.subTest(passage_key=key, replacement=replacement):
                    self.refuse(report, "twilight_cliff")
        report = self.band_report()
        del self.by_id(report, "twilight_cliff")["passages"][0]["sky_band_ratio"]
        self.refuse(report, "twilight_cliff")
        report = self.band_report()
        self.by_id(report, "twilight_cliff")["passages"][0]["extra"] = 0
        self.refuse(report, "twilight_cliff")
        # Reordered layers are not the engine's order.
        report = self.band_report()
        for frame, luma in zip(report["frame_records"], (100.0, 20.0, 20.0, 20.0)):
            frame.update(sky_band_luma=luma * .3, ground_band_luma=luma * .3)
        derive_checks(report)
        self.assertEqual(self.by_id(report, "twilight_cliff")["failed_layers"],
                         ["ground_band", "sky_band"])
        self.validate(report)
        self.by_id(report, "twilight_cliff")["failed_layers"].reverse()
        self.refuse(report, "twilight_cliff")

    def test_band_checks_that_fail_or_cannot_be_measured_block_the_release(self):
        cases = {
            "predawn_glow": lambda f: f[3]["horizon_glow"].update(excess_luma=2.5),
            "night_horizon_row_step": lambda f: f[3].update(horizon_row_step_excess=0.8),
            "water_above_horizon": lambda f: f[1]["water_mesh_horizon"].update(
                above_horizon_triangles=5, tilted_above_horizon_triangles=2),
            "water_near_vertical": lambda f: f[1]["water_mesh_horizon"].update(near_vertical_triangles=1),
        }
        for name, mutate in cases.items():
            report = self.band_report()
            mutate(report["frame_records"])
            derive_checks(report)
            self.assertEqual(self.by_id(report, name)["status"], "fail", name)
            with self.subTest(check=name, derived="fail"):
                self.refuse(report, name + ".*is not 'pass'")
            # Claiming pass against failing frames is refused with measured values untouched.
            claimed = copy.deepcopy(report)
            self.by_id(claimed, name)["status"] = "pass"
            with self.subTest(check=name, claimed="pass"):
                self.refuse(claimed, name + ".*status does not match the frame records")
        unmeasured = self.band_report()
        for frame in unmeasured["frame_records"]:
            frame["horizon_glow"] = dict(frame["horizon_glow"], judged=False) if frame["horizon_glow"] else None
        derive_checks(unmeasured)
        self.assertEqual(self.by_id(unmeasured, "predawn_glow")["status"], "unmeasured")
        self.refuse(unmeasured, "predawn_glow.*is not 'pass'")

    def test_band_checks_with_missing_applicable_samples_are_unmeasured(self):
        # Night frames are 2 and 3; the daytime frames 0 and 1 never owed a glow or step sample.
        self.validate(self.band_report())
        unjudged = lambda f: f[3].update(horizon_glow=dict(f[3]["horizon_glow"], judged=False))
        cases = {
            "glow absent": (("predawn_glow",), lambda f: f[3].update(horizon_glow=None)),
            "glow unjudged": (("predawn_glow",), unjudged),
            "step absent": (("night_horizon_row_step",), lambda f: f[3].update(
                horizon_row_step_excess=None, horizon_bright_band_excess=None)),
            "water absent": (("water_above_horizon", "water_near_vertical"),
                             lambda f: f[3].update(water_mesh_horizon=None)),
        }
        for label, (names, mutate) in cases.items():
            report = self.band_report()
            mutate(report["frame_records"])
            derive_checks(report)
            recomputed = gate.recompute_band_checks(report["frame_records"])
            for name in names:
                with self.subTest(case=label, check=name):
                    # Measured samples exist, yet the mixed capture is not fully audited.
                    self.assertEqual(self.by_id(report, name)["status"], "unmeasured")
                    self.assertEqual(recomputed[name]["status"], "unmeasured")
                    self.assertIsNone(recomputed[name]["measured"])
                    first = copy.deepcopy(report)  # Validation reports the first non-pass check.
                    first["checks"].sort(key=lambda check: check["id"] != name)
                    self.refuse(first, name + ".*is not 'pass'")
                    claimed = copy.deepcopy(first)
                    self.by_id(claimed, name)["status"] = "pass"
                    self.refuse(claimed, name + ".*status does not match the frame records")
        # A measured excess still fails when other samples are missing.
        report = self.band_report()
        frames = report["frame_records"]
        frames[2]["horizon_glow"].update(excess_luma=2.5)
        frames[3]["horizon_glow"] = None
        frames[2].update(horizon_row_step_excess=0.8)
        frames[3].update(horizon_row_step_excess=None, horizon_bright_band_excess=None)
        frames[1]["water_mesh_horizon"].update(tilted_above_horizon_triangles=2, above_horizon_triangles=5)
        frames[3]["water_mesh_horizon"] = None
        recomputed = gate.recompute_band_checks(frames)
        for name in ("predawn_glow", "night_horizon_row_step", "water_above_horizon"):
            self.assertEqual(recomputed[name]["status"], "fail", name)
        self.assertEqual(recomputed["water_near_vertical"]["status"], "unmeasured")

    def test_band_glow_flags_count_achromatic_and_first_frame(self):
        report = self.band_report()
        frames = report["frame_records"]
        frames[2]["horizon_glow"].update(excess_luma=2.5, chroma_ratio=0.35)
        frames[3]["horizon_glow"].update(excess_luma=3.0, chroma_ratio=0.36)
        result = gate.recompute_band_checks(frames)["predawn_glow"]
        self.assertEqual((result["measured"], result["achromatic_frames"],
                          result["max_chroma_ratio"], result["first_flagged_frame"],
                          result["status"]), (3.0, 1, 0.36, 2, "fail"))
        # excess exactly at the limit is not a glow and stays a pass.
        frames[2]["horizon_glow"].update(excess_luma=2.0)
        frames[3]["horizon_glow"].update(excess_luma=2.0)
        result = gate.recompute_band_checks(frames)["predawn_glow"]
        self.assertEqual((result["status"], result["achromatic_frames"], result["first_flagged_frame"]),
                         ("pass", 0, None))

    def test_bright_band_check_fails_over_the_limit_and_passes_at_it(self):
        for bright, status in ((10.0, "pass"), (10.5, "fail")):
            report = self.band_report()
            report["frame_records"][2]["horizon_bright_band_excess"] = bright
            result = gate.recompute_band_checks(report["frame_records"])["night_horizon_bright_band"]
            self.assertEqual((result["measured"], result["limit"], result["status"]),
                             (bright, 10.0, status))
            derive_checks(report)
            if status == "fail":
                self.refuse(report, "night_horizon_bright_band.*is not 'pass'")

    def test_band_unmeasured_boundaries_and_water_audit(self):
        self.assertEqual(gate.recompute_band_checks([]), {})
        report = self.band_report()
        for frame in report["frame_records"]:
            frame.update(sun_elevation_degrees=-18.0)
        result = gate.recompute_band_checks(report["frame_records"])
        for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"):
            self.assertEqual(result[name]["status"], "unmeasured")
            self.assertIsNone(result[name]["measured"])
        report = self.band_report()
        for frame in report["frame_records"]:
            frame["horizon_bright_band_excess"] = None
            if frame["horizon_row_step_excess"] is not None:
                frame["horizon_row_step_excess"] = .75
        derive_checks(report)
        self.assertIsNone(self.by_id(report, "night_horizon_row_step")["bright_band_max_excess"])
        # A judged row step without its bright band cannot pass the bright band check.
        bright = self.by_id(report, "night_horizon_bright_band")
        self.assertEqual((bright["status"], bright["measured"]), ("unmeasured", None))
        self.refuse(report, "night_horizon_bright_band.*is not 'pass'")
        report["frame_records"][2]["horizon_row_step_excess"] = None
        report["frame_records"][3]["horizon_row_step_excess"] = None
        self.by_id(report, "night_horizon_row_step")["status"] = "pass"
        self.refuse(report, "night_horizon_row_step.*status does not match")
        for tilted, vertical in ((0, 0), (1, 0), (0, 1), (1, 1)):
            report = self.band_report()
            report["frame_records"][0]["water_mesh_horizon"].update(
                unaudited_chunks=1, tilted_above_horizon_triangles=tilted,
                near_vertical_triangles=vertical)
            # Unaudited counts are valid producer inputs, including in survey mode.
            self.assertEqual(gate.validate_frame_records(report["frame_records"], "timelapse", "audit"), 0)
            derive_checks(report)
            result = gate.recompute_band_checks(report["frame_records"])
            for name, count in (("water_above_horizon", tilted), ("water_near_vertical", vertical)):
                self.assertEqual(result[name]["status"], "fail" if count else "unmeasured")
                self.assertEqual(result[name]["measured"], count if count else None)
                for key, value in result[name].items():
                    self.assertEqual(self.by_id(report, name)[key], value)
                forged = copy.deepcopy(report)
                for check in forged["checks"]:
                    if check["id"].startswith("water_"):
                        check["status"] = "pass"
                self.by_id(forged, name).update(result[name], status="pass")
                self.refuse(forged, "water_.*status does not match")
            report["mode"] = "survey"
            report["checks"] = report["checks"][-3:]
            self.validate(report)

    @staticmethod
    def parity_records(scenario: dict) -> list:
        """Frame records for one shared fixture case, on the full engine record template."""
        template = verdict()["frame_records"][0]
        template["horizon_glow"] = None
        return [dict(copy.deepcopy(template), simulation_tick=tick, **copy.deepcopy(frame))
                for tick, frame in enumerate(scenario["frames"], 1)]

    def test_band_checks_match_the_shared_engine_parity_fixture(self):
        # The C++ producer test and time-lapse consumer test read the same fixture.
        fixture = json.loads((ROOT / "test/rendering/fixtures/horizon_band_parity.json")
                             .read_text(encoding="utf-8"))
        self.assertEqual(fixture["limits"], {
            "predawn_glow": gate.HORIZON_GLOW_LIMIT,
            "night_horizon_row_step": gate.HORIZON_ROW_STEP_LIMIT,
            "night_horizon_bright_band": gate.HORIZON_BRIGHT_BAND_LIMIT})
        names = {scenario["name"] for scenario in fixture["cases"]}
        self.assertGreaterEqual(len(names), 16)
        self.assertTrue({"supported_clean_night", "unsupported_night", "unsupported_daylight",
                         "bright_without_row_step_beside_clean_night", "lone_bright_without_row_step",
                         "unjudged_night", "mixed_clean_night_then_unjudged_night",
                         "mixed_clean_night_then_unjudged_daylight",
                         "mixed_unjudged_night_with_measured_excess"} <= names)
        self.assertTrue(any(name.startswith("mixed_") for name in names))
        for scenario in fixture["cases"]:
            with self.subTest(case=scenario["name"]):
                records = self.parity_records(scenario)
                if scenario["name"] in ("supported_without_band_input",
                                        "mixed_unsampled_supported_night_beside_unsupported_daylight"):
                    # Aggregation fixtures can describe inconsistent producer records;
                    # they still pin recomputation, but cannot qualify a release.
                    with self.assertRaisesRegex(gate.GateError, "night frame.*horizon_band_unjudged"):
                        gate.validate_frame_records(records, "timelapse", "capture.json")
                else:
                    gate.validate_frame_records(records, "timelapse", "capture.json")
                reference = verdict()
                reference["frame_records"] = records
                derive_checks(reference)
                reference_bands = {c["id"]: c for c in reference["checks"]
                                   if c["id"] in fixture["limits"]}
                bands = {key: value for key, value in gate.recompute_band_checks(records).items()
                         if key in fixture["limits"]}
                self.assertEqual(set(bands), set(scenario["expected_checks"]))
                for check_id, expected in scenario["expected_checks"].items():
                    self.assertEqual(bands[check_id]["status"], expected["status"], check_id)
                    if expected["measured"] is None:
                        self.assertIsNone(bands[check_id]["measured"], check_id)
                    else:
                        self.assertAlmostEqual(bands[check_id]["measured"], expected["measured"])
                    self.assertEqual(bands[check_id]["limit"], fixture["limits"][check_id])
                    for field in ("status", "measured", "limit"):
                        self.assertEqual(reference_bands[check_id][field], bands[check_id][field])

    def test_unsupported_dimensions_owe_the_band_checks_and_block_the_release(self):
        for flag in ("horizon_band_unsupported", "horizon_band_unjudged"):
            report = self.band_report()
            for frame in report["frame_records"]:
                frame.update(horizon_glow=None, horizon_row_step_excess=None,
                             horizon_bright_band_excess=None)
                frame[flag] = frame["sun_elevation_degrees"] < -18.0
            derive_checks(report)
            for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"):
                check = self.by_id(report, name)
                self.assertEqual((check["status"], check["measured"]), ("unmeasured", None), name)
            self.refuse(report, "predawn_glow.*is not 'pass'")
            # Omitting the owed checks is refused as stale, not silently accepted.
            omitted = copy.deepcopy(report)
            omitted["checks"] = [c for c in omitted["checks"] if c["id"] not in (
                "predawn_glow", "night_horizon_row_step", "night_horizon_bright_band")]
            self.refuse(omitted, "band checks do not match the frame records")
            # Claiming a pass for owed checks is refused against the recomputed status.
            claimed = copy.deepcopy(report)
            for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"):
                self.by_id(claimed, name)["status"] = "pass"
            self.refuse(claimed, "predawn_glow status does not match the frame records")
            # Removing both night coverage flags must refuse the inconsistent frames.
            for frame in report["frame_records"]:
                frame[flag] = False
            derive_checks(report)
            self.assertFalse({"predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"}
                             & {c["id"] for c in report["checks"]})
            self.refuse(report, "night frame.*horizon_band_unjudged")

    def test_unaudited_night_frame_keeps_a_clean_band_from_passing(self):
        report = self.band_report()
        report["frame_records"][1]["horizon_band_unsupported"] = True
        report["frame_records"][1].update(horizon_row_step_excess=None,
                                          horizon_bright_band_excess=None)
        derive_checks(report)
        # Frame 1 is daylight (sun -5): input is owed but the clean night frames still pass.
        self.assertEqual(self.by_id(report, "predawn_glow")["status"], "pass")
        self.validate(report)
        report["frame_records"][3]["horizon_band_unsupported"] = True
        report["frame_records"][3].update(horizon_glow=None, horizon_row_step_excess=None,
                                          horizon_bright_band_excess=None)
        derive_checks(report)
        for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"):
            check = self.by_id(report, name)
            self.assertEqual((check["status"], check["measured"]), ("unmeasured", None), name)
        recomputed = gate.recompute_band_checks(report["frame_records"])
        for name in ("predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"):
            self.assertEqual((recomputed[name]["status"], recomputed[name]["measured"]),
                             ("unmeasured", None), name)
        self.refuse(report, "predawn_glow.*is not 'pass'")

    def test_unsupported_flag_is_a_required_boolean_without_band_measurements(self):
        for value in (None, 0, 1, "false", [], {}):
            report = verdict()
            report["frame_records"][0]["horizon_band_unsupported"] = value
            with self.subTest(value=value):
                self.refuse(report, "horizon_band_unsupported must be a boolean")
        # A legacy v1 record without the key is refused explicitly, never treated as supported.
        report = verdict()
        del report["frame_records"][0]["horizon_band_unsupported"]
        self.refuse(report, r"frame_records\[0\] predates horizon_band_unsupported.*recapture")
        # The same holds for a legacy record whose band audit could not run: no band
        # measurement, so a missing-key-means-false reading would drop the owed checks.
        report = verdict()
        for frame in report["frame_records"]:
            del frame["horizon_band_unsupported"]
            frame.update(horizon_glow=None, horizon_row_step_excess=None,
                         horizon_bright_band_excess=None)
        self.refuse(report, "predates horizon_band_unsupported")
        # Any other key mismatch keeps the exact-field refusal.
        report = verdict()
        del report["frame_records"][0]["horizon_band_unsupported"]
        # update() keeps this deliberately foreign key out of the native-writer fixture contract.
        report["frame_records"][0].update({"unexpected": 1})
        self.refuse(report, "must contain exactly the engine frame fields")
        for field, value in (("horizon_glow", {"judged": False, "excess_rgb": [0.0, 0.0, 0.0],
                                               "excess_luma": 0.0, "chroma_ratio": 0.0,
                                               "peak_column_fraction": 0.0}),
                             ("horizon_row_step_excess", 0.5),
                             ("horizon_bright_band_excess", 0.5)):
            report = verdict()
            report["frame_records"][0].update({"horizon_band_unsupported": True, field: value})
            with self.subTest(field=field):
                self.refuse(report, "cannot carry band measurements")

    def test_unjudged_flag_is_boolean_and_exclusive_with_unsupported(self):
        for value in (None, 0, 1, "false", [], {}):
            report = verdict()
            report["frame_records"][0]["horizon_band_unjudged"] = value
            with self.subTest(value=value):
                self.refuse(report, "horizon_band_unjudged must be a boolean")
        report = verdict()
        report["frame_records"][0].update(horizon_band_unsupported=True, horizon_band_unjudged=True)
        self.refuse(report, "horizon_band_unsupported and horizon_band_unjudged are mutually exclusive")

    def test_all_null_night_horizon_requires_a_coverage_flag(self):
        template = verdict()["frame_records"][0]
        template.update(horizon_glow=None, horizon_row_step_excess=None,
                        horizon_bright_band_excess=None)
        for mode in ("timelapse", "survey"):
            for elevation in (-90.0, -18.001):
                for water in (None, self.band_report()["frame_records"][0]["water_mesh_horizon"]):
                    frame = dict(copy.deepcopy(template), sun_elevation_degrees=elevation,
                                 water_mesh_horizon=water)
                    with self.subTest(mode=mode, elevation=elevation, water=water), \
                            self.assertRaisesRegex(gate.GateError, "night frame.*horizon_band_unjudged"):
                        gate.validate_frame_records([frame], mode, "capture.json")
            for elevation in (-18.0, 0.0, 90.0):
                frame = dict(copy.deepcopy(template), sun_elevation_degrees=elevation)
                self.assertEqual(gate.validate_frame_records([frame], mode, "capture.json"), 0)
            for fields in ({"horizon_band_unjudged": True}, {"horizon_band_unsupported": True},
                           {"horizon_glow": self.band_report()["frame_records"][2]["horizon_glow"]},
                           {"horizon_row_step_excess": 0.0}, {"horizon_bright_band_excess": 0.0}):
                frame = dict(copy.deepcopy(template), sun_elevation_degrees=-19.0, **fields)
                self.assertEqual(gate.validate_frame_records([frame], mode, "capture.json"), 0)
        report = verdict()
        for frame in report["frame_records"]:
            frame.update(horizon_glow=None, horizon_row_step_excess=None,
                         horizon_bright_band_excess=None)
        report["checks"] = [check for check in report["checks"] if check["id"] != "predawn_glow"]
        self.refuse(report, "night frame.*horizon_band_unjudged")

    def test_v1_records_predating_coverage_flags_require_recapture(self):
        for missing in (("horizon_band_unjudged",),
                        ("horizon_band_unsupported", "horizon_band_unjudged")):
            report = verdict()
            self.assertEqual(report["schema"], "luminumbra.verdict.v1")
            for key in missing:
                del report["frame_records"][0][key]
            with self.subTest(missing=missing):
                self.refuse(report, "predates " + ", ".join(missing)
                            + ".*cannot qualify a release; recapture it with the release engine")
            # Extra keys or another missing field still require the exact-field refusal.
            extra = copy.deepcopy(report)
            extra["frame_records"][0].update({"unexpected": 1})
            self.refuse(extra, "must contain exactly the engine frame fields")
            del report["frame_records"][0]["sky_band_luma"]
            self.refuse(report, "must contain exactly the engine frame fields")

    def test_bright_without_row_step_requires_both_checks_and_keeps_independent_maximum(self):
        for value, status in ((1.0, "pass"), (20.0, "fail")):
            report = verdict()
            for frame in report["frame_records"][2:]:
                frame["horizon_bright_band_excess"] = value
            derive_checks(report)
            row = self.by_id(report, "night_horizon_row_step")
            bright = self.by_id(report, "night_horizon_bright_band")
            self.assertEqual((row["status"], row["measured"], row["bright_band_max_excess"]),
                             ("unmeasured", None, value))
            self.assertEqual((bright["status"], bright["measured"]), (status, value))
            recomputed = gate.recompute_band_checks(report["frame_records"])
            self.assertEqual((recomputed["night_horizon_row_step"]["status"],
                              recomputed["night_horizon_bright_band"]["status"]),
                             ("unmeasured", status))
            for dropped in (("night_horizon_row_step",), ("night_horizon_bright_band",),
                            ("night_horizon_row_step", "night_horizon_bright_band")):
                omitted = copy.deepcopy(report)
                omitted["checks"] = [c for c in omitted["checks"] if c["id"] not in dropped]
                # Nonpassing checks are refused before the final owed-set comparison.
                if dropped == ("night_horizon_bright_band",):
                    refusal = "check night_horizon_row_step is not 'pass'"
                elif dropped == ("night_horizon_row_step",) and status == "fail":
                    refusal = "check night_horizon_bright_band is not 'pass'"
                else:
                    refusal = "band checks do not match the frame records"
                self.refuse(omitted, refusal)

    def test_sky_band_missing_samples_and_moon_availability(self):
        report = self.band_report()
        report["frame_records"][0]["sky_band_luma"] = None
        derive_checks(report)
        self.assertIsNone(self.by_id(report, "twilight_cliff")["sky_band_ratio"])
        self.assertIsNone(self.by_id(report, "twilight_cliff")["sky_band_below_limit"])
        self.assertEqual(self.by_id(report, "twilight_cliff")["failed_layers"], [])
        self.validate(report)
        report["frame_records"][3]["sky_band_luma"] = None
        report["frame_records"][2]["ground_band_luma"] = None
        derive_checks(report)
        moon = self.by_id(report, "clear_moon_night_underexposed")
        self.assertIsNone(moon["sky_band_min_luma"])
        self.assertIsNone(moon["ground_band_min_luma"])
        self.validate(report)

    def test_large_writer_complete_survey_fits_release_byte_bound(self):
        report = self.band_report()
        frame = copy.deepcopy(report["frame_records"][0])
        frame["frame_health"] = "\x01" * 512
        report.update(mode="survey", frames=10000, checks=report["checks"][-3:])
        report["frame_records"] = [dict(frame, simulation_tick=index) for index in range(10000)]
        payload = json.dumps(report, separators=(",", ":")).encode()
        self.assertGreater(len(payload), 16 * 1024 * 1024)
        self.assertLessEqual(len(payload), gate.VERDICT_LIMIT)
        gate.validate_verdict(payload, "large-survey.json", VERSION, (COMMIT,))

    def test_overflowing_band_passage_matches_native_json_null(self):
        # nlohmann JSON encodes an overflowing diagnostic double as null.
        # The aggregate minimum retains the writer's finite 1e300 sentinel.
        report = verdict()
        for frame, luma in zip(report["frame_records"], (5e-324, 255.0, 255.0, 255.0)):
            frame["sky_band_luma"] = luma
        report["checks"][0].update(sky_band_ratio=1e300, sky_band_below_limit=False)
        report["checks"][0]["passages"][0]["sky_band_ratio"] = None
        report["checks"][1]["sky_band_min_luma"] = 255.0
        self.validate(report)
        report["checks"][0]["passages"][0]["sky_band_ratio"] = 1e300
        self.refuse(report, "twilight_cliff.*passages")

    def test_new_frame_fields_have_exact_keys_and_bounds(self):
        base = self.band_report()["frame_records"]
        for field in ("sky_band_luma", "horizon_row_step_excess", "horizon_bright_band_excess",
                      "horizon_glow", "water_mesh_horizon"):
            report = self.band_report()
            del report["frame_records"][0][field]
            with self.subTest(deleted=field):
                self.refuse(report, "frame_records")
        bad = {
            "sky_band_luma": (-1, 256, True, "1", [], 1e309),
            "horizon_row_step_excess": (True, "1", [], 1e309),
            "horizon_bright_band_excess": (True, "1", {}, 1e309),
            "horizon_glow": ("x", [], {}, dict(base[0]["horizon_glow"], extra=1),
                             {k: v for k, v in base[0]["horizon_glow"].items() if k != "judged"},
                             dict(base[0]["horizon_glow"], judged=1),
                             dict(base[0]["horizon_glow"], excess_rgb=[1.0, 2.0]),
                             dict(base[0]["horizon_glow"], excess_rgb=[1.0, 2.0, 1e309]),
                             dict(base[0]["horizon_glow"], excess_rgb=[1.0, 2.0, True]),
                             dict(base[0]["horizon_glow"], excess_luma=1e309),
                             dict(base[0]["horizon_glow"], chroma_ratio=-0.1),
                             dict(base[0]["horizon_glow"], peak_column_fraction=1.1),
                             dict(base[0]["horizon_glow"], peak_column_fraction=-0.1)),
            "water_mesh_horizon": ("x", [], {}, dict(base[0]["water_mesh_horizon"], extra=1),
                                   dict(base[0]["water_mesh_horizon"], triangles=10.0),
                                   dict(base[0]["water_mesh_horizon"], triangles=True),
                                   dict(base[0]["water_mesh_horizon"], triangles=-1),
                                   dict(base[0]["water_mesh_horizon"], triangles=1 << 64),
                                   dict(base[0]["water_mesh_horizon"], tilted_above_horizon_triangles=4),
                                   dict(base[0]["water_mesh_horizon"], above_horizon_triangles=11),
                                   dict(base[0]["water_mesh_horizon"], near_vertical_triangles=11)),
        }
        for field, values in bad.items():
            for value in values:
                report = self.band_report()
                report["frame_records"][0][field] = value
                with self.subTest(field=field, value=value):
                    # Infinity is refused earlier, as an invalid JSON constant.
                    self.refuse(report, "" if "1e309" in json.dumps(report) or "Infinity" in json.dumps(report)
                                else "frame_records")
        for field, value in (("sky_band_luma", 0), ("sky_band_luma", 255), ("horizon_row_step_excess", -3.0),
                             ("horizon_bright_band_excess", 40.0)):
            report = self.band_report()
            report["frame_records"][0][field] = value
            self.assertEqual(gate.validate_frame_records(
                report["frame_records"], "timelapse", "capture.json"), 0)


class ApiTests(unittest.TestCase):
    def test_pagination_binds_every_link_to_expected_repository_and_endpoint(self):
        first_rules = [{"ruleset_id": index, "type": "required_signatures"}
                       for index in range(1, 101)]
        first_statuses = [status(index) for index in range(1, 101)]
        check_pages = [{"total_count": 2, "check_runs": [run(index)]} for index in (1, 2)]
        for parser, link, endpoint, first, final in (
                (lambda data: gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID), rule_link, "/rules/branches/main",
                 first_rules, rules("Linux")),
                (lambda data: gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID), status_link,
                 "/statuses?", first_statuses, [status(101)]),
                (lambda data: gate.parse_check_response_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID), check_link,
                 "/check-runs?", *check_pages)):
            for before, after in (("/owner/", "/foreign/"),
                                  ("/repository/", "/foreign/"),
                                  (f"/repos/{REPOSITORY}/", "/repositories/999999/"),
                                  ("api.github.com", "foreign.invalid"),
                                  (endpoint, "/other-endpoint?")):
                for changed_page in (0, 1, "both"):
                    links = [link(2, "next"), link(1, "prev")]
                    for index in range(2):
                        if changed_page in (index, "both"):
                            links[index] = links[index].replace(before, after)
                    with self.subTest(resource=link.__name__, change=(before, after), page=changed_page):
                        with self.assertRaisesRegex(gate.GateError, "pagination endpoint"):
                            parser(rule_stream(first, final, links=tuple(links)))

    def test_repository_id_and_mixed_links_accept_complete_101_item_captures(self):
        first_rules = [{"ruleset_id": index, "type": "required_signatures"}
                       for index in range(1, 101)]
        first_statuses = [status(index) for index in range(1, 101)]
        check_pages = [{"total_count": 101, "check_runs": [run(index) for index in range(1, 101)]},
                       {"total_count": 101, "check_runs": [run(101)]}]
        for parser, link, first, final in (
                (lambda data: gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID), rule_link,
                 first_rules, rules("Linux")),
                (lambda data: gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID),
                 status_link, first_statuses, [status(101)]),
                (lambda data: gate.parse_check_response_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID),
                 check_link, *check_pages)):
            for id_forms in ((True, True), (True, False), (False, True)):
                links = [link(2, "next"), link(1, "prev")]
                for index, use_id in enumerate(id_forms):
                    if use_id:
                        links[index] = repository_id_link(links[index])
                # A single header may also contain both trusted URL forms.
                links[0] += ", " + link(2, "last")
                with self.subTest(resource=link.__name__, id_forms=id_forms):
                    parsed = parser(rule_stream(first, final, links=tuple(links)))
                    if link is check_link:
                        self.assertEqual(parsed, check_pages)
                        gate.validate_check_runs(parsed, requirements("Linux"), COMMIT, [])
                    else:
                        self.assertEqual(parsed, first + final)
            endpoint = "/rules/branches/main" if link is rule_link else f"/commits/{COMMIT}"
            for before, after in ((f"/repositories/{REPOSITORY_ID}/", "/repositories/999999/"),
                                  ("api.github.com", "foreign.invalid"),
                                  (endpoint, "/other")):
                original = [repository_id_link(link(2, "next")), repository_id_link(link(1, "prev"))]
                for changed_page in (0, 1, "both"):
                    links = [value.replace(before, after) if changed_page in (index, "both") else value
                             for index, value in enumerate(original)]
                    with self.subTest(resource=link.__name__, change=before, page=changed_page):
                        with self.assertRaisesRegex(gate.GateError, "pagination endpoint"):
                            parser(rule_stream(first, final, links=tuple(links)))

    def test_repository_case_is_insensitive_but_endpoint_suffix_is_exact(self):
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        final = rules("Linux")
        links = (rule_link(2, "next").replace("owner/repository", "OwNeR/RePoSiToRy"),
                 rule_link(1, "prev"))
        data = rule_stream(first, final, links=links)
        self.assertEqual(gate.parse_rules_pages(data, "OWNER/REPOSITORY", REPOSITORY_ID), first + final)
        with self.assertRaises(gate.GateError):
            gate.parse_rules_pages(data.replace(b"branches/main", b"branches/MAIN"), REPOSITORY, REPOSITORY_ID)
        for repository in ("", "owner", "owner/repo/extra", "owner/repo?", "owner/repo\\name"):
            with self.subTest(repository=repository), self.assertRaises(gate.GateError):
                gate.parse_rules_pages(rule_stream([]), repository, REPOSITORY_ID)
        for repository_id in ("", "0", "-1", "01", "+1", "1.0", "123/456", "123?", "１２３"):
            with self.subTest(repository_id=repository_id), self.assertRaises(gate.GateError):
                gate.parse_rules_pages(rule_stream([]), REPOSITORY, repository_id)

    def test_many_pages_parse_with_bounded_copy_volume(self):
        copied = [0]

        class MeteredText(str):
            def __getitem__(self, key):
                value = super().__getitem__(key)
                if isinstance(key, slice):
                    copied[0] += len(value)
                    return MeteredText(value)
                return value

        class MeteredBytes(bytes):
            def decode(self, *args, **kwargs):
                return MeteredText(super().decode(*args, **kwargs))

        # Sixteen full pages still make repeated suffix copies exceed the
        # two-input-volume bound by a wide margin.
        page_count = 16
        response_pages, links = [], []
        for page_number in range(1, page_count + 1):
            response_pages.append([status(index, context=f"Context {index}")
                                   for index in range((page_number - 1) * 100 + 1, page_number * 100 + 1)])
            relations = []
            if page_number > 1:
                relations.append(status_link(page_number - 1, "prev"))
            if page_number < page_count:
                relations.append(status_link(page_number + 1, "next"))
            relations.append(status_link(page_count, "last"))
            links.append(", ".join(relations))
        for newline in ("\n", "\r\n"):
            data = b" \t\r\n" + rule_stream(*response_pages, links=tuple(links), newline=newline) + b" \t\r\n"
            copied[0] = 0
            parsed = gate.parse_status_pages(MeteredBytes(data), COMMIT, REPOSITORY, REPOSITORY_ID)
            self.assertEqual(parsed, [item for page in response_pages for item in page])
            self.assertEqual(len(gate.select_latest_statuses(parsed)), page_count * 100)
            # Count actual substring volume, including suffixes passed to regex
            # or whitespace helpers; repeated remaining-input copies exceed this.
            self.assertGreater(copied[0], 0)
            self.assertLessEqual(copied[0], 2 * len(data))

    def test_many_check_response_pages_preserve_page_order(self):
        page_count = 2000
        response_pages, links = [], []
        for page_number in range(1, page_count + 1):
            response_pages.append({"total_count": page_count, "check_runs": [run(page_number)]})
            relations = []
            if page_number > 1:
                relations.append(check_link(page_number - 1, "prev"))
            if page_number < page_count:
                relations.append(check_link(page_number + 1, "next"))
            relations.append(check_link(page_count, "last"))
            links.append(", ".join(relations))
        for newline in ("\n", "\r\n"):
            with self.subTest(newline=newline):
                data = (b" \t\r\n" + rule_stream(*response_pages, links=tuple(links), newline=newline)
                        + b" \t\r\n")
                parsed = gate.parse_check_response_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID)
                self.assertEqual(parsed, response_pages)

    def test_check_response_headers_are_required_and_pagination_must_be_complete(self):
        first, final = ({"total_count": 2, "check_runs": [run(index)]} for index in (1, 2))
        links = (check_link(2, "next"), check_link(1, "prev"))
        for newline in ("\n", "\r\n"):
            parsed = gate.parse_check_response_pages(rule_stream(first, final, links=links, newline=newline),
                                                     COMMIT, REPOSITORY, REPOSITORY_ID)
            self.assertEqual(parsed, [first, final])
            gate.validate_check_runs(parsed, requirements("Linux"), COMMIT, [])
        for data in (json.dumps([first, final]).encode(),
                     rule_stream(first, links=(links[0],)),
                     rule_stream(first, final), rule_stream(first, final, links=(links[0], "")),
                     rule_stream(first).replace(b"200 OK", b"403 Forbidden"),
                     rule_stream(first, links=(links[0].replace("filter=all", "filter=latest"),))):
            with self.subTest(data=data[:120]), self.assertRaises(gate.GateError):
                gate.parse_check_response_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID)

    def test_classic_contexts_merge_with_rules_and_preserve_all_app_bindings(self):
        response = branch("Linux", "Windows", "Legacy", "Legacy", checks=[
            {"context": "Windows", "app_id": 42},
            {"context": "Windows", "app_id": 99},
            {"context": "Windows", "app_id": 42},
            {"context": "Other", "app_id": None},
        ])
        original = copy.deepcopy(response)
        contexts = gate.required_contexts(rules("Linux"), gate.classic_required_contexts(response))
        self.assertEqual(contexts, (("Linux", None), ("Windows", 42), ("Windows", 99),
                                    ("Other", None), ("Legacy", None)))
        self.assertEqual(response, original)
        runs = [run(), run(2, "Windows", app={"id": 42}),
                run(3, "Windows", app={"id": 99})]
        gate.validate_check_runs(pages(*runs), contexts, COMMIT,
                                 [status(context="Other"), status(2, "Legacy")])
        for missing in range(len(runs)):
            with self.subTest(missing=missing), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(*(runs[:missing] + runs[missing + 1:])),
                                         contexts, COMMIT,
                                         [status(context="Other"), status(2, "Legacy")])

    def test_disabled_classic_protection_is_ignored_including_rules_only_live_shape(self):
        for response in ({"protected": False}, branch(enabled=False, level="off"),
                         branch("Windows", enabled=False), branch("Windows", level="off")):
            with self.subTest(response=response):
                self.assertEqual(gate.classic_required_contexts(response), ())
                contexts = gate.required_contexts(rules("Linux"), gate.classic_required_contexts(response))
                self.assertEqual(contexts, requirements("Linux"))
                gate.validate_check_runs(pages(run()), contexts, COMMIT, [])

    def test_classic_protected_response_refuses_missing_and_malformed_fields(self):
        for response in (None, [], {}, {"protected": 1}, {"protected": "true"},
                         {"protected": True}, {"protected": True, "protection": None}):
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.classic_required_contexts(response)
        for enabled in (True, False):
            for path, invalid_values in (
                    (("protection", "enabled"), (None, 0, "true", {})),
                    (("protection", "required_status_checks"), (None, [], True)),
                    (("protection", "required_status_checks", "enforcement_level"),
                     (None, True, "unknown", "")),
                    (("protection", "required_status_checks", "contexts"),
                     (None, {}, [True], [""], [" \n"])),
                    (("protection", "required_status_checks", "checks"),
                     (None, {}, [None], [{}],
                      [{"context": "Linux", "app_id": True}],
                      [{"context": "Linux", "app_id": False}],
                      [{"context": "Linux", "app_id": 0}],
                      [{"context": "Linux", "app_id": -2}],
                      [{"context": "Linux", "app_id": -1.0}],
                      [{"context": "Linux", "app_id": "42"}],
                      [{"context": "Linux", "app_id": 42.0}],
                      [{"context": "Linux", "app_id": {}}],
                      [{"context": "Linux", "app_id": []}],
                      [{"context": "", "app_id": 42}]))):
                for value in (*invalid_values, "missing"):
                    response = branch("Linux", enabled=enabled)
                    target = response
                    for key in path[:-1]:
                        target = target[key]
                    if value == "missing":
                        del target[path[-1]]
                    else:
                        target[path[-1]] = value
                    with self.subTest(enabled=enabled, path=path, value=value):
                        with self.assertRaises(gate.GateError):
                            gate.classic_required_contexts(response)

    def test_classic_any_app_null_and_absent_bindings_are_unpinned(self):
        for check in ({"context": "Windows", "app_id": -1},
                      {"context": "Windows", "app_id": None},
                      {"context": "Windows"}):
            response = branch("Windows", checks=[check])
            original = copy.deepcopy(response)
            classic = gate.classic_required_contexts(response)
            with self.subTest(check=check):
                self.assertEqual(classic, requirements("Windows"))
                self.assertEqual(response, original)
                contexts = gate.required_contexts(rules("Linux"), classic)
                self.assertEqual(contexts, requirements("Linux", "Windows"))
                for app_id in (42, 99):
                    with self.subTest(app_id=app_id):
                        gate.validate_check_runs(
                            pages(run(), run(2, "Windows", app={"id": app_id})),
                            contexts, COMMIT, [])
                with self.assertRaises(gate.GateError):
                    gate.validate_check_runs(pages(run()), contexts, COMMIT, [])
                with self.assertRaises(gate.GateError):
                    gate.validate_check_runs(
                        pages(run(), run(2, "Windows", conclusion="failure")),
                        contexts, COMMIT, [])

    def test_classic_app_binding_cannot_be_satisfied_by_other_app_or_status_creator(self):
        for level in ("non_admins", "everyone"):
            response = branch("Windows", level=level, checks=[{"context": "Windows", "app_id": 42}])
            contexts = gate.required_contexts(rules("Linux"), gate.classic_required_contexts(response))
            self.assertEqual(contexts, (("Linux", None), ("Windows", 42)))
            for runs in ([], [run(2, "Windows", app={"id": 99})],
                         [run(2, "Windows", app={"id": 42}, conclusion="failure"),
                          run(3, "Windows", app={"id": 99})]):
                with self.subTest(level=level, runs=runs), self.assertRaises(gate.GateError):
                    gate.validate_check_runs(pages(run(), *runs), contexts, COMMIT,
                                             [status(context="Windows", creator={"id": 42})])
            gate.validate_check_runs(pages(run(), run(2, "Windows", app={"id": 42})),
                                     contexts, COMMIT, [])

    def test_classic_contexts_do_not_replace_strict_rules_requirement(self):
        classic = gate.classic_required_contexts(branch("Windows"))
        for response in ([], rules()):
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.required_contexts(response, classic)

    def test_required_app_binding_from_rules_and_classic_protection(self):
        for source, field in ((rules("Linux"), "integration_id"),
                              ({"strict": True, "checks": [{"context": "Linux"}]}, "app_id")):
            checks = (source[0]["parameters"]["required_status_checks"]
                      if type(source) is list else source["checks"])
            for app_id in ((None, -1, 42) if field == "app_id" else (None, 42)):
                checks[0][field] = app_id
                expected = (("Linux", None if app_id == -1 else app_id),)
                self.assertEqual(gate.required_contexts(source), expected)
                gate.validate_check_runs(pages(run(app={"id": 42})), expected, COMMIT, [])
            for app_id in (True, False, 0, -2, -1.0, "42", 42.0, {}, []):
                checks[0][field] = app_id
                with self.subTest(field=field, app_id=app_id), self.assertRaises(gate.GateError):
                    gate.required_contexts(source)
            if field == "integration_id":
                checks[0][field] = -1
                with self.assertRaises(gate.GateError):
                    gate.required_contexts(source)
            del checks[0][field]
            self.assertEqual(gate.required_contexts(source), requirements("Linux"))
        for source in ({"strict": False, "checks": [{"context": "Linux", "app_id": 42}]},
                       {"strict": True, "contexts": ["Linux"]}):
            with self.assertRaises(gate.GateError):
                gate.required_contexts(source)

    def test_pinned_app_filters_before_latest_selection_across_pages(self):
        contexts = (("Linux", 42),)
        response = [{"total_count": 3, "check_runs": [run(1, app={"id": 42}, conclusion="failure")]},
                    {"total_count": 3, "check_runs": [run(2, app={"id": 42}),
                                                       run(3, app={"id": 99}, conclusion="failure")]}]
        original = copy.deepcopy(response)
        for ordered in (response, list(reversed(response))):
            gate.validate_check_runs(ordered, contexts, COMMIT, [])
        self.assertEqual(response, original)

    def test_same_name_wrong_app_success_cannot_replace_failed_or_missing_pinned_run(self):
        for runs in ((run(2, app={"id": 99}),),
                     (run(1, app={"id": 42}, conclusion="failure"), run(2, app={"id": 99})),
                     (run(1, app={"id": 42}), run(2, app={"id": 42}, conclusion="failure"),
                      run(3, app={"id": 99}))):
            with self.subTest(runs=runs), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(*runs), (("Linux", 42),), COMMIT, [])

    def test_pinned_app_refuses_missing_malformed_and_boolean_identity(self):
        for app in (None, True, [], {}, {"id": None}, {"id": "42"}, {"id": True}, {"id": 42.0}):
            with self.subTest(app=app), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(run(app=app)), (("Linux", 42),), COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run()), (("Linux", 42),), COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(app={"id": True})), (("Linux", 1),), COMMIT, [])

    def test_unpinned_requirements_keep_latest_by_name_from_any_app(self):
        for app in (None, {"id": 42}, {"id": 99}):
            response = pages(run(1, app={"id": 42}, conclusion="failure"), run(2, app=app))
            gate.validate_check_runs(response, requirements("Linux"), COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(1, app={"id": 42}),
                                          run(2, app={"id": 99}, conclusion="failure")),
                                     requirements("Linux"), COMMIT, [])

    def test_same_name_distinct_bindings_are_all_preserved(self):
        response = rules("Linux")
        checks = response[0]["parameters"]["required_status_checks"]
        checks.extend([{"context": "Linux", "integration_id": app} for app in (42, 99, 42)])
        contexts = gate.required_contexts(response)
        self.assertEqual(contexts, (("Linux", None), ("Linux", 42), ("Linux", 99)))
        gate.validate_check_runs(pages(run(1, app={"id": 42}), run(2, app={"id": 99})), contexts, COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(app={"id": 42})), contexts, COMMIT, [])

    def test_multi_page_rules_require_checks_from_later_pages(self):
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        later = rules("Windows")
        links = (rule_link(2, "next") + ", " + rule_link(2, "last"), rule_link(1, "prev"))
        for newline in ("\n", "\r\n"):
            original = copy.deepcopy(first)
            parsed = gate.parse_rules_pages(rule_stream(first, later, links=links, newline=newline), REPOSITORY, REPOSITORY_ID)
            self.assertEqual(parsed, first + later)
            self.assertEqual(first, original)
            contexts = gate.required_contexts(parsed)
            self.assertEqual(contexts, requirements("Windows"))
            gate.validate_check_runs(pages(run(name="Windows")), contexts, COMMIT, [])
            with self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(run()), contexts, COMMIT, [])

    def test_rules_pagination_refuses_missing_extra_repeated_and_changed_pages(self):
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        next_link = rule_link(2, "next") + ", " + rule_link(2, "last")
        for data in (rule_stream(first, links=(next_link,)),
                     rule_stream(rules("Linux"), links=(next_link,)),
                     rule_stream(first, first, links=(next_link, rule_link(1, "prev"))),
                     rule_stream(first, rules("Linux"), links=(next_link, "")),
                     rule_stream(first, rules("Linux"), links=(next_link, rule_link(1, "prev") + ", " + rule_link(3, "last"))),
                     rule_stream(first, links=(rule_link(3, "next"),)),
                     rule_stream(first, links=(rule_link(2, "last"),)),
                     rule_stream(rules("Linux"), rules("Windows")),
                     rule_stream(first, rules("Linux"), links=(next_link, rule_link(1, "prev").replace("/owner/", "/other/")))):
            with self.subTest(data=data[-150:]), self.assertRaises(gate.GateError):
                gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID)

    def test_rules_page_parser_refuses_malformed_status_headers_links_and_bodies(self):
        valid = rule_stream(rules("Linux"))
        for data in (b"", b"0", b"[]", json.dumps(rules("Linux")).encode(),
                     valid.replace(b"200 OK", b"403 Forbidden"),
                     valid.replace(b"Content-Type:", b"Content-Type"),
                     valid + b"trailing", valid[:-1],
                     rule_stream([{"ruleset_id": True, "type": "required_signatures"}]),
                     rule_stream([{"type": "required_signatures"}]),
                     valid.replace(b'"ruleset_id": 1', b'"ruleset_id": 1, "ruleset_id": 2'),
                     valid.replace(b'"ruleset_id": 1', b'"ruleset_id": NaN'),
                     rule_stream(rules("Linux"), links=("invalid",)),
                     rule_stream(rules("Linux"), links=(rule_link(2, "next") + ", " + rule_link(2, "next"),)),
                     valid.replace(b"Content-Type:", b'Link: invalid\nLink: invalid\nContent-Type:')):
            with self.subTest(data=data[:90]), self.assertRaises(gate.GateError):
                gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID)

    def test_rules_size_depth_and_exact_full_final_page(self):
        full = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        self.assertEqual(gate.parse_rules_pages(rule_stream(full), REPOSITORY, REPOSITORY_ID), full)
        self.assertEqual(gate.parse_rules_pages(rule_stream([]), REPOSITORY, REPOSITORY_ID), [])
        value = rules('CI / "HTTP/2" [Linux]')
        self.assertEqual(gate.parse_rules_pages(rule_stream(value), REPOSITORY, REPOSITORY_ID), value)
        for data in (rule_stream(full + [full[0]]), b" " * (gate.RULES_LIMIT + 1),
                     b"HTTP/2.0 200 OK\n\n" + b"[" * (gate.DEPTH_LIMIT + 1),
                     b"HTTP/2.0 200 OK\n\n\xff"):
            with self.subTest(data=data[:80]), self.assertRaises(gate.GateError):
                gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID)

    def test_three_rules_pages_and_full_or_empty_terminal_pages(self):
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        second = [{"ruleset_id": index, "type": "required_signatures"} for index in range(101, 201)]
        final = rules("Linux")
        links = (rule_link(2, "next") + ", " + rule_link(3, "last"),
                 rule_link(1, "prev") + ", " + rule_link(1, "first") + ", "
                 + rule_link(3, "next") + ", " + rule_link(3, "last"),
                 rule_link(2, "prev") + ", " + rule_link(1, "first"))
        self.assertEqual(gate.parse_rules_pages(rule_stream(first, second, final, links=links), REPOSITORY, REPOSITORY_ID),
                         first + second + final)
        for final in ([], second):
            data = rule_stream(first, final, links=(rule_link(2, "next"), rule_link(1, "prev")))
            self.assertEqual(gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID), first + final)
        first[0] = rules("Linux")[0]
        with self.assertRaises(gate.GateError):
            gate.parse_rules_pages(rule_stream(first, rules("Windows"),
                                               links=(rule_link(2, "next"), rule_link(1, "prev"))), REPOSITORY, REPOSITORY_ID)

    def test_rules_link_validation_and_inclusive_size_bound(self):
        link = rule_link(2, "next")
        for invalid in (link.replace("https:", "http:"),
                        link.replace("api.github.com", "other.invalid"),
                        link.replace("branches/main", "branches/devel"),
                        link.replace("per_page=100", "per_page=30"),
                        link.replace("page=2>", "page=0>"),
                        link.replace("page=2>", "page=true>"),
                        link.replace("page=2>", "page=2&page=3>"),
                        link.replace("page=2>", "page=2&extra=1>"),
                        link.replace("page=2>", "page=2#fragment>"),
                        rule_link(1, "prev"), rule_link(2, "first")):
            with self.subTest(link=invalid), self.assertRaises(gate.GateError):
                gate.rules_links(invalid, 1, REPOSITORY, REPOSITORY_ID)
        data = rule_stream(rules("Linux"))
        with mock.patch.object(gate, "RULES_LIMIT", len(data)):
            self.assertEqual(gate.parse_rules_pages(data, REPOSITORY, REPOSITORY_ID), rules("Linux"))
            with self.assertRaises(gate.GateError):
                gate.parse_rules_pages(data + b" ", REPOSITORY, REPOSITORY_ID)

    def test_concatenated_page_objects_and_single_array_are_equivalent(self):
        response = [{"total_count": 2, "check_runs": [run(1, conclusion="failure")]},
                    {"total_count": 2, "check_runs": [run(2)]}]
        for separator in (b"", b"\n", b" \r\n\t"):
            data = separator.join(json.dumps(page, indent=2).encode() for page in response)
            parsed = gate.parse_check_pages(b" \n" + data + b"\t ")
            self.assertEqual(parsed, response)
            gate.validate_check_runs(parsed, requirements("Linux"), COMMIT, [])
        self.assertEqual(gate.parse_check_pages(json.dumps(response).encode()), response)

    def test_page_stream_refuses_invalid_trailing_duplicate_and_nonobject_json(self):
        valid = json.dumps(pages(run())[0]).encode()
        for data in (b"", b" \n", b"0", b"[]", b"null", b"true", b"\xff",
                     valid + b"x", valid + b'{"check_runs":', valid + b"[]",
                     valid + b"0", b'{"a":1,"a":2}',
                     b'{"check_runs":[{"id":1,"id":2}]}',
                     b'{"a":NaN}', b'{"a":Infinity}', b'{"a":-Infinity}'):
            with self.subTest(data=data[:80]), self.assertRaises(gate.GateError):
                gate.parse_check_pages(data)

    def test_page_stream_size_and_nesting_bounds_apply_before_decoding(self):
        self.assertEqual(gate.parse_check_pages(b"{}", 2), [{}])
        with mock.patch.object(gate.json, "JSONDecoder") as decoder:
            with self.assertRaises(gate.GateError):
                gate.parse_check_pages(b"{}{}", 3)
            with self.assertRaises(gate.GateError):
                gate.parse_check_pages(b"[" * (gate.DEPTH_LIMIT + 1) + b"]" * (gate.DEPTH_LIMIT + 1))
            decoder.assert_not_called()
        value = {"a": '[{"' * 100 + "\\", "b": []}
        self.assertEqual(gate.parse_check_pages(json.dumps(value).encode()), [value])
        boundary = b'{"a":' + b"[" * (gate.DEPTH_LIMIT - 1) + b"]" * (gate.DEPTH_LIMIT - 1) + b"}"
        self.assertEqual(len(gate.parse_check_pages(boundary)), 1)
        with mock.patch.object(gate.json.JSONDecoder, "raw_decode", side_effect=RecursionError("nesting")):
            with self.assertRaises(gate.GateError):
                gate.parse_check_pages(b"{}")

    def test_stream_pages_still_enforce_pagination_consistency_and_unique_ids(self):
        responses = ([*pages(run()), *pages(run())],
                     [{"total_count": 2, "check_runs": [run()]}],
                     [*pages(run()), {"total_count": 2, "check_runs": [run(2)]}])
        for response in responses:
            data = b"\n".join(json.dumps(page).encode() for page in response)
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.validate_check_runs(gate.parse_check_pages(data), requirements("Linux"), COMMIT, [])

    def test_contexts_from_all_rules_preserve_order_and_deduplicate(self):
        response = [{"type": "required_signatures"}, *rules("Windows", "Linux"),
                    *rules("Linux", "Tidy")]
        original = copy.deepcopy(response)
        self.assertEqual(gate.required_contexts(response), requirements("Windows", "Linux", "Tidy"))
        self.assertEqual(response, original)

    def test_missing_or_malformed_required_rules_refuse(self):
        for response in (None, {}, [], [None], [{}], [{"type": 1}],
                         [{"type": "required_signatures"}], [{"type": "required_status_checks"}],
                         rules(), [{"type": "required_status_checks", "parameters": []}]):
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.required_contexts(response)

    def test_strict_policy_must_be_boolean_true_on_every_rule(self):
        for policy in (None, False, 1, "true"):
            response = rules("Linux")
            response[0]["parameters"]["strict_required_status_checks_policy"] = policy
            with self.subTest(policy=policy), self.assertRaises(gate.GateError):
                gate.required_contexts([*rules("Windows"), *response])
        response = rules("Linux")
        del response[0]["parameters"]["strict_required_status_checks_policy"]
        with self.assertRaises(gate.GateError):
            gate.required_contexts(response)

    def test_required_context_types(self):
        for checks in (None, {}, [None], [{}], [{"context": True}], [{"context": " \n"}]):
            response = rules("Linux")
            response[0]["parameters"]["required_status_checks"] = checks
            with self.subTest(checks=checks), self.assertRaises(gate.GateError):
                gate.required_contexts(response)

    def test_context_names_are_compared_exactly(self):
        context = "CI / Linux / GCC"
        contexts = gate.required_contexts(rules(context))
        gate.validate_check_runs(pages(run(name=context)), contexts, COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(name="Linux / GCC")), contexts, COMMIT, [])

    def test_paginated_latest_run_by_id_independent_of_order(self):
        response = [{"total_count": 4, "check_runs": [run(40), run(10, conclusion="failure")]},
                    {"total_count": 4, "check_runs": [run(30, "Windows"), run(20, "Other")]}]
        original = copy.deepcopy(response)
        gate.validate_check_runs(response, requirements("Linux", "Windows"), COMMIT, [])
        gate.validate_check_runs(list(reversed(response)), requirements("Windows", "Linux"), COMMIT.upper(), [])
        self.assertEqual(response, original)

    def test_newer_unsuccessful_or_incomplete_run_blocks_older_success(self):
        for status, conclusion in (("completed", "neutral"), ("completed", "skipped"),
                                   ("completed", "failure"), ("completed", "cancelled"),
                                   ("completed", "timed_out"), ("completed", "action_required"),
                                   ("completed", "stale"), ("completed", None),
                                   ("completed", "SUCCESS"), ("in_progress", "success"),
                                   ("queued", None), ("waiting", None)):
            with self.subTest(status=status, conclusion=conclusion), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(run(), run(2, status=status, conclusion=conclusion)),
                                         requirements("Linux"), COMMIT, [])

    def test_missing_context_cannot_be_replaced_by_other_success(self):
        for response in (pages(), pages(run(name="Other")), pages(run())):
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.validate_check_runs(response, requirements("Linux", "Windows"), COMMIT, [])

    def test_required_rerun_after_first_hundred_runs_is_checked(self):
        first_page = [run(index, f"Other {index}") for index in range(1, 101)]
        response = [{"total_count": 101, "check_runs": first_page},
                    {"total_count": 101, "check_runs": [run(101)]}]
        gate.validate_check_runs(response, requirements("Linux"), COMMIT, [])
        first_page[0] = run()
        response[1]["check_runs"][0]["conclusion"] = "failure"
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(response, requirements("Linux"), COMMIT, [])

    def test_pagination_missing_changed_counts_and_duplicate_runs(self):
        for response in (None, {}, [], [None], [{}],
                         [{"total_count": True, "check_runs": []}],
                         [{"total_count": -1, "check_runs": []}],
                         [{"total_count": 1, "check_runs": {}}],
                         [{"total_count": 2, "check_runs": [run()]}],
                         [{"total_count": 0, "check_runs": [run()]}],
                         [*pages(run()), {"total_count": 2, "check_runs": [run(2)]}],
                         pages(run(), run())):
            with self.subTest(response=response), self.assertRaises(gate.GateError):
                gate.validate_check_runs(response, requirements("Linux"), COMMIT, [])

    def test_malformed_runs_and_wrong_commit_refuse(self):
        invalid = [None, [], {}]
        for key, values in (("id", (True, "1", 0, -1)), ("name", (None, 0, " \n")),
                            ("head_sha", (None, "0", "f" * 40)), ("status", (None, True)),
                            ("conclusion", (True, []))):
            invalid.extend(dict(run(), **{key: value}) for value in values)
        for key in run():
            value = run()
            del value[key]
            invalid.append(value)
        for value in invalid:
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(value), requirements("Linux"), COMMIT, [])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(), run(2, "Other", head_sha="f" * 40)),
                                     requirements("Linux"), COMMIT, [])


class StatusTests(unittest.TestCase):
    def test_unsuccessful_status_refuses_even_with_passing_check(self):
        for state in ("failure", "pending", "error"):
            for checks in (pages(), pages(run())):
                with self.subTest(state=state, checks=checks), self.assertRaises(gate.GateError):
                    gate.validate_check_runs(checks, requirements("Linux"), COMMIT,
                                             [status(state=state)])

    def test_passing_status_only_satisfies_unpinned_context(self):
        gate.validate_check_runs(pages(), requirements("Linux"), COMMIT, [status()])
        gate.validate_check_runs(pages(run()), requirements("Linux"), COMMIT, [status()])
        for statuses in ([], [status(context="Other")], [status(context="linux")]):
            with self.subTest(statuses=statuses), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(), requirements("Linux"), COMMIT, statuses)

    def test_successful_status_cannot_replace_failed_or_pending_check(self):
        for fields in ({"conclusion": "failure"}, {"conclusion": "neutral"},
                       {"status": "in_progress", "conclusion": None}):
            with self.subTest(fields=fields), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(run(**fields)), requirements("Linux"), COMMIT,
                                         [status()])

    def test_latest_status_by_id_supersedes_older_result_independent_of_order(self):
        for newer_state in ("success", "failure", "pending"):
            statuses = [status(1, state="failure"), status(2, state=newer_state),
                        status(3, context="Windows"), status(4, context="Other", state="failure")]
            original = copy.deepcopy(statuses)
            for ordered in (statuses, list(reversed(statuses)), statuses[2:] + statuses[:2]):
                with self.subTest(state=newer_state, ids=[item["id"] for item in ordered]):
                    if newer_state == "success":
                        gate.validate_check_runs(pages(), requirements("Linux", "Windows"), COMMIT, ordered)
                    else:
                        with self.assertRaises(gate.GateError):
                            gate.validate_check_runs(pages(run(), run(2, "Windows")),
                                                     requirements("Linux", "Windows"), COMMIT, ordered)
            self.assertEqual(statuses, original)

    def test_status_creator_cannot_satisfy_pinned_app_binding(self):
        for source, field in ((rules("Linux"), "integration_id"),
                              ({"strict": True, "checks": [{"context": "Linux"}]}, "app_id")):
            checks = (source[0]["parameters"]["required_status_checks"]
                      if type(source) is list else source["checks"])
            checks[0][field] = 42
            contexts = gate.required_contexts(source)
            for creator in (None, {}, {"id": 42}, {"id": 99}):
                statuses = [status(creator=creator)]
                for response in (pages(), pages(run(app={"id": 99}))):
                    with self.subTest(field=field, creator=creator), self.assertRaises(gate.GateError):
                        gate.validate_check_runs(response, contexts, COMMIT, statuses)
                gate.validate_check_runs(pages(run(app={"id": 42})), contexts, COMMIT, statuses)

    def test_latest_failing_status_from_other_creator_blocks_pinned_success(self):
        response = pages(run(app={"id": 42}))
        contexts = (("Linux", 42),)
        for state in ("failure", "pending", "error"):
            for ordered in ([status(1, creator={"id": 42}), status(2, state=state)],
                            [status(2, state=state), status(1, creator={"id": 42})]):
                with self.subTest(state=state), self.assertRaises(gate.GateError):
                    gate.validate_check_runs(response, contexts, COMMIT, ordered)

    def test_status_does_not_replace_any_of_multiple_app_bindings(self):
        contexts = (("Linux", None), ("Linux", 42), ("Linux", 99))
        gate.validate_check_runs(pages(run(1, app={"id": 42}), run(2, app={"id": 99})),
                                 contexts, COMMIT, [status()])
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run(app={"id": 42})), contexts, COMMIT, [status()])

    def test_status_fields_and_duplicate_id_validation(self):
        invalid = [None, {}, True, [None], [status(), status()]]
        for field, values in (("id", (None, True, "1", 0, -1, 1.0)),
                              ("context", (None, True, "", " \n")),
                              ("state", (None, True, "SUCCESS", "", [], {}))):
            invalid.extend([dict(status(), **{field: value})] for value in values)
            value = status()
            del value[field]
            invalid.append([value])
        for statuses in invalid:
            with self.subTest(statuses=statuses), self.assertRaises(gate.GateError):
                gate.validate_check_runs(pages(run()), requirements("Linux"), COMMIT, statuses)

    def test_complete_status_pages_and_result_selection(self):
        first = [status(index, context=f"Other {index}") for index in range(1, 101)]
        first[0] = status(1, state="failure")
        later = [status(101)]
        links = (status_link(2, "next") + ", " + status_link(2, "last"), status_link(1, "prev"))
        for newline in ("\n", "\r\n"):
            parsed = gate.parse_status_pages(rule_stream(first, later, links=links, newline=newline), COMMIT, REPOSITORY, REPOSITORY_ID)
            self.assertEqual(parsed, first + later)
            for ordered in (parsed, list(reversed(parsed))):
                gate.validate_check_runs(pages(), requirements("Linux"), COMMIT, ordered)
        later[0]["state"] = "failure"
        parsed = gate.parse_status_pages(rule_stream(first, later, links=links), COMMIT, REPOSITORY, REPOSITORY_ID)
        with self.assertRaises(gate.GateError):
            gate.validate_check_runs(pages(run()), requirements("Linux"), COMMIT, parsed)

    def test_incomplete_extra_changed_and_duplicate_status_pages_refuse(self):
        first = [status(index, context=f"Other {index}") for index in range(1, 101)]
        next_link = status_link(2, "next") + ", " + status_link(2, "last")
        for data in (rule_stream(first, links=(next_link,)),
                     rule_stream([status()], links=(next_link,)),
                     rule_stream(first, [status(101)], links=(next_link, "")),
                     rule_stream(first, [status(101)], links=(next_link, status_link(1, "prev") + ", " + status_link(3, "last"))),
                     rule_stream(first, links=(status_link(3, "next"),)),
                     rule_stream(first, links=(status_link(2, "last"),)),
                     rule_stream([status()], [status(2)]),
                     rule_stream(first, [status(101)], links=(next_link, status_link(1, "prev").replace("/owner/", "/other/"))),
                     rule_stream(first, first, links=(next_link, status_link(1, "prev")))):
            with self.subTest(data=data[-150:]), self.assertRaises(gate.GateError):
                parsed = gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID)
                gate.validate_check_runs(pages(run()), requirements("Linux"), COMMIT, parsed)

    def test_status_parser_refuses_api_errors_and_malformed_headers_or_json(self):
        valid = rule_stream([status()])
        for data in (b"", b"[]", json.dumps([status()]).encode(), valid[:-1], valid + b"trailing",
                     valid.replace(b"200 OK", b"403 Forbidden"),
                     valid.replace(b"200 OK", b"500 Internal Server Error"),
                     valid.replace(b"Content-Type:", b"Content-Type"),
                     valid.replace(b'"id": 1', b'"id": 1, "id": 2', 1),
                     valid.replace(b'"id": 1', b'"id": NaN', 1),
                     valid.replace(b"Content-Type:", b"Link: invalid\nLink: invalid\nContent-Type:"),
                     rule_stream([status()], links=("invalid",))):
            with self.subTest(data=data[:100]), self.assertRaises(gate.GateError):
                gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID)

    def test_status_links_must_reference_tagged_commit_and_expected_endpoint(self):
        first = [status(index) for index in range(1, 101)]
        link = status_link(2, "next")
        for invalid in (link.replace(COMMIT, "f" * 40), link.replace("/statuses", "/status"),
                        link.replace("https:", "http:"), link.replace("api.github.com", "other.invalid"),
                        link.replace("per_page=100", "per_page=30"),
                        link.replace("page=2>", "page=2&page=3>"),
                        link.replace("page=2>", "page=2&extra=1>"),
                        link.replace("page=2>", "page=2#fragment>"),
                        status_link(2, "first"), status_link(1, "prev")):
            with self.subTest(link=invalid), self.assertRaises(gate.GateError):
                gate.parse_status_pages(rule_stream(first, links=(invalid,)), COMMIT, REPOSITORY, REPOSITORY_ID)

    def test_status_size_depth_and_full_or_empty_terminal_page(self):
        full = [status(index) for index in range(1, 101)]
        for page in (full, [], [status(context='CI / "HTTP/2" [Linux]')]):
            self.assertEqual(gate.parse_status_pages(rule_stream(page), COMMIT, REPOSITORY, REPOSITORY_ID), page)
        for data in (rule_stream(full + [status(101)]),
                     b"HTTP/2.0 200 OK\n\n" + b"[" * (gate.DEPTH_LIMIT + 1),
                     b"HTTP/2.0 200 OK\n\n\xff"):
            with self.subTest(data=data[:80]), self.assertRaises(gate.GateError):
                gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID)
        data = rule_stream([status()])
        with mock.patch.object(gate, "CHECKS_LIMIT", len(data)):
            self.assertEqual(gate.parse_status_pages(data, COMMIT, REPOSITORY, REPOSITORY_ID), [status()])
            with self.assertRaises(gate.GateError):
                gate.parse_status_pages(data + b" ", COMMIT, REPOSITORY, REPOSITORY_ID)


class GitCommandTests(unittest.TestCase):
    def test_git_errors_include_bounded_stderr_with_replacement_decoding(self):
        for stderr in (b"fatal: broken configuration\n", b"fatal: \xff\n",
                       b"x" * 4096, b"x" * 4096 + b"hidden suffix", b""):
            result = subprocess.CompletedProcess([], 128, stdout=b"", stderr=stderr)
            with self.subTest(stderr=stderr[:40]), mock.patch.object(
                    gate.subprocess, "run", return_value=result):
                with self.assertRaises(gate.GateError) as caught:
                    gate.git(ROOT, "rev-parse", "--verify", "HEAD^0")
                message = str(caught.exception)
                self.assertIn("Git prerequisite failed: rev-parse --verify HEAD^0", message)
                self.assertIn("exit 128", message)
                self.assertIn(stderr[:4096].decode("utf-8", errors="replace").strip(), message)
                self.assertLessEqual(len(message), 4300)
                self.assertNotIn("hidden suffix", message)
                self.assertEqual("[stderr truncated]" in message, len(stderr) > 4096)

    def test_git_child_configuration_is_isolated_without_mutating_parent(self):
        overrides = {"GIT_CONFIG_NOSYSTEM": "0", "GIT_CONFIG_GLOBAL": "broken-global",
                     "GIT_CONFIG_SYSTEM": "broken-system", "GIT_CONFIG_COUNT": "1",
                     "GIT_CONFIG_KEY_0": "core.bare", "GIT_CONFIG_VALUE_0": "true",
                     "GIT_DIR": "other", "GIT_WORK_TREE": "other",
                     "GIT_OBJECT_DIRECTORY": "other", "GIT_REPLACE_REF_BASE": "refs/other/",
                     "Git_Dir": "mixed-dir", "git_work_tree": "mixed-work-tree",
                     "GIT_config_global": "mixed-global"}
        result = subprocess.CompletedProcess([], 0, stdout=b"result\n", stderr=b"warning")
        # A plain mapping preserves mixed-case keys even on Windows.
        with mock.patch.object(gate.os, "environ", dict(os.environ, **overrides)):
            before = dict(os.environ)
            with mock.patch.object(gate.subprocess, "run", return_value=result) as command:
                self.assertEqual(gate.git(ROOT, "rev-parse", "--verify", "HEAD^0"), b"result\n")
            self.assertEqual(dict(os.environ), before)
        child = command.call_args.kwargs["env"]
        self.assertEqual({key: value for key, value in child.items() if key.upper().startswith("GIT_")},
                         {"GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": os.devnull})
        self.assertEqual(command.call_args.args[0],
                         ["git", "--no-replace-objects", "-C", str(ROOT),
                          "rev-parse", "--verify", "HEAD^0"])


class FakeGh:
    """Offline stand-in for `gh attestation verify`: no network, no gh binary, any platform.

    By default it answers like gh does for a genuine attestation: signed by the records
    workflow on main, naming each of `commits` as the source digest, for the exact bytes of
    the subject it is asked about. Overrides model every way an attestation can be wrong.
    """

    def __init__(self, commits=(COMMIT,), *, repository=REPOSITORY, workflow=".github/workflows/release-records.yml",
                 ref="refs/heads/main", predicate="https://slsa.dev/provenance/v1",
                 digest=None, digests=None, code=0, output=None, error=""):
        self.commits, self.repository, self.workflow = tuple(commits), repository, workflow
        self.ref, self.predicate, self.digest, self.digests = ref, predicate, digest, digests
        self.code, self.output, self.error = code, output, error
        self.calls, self.subjects = [], []

    def result(self, digest, commit):
        return {"verificationResult": {
            "statement": {"predicateType": self.predicate, "subject": [{"digest": {"sha256": digest}}]},
            "signature": {"certificate": {
                "buildSignerURI": f"https://github.com/{self.repository}/{self.workflow}@{self.ref}",
                "buildSignerDigest": commit,
                "sourceRepositoryURI": f"https://github.com/{self.repository}",
                "sourceRepositoryDigest": commit,
                "sourceRepositoryRef": self.ref}}}}

    def run(self, argv):
        self.calls.append(list(argv))
        if self.code:
            return self.code, "", self.error
        if self.output is not None:
            return 0, self.output, ""
        actual = hashlib.sha256(Path(argv[3]).read_bytes()).hexdigest()
        self.subjects.append(actual)
        digest = self.digests[len(self.calls) - 1] if self.digests else self.digest or actual
        commits = self.commits
        if "--source-digest" in argv:  # gh filters on the pin; it never echoes it back
            pin = argv[argv.index("--source-digest") + 1].lower()
            commits = [commit for commit in commits if commit.lower() == pin]
            if not commits:
                return 1, "", "Error: no attestations matched the source digest"
        return 0, json.dumps([self.result(digest, commit) for commit in commits]), ""


# Runs the validator CLI in a child process with FakeGh injected, so the process-level tests
# (stdin, default root, ambient git configuration) need no network and no real gh.
SUBPROCESS_GATE = [sys.executable, "-I", "-B", "-c", (
    "import sys; tests, tool, commits = sys.argv[1:4]; del sys.argv[1:4]; "
    "sys.path.insert(0, tool); import validate_release_gates as g; sys.path.insert(0, tests); "
    "import test_validate_release_gates as t; "
    "sys.exit(g.main(sys.argv[1:], runner=t.FakeGh(commits.split(','), repository=t.REPOSITORY)))"
)]


class _GitFixture:
    @classmethod
    def setUpClass(cls):
        # Build the immutable object graph once; each test gets independent
        # objects, refs, configuration and worktree files, without Git startup.
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        fixture = cls()
        fixture.root = Path(temporary.name)
        fixture.env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        fixture.env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                           GIT_AUTHOR_NAME="Fixture", GIT_AUTHOR_EMAIL="fixture@example.org",
                           GIT_COMMITTER_NAME="Fixture", GIT_COMMITTER_EMAIL="fixture@example.org",
                           GIT_AUTHOR_DATE="2000-01-01T00:00:00+00:00",
                           GIT_COMMITTER_DATE="2000-01-01T00:00:00+00:00")
        fixture.trees = {}
        fixture.git("init", "-q", "--template=")
        fixture.base_files = {"shipping.txt": ("100644", b"qualified content\n"),
                              f"docs/release-notes-v{VERSION}.md": ("100644", b"Release notes\n")}
        fixture.base = fixture.commit(fixture.base_files)
        fixture.tag = fixture.candidate(record(fixture.base))
        fixture.promote(fixture.tag)
        cls.fixture = fixture

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        shutil.copytree(self.fixture.root / ".git", self.root / ".git")
        self.env = self.fixture.env.copy()
        self.base_files = self.fixture.base_files.copy()
        self.trees = self.fixture.trees.copy()
        self.base, self.tag = self.fixture.base, self.fixture.tag
        self.statuses_path = self.root / "statuses.json"
        self.statuses_path.write_bytes(rule_stream([]))
        self.branch_path = self.root / "branch.json"
        self.branch_path.write_text(json.dumps(branch(enabled=False, level="off")), encoding="utf-8")
        self.verdicts_path = self.root / "verdicts"
        self.verdicts_path.mkdir()
        self.write_verdict("timelapse.json")
        (self.verdicts_path / "smoke.json").write_text(json.dumps(smoke_record(VERSION, self.base)), encoding="utf-8")

    def write_verdict(self, name: str, **overrides) -> None:
        report = verdict(self.tag)
        report.update(overrides)
        (self.verdicts_path / name).write_text(json.dumps(report), encoding="utf-8")

    def git(self, *args: str, data: bytes = b"") -> str:
        result = subprocess.run(["git", "-C", str(self.root), *args], env=self.env, input=data,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
        return result.stdout.decode().strip()

    def tree(self, files: dict) -> str:
        # Object IDs depend only on content. Reuse trees already written to this
        # fixture, including unchanged subtrees in record-only candidates.
        key = tuple(sorted(files.items()))
        if key in self.trees:
            return self.trees[key]
        children = {}
        for path, value in files.items():
            head, separator, tail = path.partition("/")
            if separator:
                children.setdefault(head, {})[tail] = value
            else:
                children[head] = value
        entries = []
        for name, value in sorted(children.items()):
            if type(value) is dict:
                mode, kind, object_id = "040000", "tree", self.tree(value)
            else:
                mode, content = value
                kind, object_id = "blob", self.git("hash-object", "-w", "--stdin", data=content)
            entries.append(f"{mode} {kind} {object_id}\t{name}\0".encode())
        result = self.git("mktree", "-z", data=b"".join(entries))
        self.trees[key] = result
        return result

    def commit(self, files: dict, parent: str | None = None,
               second_parent: str | None = None) -> str:
        args = [argument for value in (parent, second_parent) if value for argument in ("-p", value)]
        return self.git("commit-tree", self.tree(files), *args, data=b"fixture\n")

    def candidate(self, value: dict, **extra: tuple[str, bytes]) -> str:
        return self.commit(dict(self.base_files, **extra, **{
            RECORD_PATH: ("100644", json.dumps(value).encode()),
        }), self.base)

    def promote(self, commit: str) -> None:
        self.git("update-ref", "HEAD", commit)
        self.git("update-ref", "refs/remotes/origin/main", commit)

    def validate(self, commit: str | None = None, version: str = VERSION) -> None:
        gate.validate_git_record(self.root, version, commit or self.tag)

    def subprocess_gate(self, script: Path | None = None) -> list[str]:
        """Command prefix for a child-process CLI run that attests through FakeGh."""
        script = Path(gate.__file__) if script is None else script
        return [*SUBPROCESS_GATE, str(Path(__file__).resolve().parent),
                str(script.parent), f"{self.base},{self.tag}"]

    def invoke_gate(self, args: list[str], *, input: bytes = b"", runner: object | None = None,
                    default_runner: bool = False) -> subprocess.CompletedProcess:
        # Exercise argument parsing, bounded stdin/file reads, real Git and exit
        # diagnostics in-process. Dedicated CLI tests retain process coverage.
        with io.TextIOWrapper(io.BytesIO(input), encoding="utf-8") as stdin, \
                mock.patch.object(sys, "stdin", stdin), \
                mock.patch.object(sys, "stdout", new_callable=io.StringIO) as stdout, \
                mock.patch.object(sys, "stderr", new_callable=io.StringIO) as stderr, \
                mock.patch.object(sys, "argv", [str(Path(gate.__file__)), *args]), \
                mock.patch.dict(os.environ, self.env, clear=True):
            try:
                if default_runner:
                    returncode = gate.main()
                else:
                    returncode = gate.main(runner=FakeGh((self.base, self.tag)) if runner is None else runner)
            except SystemExit as error:
                returncode = error.code
            return subprocess.CompletedProcess(args, returncode, stdout.getvalue().encode(),
                                               stderr.getvalue().encode())


class SmokeRecordTests(unittest.TestCase):
    def validate(self, report):
        return gate.validate_smoke_record(json.dumps(report).encode(), "smoke.json", VERSION, (COMMIT,))

    def test_honest_smoke(self):
        self.validate(smoke_record(VERSION, COMMIT))

    def test_windows_platform_qualification_is_mandatory(self):
        report = smoke_record(VERSION, COMMIT)
        report.pop("platform", None)
        with self.assertRaises(gate.GateError):
            self.validate(report)
        report = smoke_record(VERSION, COMMIT)
        report["schema"] = "luminumbra.smoke.v1"
        with self.assertRaisesRegex(gate.GateError, "schema"):
            self.validate(report)

    def test_other_or_malformed_platforms_are_refused(self):
        for platform in (None, {}, "Windows", {"system": "Windows"},
                         {"system": "Linux", "release": "6", "machine": "x86_64"},
                         {"system": "windows", "release": "11", "machine": "AMD64"},
                         {"system": "Windows", "release": "", "machine": "AMD64"},
                         {"system": "Windows", "release": 11, "machine": "AMD64"},
                         {"system": "Windows", "release": "11", "machine": None},
                         {"system": "Windows", "release": "11", "machine": "x" * 257}):
            with self.subTest(platform=platform), self.assertRaises(gate.GateError):
                report = smoke_record(VERSION, COMMIT)
                report["platform"] = platform
                self.validate(report)

    def test_claimed_pass_contradictions_are_rejected(self):
        cases = (
            ("steps.boot-menu", lambda r: r["steps"][0].update(status="fail", failure="nonzero-exit", exit_code=1)),
            ("unhealthy", lambda r: r["frames"]["records"][0].update(anomalous=True)),
            ("sun_elevation_min", lambda r: r["frames"].update(sun_elevation_min=0)),
            ("sun_elevation_max", lambda r: r["frames"].update(sun_elevation_max=0)),
            ("count", lambda r: r["frames"].update(count=96)),
            ("world-mismatch", lambda r: r["steps"][3]["evidence"]["phase"].update(world_hash="b" * 16)),
            ("id/order", lambda r: r["steps"].reverse()),
            ("duration_ms", lambda r: r["steps"][0].update(duration_ms=999999)),
            ("elapsed_ms", lambda r: r.update(elapsed_ms=1503000)),
            ("elapsed_ms", lambda r: r.update(elapsed_ms=0)),
            ("commit", lambda r: r.update(commit="f" * 40)),
            ("client.git_sha", lambda r: r["client"].update(git_sha="f" * 12)),
            ("client.version", lambda r: r["client"].update(version="1.2.3")),
            ("version_json", lambda r: r["steps"][0]["evidence"].update(version_json="")),
            ("UTF-8", lambda r: r["steps"][1]["evidence"].update(verdict_json="\ud800")),
            ("finite", lambda r: r.update(time_budget_seconds=10**1000)),
            ("exit_code", lambda r: r["steps"][0].update(exit_code=None)),
            ("keys", lambda r: r.update(extra=True)),
            ("keys", lambda r: r["steps"][0]["evidence"].update(extra=True)),
            ("keys", lambda r: r["frames"]["records"][0].update(extra=True)),
            ("four steps", lambda r: r["steps"].pop()),
            ("clean_quit", lambda r: r["steps"][0].update(clean_quit=False)),
            ("client.sha256", lambda r: r["client"].update(sha256="A" * 64)),
            ("client.size", lambda r: r["client"].update(size=True)),
            ("verdict_sha256", lambda r: r["frames"].update(verdict_sha256="b" * 64)),
            ("simulation_tick", lambda r: r["frames"]["records"][1].update(simulation_tick=0)),
            ("finite", lambda r: r["frames"]["records"][0].update(sun_elevation_degrees=1e309)),
            ("edited_chunk_ids", lambda r: r["steps"][2]["evidence"]["phase"].update(edited_chunk_ids=[True])),
            ("missing-artifact", lambda r: r["steps"][2]["evidence"].update(phase=None)),
            ("failure", lambda r: r.update(failure="forged failure")),
        )
        for field, mutate in cases:
            report = smoke_record(VERSION, COMMIT)
            mutate(report)
            with self.subTest(field=field), self.assertRaisesRegex(gate.GateError, field + "|invalid JSON constant"):
                self.validate(report)

    def test_native_verdict_is_cross_checked_instead_of_trusting_copied_frames(self):
        report = smoke_record(VERSION, COMMIT)
        raw = json.loads(report["steps"][1]["evidence"]["verdict_json"])
        raw["frame_records"][0]["frame_health_flags"]["anomalous"] = True
        report["steps"][1]["evidence"]["verdict_json"] = json.dumps(raw)
        report["frames"]["verdict_sha256"] = gate.hashlib.sha256(json.dumps(raw).encode()).hexdigest()
        with self.assertRaisesRegex(gate.GateError, "records contradict verdict"):
            self.validate(report)

    def test_directory_refuses_changed_opened_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "capture.json"
            path.write_text(json.dumps(verdict()), encoding="utf-8")
            identity = os.lstat(path)
            other = Path(directory) / "other.txt"
            other.write_text("replacement", encoding="utf-8")
            replacement = os.lstat(other)
            self.assertNotEqual(identity.st_ino, replacement.st_ino)
            original_lstat = os.lstat

            def swapped_verdict(target, **kwargs):
                # Only the verdict file's identity changes between lstat and open.
                if Path(target).name == "capture.json":
                    return replacement
                return original_lstat(target, **kwargs)

            with mock.patch.object(gate.os, "lstat", side_effect=swapped_verdict), \
                    self.assertRaisesRegex(gate.GateError, "same regular file"):
                gate.validate_native_verdicts(directory, VERSION, (COMMIT,))

    def test_directory_requires_smoke_and_capture_separately(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "capture.json").write_text(json.dumps(verdict()), encoding="utf-8")
            gate.validate_native_verdicts(root, VERSION, (COMMIT,))
            with self.assertRaisesRegex(gate.GateError, "requires smoke.json"):
                gate.validate_native_verdicts(root, VERSION, (COMMIT,), require_smoke=True)
            (root / "smoke.json").write_text(json.dumps(smoke_record(VERSION, COMMIT)), encoding="utf-8")
            gate.validate_native_verdicts(root, VERSION, (COMMIT,), require_smoke=True)
            (root / "duplicate.json").write_bytes((root / "smoke.json").read_bytes())
            with self.assertRaisesRegex(gate.GateError, "named smoke.json"):
                gate.validate_native_verdicts(root, VERSION, (COMMIT,), require_smoke=True)
            (root / "duplicate.json").unlink()
            (root / "capture.json").unlink()
            with self.assertRaisesRegex(gate.GateError, "no capture verdicts"):
                gate.validate_native_verdicts(root, VERSION, (COMMIT,))
            (root / "capture.json").write_text(json.dumps(verdict()), encoding="utf-8")
            failed = smoke_record(VERSION, COMMIT)
            failed["steps"][3].update(status="fail", failure="world-mismatch")
            failed["steps"][3]["evidence"]["phase"]["world_hash"] = "b" * 16
            failed.update(result="world-mismatch", failure="reload: world-mismatch")
            self.validate(failed)
            (root / "smoke.json").write_text(json.dumps(failed), encoding="utf-8")
            with self.assertRaisesRegex(gate.GateError, "result is not pass"):
                gate.validate_native_verdicts(root, VERSION, (COMMIT,), require_smoke=True)
            (root / "smoke.json").write_text(json.dumps(verdict()), encoding="utf-8")
            with self.assertRaisesRegex(gate.GateError, "smoke schema"):
                gate.validate_native_verdicts(root, VERSION, (COMMIT,))


class GitTests(_GitFixture, unittest.TestCase):
    def test_notes_at_candidate_must_be_regular_bounded_utf8_for_rc_and_final(self):
        for version in (VERSION, VERSION + "-rc.1"):
            path = f"docs/release-notes-v{version}.md"
            for entry in (None, ("120000", b"shipping.txt"), ("100644", b"x" * 125001),
                          ("100644", b"\xff"), ("100644", b" \n"), ("100644", b"Ready\n")):
                with self.subTest(version=version, entry=None if entry is None else (entry[0], len(entry[1]))):
                    files = dict(self.base_files)
                    files.pop(path, None)
                    if entry is not None:
                        files[path] = entry
                    commit = self.commit(files)
                    if entry == ("100644", b"Ready\n"):
                        gate.validate_committed_notes(self.root, version, commit)
                    else:
                        with self.assertRaisesRegex(gate.GateError, re.escape(path)):
                            gate.validate_committed_notes(self.root, version, commit)


    def test_version_verdicts_may_be_committed_alongside_gate_record(self):
        directory = f"docs/release-gates/verdicts/v{VERSION}"
        files = dict(self.base_files, **{
            RECORD_PATH: ("100644", json.dumps(record(self.base)).encode()),
            f"{directory}/timelapse.json": ("100644", json.dumps(verdict(self.base)).encode()),
            f"{directory}/smoke.json": ("100644", json.dumps(smoke_record(VERSION, self.base)).encode()),
        })
        candidate = self.commit(files, self.base)
        self.promote(candidate)
        self.validate(candidate)

    def test_verdict_tree_allowance_is_limited_to_direct_version_json(self):
        for path in ("docs/release-gates/verdicts/v1.2.3/capture.json",
                     f"docs/release-gates/verdicts/v{VERSION}/nested/capture.json",
                     f"docs/release-gates/verdicts/v{VERSION}/notes.txt",
                     "docs/release-gates/verdicts/README.md"):
            with self.subTest(path=path):
                files = dict(self.base_files, **{
                    RECORD_PATH: ("100644", json.dumps(record(self.base)).encode()),
                    path: ("100644", b"{}"),
                })
                candidate = self.commit(files, self.base)
                self.promote(candidate)
                with self.assertRaisesRegex(gate.GateError, "outside"):
                    self.validate(candidate)

    def test_committed_native_evidence_refusals_are_read_only(self):
        for index in range(1, len(EXPECTED_IDS)):
            for evidence in ("issue #123", f"{'f' * 40} https://github.com/owner/repository/actions/runs/123"):
                value = record(self.base)
                value["gates"][index]["evidence"] = evidence
                candidate = self.candidate(value)
                self.promote(candidate)
                before = self.git("show-ref")
                with self.subTest(index=index, evidence=evidence), self.assertRaises(gate.GateError):
                    self.validate(candidate)
                self.assertEqual(self.git("show-ref"), before)
                self.assertFalse((self.root / ".git/index").exists())

    def test_release_candidate_record_validates_at_its_own_path(self):
        version = "9.8.7-rc.1"
        value = dict(record(self.base), version=version)
        candidate = self.commit(dict(self.base_files, **{
            f"docs/release-gates/v{version}.json": ("100644", json.dumps(value).encode()),
        }), self.base)
        self.promote(candidate)
        self.assertEqual(gate.validate_git_record(self.root, version, candidate), self.base)
        with self.assertRaisesRegex(gate.GateError, "development version"):
            gate.validate_git_record(self.root, "9.8.7-dev", candidate)
        with self.assertRaisesRegex(gate.GateError, "release version"):
            gate.validate_git_record(self.root, "9.8.7-beta.1", candidate)

    def test_git_arguments_survive_msys_brace_expansion(self):
        # MSYS2 runtimes brace-expand argv, so validator Git arguments must contain no braces.
        with mock.patch.object(gate.subprocess, "run", wraps=subprocess.run) as command:
            self.validate()
        self.assertTrue(command.call_args_list)
        for call in command.call_args_list:
            for argument in call.args[0]:
                self.assertNotRegex(argument, r"[{}]")

    def test_record_only_commit_promoted_at_tip_or_ancestor(self):
        self.validate()
        future = self.commit({"future.txt": ("100644", b"main advances")}, self.tag)
        self.git("update-ref", "refs/remotes/origin/main", future)
        self.validate()

    def test_tag_on_merged_second_parent_omitting_promotion_content_refuses(self):
        first_parent = self.commit({"shipping.txt": ("100644", b"promotion content\n")}, self.base)
        files = {"shipping.txt": ("100644", b"promotion content\n"),
                 RECORD_PATH: ("100644", json.dumps(record(self.base)).encode())}
        promotion = self.commit(files, first_parent, self.tag)
        self.git("update-ref", "refs/remotes/origin/main", promotion)
        self.assertTrue(self.git("diff", "--name-only", self.tag, promotion))
        self.git("merge-base", "--is-ancestor", self.tag, promotion)
        before = self.git("show-ref")
        with self.assertRaisesRegex(gate.GateError, "tag commit.*first-parent"):
            self.validate()
        self.assertEqual(self.git("show-ref"), before)
        self.assertFalse((self.root / ".git/index").exists())

    def test_tag_on_first_parent_promotion_merge_adding_only_record_is_allowed(self):
        files = dict(self.base_files, **{RECORD_PATH: ("100644", json.dumps(record(self.base)).encode())})
        promotion = self.commit(files, self.base, self.tag)
        self.promote(promotion)
        self.assertEqual(self.git("diff", "--name-only", self.base, promotion), RECORD_PATH)
        self.validate(promotion)

    def test_qualified_commit_on_merged_second_parent_refuses(self):
        qualified = self.commit(self.base_files, self.base)
        files = dict(self.base_files, **{RECORD_PATH: ("100644", json.dumps(record(qualified)).encode())})
        branch = self.commit(files, qualified)
        promotion = self.commit(files, self.base, branch)
        self.promote(promotion)
        self.git("merge-base", "--is-ancestor", qualified, promotion)
        with self.assertRaisesRegex(gate.GateError, "qualified_commit.*first-parent"):
            self.validate(promotion)

    def test_first_parent_scan_is_bounded_and_refuses_even_tip_match_on_overflow(self):
        with mock.patch.object(gate, "MAIN_HISTORY_LIMIT", 2):
            self.validate()
            future = self.commit(self.base_files, self.tag)
            self.promote(future)
            with self.assertRaisesRegex(gate.GateError, "history exceeds bound"):
                self.validate(future)
        with mock.patch.object(gate, "git", return_value=b"\n") as command:
            with self.assertRaises(gate.GateError):
                gate.main_first_parent_history(self.root)
            command.assert_called_once_with(self.root, "rev-list", "--first-parent",
                                            f"--max-count={gate.MAIN_HISTORY_LIMIT + 1}",
                                            "refs/remotes/origin/main")
        for output in (b"", b"0\n", f"{COMMIT}\n{COMMIT}\n".encode()):
            with self.subTest(output=output), mock.patch.object(gate, "git", return_value=output):
                with self.assertRaises(gate.GateError):
                    gate.main_first_parent_history(self.root)


class GitHistoryTests(_GitFixture, unittest.TestCase):
    def test_absent_record_even_with_worktree_file_refuses(self):
        self.promote(self.base)
        path = self.root / RECORD_PATH
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps(record(self.base)), encoding="utf-8")
        with self.assertRaisesRegex(gate.GateError, "missing committed"):
            self.validate(self.base)

    def test_worktree_cannot_override_committed_pending_record(self):
        pending = record(self.base)
        pending["gates"][0]["status"] = "pending"
        candidate = self.candidate(pending)
        self.promote(candidate)
        path = self.root / RECORD_PATH
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps(record(self.base)), encoding="utf-8")
        with self.assertRaisesRegex(gate.GateError, "has not passed"):
            self.validate(candidate)

    def test_tag_not_reachable_from_main_or_missing_main_refuses(self):
        self.git("update-ref", "refs/remotes/origin/main", self.base)
        with self.assertRaises(gate.GateError):
            self.validate()
        self.git("update-ref", "-d", "refs/remotes/origin/main")
        with self.assertRaises(gate.GateError):
            self.validate()

    def test_checkout_must_match_tag_and_inputs_cannot_be_revisions(self):
        self.git("update-ref", "HEAD", self.base)
        with self.assertRaisesRegex(gate.GateError, "checkout"):
            self.validate()
        for value in ("HEAD", "0", "a" * 39, "g" * 40):
            with self.subTest(value=value), self.assertRaises(gate.GateError):
                self.validate(value)
        for version in ("../9.8.7", "v9.8.7", "0", "9.8.7\n"):
            with self.subTest(version=version), self.assertRaises(gate.GateError):
                self.validate(version=version)

    def test_unrelated_descendant_and_missing_qualified_commits_refuse(self):
        unrelated = self.commit({"other.txt": ("100644", b"other")})
        descendant = self.commit(self.base_files, self.tag)
        for qualified in (unrelated, descendant, "f" * 40):
            candidate = self.candidate(record(qualified))
            self.promote(candidate)
            with self.subTest(qualified=qualified), self.assertRaises(gate.GateError):
                self.validate(candidate)

    def test_changes_additions_deletions_and_renames_outside_record_refuse(self):
        for files in (
            {"shipping.txt": ("100644", b"changed")},
            {"new.txt": ("100644", b"new")},
            {"docs/release-gates/v1.2.3.json": ("100644", b"{}")},
            {"shipping.txt": ("100755", b"qualified content\n")},
        ):
            candidate = self.candidate(record(self.base), **files)
            self.promote(candidate)
            with self.subTest(files=files), self.assertRaisesRegex(gate.GateError, "outside"):
                self.validate(candidate)
        for files in ({}, {"renamed.txt": self.base_files["shipping.txt"]}):
            files[RECORD_PATH] = ("100644", json.dumps(record(self.base)).encode())
            candidate = self.commit(files, self.base)
            self.promote(candidate)
            with self.subTest(files=files), self.assertRaisesRegex(gate.GateError, "outside"):
                self.validate(candidate)

    def test_symlink_oversized_and_malformed_committed_records_refuse(self):
        for mode, data in (("120000", b"shipping.txt"),
                           ("100644", b" " * (gate.RECORD_LIMIT + 1)),
                           ("100644", b"{")):
            candidate = self.commit(dict(self.base_files, **{RECORD_PATH: (mode, data)}), self.base)
            self.promote(candidate)
            with self.subTest(mode=mode, size=len(data)), self.assertRaises(gate.GateError):
                self.validate(candidate)

    def test_equal_qualified_commit_is_allowed(self):
        gate.validate_qualified_tree(self.root, self.tag, self.tag, RECORD_PATH)

    def test_rewriting_only_existing_record_is_allowed(self):
        self.base_files[RECORD_PATH] = ("100644", b"{}")
        self.base = self.commit(self.base_files, self.base)
        self.tag = self.candidate(record(self.base))
        self.promote(self.tag)
        self.validate()

    def test_submodule_changes_cannot_be_hidden_by_git_configuration(self):
        nested = self.git("mktree", data=b"")
        first = self.git("commit-tree", nested, data=b"first\n")
        second = self.git("commit-tree", nested, "-p", first, data=b"second\n")
        first_tree = self.git("mktree", data=f"160000 commit {first}\tdependency\n".encode())
        second_tree = self.git("mktree", data=f"160000 commit {second}\tdependency\n".encode())
        qualified = self.git("commit-tree", first_tree, data=b"qualified\n")
        changed = self.git("commit-tree", second_tree, "-p", qualified, data=b"changed\n")
        self.git("config", "diff.ignoreSubmodules", "all")
        with self.assertRaisesRegex(gate.GateError, "outside"):
            gate.validate_qualified_tree(self.root, qualified, changed, RECORD_PATH)

    def test_inherited_git_location_and_replace_objects_cannot_bypass_history(self):
        with mock.patch.dict(os.environ, {"GIT_DIR": str(self.root / "missing"),
                                          "GIT_WORK_TREE": str(self.root / "other")}):
            self.validate()
        candidate = self.candidate(record(self.base), **{"shipping.txt": ("100644", b"changed")})
        self.promote(candidate)
        self.git("replace", candidate, self.tag)
        with self.assertRaises(gate.GateError):
            self.validate(candidate)

    def test_broken_ambient_global_and_system_configuration_cannot_change_validation(self):
        home = self.root / "ambient home"
        xdg = home / ".config"
        (xdg / "git").mkdir(parents=True)
        broken = home / ".gitconfig"
        broken.write_text("[invalid configuration\n", encoding="utf-8")
        (xdg / "git/config").write_bytes(broken.read_bytes())
        before = self.git("show-ref")
        overrides = {"HOME": str(home), "USERPROFILE": str(home), "XDG_CONFIG_HOME": str(xdg),
                     "GIT_CONFIG_NOSYSTEM": "0", "GIT_CONFIG_SYSTEM": str(broken)}
        with mock.patch.dict(os.environ, overrides):
            # Show that Git really encounters the bad file without isolation.
            ambient = {key: value for key, value in os.environ.items()
                       if not key.startswith("GIT_")}
            result = subprocess.run(["git", "-C", str(self.root), "rev-parse", "HEAD^0"],
                                    env=ambient, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    check=False)
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertTrue(result.stderr)
            self.validate()
            # Exercise the publication caller's default root and stdin interface.
            script = self.root / "tools/release/validate_release_gates.py"
            script.parent.mkdir(parents=True)
            script.write_bytes(Path(gate.__file__).read_bytes())
            rules_path = self.root / "rules.json"
            rules_path.write_bytes(rule_stream(rules("Linux")))
            result = subprocess.run([
                *self.subprocess_gate(script), "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION,
                "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path), "--statuses", str(self.statuses_path),
                "--branch", str(self.branch_path),
            ], input=rule_stream(*pages(run(head_sha=self.tag))), cwd=home,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b"PASS", result.stdout)
            # Valid configuration must not hide changes to qualified content either.
            broken.write_text("[diff]\n\tignoreSubmodules = all\n", encoding="utf-8")
            (xdg / "git/config").write_bytes(broken.read_bytes())
            candidate = self.candidate(record(self.base), **{"shipping.txt": ("100644", b"changed")})
            with self.assertRaisesRegex(gate.GateError, "outside"):
                gate.validate_qualified_tree(self.root, self.base, candidate, RECORD_PATH)
        self.assertEqual(self.git("show-ref"), before)
        self.assertFalse((self.root / ".git/index").exists())


class CliTests(_GitFixture, unittest.TestCase):
    def test_waiting_exit_code_only_after_all_other_gates_pass(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux", "Windows")))
        args = ["--repo-root", str(self.root), "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID,
                "--version", VERSION, "--tag-commit", self.tag,
                "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path), "--waiting-exit-code", "3"]
        pending = run(head_sha=self.tag, status="in_progress", conclusion=None)
        success = run(2, "Windows", head_sha=self.tag)
        for runs, statuses, expected in (
                ([pending, success], [], 3),
                ([], [], 3),
                ([dict(pending, status="queued"), success], [], 3),
                ([run(head_sha=self.tag), success], [status(state="pending")], 3),
                ([pending, dict(success, conclusion="failure")], [], 1),
                ([dict(success, conclusion="failure"), pending], [], 1),
                ([pending, success], [status(state="error")], 1),
                ([dict(pending, status="unknown"), success], [], 1),
                ([run(head_sha=self.tag), success], [], 0)):
            with self.subTest(runs=runs, statuses=statuses):
                self.statuses_path.write_bytes(rule_stream(statuses))
                result = self.invoke_gate(args, input=rule_stream(*pages(*runs)))
                self.assertEqual(result.returncode, expected, result.stderr)
                if expected == 3:
                    self.assertIn(f"waiting for CI on {self.tag}".encode(), result.stderr)
                else:
                    self.assertNotIn(b"waiting for CI", result.stderr)
        (self.verdicts_path / "smoke.json").unlink()
        result = self.invoke_gate(args, input=rule_stream(*pages(pending, success)))
        self.assertEqual(result.returncode, 1)
        self.assertNotIn(b"waiting for CI", result.stderr)

    def test_pre_1_0_without_evidence_still_needs_ci_notes_and_the_commit(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        def invoke(version, conclusion="success", tag=self.tag):
            args = ["--repo-root", str(self.root), "--branch", str(self.branch_path),
                    "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID,
                    "--version", version, "--tag-commit", tag,
                    "--verdicts", str(self.root / "absent"), "--rules", str(rules_path),
                    "--statuses", str(self.statuses_path)]
            return self.invoke_gate(args, input=rule_stream(*pages(run(head_sha=self.tag, conclusion=conclusion))))
        with mock.patch.object(gate, "validate_committed_notes") as notes:
            result = invoke("0.9.9-rc.1")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b"not required before 1.0.0", result.stderr)
            notes.assert_called_once()
            self.assertEqual(invoke("0.9.9-rc.1", conclusion="failure").returncode, 1)
            self.assertEqual(invoke("0.9.9-rc.1", tag="0" * 40).returncode, 1)
            for version in ("1.0.0-rc.1", "1.0.0", "2.0.0"):
                result = invoke(version)
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"missing committed gate record", result.stderr)
        result = invoke("0.9.9-rc.1")
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"missing release notes", result.stderr)

    def test_partial_pre_1_0_evidence_is_never_waived(self):
        for path in ("docs/release-gates/v0.9.9.json", "docs/release-gates/verdicts/v0.9.9"):
            with mock.patch.object(gate, "git", return_value=b"100644 blob x\t" + path.encode() + b"\0"):
                self.assertFalse(gate.native_evidence_waived(self.root, "0.9.9", self.tag))
        with mock.patch.object(gate, "git", return_value=b""):
            self.assertTrue(gate.native_evidence_waived(self.root, "0.9.9", self.tag))
            self.assertFalse(gate.native_evidence_waived(self.root, "1.0.0", self.tag))

    def test_missing_committed_release_notes_blocks_cut_preflight(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root), "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID,
                "--version", VERSION, "--tag-commit", self.tag,
                "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        original = gate.git
        notes = f"docs/release-notes-v{VERSION}.md"
        # An untracked checkout copy must not substitute for a committed file.
        (self.root / "docs").mkdir(exist_ok=True)
        (self.root / notes).write_text("Uncommitted notes", encoding="utf-8")
        def missing_notes(root, *arguments):
            if arguments[0] == "ls-tree" and arguments[-1] == notes:
                return b""
            return original(root, *arguments)
        with mock.patch.object(gate, "git", side_effect=missing_notes):
            result = self.invoke_gate(args, input=rule_stream(*pages(run(head_sha=self.tag))))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(notes.encode(), result.stderr)

    def test_cli_success_and_refusals_are_read_only(self):
        rules_path, checks_path = self.root / "rules.json", self.root / "checks.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        checks_path.write_bytes(rule_stream({"total_count": 2, "check_runs": [
            run(1, head_sha=self.tag, conclusion="failure")
        ]}, {"total_count": 2, "check_runs": [
            run(2, head_sha=self.tag)
        ]}, links=(check_link(2, "next").replace(COMMIT, self.tag),
                   check_link(1, "prev").replace(COMMIT, self.tag))))
        args = [*self.subprocess_gate(), "--repo-root", str(self.root),
                "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path), "--statuses", str(self.statuses_path)]
        before = self.git("show-ref")
        result = subprocess.run(args, input=checks_path.read_bytes(), stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, env=self.env, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"PASS", result.stdout)
        result = subprocess.run([*args, "--checks", str(checks_path)], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, env=self.env, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        for checks in ("missing.json", str(checks_path)):
            if checks == str(checks_path):
                checks_path.write_text("[]", encoding="utf-8")
            result = subprocess.run([*args, "--checks", checks], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, env=self.env, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn(b"FAIL", result.stderr)
        for rules_input in ("-", str(self.root / "missing-rules.json")):
            result = subprocess.run([*args, "--rules", rules_input], input=b"",
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    env=self.env, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn(b"FAIL", result.stderr)
        self.assertEqual(self.git("show-ref"), before)
        self.assertFalse((self.root / ".git/index").exists())

    def test_cli_blocks_missing_or_failing_native_verdicts(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root), "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION,
                "--tag-commit", self.tag, "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        checks = rule_stream(*pages(run(head_sha=self.tag)))
        result = self.invoke_gate([*args, "--verdicts", str(self.verdicts_path)], input=checks)
        self.assertEqual(result.returncode, 0, result.stderr)
        saved_smoke = (self.verdicts_path / "smoke.json").read_bytes()
        (self.verdicts_path / "smoke.json").unlink()
        missing_smoke = self.invoke_gate([*args, "--verdicts", str(self.verdicts_path)], input=checks)
        self.assertEqual(missing_smoke.returncode, 1)
        self.assertIn(b"requires smoke.json", missing_smoke.stderr)
        (self.verdicts_path / "smoke.json").write_bytes(saved_smoke)
        # No directory argument, a missing directory and an empty directory all fail closed.
        empty = self.root / "empty-verdicts"
        empty.mkdir()
        for extra in ([], ["--verdicts", str(self.root / "absent")], ["--verdicts", str(empty)],
                      ["--verdicts", str(self.verdicts_path / "timelapse.json")]):
            with self.subTest(extra=extra):
                result = self.invoke_gate([*args, *extra], input=checks)
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"native verdict", result.stderr)
        for outcome in ("fail", "unmeasured"):
            with self.subTest(outcome=outcome):
                self.write_verdict("survey.json", verdict=outcome)
                result = self.invoke_gate([*args, "--verdicts", str(self.verdicts_path)], input=checks)
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"survey.json", result.stderr)

class CliRepositoryTests(_GitFixture, unittest.TestCase):
    def test_cli_requires_repository_and_refuses_foreign_links(self):
        rules_path = self.root / "rules.json"
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        links = (rule_link(2, "next"), rule_link(1, "prev"))
        rules_path.write_bytes(rule_stream(first, rules("Linux"), links=links))
        args = [*self.subprocess_gate(), "--repo-root", str(self.root),
                "--repository-id", REPOSITORY_ID,
                "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--branch", str(self.branch_path), "--statuses", str(self.statuses_path)]
        before = self.git("show-ref")
        for repository, expected in ((None, 2), ("foreign/repository", 1), ("owner/foreign", 1),
                                     ("owner/repository/extra", 1), ("OWNER/REPOSITORY", 0)):
            arguments = args if repository is None else [*args, "--repository", repository]
            result = subprocess.run(arguments, input=rule_stream(*pages(run(head_sha=self.tag))),
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=self.env, check=False)
            with self.subTest(repository=repository):
                self.assertEqual(result.returncode, expected, result.stderr)
                if repository is None:
                    self.assertIn(b"--repository", result.stderr)
                elif expected:
                    self.assertIn(b"FAIL", result.stderr)
                else:
                    self.assertIn(b"PASS", result.stdout)
                self.assertEqual(self.git("show-ref"), before)
                self.assertFalse((self.root / ".git/index").exists())

    def test_cli_requires_repository_id_and_binds_canonical_101_run_capture(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        first = {"total_count": 101, "check_runs": [run(index, head_sha=self.tag)
                                                    for index in range(1, 101)]}
        final = {"total_count": 101, "check_runs": [run(101, head_sha=self.tag)]}
        links = tuple(repository_id_link(check_link(page, relation)).replace(COMMIT, self.tag)
                      for page, relation in ((2, "next"), (1, "prev")))
        data = rule_stream(first, final, links=links)
        args = [*self.subprocess_gate(), "--repo-root", str(self.root),
                "--repository", REPOSITORY, "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path),
                "--rules", str(rules_path), "--branch", str(self.branch_path),
                "--statuses", str(self.statuses_path)]
        before = self.git("show-ref")
        for repository_id, expected in ((None, 2), ("999999", 1), ("", 1), ("0", 1), (REPOSITORY_ID, 0)):
            arguments = args if repository_id is None else [*args, "--repository-id", repository_id]
            result = subprocess.run(arguments, input=data, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, env=self.env, check=False)
            with self.subTest(repository_id=repository_id):
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertIn(b"--repository-id" if repository_id is None else b"FAIL" if expected else b"PASS",
                              result.stderr if expected else result.stdout)
                self.assertEqual(self.git("show-ref"), before)
                self.assertFalse((self.root / ".git/index").exists())

    def test_cli_pinned_app_and_later_rules_page_with_read_only_refusals(self):
        rules_path = self.root / "rules.json"
        first = [{"ruleset_id": index, "type": "required_signatures"} for index in range(1, 101)]
        later = rules("Windows")
        later[0]["parameters"]["required_status_checks"][0]["integration_id"] = 42
        next_link = rule_link(2, "next") + ", " + rule_link(2, "last")
        complete = rule_stream(first, later, links=(next_link, rule_link(1, "prev")))
        args = ["--repo-root", str(self.root),
                "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path), "--statuses", str(self.statuses_path)]
        before = self.git("show-ref")
        for rules_data, runs, expected in (
                (complete, [run(name="Windows", head_sha=self.tag, app={"id": 42})], 0),
                (complete, [run(name="Linux", head_sha=self.tag, app={"id": 42})], 1),
                (complete, [run(name="Windows", head_sha=self.tag, app={"id": 99})], 1),
                (complete, [run(name="Windows", head_sha=self.tag, app={"id": 42}, conclusion="failure"),
                            run(2, name="Windows", head_sha=self.tag, app={"id": 99})], 1),
                (rule_stream(first, links=(next_link,)), [run(head_sha=self.tag)], 1)):
            rules_path.write_bytes(rules_data)
            result = self.invoke_gate(args, input=rule_stream(*pages(*runs)))
            with self.subTest(expected=expected, runs=runs):
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertIn(b"PASS" if expected == 0 else b"FAIL",
                              result.stdout if expected == 0 else result.stderr)
                self.assertEqual(self.git("show-ref"), before)
                self.assertFalse((self.root / ".git/index").exists())


class ProtectionTests(_GitFixture, unittest.TestCase):
    def test_cli_status_results_and_incomplete_inputs_are_read_only(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root),
                "--branch", str(self.branch_path),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        first = [status(index, context=f"Other {index}") for index in range(1, 101)]
        next_link = status_link(2, "next", self.tag) + ", " + status_link(2, "last", self.tag)
        incomplete = rule_stream(first, links=(next_link,))
        complete = rule_stream(first, [status(101, state="failure")],
                               links=(next_link, status_link(1, "prev", self.tag)))
        before = self.git("show-ref")
        for statuses_data, runs, expected in (
                (rule_stream([status(state="failure")]), [run(head_sha=self.tag)], 1),
                (rule_stream([status()]), [], 0),
                (rule_stream([status(state="pending")]), [run(head_sha=self.tag)], 1),
                (rule_stream([status(1, state="failure"), status(2)]), [run(head_sha=self.tag)], 0),
                (rule_stream([status(2), status(1, state="failure")]), [run(head_sha=self.tag)], 0),
                (rule_stream([status()]), [run(head_sha=self.tag, conclusion="failure")], 1),
                (incomplete, [run(head_sha=self.tag)], 1),
                (complete, [run(head_sha=self.tag)], 1),
                (b"[]", [run(head_sha=self.tag)], 1),
                (rule_stream([]).replace(b"200 OK", b"403 Forbidden"), [run(head_sha=self.tag)], 1)):
            self.statuses_path.write_bytes(statuses_data)
            result = self.invoke_gate(args, input=rule_stream(*pages(*runs)))
            with self.subTest(statuses=statuses_data[-150:], runs=runs):
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertIn(b"PASS" if expected == 0 else b"FAIL",
                              result.stdout if expected == 0 else result.stderr)
                self.assertEqual(self.git("show-ref"), before)
                self.assertFalse((self.root / ".git/index").exists())
        for statuses_input in ("-", str(self.root / "missing-statuses.json")):
            result = self.invoke_gate([*args, "--statuses", statuses_input],
                                      input=rule_stream(*pages(run(head_sha=self.tag))))
            self.assertEqual(result.returncode, 1)
            self.assertIn(b"FAIL", result.stderr)
        result = self.invoke_gate(args[:-2], input=rule_stream(*pages(run(head_sha=self.tag))))
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"--statuses", result.stderr)
        self.assertEqual(self.git("show-ref"), before)
        self.assertFalse((self.root / ".git/index").exists())

    def test_cli_classic_protection_merge_bindings_and_malformed_inputs(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root),
                "--repository", REPOSITORY, "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag, "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        bound = branch("Windows", checks=[{"context": "Windows", "app_id": 42}])
        before = self.git("show-ref")
        for response, extra_runs, expected in (
                (branch(enabled=False, level="off"), [], 0),
                (branch("Windows", enabled=False), [], 0),
                (branch("Windows", level="off"), [], 0),
                (branch("Windows"), [], 1),
                (branch("Windows"), [run(2, "Windows")], 0),
                (bound, [run(2, "Windows", app={"id": 99})], 1),
                (bound, [run(2, "Windows", app={"id": 42})], 0),
                (None, [], 1), ({"protected": True}, [], 1),
                ({"protected": True, "protection": {"enabled": False}}, [], 1)):
            self.branch_path.write_text(json.dumps(response), encoding="utf-8")
            result = self.invoke_gate([*args, "--branch", str(self.branch_path)],
                                      input=rule_stream(*pages(run(head_sha=self.tag), *[
                                          dict(item, head_sha=self.tag) for item in extra_runs])))
            with self.subTest(response=response, runs=extra_runs):
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertIn(b"PASS" if expected == 0 else b"FAIL",
                              result.stdout if expected == 0 else result.stderr)
        for data in (b"", b"{", b'{"protected":false,"protected":false}',
                     b" " * (gate.RULES_LIMIT + 1)):
            self.branch_path.write_bytes(data)
            result = self.invoke_gate([*args, "--branch", str(self.branch_path)],
                                      input=rule_stream(*pages(run(head_sha=self.tag))))
            with self.subTest(data=data[:50]):
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"FAIL", result.stderr)
        for branch_input in ("-", str(self.root / "missing-branch.json")):
            result = self.invoke_gate([*args, "--branch", branch_input], input=b"")
            self.assertEqual(result.returncode, 1)
            self.assertIn(b"FAIL", result.stderr)
        result = self.invoke_gate(args, input=b"")
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"--branch", result.stderr)
        self.assertEqual(self.git("show-ref"), before)
        self.assertFalse((self.root / ".git/index").exists())


class ProvenanceTests(_GitFixture, unittest.TestCase):
    """Content checks cannot prove who wrote a record; only a verified attestation can."""

    def files(self) -> dict[str, bytes]:
        return {path.name: path.read_bytes() for path in sorted(self.verdicts_path.iterdir())}

    def provenance(self, runner, files=None):
        return gate.validate_native_provenance(self.root, VERSION, self.tag, self.base,
                                               self.files() if files is None else files,
                                               REPOSITORY, runner)

    def refuse(self, runner, pattern, files=None):
        with self.assertRaisesRegex(gate.GateError, pattern):
            self.provenance(runner, files)

    def test_attested_record_and_every_verdict_verify(self):
        runner = FakeGh((self.base, self.tag))
        self.assertEqual(self.provenance(runner), [f"v{VERSION}.json", "smoke.json", "timelapse.json"])
        record = gate.git_record_bytes(self.root, self.tag, VERSION)
        expected = [hashlib.sha256(record).hexdigest()] + [
            hashlib.sha256(data).hexdigest() for _, data in sorted(self.files().items())]
        self.assertEqual(runner.subjects, expected)
        for call in runner.calls:
            self.assertEqual(call[:3], ["gh", "attestation", "verify"])
            for flag, value in (("--repo", REPOSITORY),
                                ("--signer-workflow", f"{REPOSITORY}/{gate.RECORDS_WORKFLOW}"),
                                ("--cert-oidc-issuer", "https://token.actions.githubusercontent.com"),
                                ("--source-ref", "refs/heads/main"),
                                ("--predicate-type", "https://slsa.dev/provenance/v1")):
                self.assertEqual(call[call.index(flag) + 1], value)
        # The record and smoke are pinned to the qualified commit; verdicts may also name the tag.
        self.assertEqual(runner.calls[0][runner.calls[0].index("--source-digest") + 1], self.base)
        self.assertNotIn("--source-digest", runner.calls[2])

    def test_unrunnable_or_failing_verifier_is_a_named_refusal_never_a_pass(self):
        self.refuse(FakeGh(code=127, error="gh: not found"), "verifier unavailable")
        self.refuse(FakeGh(code=124), "timed out")
        self.refuse(FakeGh(code=1, error="Error: no attestations found"), "no verified attestation for gate record")
        self.refuse(FakeGh(code=1, error="dial tcp: lookup api.github.com: no such host"), "gh exit 1")
        self.refuse(FakeGh(output="not json"), "no result")
        self.refuse(FakeGh(output="[]"), "no result")
        self.refuse(FakeGh(output="{}"), "no result")
        self.refuse(FakeGh(output="[1, 2]"), "not from")
        self.refuse(FakeGh(output='[{"verificationResult": {}}]'), "not from")

    def test_attestation_must_come_from_this_repositorys_records_workflow(self):
        for workflow in (".github/workflows/ci.yml", ".github/workflows/release-records.yml.evil",
                         ".github/workflows/Release-Records.yml"):
            with self.subTest(workflow=workflow):
                self.refuse(FakeGh((self.base, self.tag), workflow=workflow), "not from")
        self.refuse(FakeGh((self.base, self.tag), repository="attacker/repository"), "not from")
        # The repository owner and name are case-insensitive on GitHub.
        self.provenance(FakeGh((self.base, self.tag), repository="OWNER/Repository"))

    def test_attestation_must_come_from_the_trusted_ref(self):
        for ref in ("refs/heads/feature", "refs/tags/v9.8.7", "refs/pull/example/merge", "main"):
            with self.subTest(ref=ref):
                self.refuse(FakeGh((self.base, self.tag), ref=ref), "not from")

    def test_attestation_must_name_the_qualified_commit(self):
        other = "f" * 40
        self.refuse(FakeGh((other,)), "no verified attestation")
        # The record and smoke belong to the qualified commit, not the record-only tag commit.
        self.refuse(FakeGh((self.tag,)), "no verified attestation")
        # A gh that ignored the source-digest pin would still be caught by the exact re-check.
        self.refuse(FakeGh(output=json.dumps([FakeGh().result("0" * 64, other)])), "not from")
        # A capture made after the record-only tag change may be attested at the tag commit.
        runner = FakeGh((self.base, self.tag))
        self.provenance(runner, {"smoke.json": self.files()["smoke.json"]})
        smoke_only = FakeGh((self.tag,))
        with self.assertRaisesRegex(gate.GateError, "no verified attestation"):
            gate.validate_native_provenance(self.root, VERSION, self.tag, self.base,
                                            {"smoke.json": self.files()["smoke.json"]}, REPOSITORY, smoke_only)

    def test_attestation_must_cover_the_exact_bytes(self):
        self.refuse(FakeGh((self.base, self.tag), digest="0" * 64), "not from")
        self.refuse(FakeGh((self.base, self.tag), predicate="https://spdx.dev/Document/v2.3"), "not from")
        # Attested bytes, then a different (still valid-looking) verdict: the digest no longer matches.
        attested = self.files()
        runner = FakeGh((self.base, self.tag))
        self.provenance(runner, attested)
        forged = dict(attested, **{"timelapse.json": attested["timelapse.json"] + b" "})
        replay = FakeGh((self.base, self.tag), digests=runner.subjects)
        self.refuse(replay, "native verdict timelapse.json", forged)

    def test_forged_record_without_attestation_is_not_counted_by_the_cli(self):
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root), "--branch", str(self.branch_path), "--repository", REPOSITORY,
                "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag,
                "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        checks = rule_stream(*pages(run(head_sha=self.tag)))
        self.assertEqual(self.invoke_gate(args, input=checks).returncode, 0)
        for runner, text in ((FakeGh(code=1, error="no attestations found"), b"no verified attestation"),
                             (FakeGh(code=127, error="gh missing"), b"verifier unavailable"),
                             (FakeGh((self.base, self.tag), workflow=".github/workflows/ci.yml"), b"not from")):
            with self.subTest(text=text):
                result = self.invoke_gate(args, input=checks, runner=runner)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(text, result.stderr)
                self.assertNotIn(b"PASS", result.stdout)

    def test_default_runner_without_gh_refuses_a_content_valid_record(self):
        # Black-box detector: the stock CLI with no runner injected, and gh not runnable.
        rules_path = self.root / "rules.json"
        rules_path.write_bytes(rule_stream(rules("Linux")))
        args = ["--repo-root", str(self.root), "--branch", str(self.branch_path), "--repository", REPOSITORY,
                "--repository-id", REPOSITORY_ID, "--version", VERSION, "--tag-commit", self.tag,
                "--verdicts", str(self.verdicts_path), "--rules", str(rules_path),
                "--statuses", str(self.statuses_path)]
        real = subprocess.run

        def without_gh(argv, *positional, **keywords):
            if argv[0] == "gh":
                raise FileNotFoundError("gh")
            return real(argv, *positional, **keywords)

        with mock.patch.object(gate.subprocess, "run", side_effect=without_gh):
            result = self.invoke_gate(args, input=rule_stream(*pages(run(head_sha=self.tag))),
                                      default_runner=True)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(b"FAIL", result.stderr)
        self.assertNotIn(b"PASS", result.stdout)

    def test_stock_runner_maps_process_failures_to_refusal_codes(self):
        runner = gate.GhRunner()
        with mock.patch.object(gate.subprocess, "run", side_effect=FileNotFoundError("gh")):
            self.assertEqual(runner.run(["gh"])[0], 127)
        with mock.patch.object(gate.subprocess, "run",
                               side_effect=subprocess.TimeoutExpired("gh", gate.ATTESTATION_TIMEOUT)):
            self.assertEqual(runner.run(["gh"])[0], 124)
        done = subprocess.CompletedProcess(["gh"], 0, stdout=b"[]", stderr=b"")
        with mock.patch.object(gate.subprocess, "run", return_value=done) as command:
            self.assertEqual(runner.run(["gh", "x"]), (0, "[]", ""))
        self.assertEqual(command.call_args.kwargs["timeout"], gate.ATTESTATION_TIMEOUT)

    def test_content_only_validation_still_works_offline_for_the_record_producers(self):
        # The producing workflows validate content before an attestation can exist.
        names = gate.validate_native_verdicts(self.verdicts_path, VERSION, (self.base, self.tag),
                                              require_smoke=True)
        self.assertEqual(names, ["smoke.json", "timelapse.json"])


class WiringTests(unittest.TestCase):
    def test_ctest_and_python_plan_registration(self):
        sys.path.insert(0, str(ROOT / "tools/ci"))
        import ci_paths
        path = "tools/release/test_validate_release_gates.py"
        self.assertIn(path, ci_paths.PYTHON_TESTS)
        self.assertIn((path,), ci_paths.python_test_commands(ROOT))
        self.assertIn("tools/release/validate_release_gates.py", ci_paths.PYTHON_MODULES)
        self.assertTrue(ci_paths.needs_cpp("tools/release/validate_release_gates.py"))
        cmake = (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME ReleaseGatesScriptContract\n', cmake)
        self.assertIn('"${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py"', cmake)
        # Positional unittest class selectors keep the default Python plan's
        # full discovery, while bounding each CTest entry's Windows startup cost.
        registrations = re.findall(
            r'add_test\(\s+NAME (ReleaseGates\w+)\s+'
            r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B\s+'
            r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/release/test_validate_release_gates.py"\s+([^)]*)\)',
            cmake)
        expected = {
            "ReleaseGatesScriptContract": "RecordTests ApiTests StatusTests GitCommandTests WiringTests SmokeRecordTests",
            "ReleaseGatesGitContract": "GitTests",
            "ReleaseGatesGitHistoryContract": "GitHistoryTests",
            "ReleaseGatesCliContract": "CliTests",
            "ReleaseGatesCliRepositoryContract": "CliRepositoryTests",
            "ReleaseGatesProvenanceContract": "ProvenanceTests",
            "ReleaseGatesProtectionContract": "ProtectionTests",
        }
        self.assertEqual(len(registrations), len(expected))
        self.assertEqual(dict(registrations), expected)

        def collect_ids(suite):
            for item in suite:
                if isinstance(item, unittest.TestSuite):
                    yield from collect_ids(item)
                else:
                    yield item.id()

        loader = unittest.defaultTestLoader
        module = sys.modules[__name__]
        registered = []
        for name, selectors in registrations:
            self.assertIn(f'set_tests_properties({name}\n'
                          '        PROPERTIES LABELS "release;tools" TIMEOUT 60)', cmake)
            registered.extend(collect_ids(loader.loadTestsFromNames(selectors.split(), module)))
        discovered = list(collect_ids(loader.loadTestsFromModule(module)))
        self.assertEqual(sorted(registered), sorted(discovered))
        self.assertEqual(len(registered), len(set(registered)))

    def test_ucrt64_guard_is_the_required_runaway_preparation_bound(self):
        # The UCRT64 gate ID names the horizon-preparation bound that the UCRT64 lane runs.
        source = (ROOT / "test/performance/initial_world_loading_perf_test.cpp").read_text(encoding="utf-8")
        limit = re.search(r"^constexpr double kRunawayPrepLimitMs = ([0-9.]+);$", source, re.MULTILINE)
        self.assertIsNotNone(limit)
        self.assertIn("EXPECT_LT(prep_ms, kRunawayPrepLimitMs);", source)
        ids = [item for item in gate.GATE_IDS if item.startswith("ucrt64-")]
        self.assertEqual(len(ids), 1)
        seconds = re.fullmatch(r"ucrt64-(\d+)-second-guard", ids[0])
        self.assertIsNotNone(seconds, ids[0])
        self.assertEqual(int(seconds[1]) * 1000, float(limit[1]))
        # Manual tests are excluded from the lane (-LE manual), so the target must stay unlabelled.
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        branch = cmake.split("_lum_gtest_target STREQUAL initial_world_loading_perf_test)", 1)[1]
        branch = branch.split("elseif(", 1)[0]
        self.assertIn("gtest_discover_tests(${_lum_gtest_target}", branch)
        self.assertNotIn("manual", branch.replace("# ", "").split("gtest_discover_tests", 1)[1])
        import importlib.util
        spec = importlib.util.spec_from_file_location("ctest_shards", ROOT / "tools/ci/ctest_shards.py")
        shards = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(shards)
        self.assertGreater(shards.PROFILES["ucrt64"][2], int(seconds[1]), "the per-test leash must outlast the guard")
        windows = (ROOT / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        self.assertIn("ctest_shards.py run --profile ucrt64", windows)

    def test_workflow_requires_gates_before_archive_and_publication(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        identity = workflow.index("      - name: Verify release identity and public tree")
        verification = workflow.index("      - name: Verify release gates")
        archive = workflow.index("      - name: Build source archive, SBOM, and checksums")
        publication = workflow.index("      - name: Create source-only GitHub release")
        self.assertLess(identity, verification)
        self.assertLess(verification, archive)
        self.assertLess(archive, publication)
        step = workflow[verification:archive]
        self.assertNotIn("continue-on-error", step)
        self.assertNotIn("if:", step)
        for text in ("set -euo pipefail", "git fetch --no-tags origin +refs/heads/main:refs/remotes/origin/main",
                     'git rev-parse "${GITHUB_REF_NAME}^{commit}"',
                     'gh api --include --paginate "repos/${GITHUB_REPOSITORY}/rules/branches/main?per_page=100"',
                     'gh api "repos/${GITHUB_REPOSITORY}/branches/main" > "${RUNNER_TEMP}/release-branch.json"',
                     'gh api --include --paginate "repos/${GITHUB_REPOSITORY}/commits/${tag_commit}/statuses?per_page=100" > "${RUNNER_TEMP}/release-statuses.json"',
                     'gh api --include --paginate "repos/${GITHUB_REPOSITORY}/commits/${tag_commit}/check-runs?filter=all&per_page=100" |',
                     "python3 -I -B tools/release/validate_release_gates.py",
                     '--repository "${GITHUB_REPOSITORY}"',
                     'RELEASE_REPOSITORY_ID: ${{ github.repository_id }}',
                     '--repository-id "$RELEASE_REPOSITORY_ID"',
                     '--version "$RELEASE_VERSION" --tag-commit "$tag_commit"',
                     '--rules "${RUNNER_TEMP}/release-rules.json"',
                     '--branch "${RUNNER_TEMP}/release-branch.json"',
                     '--statuses "${RUNNER_TEMP}/release-statuses.json"',
                     '--verdicts "docs/release-gates/verdicts/v${RELEASE_VERSION}"'):
            self.assertIn(text, step)
        self.assertNotIn("--slurp", step)
        self.assertIn("fetch-depth: 0", workflow[:verification])

    def test_platform_checksum_manifests_include_package_and_spdx(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        self.assertIn("sha256sum luminumbra-*.tar.gz luminumbra-linux.spdx.json > SHA256SUMS-linux",
                      workflow)
        self.assertIn("Get-FileHash -Path $archive.FullName, build/package/luminumbra-windows.spdx.json",
                      workflow)
        self.assertIn("$([System.IO.Path]::GetFileName($_.Path))", workflow)

    def test_every_release_create_path_is_draft_and_workflow_never_publishes(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        commands = [shlex.split(line.strip()) for line in workflow.splitlines()
                    if "gh release create " in line]
        self.assertEqual(len(commands), 1)
        for command in commands:
            with self.subTest(command=command):
                self.assertEqual(command[:3], ["gh", "release", "create"])
                self.assertIn("--draft", command)
                self.assertIn("--verify-tag", command)
                self.assertNotIn("--draft=false", command)
        self.assertIn("--notes-file", commands[0])
        self.assertNotIn("--generate-notes", commands[0])
        self.assertLess(workflow.index('release_notes.py "$notes"'), workflow.index("gh release create "))
        self.assertNotRegex(workflow, r"--draft(?:=|\s+)false\b")
        self.assertNotRegex(workflow, r"--latest\b")
        self.assertNotRegex(workflow, r"gh\s+release\s+edit\b")
        self.assertNotRegex(workflow, r"gh\s+api[^\n]*draft.*false")
        self.assertIn("/releases/generate-notes", workflow)
        release_commands = re.findall(r"gh\s+release\s+(\S+)", workflow)
        self.assertEqual(release_commands, ["create", "view", "upload"])

    def test_artifacts_and_attestations_support_draft_until_owner_publication(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        source, binaries = workflow.split("\n  binary-linux:\n", 1)
        creation = source.index("gh release create ")
        for action in ("actions/attest-build-provenance@", "actions/attest-sbom@"):
            self.assertLess(source.index(action), creation)
            self.assertEqual(binaries.count(action), 2)
        upload = workflow.split("\n  publish-binaries:\n", 1)[1]
        self.assertIn("needs: [source, binary-linux, binary-windows]", upload)
        self.assertIn("    permissions:\n      contents: write\n", upload)
        upload_step = upload.split("      - name: Attach binary packages\n", 1)[1]
        self.assertIn("        env:\n          GH_TOKEN: ${{ github.token }}\n"
                      "          GH_REPO: ${{ github.repository }}\n", upload_step)
        draft_query = 'is_draft=$(gh release view "$GITHUB_REF_NAME" --json isDraft --jq \'.isDraft\')'
        draft_guard = 'test "$is_draft" = true'
        upload_command = 'gh release upload "${GITHUB_REF_NAME}" dist/* --clobber'
        self.assertIn("        shell: bash\n        run: |\n          set -euo pipefail\n", upload_step)
        self.assertLess(upload_step.index(draft_query), upload_step.index(draft_guard))
        self.assertLess(upload_step.index(draft_guard), upload_step.index(upload_command))
        self.assertNotIn("verify_release.py", workflow)

    def test_source_job_has_only_required_permissions_including_checks_read(self):
        workflow = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        self.assertIn("\npermissions:\n  contents: read\n", workflow)
        source = workflow.split("\n  source:\n", 1)[1].split("\n  binary-linux:\n", 1)[0]
        permissions = source.split("    permissions:\n", 1)[1].split("    steps:\n", 1)[0]
        self.assertEqual(permissions, "      contents: write\n      checks: read\n"
                         "      statuses: read\n"
                         "      id-token: write\n      attestations: write\n")

    def test_documented_ids_match_validator_and_acceptance_link(self):
        documentation = (ROOT / "tools/release/README.md").read_text(encoding="utf-8")
        positions = [documentation.index(f'"id": "{name}"') for name in EXPECTED_IDS]
        self.assertEqual(positions, sorted(positions))
        acceptance = (ROOT / "docs/v0.3-acceptance.md").read_text(encoding="utf-8")
        self.assertIn('`tools/release/README.md` (section "Publication gate record")', acceptance)
        self.assertIn("## Publication gate record", documentation)
        self.assertNotIn('"id": "independent-release-verification"', documentation)
        self.assertNotIn("- independent release verification;", acceptance)
        self.assertIn("six pre-publication gates", documentation)
        self.assertIn("post-publication", documentation)
        self.assertIn("post-publication", acceptance)
        self.assertIn("gh api --include --paginate", documentation)
        self.assertIn("qualified_commit", documentation)
        self.assertIn("concrete record URL", documentation)
        self.assertIn("local paths", documentation)
        self.assertNotIn("docs/release-evidence/", documentation)
        for path in ("tools/release/README.md", "docs/v0.3-acceptance.md", "README.md"):
            text = (ROOT / path).read_text(encoding="utf-8")
            with self.subTest(path=path):
                self.assertIn("--branch", text)
                self.assertIn("classic", text)
                self.assertIn("draft", text)
                self.assertIn("owner", text)
                self.assertIn("evidence", text)
                self.assertIn("manually", text)
                self.assertIn("post-publication", text)


if __name__ == "__main__":
    # No selectors runs everything; CTest passes positional test class names.
    unittest.main()
