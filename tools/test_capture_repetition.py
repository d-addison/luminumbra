#!/usr/bin/env python3
"""Synthetic fixed-route fixtures for pixel repetition and strict exit status."""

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


H, W = 128, 192
FLAGS = {"LUMA_TILE_REPEAT", "SKY_SILHOUETTE_REPEAT", "PATCH_REPEAT"}


def frame(seed=42, defect=None):
    rng = np.random.default_rng(seed)
    heights = rng.integers(32, 56, W)
    if defect == "sky":
        heights = 35 + np.abs(np.arange(W) % 24 - 12)
    levels = np.where(np.arange(H)[:, None] < heights, 148, 76)
    levels[64:] = rng.integers(68, 132, (64, W))
    if defect == "tiles":
        # Keep contrast below the detailed-patch floor to isolate autocorrelation.
        tile = 100 + 7 * (-1) ** np.indices((11, 13)).sum(axis=0)
        levels[64:] = np.tile(tile, (6, 15))[:64, :W]
    if defect == "patch":
        # A local exposure shift and quantization noise rule out byte equality.
        noise = rng.integers(-1, 2, (16, 16))
        levels[96:112, 144:160] = levels[64:80, 16:32] + 8 + noise
    return np.repeat(levels[..., None], 3, axis=2).astype(np.uint8)


class CaptureTests(unittest.TestCase):
    def analyze(self, defect=None):
        rgb = frame(defect=defect)
        result = vc.analyze_array(rgb, {})
        self.assertEqual(result, vc.analyze_array(rgb, {}))
        json.dumps(result, allow_nan=False)
        return result["metrics"]["repetition"], FLAGS.intersection(result["flags"])

    def test_tiled_ground(self):
        metrics, flags = self.analyze("tiles")
        self.assertEqual(flags, {"LUMA_TILE_REPEAT"})
        for axis, period in (("x", 13), ("y", 11)):
            peak = metrics["luma_tiles"][axis]
            self.assertEqual(peak["lag_px"] % period, 0)
            self.assertGreater(peak["correlation"], 0.99)

    def test_repeated_skyline(self):
        metrics, flags = self.analyze("sky")
        self.assertEqual(flags, {"SKY_SILHOUETTE_REPEAT"})
        sky = metrics["sky_silhouette"]
        self.assertEqual(sum(sky["height_histogram"]), W)
        self.assertEqual(sky["lag_px"], 24)
        self.assertEqual(sky["correlation"], 1)
        down = vc.analyze_array(frame(defect="sky"), {"angle": "down35"})
        self.assertNotIn("SKY_SILHOUETTE_REPEAT", down["flags"])

    def test_local_patch(self):
        metrics, flags = self.analyze("patch")
        self.assertEqual(flags, {"PATCH_REPEAT"})
        match = metrics["patches"]
        self.assertGreater(match["correlation"], 0.995)
        self.assertLess(match["correlation"], 1)
        self.assertCountEqual(match["origins_px"], [[16, 64], [144, 96]])

    def test_shifted_patch(self):
        rgb = frame()
        # An interior contrast edge gives both copies the same landmark.
        rgb[84, 23:25] = [[60] * 3, [150] * 3]
        rgb[83:115, 113:145] = rgb[70:102, 10:42]
        result = vc.analyze_array(rgb, {})
        match = result["metrics"]["repetition"]["patches"]
        self.assertIn("PATCH_REPEAT", result["flags"])
        self.assertEqual(match["correlation"], 1)
        (x, y), (other_x, other_y) = sorted(match["origins_px"])
        self.assertEqual((other_x - x, other_y - y), (103, 13))

    def test_varied_detail_and_skyline(self):
        metrics, flags = self.analyze()
        self.assertFalse(flags)
        self.assertGreater(metrics["patches"]["count"], 30)
        self.assertLess(metrics["patches"]["correlation"], 0.8)
        self.assertLess(metrics["sky_silhouette"]["correlation"], 0.5)
        for peak in metrics["luma_tiles"].values():
            self.assertLess(peak["correlation"], 0.5)

    def test_flat_and_sloped_horizons_are_quiet(self):
        for h, w in ((8, 9), (128, 192)):
            for slope in (0, 0.1):
                plane = np.where(np.arange(h)[:, None] < h // 3 + slope * np.arange(w), 145, 80)
                metrics, flags = vc.capture_repetition.measure(plane)
                self.assertEqual(flags, [])
                self.assertEqual(metrics["patches"]["count"], 0)
                json.dumps(metrics, allow_nan=False)


class RouteTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for index, height in enumerate((19.1, 56, 19.1)):
            path = self.root / str(index)
            path.mkdir()
            scene = {"camera": {"pos": [8, height, 8], "yaw": 35, "pitch": -6, "fov": 110},
                     "time_of_day": 0.04, "weather": {"type": "none", "intensity": 0.0}}
            (path / "scene.json").write_text(json.dumps(scene), encoding="utf-8")

    def capture(self, index, defect=None):
        rgb = frame(seed=42 + index % 2, defect=defect)
        Image.fromarray(rgb).save(self.root / str(index) / "original.ppm")

    def strict(self, expected):
        result = subprocess.run([sys.executable, "-I", "-B", "-X", "utf8", vc.__file__, "route",
                                 str(self.root), "--strict"], capture_output=True,
                                encoding="utf-8", check=False)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return (self.root / "objective-critique.json").read_bytes()

    def test_copied_route_fails(self):
        for index, defect in enumerate(("tiles", "sky", "patch")):
            self.capture(index, defect)
        output = self.strict(1)
        self.assertEqual(output, self.strict(1))
        report = json.loads(output)
        self.assertEqual(report["flag_counts"], {flag: 1 for flag in FLAGS})
        self.assertEqual(len(report["defects"]), 3)
        scene = vc.analyze_scene(self.root / "2/original.ppm")
        self.assertIn("PATCH_REPEAT", scene["flags"])
        self.assertEqual(scene["metrics"]["repetition"],
                         report["cells"][2]["metrics"]["repetition"])

    def test_varied_route_passes_including_return(self):
        for index in range(3):
            self.capture(index)
        output = self.strict(0)
        self.assertEqual(output, self.strict(0))
        report = json.loads(output)
        self.assertEqual(report["flag_counts"], {})
        self.assertEqual([c["label"]["angle"] for c in report["cells"]],
                         ["ground", "elevated", "ground"])

    def test_missing_or_wrong_endpoint(self):
        self.capture(0)
        self.capture(2)
        self.assertEqual(json.loads(self.strict(1))["missing"], ["1/original.ppm"])
        self.capture(1)
        (self.root / "1/scene.json").write_text("{}", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "forest route"):
            vc.analyze_route(self.root)


if __name__ == "__main__":
    unittest.main()
