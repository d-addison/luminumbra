#!/usr/bin/env python3
"""Sweep completeness and real-capture detail-floor regressions."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import visual_critique as vc


SCRIPT = Path(vc.__file__).resolve()


class SweepGateTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        levels = np.random.default_rng(1553).integers(90, 121, (96, 128), dtype=np.uint8)
        self.rgb = np.repeat(levels[..., None], 3, axis=2)

    def sweep(self, names=("a", "b"), present=("a", "b")):
        cells = [dict(file=f"sweep/{name}.ppm", tod="noon", angle="yaw000",
                      weather="clear", season="summer", daytime=True, storm=False)
                 for name in names]
        (self.root / "world-visual-sweep-manifest.json").write_text(
            json.dumps({"cells": cells}), encoding="utf-8")
        png = self.root / "sweep" / "png"
        png.mkdir(parents=True)
        for name in present:
            Image.fromarray(self.rgb).save(png / f"{name}.png")
        return cells

    def strict(self, report, code):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            with self.assertRaises(SystemExit) as raised:
                vc._strict_exit(report)
        self.assertEqual(raised.exception.code, code)
        if code:
            self.assertIn("GATE FAIL (--strict):", errors.getvalue())
            self.assertNotIn("GATE PASS", output.getvalue())
        else:
            self.assertIn("GATE PASS", output.getvalue())
            self.assertEqual(errors.getvalue(), "")

    def test_complete_sweep_passes(self):
        names = tuple(f"cell{index:02d}" for index in range(48))
        cells = self.sweep(names=names, present=names)
        flags = vc.analyze_array(self.rgb, cells[0])["flags"]
        self.assertFalse(set(flags) & (vc.HARD_FLAGS | vc.FIDELITY_FLAGS), flags)
        report = vc.analyze(str(self.root))
        self.assertEqual(report["missing"], [])
        self.assertEqual(report["n_expected"], 48)
        self.assertEqual(report["n_cells"], 48)
        self.strict(report, 0)
        legacy = {key: value for key, value in report.items()
                  if key not in ("missing", "n_expected")}
        self.assertEqual(vc.md(report), vc.md(legacy))
        self.strict(legacy, 0)

    def test_model_detail_strict_gate_uses_integer_counts_for_each_camera_pass(self):
        cells = self.sweep(names=("reference",), present=("reference",))
        detail = dict(gbuffer=dict(lod_histogram=[0, 0, 0, 0, 8191], merged_proxies=1,
                                   visible_instances=8192, submitted_triangles=8192 * 600),
                      glass=dict(lod_histogram=[0, 0, 0, 1, 8], merged_proxies=1,
                                 visible_instances=10, submitted_triangles=8000))
        cells[0]["model_detail"] = detail

        def analyze():
            (self.root / "world-visual-sweep-manifest.json").write_text(
                json.dumps({"cells": cells}), encoding="utf-8")
            return vc.analyze(str(self.root))

        reference = analyze()
        self.strict(reference, 0)
        self.assertEqual(reference, analyze())
        detail["glass"]["submitted_triangles"] += 1
        self.strict(analyze(), 1)
        detail["glass"]["submitted_triangles"] -= 1
        detail["gbuffer"].update(lod_histogram=[0, 0, 0, 8192, 0], merged_proxies=0,
                                 submitted_triangles=8192 * 2400, over_budget=False)
        forced = analyze()
        self.assertEqual(forced["flag_counts"].get("TRIANGLES_PER_VISIBLE_INSTANCE"), 1)
        self.assertEqual(forced["cells"][0]["metrics"]["model_detail_over_budget"], ["gbuffer"])
        self.strict(forced, 1)
        detail["gbuffer"]["visible_instances"] *= 3
        with self.assertRaises(ValueError):
            analyze()

    def test_missing_image_fails(self):
        self.sweep(present=("a",))
        report = vc.analyze(str(self.root))
        self.assertEqual(report["missing"], ["b.png"])
        self.assertEqual(report["n_expected"], 2)
        self.assertEqual(report["n_cells"], 1)
        self.assertIn("## Missing images (1)", vc.md(report))
        self.assertIn("`b.png`", vc.md(report))
        self.strict(report, 1)

    def test_no_images_fails_and_preserves_manifest_order(self):
        self.sweep(names=("z", "a"), present=())
        report = vc.analyze(str(self.root))
        self.assertEqual(report["missing"], ["z.png", "a.png"])
        self.assertEqual(report["n_expected"], 2)
        self.assertEqual(report["n_cells"], 0)
        self.assertIn("No capture cells were analysed.", vc.md(report))
        self.assertLess(vc.md(report).index("`z.png`"), vc.md(report).index("`a.png`"))
        self.strict(report, 1)

    def test_empty_manifest_fails(self):
        self.sweep(names=(), present=())
        report = vc.analyze(str(self.root))
        self.assertEqual(report["missing"], [])
        self.assertEqual(report["n_expected"], 0)
        self.assertEqual(report["n_cells"], 0)
        self.assertIn("No capture cells were analysed.", vc.md(report))
        self.strict(report, 1)
        self.strict({"n_cells": 0}, 1)

    def test_blocking_flags_still_fail(self):
        self.sweep()
        Image.fromarray(np.zeros_like(self.rgb)).save(self.root / "sweep" / "png" / "a.png")
        report = vc.analyze(str(self.root))
        self.assertIn("DEAD_BLACK_FRAME", report["flag_counts"])
        self.strict(report, 1)

    def test_corrupt_image_is_not_reported_as_missing(self):
        self.sweep()
        (self.root / "sweep" / "png" / "b.png").write_bytes(b"invalid PNG")
        with self.assertRaises(OSError):
            vc.analyze(str(self.root))

    def test_cli_status_and_reports(self):
        self.sweep(present=("a",))
        for strict, code in ((True, 1), (False, 0)):
            with self.subTest(strict=strict):
                command = [sys.executable, "-I", "-B", str(SCRIPT), "analyze", str(self.root)]
                if strict:
                    command.append("--strict")
                result = subprocess.run(command, cwd=self.root, capture_output=True,
                                        text=True, check=False)
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)
                if strict:
                    self.assertIn("GATE FAIL (--strict):", result.stderr)
                report = json.loads((self.root / "objective-critique.json").read_text(encoding="utf-8"))
                self.assertEqual(report["missing"], ["b.png"])
                self.assertIn("`b.png`", (self.root / "objective-critique.md").read_text(encoding="utf-8"))
        Image.fromarray(self.rgb).save(self.root / "sweep" / "png" / "b.png")
        result = subprocess.run([sys.executable, "-I", "-B", str(SCRIPT), "analyze",
                                 str(self.root), "--strict"], cwd=self.root,
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("GATE PASS", result.stdout)


class DetailFloorCalibration(unittest.TestCase):
    def test_real_capture_margin_and_blur_bracket(self):
        # Native 3840x1600 down35 clear summer captures: 13 sweeps, 39 cells.
        # Blur values come from blurring real captures in output pixels. No real
        # blurry capture existed, so these measurements bracket rather than fit.
        healthy = {"dawn": (0.0692, 0.0790), "noon": (0.0598, 0.0611),
                   "dusk": (0.0545, 0.0555)}
        # Sigma 0, 0.5, 1, 1.5, 2, 3, 4, 6, 10 respectively.
        blurred = {
            "dawn": (0.0701, 0.0695, 0.0606, 0.0484, 0.0364, 0.0222, 0.0139, 0.0074, 0.0046),
            "noon": (0.0603, 0.0594, 0.0507, 0.0401, 0.0298, 0.0180, 0.0112, 0.0058, 0.0032),
            "dusk": (0.0549, 0.0548, 0.0506, 0.0416, 0.0333, 0.0218, 0.0146, 0.0088, 0.0061),
        }
        self.assertEqual(vc.T["fidelity_relative_detail_min"], 0.04)
        self.assertEqual(vc.T["raking_floor_scale"], {"dawn": 1.0, "noon": 0.86, "dusk": 1.0})
        for tod, (healthy_min, healthy_max) in healthy.items():
            with self.subTest(tod=tod):
                floor = vc.T["fidelity_relative_detail_min"] * vc.T["raking_floor_scale"][tod]
                self.assertGreaterEqual(healthy_min, 1.25 * floor)
                self.assertLess(healthy_max, 0.08)
                for score in blurred[tod][:4]:
                    self.assertGreater(score, floor)
                for score in blurred[tod][4:]:
                    self.assertLess(score, floor)


if __name__ == "__main__":
    unittest.main()
