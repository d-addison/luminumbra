"""Synthetic fixtures for the clear-weather sky and still-water detectors."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "checks", Path(__file__).with_name("visual_critique_sky_water.py"))
checks = importlib.util.module_from_spec(spec)
spec.loader.exec_module(checks)


class SkyWaterTests(unittest.TestCase):
    def test_native_framing(self):
        # Sky gradient with a seam in the right third, a blob in the
        # left third and a bright horizon. Exercise the native P6 reader.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "frame.ppm"
            for defects in (False, True):
                data = bytearray(b"P6\n256 128\n255\n")
                for y in range(128):
                    for x in range(256):
                        pixel = (115, 165, 220) if y < 36 else (231, 234, 243)
                        if defects and 5 <= y < 18 and 40 <= x < 61:
                            pixel = (97, 104, 109)
                        if defects and 115 <= x < 205:
                            pixel = (242, 236, 192)
                        data.extend(pixel)
                path.write_bytes(data)
                vista = checks.measure("seam", path)
                self.assertEqual(vista["seam"]["failed"], defects)
                self.assertEqual(vista["cloud"]["failed"], defects)
                self.assertEqual(checks.measure("horizon", path)["day"]["failed"], defects)

    def test_step_and_soft_ramp_but_not_gradient_or_single_row(self):
        smooth = [(220-x, 205, 150+x) for x in range(64)]
        self.assertFalse(checks.sunset_seam([smooth]*8)["failed"])
        for span in (1, 10):
            seam = [(220, 205, 150 + 80*min(span, max(0, x-26))//span) for x in range(64)]
            self.assertTrue(checks.sunset_seam([seam]*8)["failed"])
            self.assertFalse(checks.sunset_seam([seam]+[smooth]*7)["failed"])

    def test_daylight_and_haze_are_independent(self):
        blue = [[(120, 165, 215)]]
        cream = [[(240, 238, 201)]]
        haze = [[(240, 238, 234)]]
        for bad in (cream, [[(188, 228, 199)]], haze):
            self.assertTrue(checks.daylight_hue(bad, haze)["failed"])
        self.assertTrue(checks.daylight_hue(blue, cream)["failed"])
        self.assertFalse(checks.daylight_hue(blue, haze)["failed"])

    def test_cloud_deficit_needs_dark_body_and_two_bright_sides(self):
        for level in (80, 230):
            for delta in (-22, 0, 20):
                sky = [[(level + (delta if 10 <= x < 20 and 2 <= y < 6 else 0),)*3
                        for x in range(32)] for y in range(8)]
                self.assertEqual(checks.dark_cloud(sky)["failed"], delta < 0)
        self.assertFalse(checks.dark_cloud([[(x*5,)*3 for x in range(32)]]*8)["failed"])

    def test_pond_tint_detail_and_bank(self):
        grey = [[(72, 78, 84)]*10]
        self.assertTrue(checks.pond_surface(grey)["failed"])
        self.assertFalse(checks.pond_surface([[(37, 93, 124)]*10])["failed"])
        self.assertFalse(checks.pond_surface([[(x,)*3 for x in range(70, 95)]])["failed"])
        self.assertTrue(checks.pink_bank([grey[0]+[(81, 70, 79)]*3])["failed"])
        self.assertFalse(checks.pink_bank([grey[0]+[(85, 73, 61)]*3])["failed"])


if __name__ == "__main__":
    unittest.main()
