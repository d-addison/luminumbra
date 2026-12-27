"""The capture plan stands on surveyed ground, aims at the right subject, and refuses gaps."""
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mountain_capture_plan as plan  # noqa: E402


def point(x, y, z):
    return {"x": x, "y": y, "z": z}


REPORT = {
    "peaks": [{"camera_m": point(300, 90, 0), "position_m": point(100, 190, 0)}],
    "landmarks": {"examples": [
        {"start_m": point(0, 10, 0), "summit_m": point(0, 160, 500), "path_m": 520.0},
        {"start_m": point(900, 12, 0), "summit_m": point(900, 150, 800), "path_m": 840.0},
    ]},
    "passes": {"walkable_passes_listed": [{"position_m": point(-400, 80, 0), "prominence_m": 60}]},
}


class CapturePlan(unittest.TestCase):
    def test_every_view_exists_and_stands_on_surveyed_ground(self):
        made = plan.scenes(REPORT, Path("/shots"))
        self.assertEqual(tuple(made), plan.VIEWS)
        self.assertAlmostEqual(made["valley_floor"]["camera"]["pos"][1], 10 + plan.EYE_M)
        self.assertAlmostEqual(made["pass"]["camera"]["pos"][1], 80 + plan.EYE_M)
        self.assertAlmostEqual(made["summit"]["camera"]["pos"][1], 90)
        self.assertAlmostEqual(made["distant"]["camera"]["pos"][1], 12 + plan.HEIGHT_FOR_DISTANT_M)
        self.assertEqual(made["distant"]["camera"]["pos"][0], 900)  # the longest walk

    def test_valley_view_takes_the_lower_half_of_the_walks_and_distant_the_longest(self):
        walks = [
            {"start_m": point(x, 10 + x / 100, 0), "summit_m": point(x, 200, 500), "path_m": walk}
            for x, walk in ((0, 410.0), (100, 520.0), (200, 700.0), (300, 880.0))
        ]
        report = {**REPORT, "landmarks": {"examples": list(reversed(walks))}}
        made = plan.scenes(report, Path("/shots"))
        self.assertEqual(made["valley_floor"]["camera"]["pos"][0], 100)
        self.assertEqual(made["distant"]["camera"]["pos"][0], 300)

    def test_aim_follows_the_engine_convention(self):
        looking = plan.aim(point(0, 0, 0), point(0, 100, 100))
        self.assertAlmostEqual(looking["yaw"], 90.0)  # +Z
        self.assertAlmostEqual(looking["pitch"], math.degrees(math.atan2(100, 100)))
        east = plan.aim(point(0, 5, 0), point(10, 5, 0))
        self.assertAlmostEqual(east["yaw"], 0.0)
        self.assertAlmostEqual(east["pitch"], 0.0)

    def test_dusk_and_mist_repeat_the_valley_view(self):
        made = plan.scenes(REPORT, Path("/shots"))
        for view in ("dusk", "mist"):
            self.assertEqual(made[view]["camera"], made["valley_floor"]["camera"])
        self.assertEqual(made["dusk"]["time_of_day"], 0.25)
        self.assertEqual(made["mist"]["weather"]["type"], "fog")
        self.assertEqual(made["valley_floor"]["weather"]["type"], "none")

    def test_a_survey_without_a_subject_is_refused(self):
        for key in ("peaks", "landmarks", "passes"):
            report = {k: v for k, v in REPORT.items() if k != key}
            with self.assertRaises(ValueError, msg=key):
                plan.scenes(report, Path("/shots"))

    def test_commands_are_hidden_and_name_every_scene(self):
        with tempfile.TemporaryDirectory() as folder:
            report = Path(folder) / "report.json"
            report.write_text(json.dumps(REPORT), encoding="utf-8")
            out = Path(folder) / "shots"
            plan.write(report, "fixture.json", out, "client")
            lines = (out / "commands.txt").read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), len(plan.VIEWS))
            for line, view in zip(lines, plan.VIEWS):
                self.assertIn("--hidden-window", line)
                self.assertIn(f"{view}.json", line)
                self.assertTrue((out / f"{view}.json").exists())


if __name__ == "__main__":
    unittest.main()
