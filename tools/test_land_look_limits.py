"""The land look limits file, the metrics the C++ measure emits, and the picture poses."""

import json
import math
from pathlib import Path
import re
import shlex
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import land_look_pictures as pictures  # noqa: E402

LIMITS = json.loads((ROOT / "test/fixtures/worldgen/look_limits.json").read_text(encoding="utf-8"))
MEASURE_SOURCE = (ROOT / "test/diagnostics/LandLook.cpp").read_text(encoding="utf-8")
PARAMS_HEADER = (ROOT / "test/diagnostics/LandLook.h").read_text(encoding="utf-8")


def emitted_metrics():
    """Every key of the row that Measure returns."""
    body = MEASURE_SOURCE.split("nlohmann::json Measure(", 1)[1].split("\nParams ParamsFrom(", 1)[0]
    return set(re.findall(r'\{"(\w+)",', body))


def every_limit(preset):
    return {**preset["limits"], **preset["spawn_limits"], **preset["far_start_limits"]}


class LimitsFileTests(unittest.TestCase):
    def test_every_limit_names_a_metric_the_measure_emits(self):
        emitted = emitted_metrics()
        self.assertIn("relief_m", emitted)  # the extraction found the row at all
        for name, preset in LIMITS["presets"].items():
            for metric in every_limit(preset):
                with self.subTest(preset=name, metric=metric):
                    self.assertIn(metric, emitted)

    def test_every_limit_is_a_real_bound(self):
        for name, preset in LIMITS["presets"].items():
            for metric, bound in every_limit(preset).items():
                with self.subTest(preset=name, metric=metric):
                    self.assertTrue({"min", "max"} & set(bound))
                    if {"min", "max"} <= set(bound):
                        self.assertLessEqual(bound["min"], bound["max"])
            for metric, bound in preset["far_start_limits"].items():
                with self.subTest(preset=name, metric=metric, part="share"):
                    self.assertGreater(bound["share"], 0.5)
                    self.assertLessEqual(bound["share"], 1)
            for metric, bound in preset["spawn_limits"].items():
                with self.subTest(preset=name, metric=metric, part="spawn"):
                    self.assertNotIn("share", bound)  # a real spawn is never a share

    def test_every_preset_ships_and_has_the_owner_checks(self):
        shipped = {path.stem for path in (ROOT / "worlds/atlas/presets").glob("*.json")}
        self.assertEqual(set(LIMITS["presets"]), {"green_karst", "stepped_rivers"})
        self.assertLessEqual(set(LIMITS["presets"]), shipped)
        for name, preset in LIMITS["presets"].items():
            with self.subTest(preset=name):
                self.assertGreaterEqual(preset["limits"]["relief_m"]["min"], 100)
                self.assertEqual(preset["spawn_limits"]["landmark_in_reach"], {"min": 1})
                self.assertGreaterEqual(preset["far_start_limits"]["landmark_in_reach"]["share"], 0.9)
                # every start of a real spawn is held to what the far starts are held to
                self.assertLessEqual(set(preset["far_start_limits"]), set(preset["spawn_limits"]))
                self.assertGreaterEqual(preset["limits"]["walkable_share"]["min"], 0.5)

    def test_owner_numbers_are_not_loosened(self):
        measure = LIMITS["measure"]
        self.assertGreaterEqual(measure["landmark_rise_m"], 100)
        self.assertGreaterEqual(measure["path_min_m"], 400)
        self.assertLessEqual(measure["path_max_m"], 900)
        # The walkable slope is the player's rule from code, not a number of the file.
        self.assertNotIn("walk_degrees", measure)
        self.assertRegex(PARAMS_HEADER, r"walk_degrees\s*=\s*kPlayerMaxSlopeDegrees")
        self.assertGreaterEqual(len(LIMITS["seeds"]), 6)
        self.assertEqual(len(set(LIMITS["seeds"])), len(LIMITS["seeds"]))

    def test_measure_constants_are_parameters_of_the_measure(self):
        for key in LIMITS["measure"]:
            with self.subTest(constant=key):
                self.assertRegex(PARAMS_HEADER, r"\b" + key + r"\s*=")
                self.assertIn(f'"{key}"', MEASURE_SOURCE)

    def test_the_limits_file_can_fail(self):
        # A flat, empty window breaks every preset; a bound that nothing can break proves nothing.
        flat = {"relief_m": 0, "walkable_share": 1, "calm_share": 1, "water_share": 0}
        for name, preset in LIMITS["presets"].items():
            with self.subTest(preset=name):
                broken = [m for m, b in preset["limits"].items()
                          if flat.get(m, 0) < b.get("min", -math.inf) or flat.get(m, 0) > b.get("max", math.inf)]
                self.assertIn("relief_m", broken)
                self.assertIn("water_share", broken)


def row(seed=424242, start_index=0, landmark=True):
    return {
        "seed": seed, "start_index": start_index,
        "start": {"x": 24.0, "y": 5.0, "z": -8.0},
        "landmark": ({"x": 24.0, "y": 155.0, "z": 592.0, "rise_m": 150.0, "path_m": 480.0}
                     if landmark else None),
    }


class PictureTests(unittest.TestCase):
    def test_three_views_with_wide_valley_and_night(self):
        views = pictures.scenes(row())
        self.assertEqual(tuple(views), pictures.VIEWS)
        self.assertGreater(views["wide"]["camera"]["pos"][1] - 5.0, 30)
        self.assertAlmostEqual(views["valley"]["camera"]["pos"][1], 5.0 + pictures.EYE_M)
        self.assertEqual(views["valley"]["time_of_day"], pictures.DAY)
        self.assertEqual(views["night"]["time_of_day"], 0.5)
        self.assertEqual(views["night"]["camera"], views["valley"]["camera"])

    def test_the_camera_faces_the_landmark(self):
        for view in pictures.scenes(row()).values():
            camera = view["camera"]
            # The landmark lies in +z of the start; yaw is atan2(dz, dx).
            self.assertAlmostEqual(camera["yaw"], 90.0, places=3)
            self.assertGreater(camera["pitch"], pictures.PITCH_LIMITS[0])
            self.assertLessEqual(camera["pitch"], pictures.PITCH_LIMITS[1])
        wide = pictures.scenes(row())["wide"]["camera"]
        self.assertLess(wide["pitch"], pictures.scenes(row())["valley"]["camera"]["pitch"])

    def test_a_window_without_a_landmark_keeps_the_fallback_heading(self):
        camera = pictures.scenes(row(landmark=False))["valley"]["camera"]
        self.assertEqual((camera["yaw"], camera["pitch"]), (pictures.FALLBACK_YAW, 0.0))

    def test_a_camera_on_top_of_the_target_is_refused(self):
        with self.assertRaises(ValueError):
            pictures.look_at((1, 2, 3), (1, 9, 3))

    def test_commands_use_the_recorded_capture_recipe(self):
        report = {"green_karst": [row()], "stepped_rivers": [row()]}
        with tempfile.TemporaryDirectory() as directory:
            commands = pictures.write_pictures(report, directory, "/bin/client", 424242, 0)
            self.assertEqual(len(commands), 6)
            self.assertEqual(len(set(commands)), 6)
            for line in commands:
                argv = shlex.split(line)
                self.assertEqual(argv[0], "/bin/client")
                for flag in ("--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
                             "--auto-create-world", "--auto-enter-world"):
                    self.assertIn(flag, argv)
                scene = json.loads(Path(argv[argv.index("--scene-config") + 1]).read_text(encoding="utf-8"))
                self.assertTrue(scene["screenshot"].endswith(".ppm"))
                self.assertIn(argv[argv.index("--world-preset") + 1], report)
            self.assertEqual((Path(directory) / "commands.txt").read_text(encoding="utf-8").count("\n"), 6)

    def test_a_missing_window_is_an_error(self):
        with self.assertRaises(ValueError):
            pictures.pick_row({"green_karst": [row(seed=1)]}, "green_karst", 424242, 0)
        with self.assertRaises(ValueError):
            pictures.pick_row({}, "green_karst", 424242, 0)


if __name__ == "__main__":
    unittest.main()
