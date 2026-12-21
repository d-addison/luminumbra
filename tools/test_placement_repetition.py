#!/usr/bin/env python3
"""Regression fixtures for the headless world placement gate."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import placement_repetition as placement


FIXTURE = Path(__file__).resolve().parents[1] / "test/fixtures/world_content/placements.json"


def scatter(x, z, yaw=0, part="fern", **fields):
    return dict(part=part, x=x, z=z, yaw_deg=yaw, **fields)


def world(rows):
    return {"side_m": 1000, "placements": rows}


def wallpaper():
    rows = []
    for x in range(50, 1000, 200):
        for z in range(50, 1000, 200):
            name = f"site_{x}_{z}"
            rows.extend((scatter(x, z, cluster=name), scatter(x + 2, z, 15, cluster=name),
                         scatter(x, z + 1, 90, "pebble", cluster=name)))
    return world(rows)


class PlacementTests(unittest.TestCase):
    def strict(self, path, expected):
        result = subprocess.run([sys.executable, "-I", "-B", placement.__file__, str(path),
                                 "--strict"], capture_output=True, encoding="utf-8", check=False)
        self.assertEqual(result.returncode, expected, result.stderr)
        return result.stdout

    def test_wallpaper_fails_all_three(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "wallpaper.json"
            path.write_text(json.dumps(wallpaper()), encoding="utf-8")
            output = self.strict(path, 1)
            self.assertEqual(output, self.strict(path, 1))
        report = json.loads(output)
        self.assertFalse(report["passed"])
        self.assertEqual(report["flags"], ["TIGHT_IDENTICAL_PLACEMENT", "DUPLICATE_CLUSTER",
                                           "UNIFORM_DENSITY"])
        metrics = report["metrics"]
        self.assertEqual(metrics["density_cv"], 0)
        self.assertEqual(metrics["nearest"][0]["nearest_m"], 2)
        self.assertTrue(metrics["duplicate_clusters"])

    def test_varied_world_passes(self):
        output = self.strict(FIXTURE, 0)
        self.assertEqual(output, self.strict(FIXTURE, 0))
        report = json.loads(output)
        self.assertTrue(report["passed"])
        self.assertEqual(report["flags"], [])
        metrics = report["metrics"]
        self.assertEqual(metrics["duplicate_clusters"], [])
        self.assertEqual(len(metrics["cell_counts"]), 25)
        self.assertIn(0, metrics["cell_counts"])
        self.assertGreater(metrics["density_cv"], 0.5)
        self.assertIn({"part": "fixture_oak", "yaw_bucket_deg": 0, "count": 3,
                       "nearest_m": 100}, metrics["nearest"])

    def test_part_yaw_wrap_and_spacing(self):
        rows = [scatter(0, 0, -360), scatter(0, 1, 30), scatter(1, 1, part="pebble"),
                scatter(3, 4, 389)]
        report = placement.analyze(world(rows))
        self.assertEqual(report["flags"], [])
        self.assertEqual([m["nearest_m"] for m in report["metrics"]["nearest"]], [5, None, None])
        rows.append(scatter(3, 4, 29))
        report = placement.analyze(world(rows))
        self.assertEqual(report["flags"], ["TIGHT_IDENTICAL_PLACEMENT"])
        self.assertEqual(report["metrics"]["nearest"][0]["nearest_m"], 0)

    def test_layout_order_orientation_and_euclidean_radius(self):
        rows = [scatter(5, 10, cluster="a"), scatter(7, 10, 45, "pebble", cluster="a"),
                scatter(307, 410, 48, "pebble", cluster="b"), scatter(305, 410, cluster="b")]
        report = placement.analyze(world(rows))
        self.assertEqual(report["flags"], ["DUPLICATE_CLUSTER"])
        self.assertEqual(report["metrics"]["duplicate_clusters"],
                         [{"clusters": ["a", "b"], "distance_m": 500}])
        self.assertEqual(report, placement.analyze(world(rows[::-1])))
        for field, value in (("x", 308), ("yaw_deg", 60), ("part", "grass_short")):
            changed = rows.copy()
            changed[2] = dict(rows[2], **{field: value})
            self.assertEqual(placement.analyze(world(changed))["flags"], [])
        for row in rows[2:]:
            row["z"] += 1
        self.assertEqual(placement.analyze(world(rows))["flags"], [])

    def test_nearly_uniform_counts(self):
        rows = [scatter(x, z + offset) for x in range(50, 1000, 200)
                for z in range(50, 1000, 200) for offset in (0, 20)]
        self.assertEqual(placement.analyze(world(rows[:-1]))["flags"], ["UNIFORM_DENSITY"])
        self.assertEqual(placement.analyze(world(rows[:-2]))["flags"], [])

    def test_invalid_world_cannot_pass(self):
        for fixture in (world([]), {"side_m": 500, "placements": [scatter(5, 5)]},
                        world([scatter(-1, 0)]), world([scatter(1, 1000)]),
                        world([scatter(0, 0, float("nan"))]), world([scatter(0, 0, cluster="a")])):
            with self.subTest(fixture=fixture), self.assertRaises(ValueError):
                placement.analyze(fixture)


if __name__ == "__main__":
    unittest.main()
