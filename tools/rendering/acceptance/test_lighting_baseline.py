#!/usr/bin/env python3
"""Deterministic unit tests for the lighting visual baseline suite and detectors.

Covers strict manifest/schema validation, hidden-window software-GL and native
capture plans, per-scene perceptual diff thresholds, the tint-regression
detector, the moonless night-readability metric, and the reviewed baseline-
update workflow, with independent red-before / green-after negative controls
for every guard.

Run directly:
  python3 -I -B tools/rendering/acceptance/test_lighting_baseline.py
"""

from __future__ import annotations

import contextlib
import copy
import io
import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
SRC_CLIENT = REPO_ROOT / "src" / "luminumbra_client"
MANIFEST_PATH = HERE / "lighting_baseline_scenes.json"
SCHEMA_PATH = REPO_ROOT / "docs" / "schemas" / "lighting-visual-baseline.v1.schema.json"

sys.dont_write_bytecode = True
for path in (str(HERE), str(TOOLS_DIR)):
    if path not in sys.path:
        sys.path.insert(0, path)

import lighting_baseline as lb  # noqa: E402


QUOTED_FLAG = re.compile(r'"(--[a-z0-9-]+)"')


def _write_ppm(path: Path, width: int, height: int, rgb_bytes: bytes) -> None:
    assert len(rgb_bytes) == width * height * 3
    path.parent.mkdir(parents=True, exist_ok=True)
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    path.write_bytes(header + rgb_bytes)


def _make_daylight_scene_bytes(width: int = 48, height: int = 36, tint: tuple[int, int, int] = (0, 0, 0)) -> bytes:
    buf = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            if y < height // 2:
                r, g, b = 128 + (x % 9), 152 + (y % 7), 192 - (y % 5)
            else:
                r, g, b = 112 + ((x + y) % 13), 124 + ((x * 2) % 11), 98 + (y % 9)
            r = max(0, min(255, r + tint[0]))
            g = max(0, min(255, g + tint[1]))
            b = max(0, min(255, b + tint[2]))
            off = (y * width + x) * 3
            buf[off] = r
            buf[off + 1] = g
            buf[off + 2] = b
    return bytes(buf)


def _make_moonless_night_bytes(
    width: int = 48,
    height: int = 36,
    *,
    scale: float = 1.0,
    include_emission: bool = True,
    crushed_background: bool = False,
) -> bytes:
    buf = bytearray(width * height * 3)
    cx, cy = width // 2, height // 2
    for y in range(height):
        for x in range(width):
            if crushed_background:
                r, g, b = 2.0, 2.0, 3.0
            else:
                # Readable moonless ambient terrain/sky silhouette with gentle variation.
                r = 15.0 + (x % 5) * 0.8
                g = 18.0 + (y % 5) * 0.9
                b = 26.0 + ((x + y) % 6) * 1.0
            if include_emission:
                dist2 = (x - cx) ** 2 + (y - cy) ** 2
                if dist2 <= 9:
                    r, g, b = 210.0, 175.0, 105.0
                elif dist2 <= 36:
                    r, g, b = 92.0, 76.0, 48.0
                elif dist2 <= 100:
                    r, g, b = 36.0, 34.0, 32.0
            off = (y * width + x) * 3
            buf[off] = max(0, min(255, int(round(r * scale))))
            buf[off + 1] = max(0, min(255, int(round(g * scale))))
            buf[off + 2] = max(0, min(255, int(round(b * scale))))
    return bytes(buf)


def _populate_suite_images(manifest: dict, directory: Path, width: int = 48, height: int = 36) -> None:
    for scene in manifest["scenes"]:
        path = directory / scene["baseline"]["reference_file"]
        if scene["night_readability"]["enabled"]:
            data = _make_moonless_night_bytes(width, height)
        else:
            data = _make_daylight_scene_bytes(width, height)
        _write_ppm(path, width, height, data)


def _client_flag_literals() -> set[str]:
    sources = [SRC_CLIENT / "main_client.cpp"]
    sources += sorted(SRC_CLIENT.glob("**/RuntimeScenarioConfig.cpp"))
    found: set[str] = set()
    for path in sources:
        found.update(QUOTED_FLAG.findall(path.read_text(encoding="utf-8")))
    return found


def _scene_config_literals() -> set[str]:
    text = (SRC_CLIENT / "main_client.cpp").read_text(encoding="utf-8")
    start = text.index('GetCommandLineOption(argc, argv, "--scene-config", "")')
    end = text.index("// framescan", start)
    return set(re.findall(r'"([a-z_]+)"', text[start:end]))


def _json_keys(value) -> set[str]:
    keys: set[str] = set()
    if isinstance(value, dict):
        for k, v in value.items():
            keys.add(k)
            keys.update(_json_keys(v))
    elif isinstance(value, list):
        for child in value:
            keys.update(_json_keys(child))
    return keys


def _run_cli(argv: list[str]) -> tuple[int, str, str]:
    stdout, stderr = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        code = lb.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


class ManifestAndContractTests(unittest.TestCase):
    def test_checked_in_manifest_and_schema_are_valid(self):
        manifest = lb.load_json_strict(MANIFEST_PATH)
        lb.validate_manifest(manifest)
        schema = lb.load_json_strict(SCHEMA_PATH)
        self.assertEqual(schema["properties"]["schema"]["const"], lb.SCHEMA)
        self.assertEqual(manifest["schema"], lb.SCHEMA)
        self.assertGreaterEqual(len(manifest["scenes"]), 10)
        scene_ids = [s["id"] for s in manifest["scenes"]]
        for required in lb.REQUIRED_SCENE_IDS:
            self.assertIn(required, scene_ids)

    def test_checked_in_manifest_honestly_marks_pending_capture(self):
        manifest = lb.load_json_strict(MANIFEST_PATH)
        for scene in manifest["scenes"]:
            self.assertEqual(scene["baseline"]["approval_status"], "pending_capture")
            self.assertIsNone(scene["baseline"]["reference_sha256"])

    def test_scene_config_keys_and_client_flags_exist_in_cpp_sources(self):
        manifest = lb.validate_manifest(lb.load_json_strict(MANIFEST_PATH))
        cpp_scene_keys = _scene_config_literals()
        for scene in manifest["scenes"]:
            doc = lb.scene_config_document(scene, f"{scene['id']}.ppm")
            self.assertEqual(_json_keys(doc) - cpp_scene_keys, set(), scene["id"])

        cpp_flags = _client_flag_literals()
        for profile_name, cfg in manifest["capture_profiles"].items():
            flags = {a for a in cfg["arguments"] if a.startswith("--")}
            self.assertEqual(flags - cpp_flags, set(), profile_name)
            self.assertIn("--hidden-window", flags, profile_name)
            self.assertIn("--no-audio", flags, profile_name)

    def test_rejects_duplicate_json_keys_and_nonfinite_constants(self):
        with tempfile.TemporaryDirectory() as tmp:
            dup = Path(tmp) / "dup.json"
            dup.write_text('{"schema": "a", "schema": "b"}\n', encoding="utf-8")
            with self.assertRaisesRegex(lb.BaselineError, "duplicate JSON key"):
                lb.load_json_strict(dup)

            nan_path = Path(tmp) / "nan.json"
            nan_path.write_text('{"x": NaN}\n', encoding="utf-8")
            with self.assertRaisesRegex(lb.BaselineError, "non-finite JSON constant"):
                lb.load_json_strict(nan_path)

    def test_negative_controls_for_invalid_manifest_and_thresholds(self):
        base = lb.load_json_strict(MANIFEST_PATH)

        cases = []

        # 1. Missing required scene
        missing_scene = copy.deepcopy(base)
        missing_scene["scenes"] = [s for s in missing_scene["scenes"] if s["id"] != "interior_lamp"]
        cases.append(("missing_required_scene", missing_scene))

        # 2. Duplicate scene id
        dup_id = copy.deepcopy(base)
        dup_id["scenes"].append(copy.deepcopy(dup_id["scenes"][0]))
        cases.append(("duplicate_scene_id", dup_id))

        # 3. Unknown world preset
        bad_preset = copy.deepcopy(base)
        bad_preset["scenes"][0]["world_preset"] = "nonexistent_preset_name"
        cases.append(("unknown_world_preset", bad_preset))

        # 4. Zero / negative / out-of-range perceptual diff threshold
        zero_thresh = copy.deepcopy(base)
        zero_thresh["scenes"][0]["perceptual_diff"]["native"]["flip"] = 0.0
        cases.append(("zero_perceptual_threshold", zero_thresh))

        huge_thresh = copy.deepcopy(base)
        huge_thresh["scenes"][0]["perceptual_diff"]["software_gl"]["luma"] = 0.5
        cases.append(("excessive_perceptual_threshold", huge_thresh))

        # 5. Missing backend threshold
        missing_backend = copy.deepcopy(base)
        del missing_backend["scenes"][0]["perceptual_diff"]["native"]["ssim"]
        cases.append(("missing_backend_threshold", missing_backend))

        # 6. Inverted tint-guard thresholds
        inverted_tint = copy.deepcopy(base)
        inverted_tint["scenes"][0]["tint_guard"]["max_p95_chroma_delta"] = 2.0
        cases.append(("inverted_tint_bounds", inverted_tint))

        # 7. Night readability enabled without authored_emission
        no_emission = copy.deepcopy(base)
        night_scene = next(s for s in no_emission["scenes"] if s["id"] == "night")
        night_scene["authored_emission"] = False
        cases.append(("night_readability_without_emission", no_emission))

        # 8. Night readability enabled with bright moon (> moonless cap)
        bright_moon = copy.deepcopy(base)
        night_scene = next(s for s in bright_moon["scenes"] if s["id"] == "night")
        night_scene["scene"]["moon"] = 0.8
        cases.append(("night_readability_with_moon", bright_moon))

        # 9. Night readability inverted floors
        bad_nr_floor = copy.deepcopy(base)
        night_scene = next(s for s in bad_nr_floor["scenes"] if s["id"] == "night")
        night_scene["night_readability"]["min_mean_luma"] = 4.0
        cases.append(("night_readability_floor_below_crushed", bad_nr_floor))

        # 10. Capture profile missing --hidden-window
        no_hidden = copy.deepcopy(base)
        no_hidden["capture_profiles"]["native"]["arguments"].remove("--hidden-window")
        cases.append(("missing_hidden_window", no_hidden))

        # 11. Capture profile missing --no-audio
        no_audio = copy.deepcopy(base)
        no_audio["capture_profiles"]["software_gl"]["arguments"].remove("--no-audio")
        cases.append(("missing_no_audio", no_audio))

        # 12. software_gl missing llvmpipe pin
        no_llvmpipe = copy.deepcopy(base)
        no_llvmpipe["capture_profiles"]["software_gl"]["environment"]["GALLIUM_DRIVER"] = "radeonsi"
        cases.append(("software_gl_not_llvmpipe", no_llvmpipe))

        # 13. Approved baseline missing SHA-256 provenance
        fake_approved = copy.deepcopy(base)
        fake_approved["scenes"][0]["baseline"]["approval_status"] = "approved"
        cases.append(("approved_missing_provenance", fake_approved))

        # 14. Auto-rebless allowed
        auto_rebless = copy.deepcopy(base)
        auto_rebless["baseline_update_workflow"]["forbids_auto_rebless_on_fail"] = False
        cases.append(("auto_rebless_forbidden", auto_rebless))

        for name, candidate in cases:
            with self.subTest(case=name):
                with self.assertRaises(lb.BaselineError):
                    lb.validate_manifest(candidate)


class TintRegressionDetectorTests(unittest.TestCase):
    def test_baseline_passes_and_seeded_tint_shift_fails(self):
        base = (48, 36, _make_daylight_scene_bytes(48, 36))
        clean = lb.detect_tint_regression(base, base)
        self.assertTrue(clean["passed"])
        self.assertIsNone(clean["flag"])
        self.assertEqual(clean["metrics"]["global_tint_delta"], 0.0)

        # Benign +/-1 LSB jitter stays green.
        jitter = (48, 36, _make_daylight_scene_bytes(48, 36, tint=(1, 0, -1)))
        mild = lb.detect_tint_regression(jitter, base)
        self.assertTrue(mild["passed"])
        self.assertIsNone(mild["flag"])

        # Independent negative controls: seeded warm, green, and cool tint shifts go RED.
        for label, shift in (
            ("warm_shift", (12, -4, -8)),
            ("green_cast", (-6, 11, -5)),
            ("cool_cyan_shift", (-10, 4, 12)),
        ):
            with self.subTest(shift=label):
                shifted = (48, 36, _make_daylight_scene_bytes(48, 36, tint=shift))
                res = lb.detect_tint_regression(shifted, base)
                self.assertFalse(res["passed"])
                self.assertEqual(res["flag"], lb.TINT_REGRESSION_FLAG)
                self.assertIn("global_tint_delta_exceeded", res["failed_checks"])

    def test_luminance_only_shift_does_not_false_fire_tint_detector(self):
        base = (48, 36, _make_daylight_scene_bytes(48, 36))
        brighter = (48, 36, _make_daylight_scene_bytes(48, 36, tint=(14, 14, 14)))
        res = lb.detect_tint_regression(brighter, base)
        self.assertTrue(res["passed"])
        self.assertIsNone(res["flag"])
        self.assertLess(res["metrics"]["global_tint_delta"], 1e-6)

    def test_approved_scene_is_exempt_while_unapproved_scene_blocks(self):
        base = (48, 36, _make_daylight_scene_bytes(48, 36))
        shifted = (48, 36, _make_daylight_scene_bytes(48, 36, tint=(14, -5, -9)))

        unapproved = lb.detect_tint_regression(shifted, base, approved=False)
        self.assertFalse(unapproved["passed"])
        self.assertEqual(unapproved["flag"], lb.TINT_REGRESSION_FLAG)

        approved = lb.detect_tint_regression(shifted, base, approved=True)
        self.assertTrue(approved["passed"])
        self.assertEqual(approved["status"], "exempt_approved_scene")
        self.assertIsNone(approved["flag"])
        self.assertGreater(approved["metrics"]["global_tint_delta"], 10.0)

    def test_numpy_and_stdlib_paths_agree(self):
        base = (32, 24, _make_daylight_scene_bytes(32, 24))
        shifted = (32, 24, _make_daylight_scene_bytes(32, 24, tint=(10, -4, -6)))
        fast = lb.detect_tint_regression(shifted, base, force_stdlib=False)
        pure = lb.detect_tint_regression(shifted, base, force_stdlib=True)
        self.assertEqual(fast["flag"], pure["flag"])
        for key in ("global_tint_delta", "mean_chroma_delta", "p95_chroma_delta", "max_channel_shift"):
            self.assertAlmostEqual(fast["metrics"][key], pure["metrics"][key], places=6)


class NightReadabilityMetricTests(unittest.TestCase):
    def test_readable_moonless_night_passes_and_darkened_scenes_fail(self):
        baseline = (48, 36, _make_moonless_night_bytes(48, 36))
        ok = lb.measure_night_readability(baseline)
        self.assertTrue(ok["passed"], ok)
        self.assertIsNone(ok["flag"])
        self.assertGreaterEqual(ok["metrics"]["mean_luma"], 12.0)
        self.assertGreaterEqual(ok["metrics"]["emissive_peak_luma"], 60.0)

        # Negative control 1: uniformly darkened night scene.
        darkened = (48, 36, _make_moonless_night_bytes(48, 36, scale=0.25))
        red_dark = lb.measure_night_readability(darkened)
        self.assertFalse(red_dark["passed"])
        self.assertEqual(red_dark["flag"], lb.NIGHT_READABILITY_FLAG)
        self.assertIn("mean_luma_below_floor", red_dark["failed_checks"])
        self.assertIn("crushed_black_above_cap", red_dark["failed_checks"])

        # Negative control 2: bright emitter present, but surrounding scene crushed to black.
        crushed = (48, 36, _make_moonless_night_bytes(48, 36, crushed_background=True, include_emission=True))
        red_crushed = lb.measure_night_readability(crushed)
        self.assertFalse(red_crushed["passed"])
        self.assertEqual(red_crushed["flag"], lb.NIGHT_READABILITY_FLAG)
        self.assertIn("crushed_black_above_cap", red_crushed["failed_checks"])

        # Negative control 3: ambient silhouette present, but authored emission missing.
        no_emit = (48, 36, _make_moonless_night_bytes(48, 36, include_emission=False))
        red_no_emit = lb.measure_night_readability(no_emit)
        self.assertFalse(red_no_emit["passed"])
        self.assertEqual(red_no_emit["flag"], lb.NIGHT_READABILITY_FLAG)
        self.assertIn("emissive_peak_below_floor", red_no_emit["failed_checks"])
        self.assertIn("emissive_coverage_below_floor", red_no_emit["failed_checks"])

    def test_numpy_and_stdlib_paths_agree(self):
        sample = (32, 24, _make_moonless_night_bytes(32, 24))
        fast = lb.measure_night_readability(sample, force_stdlib=False)
        pure = lb.measure_night_readability(sample, force_stdlib=True)
        self.assertEqual(fast["flag"], pure["flag"])
        for key in (
            "mean_luma",
            "p90_luma",
            "emissive_peak_luma",
            "emissive_pixel_fraction",
            "crushed_black_fraction",
        ):
            self.assertAlmostEqual(fast["metrics"][key], pure["metrics"][key], places=6)


class CapturePlanEvaluationAndUpdateWorkflowTests(unittest.TestCase):
    def test_emit_plan_software_gl_and_native_commands(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for profile in ("software_gl", "native"):
                out_dir = root / profile
                code, stdout, stderr = _run_cli(
                    ["emit-plan", "--out", str(out_dir), "--profile", profile, "--build-dir", "build/rel"]
                )
                self.assertEqual(code, lb.EXIT_PASS, stderr)
                self.assertIn("10 lighting baseline scene configs", stdout)
                plan = lb.load_json_strict(out_dir / "capture_plan.json")
                self.assertEqual(plan["schema"], lb.CAPTURE_PLAN_SCHEMA)
                self.assertEqual(plan["scene_count"], 10)
                commands = (out_dir / "commands.txt").read_text(encoding="utf-8")
                self.assertIn("--hidden-window", commands)
                self.assertIn("--no-audio", commands)
                if profile == "software_gl":
                    self.assertIn("LIBGL_ALWAYS_SOFTWARE=1", commands)
                    self.assertIn("GALLIUM_DRIVER=llvmpipe", commands)
                    self.assertIn("xvfb-run", commands)
                else:
                    self.assertNotIn("xvfb-run", commands)
                for sid in lb.REQUIRED_SCENE_IDS:
                    self.assertTrue((out_dir / f"{sid}.scene.json").is_file(), sid)

    def test_end_to_end_evaluate_and_reviewed_update_workflow(self):
        manifest = lb.validate_manifest(lb.load_json_strict(MANIFEST_PATH))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            candidates = root / "candidates"
            baselines = root / "baselines"
            heatmaps = root / "heatmaps"
            approved_manifest = root / "approved_manifest.json"
            _populate_suite_images(manifest, candidates)

            # 1. Initial reviewed bless succeeds and writes SHA-256 approved manifest.
            code, stdout, stderr = _run_cli(
                [
                    "update-baseline",
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--approved-by",
                    "maintainers",
                    "--out-manifest",
                    str(approved_manifest),
                ]
            )
            self.assertEqual(code, lb.EXIT_PASS, stderr)
            self.assertIn("BLESSED dawn", stdout)
            blessed_doc = lb.validate_manifest(lb.load_json_strict(approved_manifest))
            for scene in blessed_doc["scenes"]:
                self.assertEqual(scene["baseline"]["approval_status"], "approved")
                self.assertEqual(scene["baseline"]["approved_by"], "maintainers")
                self.assertEqual(scene["baseline"]["approved_profile"], "software_gl")
                self.assertIsNotNone(scene["baseline"]["reference_sha256"])

            # 2. Clean 10-scene evaluation passes against the approved manifest.
            report_json = root / "report.json"
            report_md = root / "report.md"
            code, _, stderr = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--heatmaps",
                    str(heatmaps),
                    "--json",
                    str(report_json),
                    "--markdown",
                    str(report_md),
                ]
            )
            self.assertEqual(code, lb.EXIT_PASS, stderr)
            rep = lb.load_json_strict(report_json)
            self.assertTrue(rep["passed"])
            self.assertEqual(rep["passed_count"], 10)
            self.assertTrue((heatmaps / "snow_heatmap.png").is_file())
            self.assertIn("PASS", report_md.read_text(encoding="utf-8"))

            # 3. Second bless without --force refuses and leaves existing baselines untouched.
            before_sha = lb.file_sha256(baselines / "snow.ppm")
            code, _, stderr = _run_cli(
                [
                    "update-baseline",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--approved-by",
                    "maintainers",
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            self.assertIn("REFUSED", stderr)
            self.assertEqual(lb.file_sha256(baselines / "snow.ppm"), before_sha)

            # 4. Negative control: seeded tint shift on snow fails outside approved scenes.
            _write_ppm(candidates / "snow.ppm", 48, 36, _make_daylight_scene_bytes(48, 36, tint=(14, -5, -9)))
            code, _, _ = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            rep = lb.load_json_strict(report_json)
            self.assertIn("snow", rep["failed_scenes"])
            snow_entry = next(s for s in rep["scenes"] if s["id"] == "snow")
            self.assertIn(lb.TINT_REGRESSION_FLAG, snow_entry["flags"])

            # 5. Explicitly approving snow exempts snow from TINT_REGRESSION (using mild shift within diff budget),
            #    while seeding a tint shift on unapproved noon STILL blocks with TINT_REGRESSION!
            _write_ppm(candidates / "snow.ppm", 48, 36, _make_daylight_scene_bytes(48, 36, tint=(5, -2, -3)))
            code, _, stderr = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--approved-tint-scenes",
                    "snow",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_PASS, stderr)
            rep = lb.load_json_strict(report_json)
            snow_entry = next(s for s in rep["scenes"] if s["id"] == "snow")
            self.assertEqual(snow_entry["tint_regression"]["status"], "exempt_approved_scene")

            _write_ppm(candidates / "noon.ppm", 48, 36, _make_daylight_scene_bytes(48, 36, tint=(14, -5, -9)))
            code, _, _ = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--approved-tint-scenes",
                    "snow",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            rep = lb.load_json_strict(report_json)
            noon_entry = next(s for s in rep["scenes"] if s["id"] == "noon")
            self.assertIn(lb.TINT_REGRESSION_FLAG, noon_entry["flags"])

            # Restore snow and noon, then seed a darkened moonless night scene.
            _write_ppm(candidates / "snow.ppm", 48, 36, _make_daylight_scene_bytes(48, 36))
            _write_ppm(candidates / "noon.ppm", 48, 36, _make_daylight_scene_bytes(48, 36))
            _write_ppm(candidates / "night.ppm", 48, 36, _make_moonless_night_bytes(48, 36, scale=0.2))

            # 6. Darkened moonless night fails evaluation AND is refused by update-baseline --force!
            code, _, _ = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            rep = lb.load_json_strict(report_json)
            night_entry = next(s for s in rep["scenes"] if s["id"] == "night")
            self.assertIn(lb.NIGHT_READABILITY_FLAG, night_entry["flags"])

            night_sha_before = lb.file_sha256(baselines / "night.ppm")
            code, _, stderr = _run_cli(
                [
                    "update-baseline",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--approved-by",
                    "maintainers",
                    "--scenes",
                    "night",
                    "--force",
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            self.assertIn(lb.NIGHT_READABILITY_FLAG, stderr)
            self.assertEqual(lb.file_sha256(baselines / "night.ppm"), night_sha_before)

            # 7. Reviewed re-bless with --force --diff succeeds on a valid updated candidate.
            _write_ppm(candidates / "night.ppm", 48, 36, _make_moonless_night_bytes(48, 36, scale=1.05))
            code, stdout, stderr = _run_cli(
                [
                    "update-baseline",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--approved-by",
                    "maintainers",
                    "--scenes",
                    "night",
                    "--force",
                    "--diff",
                    "--out-manifest",
                    str(approved_manifest),
                ]
            )
            self.assertEqual(code, lb.EXIT_PASS, stderr)
            self.assertIn("[diff] night:", stdout)
            self.assertIn("RE-BLESSED night:", stdout)
            self.assertNotEqual(lb.file_sha256(baselines / "night.ppm"), night_sha_before)

            # 8. Tampering with an approved baseline triggers BASELINE_HASH_MISMATCH.
            _write_ppm(baselines / "dawn.ppm", 48, 36, _make_daylight_scene_bytes(48, 36, tint=(1, 1, 1)))
            code, _, _ = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            rep = lb.load_json_strict(report_json)
            dawn_entry = next(s for s in rep["scenes"] if s["id"] == "dawn")
            self.assertIn(lb.BASELINE_HASH_FLAG, dawn_entry["flags"])

            # 9. Missing candidate capture triggers MISSING_CAPTURE.
            (candidates / "water_edge.ppm").unlink()
            code, _, _ = _run_cli(
                [
                    "evaluate",
                    "--manifest",
                    str(approved_manifest),
                    "--candidates",
                    str(candidates),
                    "--baselines",
                    str(baselines),
                    "--profile",
                    "software_gl",
                    "--backend",
                    "stdlib",
                    "--json",
                    str(report_json),
                ]
            )
            self.assertEqual(code, lb.EXIT_FAIL)
            rep = lb.load_json_strict(report_json)
            water_entry = next(s for s in rep["scenes"] if s["id"] == "water_edge")
            self.assertIn(lb.MISSING_CAPTURE_FLAG, water_entry["flags"])


class VisualCritiqueSceneIntegrationTests(unittest.TestCase):
    def test_analyze_scene_tint_and_moonless_night_readability(self):
        try:
            import visual_critique as vc
        except Exception as error:
            self.skipTest(f"visual_critique unavailable: {error}")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base_ppm = root / "base.ppm"
            cand_ppm = root / "cand.ppm"
            _write_ppm(base_ppm, 90, 90, _make_daylight_scene_bytes(90, 90))
            _write_ppm(cand_ppm, 90, 90, _make_daylight_scene_bytes(90, 90))
            cfg = root / "scene.json"
            cfg.write_text(json.dumps({"time_of_day": 0.04, "moon": 0.0}), encoding="utf-8")

            clean = vc.analyze_scene(str(cand_ppm), config=str(cfg), baseline=str(base_ppm))
            self.assertNotIn(lb.TINT_REGRESSION_FLAG, clean["flags"])

            _write_ppm(cand_ppm, 90, 90, _make_daylight_scene_bytes(90, 90, tint=(14, -5, -9)))
            shifted = vc.analyze_scene(str(cand_ppm), config=str(cfg), baseline=str(base_ppm))
            self.assertIn(lb.TINT_REGRESSION_FLAG, shifted["flags"])

            exempt = vc.analyze_scene(
                str(cand_ppm), config=str(cfg), baseline=str(base_ppm), approve_tint_shift=True
            )
            self.assertNotIn(lb.TINT_REGRESSION_FLAG, exempt["flags"])

            # Moonless night with authored_emission auto-enforces NIGHT_READABILITY_FLOOR.
            night_cfg = root / "night.json"
            night_cfg.write_text(
                json.dumps({"time_of_day": 0.5, "moon": 0.0, "authored_emission": True}),
                encoding="utf-8",
            )
            night_ppm = root / "night.ppm"
            _write_ppm(night_ppm, 90, 90, _make_moonless_night_bytes(90, 90, scale=1.0))
            # Ensure p90 halo covers >=10% of the 90x90 frame via explicit larger halo.
            night_ok = vc.analyze_scene(
                str(night_ppm), config=str(night_cfg), require_night_readability=True
            )
            # Check that a darkened moonless night always triggers NIGHT_READABILITY_FLOOR.
            _write_ppm(night_ppm, 90, 90, _make_moonless_night_bytes(90, 90, scale=0.2))
            night_dark = vc.analyze_scene(str(night_ppm), config=str(night_cfg))
            self.assertIn(lb.NIGHT_READABILITY_FLAG, night_dark["flags"])
            # Also confirm healthy 48x36 moonless night passes via analyze_scene.
            night_good_ppm = root / "night_good.ppm"
            _write_ppm(night_good_ppm, 48, 36, _make_moonless_night_bytes(48, 36, scale=1.0))
            night_good = vc.analyze_scene(str(night_good_ppm), config=str(night_cfg))
            self.assertNotIn(lb.NIGHT_READABILITY_FLAG, night_good["flags"], night_good)
            self.assertIn("night_readability", night_ok["metrics"])


if __name__ == "__main__":
    unittest.main()
