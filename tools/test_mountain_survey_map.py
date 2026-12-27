"""The survey map puts the start and the landmark where the report says they are."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    from PIL.Image import open as open_image
    import mountain_survey_map as survey_map
except ImportError:  # the map is a diagnostic; hosts without Pillow skip it
    survey_map = None


def write_ppm(path, width, height, rgb):
    path.write_bytes(b"P6\n%d %d\n255\n" % (width, height) + bytes(rgb) * (width * height))


@unittest.skipIf(survey_map is None, "Pillow is not installed")
class SurveyMap(unittest.TestCase):
    def render(self, spawn):
        report = {"preset": "x.json", "seed": 1, "size_m": 2000, "map": "m.ppm", "spawn": spawn}
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            write_ppm(folder / "m.ppm", 201, 201, (40, 90, 40))
            (folder / "r.json").write_text(json.dumps(report), encoding="utf-8")
            survey_map.main([str(folder / "r.json"), str(folder / "out.png")])
            return open_image(folder / "out.png").convert("RGB")

    def test_markers_land_on_the_reported_metres(self):
        image = self.render({
            "in_map": True, "position_m": {"x": -500, "y": 5, "z": 0},
            "landmark": {"found": True, "summit_m": {"x": 500, "y": 200, "z": 0},
                         "relief_m": 195.0, "path_m": 1500.0}})
        self.assertEqual(image.size, (402, 402))
        # 200 intervals span 2000 m and are doubled: x = -500 m is pixel 100, +500 m is 300,
        # and z = 0 is the middle row 200.
        self.assertEqual(image.getpixel((100, 200)), survey_map.START)
        self.assertEqual(image.getpixel((300, 200)), survey_map.LANDMARK)
        self.assertEqual(image.getpixel((200, 200)), survey_map.LINE)

    def test_a_start_off_the_map_draws_no_marker(self):
        image = self.render({"in_map": False, "position_m": {"x": 9000, "y": 0, "z": 0}})
        colours = {image.getpixel((x, 200)) for x in range(image.width)}
        self.assertNotIn(survey_map.START, colours)

    def test_a_ppm_with_missing_pixels_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "m.ppm"
            path.write_bytes(b"P6\n4 4\n255\n" + b"\0" * 10)
            with self.assertRaises(ValueError):
                survey_map.read_ppm(path)


if __name__ == "__main__":
    unittest.main()
