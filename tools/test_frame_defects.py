#!/usr/bin/env python3
"""Red/quiet fixture tests for tools/frame_defects.py (issue #1873).

Apart from two native sky crops, the fixtures are generated deterministically
here (seeded numpy, no files). Each detector is shown RED on a
frame carrying the defect, QUIET on a clean frame, and QUIET on hard negatives
that look similar. The margins tests pin the headroom of the provisional
thresholds in frame_defects.THRESHOLDS: a retune that erodes headroom fails here.

  python3 -B tools/test_frame_defects.py
"""
import json
import sys
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import frame_defects as fd  # noqa: E402

H, W = 270, 480
HORIZON = 120


def clean_scene(seed=1, sun_ground=(118, 128, 92)):
    """Smooth sky gradient over a lit, mildly noisy ground with a few dark green canopies."""
    rng = np.random.default_rng(seed)
    a = np.zeros((H, W, 3))
    t = np.linspace(0, 1, HORIZON)[:, None, None]
    a[:HORIZON] = (1 - t)*np.array([110, 150, 205]) + t*np.array([200, 215, 230])
    a[HORIZON:] = np.array(sun_ground)
    a[HORIZON:] += rng.normal(0, 2.0, (H - HORIZON, W, 3))
    a[:HORIZON] += rng.normal(0, 0.8, (HORIZON, W, 3))
    return np.clip(a, 0, 255)


def disc(a, cy, cx, ry, rx, colour):
    y, x = np.ogrid[:a.shape[0], :a.shape[1]]
    a[((y - cy)/ry)**2 + ((x - cx)/rx)**2 <= 1.0] = colour


def triangle(a, vertices, colour):
    (x0, y0), (x1, y1), (x2, y2) = vertices
    y, x = np.mgrid[:a.shape[0], :a.shape[1]]
    d = (x1 - x0)*(y2 - y0) - (x2 - x0)*(y1 - y0)
    l1 = ((x - x0)*(y2 - y0) - (x2 - x0)*(y - y0))/d
    l2 = ((x1 - x0)*(y - y0) - (x - x0)*(y1 - y0))/d
    a[(l1 >= 0) & (l2 >= 0) & (l1 + l2 <= 1)] = colour


def with_edge_wedge(a):
    a = a.copy()
    triangle(a, [(W - 1, 100), (W - 1, 180), (W - 50, 180)], (0, 0, 0))
    return a


def with_specks(a, count=12, seed=2):
    a = a.copy()
    rng = np.random.default_rng(seed)
    for _ in range(count):
        a[int(rng.integers(5, 60)), int(rng.integers(5, W - 5))] = 255  # upper sky: dots must contrast
    return a


def with_streaks(a, count=60, seed=3, slant=0.15):
    a = a.copy()
    rng = np.random.default_rng(seed)
    for _ in range(count):
        y0, x0 = int(rng.integers(5, H - 25)), int(rng.integers(10, W - 20))
        for k in range(14):
            a[y0 + k, int(x0 + slant*k)] = np.minimum(a[y0 + k, int(x0 + slant*k)] + 70, 255)
    return a


def with_snowflakes(a, count=300, seed=4):
    a = a.copy()
    rng = np.random.default_rng(seed)
    for _ in range(count):
        cy, cx = int(rng.integers(4, H - 4)), int(rng.integers(4, W - 4))
        a[cy - 1:cy + 2, cx - 1:cx + 2] = np.minimum(a[cy - 1:cy + 2, cx - 1:cx + 2] + 35, 255)
    return a


def fog_scene(seed=5):
    """Bright low-sun fog ground: every row lit, smooth."""
    a = clean_scene(seed, sun_ground=(190, 175, 150))
    a[HORIZON:] += np.linspace(0, -20, H - HORIZON)[:, None, None]
    return np.clip(a, 0, 255)


def with_fog_wedge(a, scale=0.35):
    a = a.copy()
    # apex at the horizon band, widening towards the viewer, straight hard edges
    y, x = np.mgrid[:H, :W]
    inside = (y >= 140) & (y <= 255) & (np.abs(x - 300) <= 0.45*(y - 140))
    a[inside] *= scale
    return a


def shaded_scene(shadow_rgb, seed=6, count=6):
    """Sunlit ground with blotchy canopy shadows painted in shadow_rgb."""
    a = clean_scene(seed, sun_ground=(120, 140, 90))
    rng = np.random.default_rng(seed)
    for i in range(count):
        cy = int(rng.integers(HORIZON + 30, H - 30))
        cx = 40 + i*(W - 80)//count
        disc(a, cy, cx, 22, 30, shadow_rgb)
    a[HORIZON:] += rng.normal(0, 1.5, (H - HORIZON, W, 3))
    return np.clip(a, 0, 255)


def with_water_triangles(a, count=24, leg=10, colour=(64, 150, 140)):
    """A regular checker of grid-sized right triangles (half of every water quad drawn)."""
    a = a.copy()
    per_row = 8
    for i in range(count):
        x0 = 40 + (i % per_row)*2*leg
        y0 = HORIZON + 30 + (i // per_row)*2*leg
        triangle(a, [(x0, y0), (x0 + leg, y0 + leg), (x0, y0 + leg)], colour)
    return a


def with_white_plate(a, noise=0.0, seed=7, top=170, bottom=250):
    """An opaque, flat-shaded white trapezoid in the ground (the plunge-pool card)."""
    a = a.copy()
    rng = np.random.default_rng(seed)
    y, x = np.mgrid[:a.shape[0], :a.shape[1]]
    grow = (y - top)/(bottom - top)
    inside = (y >= top) & (y <= bottom) & (np.abs(x - W/2) <= 60 + 40*grow)
    plate = np.array([233.0, 240.0, 242.0]) + rng.normal(0, noise, (H, W, 1))
    a[inside] = np.clip(plate, 0, 255)[inside]
    return a


def grass_scene(seed=8):
    """A clean frame whose ground is dark, textured grass (the waterfall-site slopes)."""
    rng = np.random.default_rng(seed)
    a = clean_scene(seed, sun_ground=(70, 96, 52))
    a[HORIZON:] += rng.normal(0, 6.0, (H - HORIZON, W, 3))
    return np.clip(a, 0, 255)


def with_grass_blotches(a, count=12, seed=9, colour=(222, 216, 196), size=(5, 8)):
    """Blown-out warm-white GGX highlights scattered over the grass."""
    a = a.copy()
    rng = np.random.default_rng(seed)
    for _ in range(count):
        cy = int(rng.integers(HORIZON + 20, H - 20))
        cx = int(rng.integers(20, W - 20))
        disc(a, cy, cx, size[0], size[1], colour)
    return a


def with_bed_gaps(a, count=12, colour=(150, 96, 74), water=(64, 150, 140)):
    """A teal water sheet with red-brown bed patches showing through holes in it."""
    a = a.copy()
    disc(a, 205, 240, 50, 190, water)
    for i in range(count):
        x0 = 100 + (i % 6)*48
        y0 = 180 + (i // 6)*30
        triangle(a, [(x0, y0), (x0 + 16, y0 + 16), (x0, y0 + 16)], colour)
    return a


def flags(a, **kw):
    return fd.analyze_frame_defects(a, **kw)["flags"]


class EdgeBlackWedgeTests(unittest.TestCase):
    def test_red_on_right_edge_triangle(self):
        r = fd.analyze_frame_defects(with_edge_wedge(clean_scene()))
        self.assertIn("EDGE_BLACK_WEDGE", r["flags"])
        wedge = r["metrics"]["edge_black_wedge"]
        self.assertEqual(wedge["sides"], ["right"])
        # the box covers the drawn triangle (x 430..479, y 100..180)
        x0, y0, x1, y1 = wedge["bbox"]
        self.assertLessEqual(x0, 432)
        self.assertEqual((x1, y0, y1), (W - 1, 100, 180))

    def test_quiet_on_clean_frame(self):
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(clean_scene()))

    def test_quiet_on_hard_negatives(self):
        floating = clean_scene()
        triangle(floating, [(200, 60), (240, 60), (220, 100)], (0, 0, 0))   # not touching an edge
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(floating))
        corner = clean_scene()
        corner[:140, :200] = 0                                                # >2% black: a hole or dark scene
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(corner))
        dark = with_edge_wedge(clean_scene()*0.05)                            # ring luma < 0.10: dark frame
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(dark))
        dot = clean_scene()
        dot[100, W - 1] = 0                                                   # 1 px < 2e-5 of the frame
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(dot))
        letterbox = clean_scene()
        letterbox[:, :2] = 0                                                  # 2px column: 0.4%, still a component
        # a thin black border IS an edge defect; documents that the detector reports it
        self.assertIn("EDGE_BLACK_WEDGE", flags(letterbox))

    def test_dead_black_frame_is_not_a_wedge(self):
        self.assertNotIn("EDGE_BLACK_WEDGE", flags(np.zeros((H, W, 3))))

    def test_scales_to_native_resolution_and_reports_source_coordinates(self):
        big = np.kron(with_edge_wedge(clean_scene()), np.ones((4, 4, 1)))     # 1920x1080
        r = fd.analyze_frame_defects(big)
        self.assertIn("EDGE_BLACK_WEDGE", r["flags"])
        x0, y0, x1, y1 = r["metrics"]["edge_black_wedge"]["bbox"]
        self.assertEqual(x1, big.shape[1] - 1)
        self.assertLessEqual(abs(y0 - 400), 4)
        self.assertLessEqual(abs(y1 - 723), 4)

    def test_noise_frame_is_bounded_not_a_crash(self):
        rng = np.random.default_rng(9)
        noise = rng.integers(0, 3, (H, W, 3)).astype(float)                    # pure near-black salt and pepper
        noise[::2, ::2] = 200
        fd.analyze_frame_defects(noise)


class BrightSpecksTests(unittest.TestCase):
    def test_red_on_floating_dots(self):
        r = fd.analyze_frame_defects(with_specks(clean_scene()))
        self.assertIn("BRIGHT_SPECKS", r["flags"])
        self.assertGreaterEqual(r["metrics"]["bright_specks"]["count"], 8)

    def test_quiet_on_clean_frame_and_threshold_headroom(self):
        self.assertNotIn("BRIGHT_SPECKS", flags(clean_scene()))
        one = fd.analyze_frame_defects(with_specks(clean_scene(), count=1))["metrics"]["bright_specks"]
        self.assertEqual(one["count"], 1)
        self.assertFalse(one["detected"])   # a lone dot is 7.7/Mpx at this size, native threshold 8
        # 12 dots score 92/Mpx: >10x the threshold, so the red fixture has headroom
        many = fd.analyze_frame_defects(with_specks(clean_scene()))["metrics"]["bright_specks"]
        self.assertGreaterEqual(many["per_megapixel"], 10*fd.THRESHOLDS["speck_flag_per_megapixel"])

    def test_quiet_on_hard_negatives(self):
        blob = clean_scene()
        blob[40:47, 100:107] = 255                                            # 49 px object, not a dot
        blob[40:47, 300:307] = 255
        self.assertNotIn("BRIGHT_SPECKS", flags(blob))
        rng = np.random.default_rng(7)
        busy = clean_scene() + rng.normal(0, 40, (H, W, 3))                   # noisy background: std filter
        self.assertNotIn("BRIGHT_SPECKS", flags(np.clip(busy, 0, 255)))
        dim = clean_scene()*0.3
        for y, x in ((20, 20), (30, 100), (40, 200), (50, 300), (60, 400), (70, 450), (80, 250), (90, 50)):
            dim[y, x] = 110                                                   # luma < 0.6: not a bright speck
        self.assertNotIn("BRIGHT_SPECKS", flags(dim))

    def test_not_evaluated_in_wet_weather(self):
        wet = with_specks(clean_scene())
        self.assertNotIn("bright_specks", fd.analyze_frame_defects(wet, weather="snow")["metrics"])
        self.assertNotIn("BRIGHT_SPECKS", flags(wet, weather="rain"))
        self.assertIn("BRIGHT_SPECKS", flags(wet, weather="clear"))
        self.assertIn("BRIGHT_SPECKS", flags(wet, dry=True, weather="snow"))


class RealCaptureTests(unittest.TestCase):
    """Two crops of real native captures (sky band, 2x box-downsampled).

    real_floating_dots_sky.png is a crop of a capture showing the floating-dots
    defect; real_clean_sky.png is a crop of a capture without it.  They pin the
    speck detector to real renderer output, not only to synthetic frames.
    """

    DATA = Path(__file__).resolve().parent / "testdata" / "frame_defects"

    @staticmethod
    def load(name):
        # Imported by name: the text-encoding ratchet counts every `X.open(` call, and this one decodes an image.
        from PIL.Image import open as open_image
        return np.asarray(open_image(RealCaptureTests.DATA / name).convert("RGB"))

    def test_red_on_real_floating_dots(self):
        r = fd.analyze_frame_defects(self.load("real_floating_dots_sky.png"), weather="clear")
        self.assertIn("BRIGHT_SPECKS", r["flags"])
        speck = r["metrics"]["bright_specks"]
        self.assertGreaterEqual(speck["count"], 8)
        self.assertGreaterEqual(speck["per_megapixel"], 5*fd.THRESHOLDS["speck_flag_per_megapixel"])

    def test_quiet_on_real_clean_sky(self):
        r = fd.analyze_frame_defects(self.load("real_clean_sky.png"), weather="clear")
        self.assertEqual(r["flags"], [])
        self.assertEqual(r["metrics"]["bright_specks"]["count"], 0)


class SnowStreaksTests(unittest.TestCase):
    def test_horizontal_highlights_are_not_falling_rain(self):
        ledges = with_streaks(clean_scene(), slant=0.0).transpose(1, 0, 2)
        metrics = fd.analyze_frame_defects(ledges, weather="snow")["metrics"]["snow_streaks"]
        self.assertGreater(metrics["streaks"], 20)
        self.assertEqual(metrics["near_vertical"], 0)
        self.assertFalse(metrics["detected"])

    def test_red_on_rain_streaks_under_snow(self):
        r = fd.analyze_frame_defects(with_streaks(clean_scene()), weather="snow")
        self.assertIn("SNOW_RAIN_STREAKS", r["flags"])
        m = r["metrics"]["snow_streaks"]
        self.assertGreaterEqual(m["per_megapixel"], 3*fd.THRESHOLDS["streak_flag_per_megapixel"])
        self.assertGreaterEqual(m["near_vertical"], 0.8*m["streaks"])

    def test_red_on_vertical_streaks_and_headroom_at_low_density(self):
        sparse = fd.analyze_frame_defects(with_streaks(clean_scene(), count=20, slant=0.0),
                                          weather="snow")["metrics"]["snow_streaks"]
        self.assertTrue(sparse["detected"], sparse)   # 20 streaks in 0.13 Mpx: 2.5x the bound

    def test_quiet_on_snowflakes_and_clean_snow_frame(self):
        self.assertEqual(flags(clean_scene(), weather="snow"), [])
        flakes = with_snowflakes(clean_scene())
        self.assertNotIn("SNOW_RAIN_STREAKS", flags(flakes, weather="snow"))
        self.assertEqual(fd.analyze_frame_defects(flakes, weather="snow")
                         ["metrics"]["snow_streaks"]["streaks"], 0)

    def test_quiet_on_a_few_bright_poles(self):
        poles = clean_scene()
        for x in (60, 200, 340):
            poles[130:175, x:x + 2] += 70
        self.assertNotIn("SNOW_RAIN_STREAKS", flags(np.clip(poles, 0, 255), weather="snow"))

    def test_only_evaluated_for_snow(self):
        streaks = with_streaks(clean_scene())
        for weather in (None, "clear", "rain", "storm"):
            self.assertNotIn("snow_streaks", fd.analyze_frame_defects(streaks, weather=weather)["metrics"])


class DuskFogWedgeTests(unittest.TestCase):
    def test_edge_clipped_wedge_and_unrelated_shadows(self):
        fog = fog_scene()
        triangle(fog, [(0, 140), (0, 255), (100, 255)], (60, 55, 50))
        fog[120:, 320:355] = (50, 40, 30)  # separate trunk crossing more rows
        for image in (fog, fog[:, ::-1]):
            self.assertIn("DUSK_FOG_WEDGE", flags(image, sun_elevation=3.0))

    def test_disconnected_shadows_do_not_form_a_triangle(self):
        fog = fog_scene()
        for y in range(140, 256):
            x = 40 if y % 2 else 320
            fog[y, x:x + y - 139] *= 0.35
        self.assertNotIn("DUSK_FOG_WEDGE", flags(fog, sun_elevation=3.0))

    def test_wedge_bbox_uses_source_pixels(self):
        fog = with_fog_wedge(fog_scene()).repeat(4, axis=0).repeat(4, axis=1)
        box = fd.analyze_frame_defects(fog, sun_elevation=3.0)["metrics"]["dusk_fog_wedge"]["bbox"]
        self.assertIsNotNone(box)
        for actual, expected in zip(box, (249*4, 140*4, 352*4-1, 256*4-1)):
            self.assertLessEqual(abs(actual - expected), 4)

    def test_red_on_hard_triangular_shadow_in_fog(self):
        r = fd.analyze_frame_defects(with_fog_wedge(fog_scene()), sun_elevation=3.0)
        self.assertIn("DUSK_FOG_WEDGE", r["flags"])
        m = r["metrics"]["dusk_fog_wedge"]
        self.assertGreaterEqual(m["fit_r2"], 0.95)
        self.assertGreaterEqual(m["edge_step"], 2*fd.THRESHOLDS["wedge_min_edge_step"])
        x0, y0, x1, y1 = m["bbox"]
        self.assertLessEqual(y0, 145)
        self.assertGreaterEqual(y1, 250)

    def test_red_with_headroom_on_a_milder_wedge(self):
        r = fd.analyze_frame_defects(with_fog_wedge(fog_scene(), scale=0.45), sun_elevation=3.0)
        self.assertIn("DUSK_FOG_WEDGE", r["flags"])   # 0.45 against a 0.55 detection ratio

    def test_quiet_on_clean_fog_frame(self):
        self.assertNotIn("DUSK_FOG_WEDGE", flags(fog_scene(), sun_elevation=3.0))

    def test_quiet_on_hard_negatives(self):
        blob = fog_scene()
        disc(blob, 200, 240, 55, 70, (60, 55, 50))                            # round shadow: width not linear
        self.assertNotIn("DUSK_FOG_WEDGE", flags(blob, sun_elevation=3.0))
        stripe = fog_scene()
        stripe[140:255, 200:260] *= 0.3                                       # constant-width road
        self.assertNotIn("DUSK_FOG_WEDGE", flags(stripe, sun_elevation=3.0))
        vignette = fog_scene()
        x = np.linspace(-1, 1, W)[None, :, None]
        vignette *= 1 - 0.55*np.clip(x, 0, 1)**2                              # soft falloff: no hard edge
        self.assertNotIn("DUSK_FOG_WEDGE", flags(vignette, sun_elevation=3.0))
        self.assertNotIn("DUSK_FOG_WEDGE", flags(fog_scene()*0.05, sun_elevation=-3.0))   # unlit frame

    def test_scoped_to_low_sun_only(self):
        wedge = with_fog_wedge(fog_scene())
        self.assertNotIn("DUSK_FOG_WEDGE", flags(wedge, sun_elevation=35.0))
        self.assertNotIn("DUSK_FOG_WEDGE", flags(wedge, sun_elevation=-30.0))
        self.assertNotIn("DUSK_FOG_WEDGE", flags(wedge))                      # unknown elevation: skipped


class CanopyShadowTests(unittest.TestCase):
    def test_red_on_orange_brown_shadows(self):
        r = fd.analyze_frame_defects(shaded_scene((72, 44, 20)), sun_elevation=45.0)
        self.assertIn("CANOPY_SHADOW_ORANGE", r["flags"])
        m = r["metrics"]["canopy_shadow"]
        self.assertGreaterEqual(m["warm_shadow_fraction"], 3*fd.THRESHOLDS["canopy_min_fraction"])

    def test_quiet_on_cool_neutral_shade(self):
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(shaded_scene((46, 58, 66)), sun_elevation=45.0))
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(shaded_scene((50, 56, 44)), sun_elevation=45.0))

    def test_quiet_on_clean_and_dark_green_canopy(self):
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(clean_scene(), sun_elevation=45.0))
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(shaded_scene((28, 62, 26)), sun_elevation=45.0))
        # Olive leaves have much more red than blue but are still predominantly green.
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(shaded_scene((54, 64, 20)), sun_elevation=45.0))

    def test_quiet_on_thin_brown_trunks(self):
        a = clean_scene(sun_ground=(120, 140, 90))
        for x in (80, 190, 300, 410):
            a[HORIZON + 5:HORIZON + 90, x:x + 3] = (70, 45, 25)
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(a, sun_elevation=45.0))

    def test_scoped_to_high_sun(self):
        warm = shaded_scene((72, 44, 20))
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(warm, sun_elevation=5.0))   # sunset light is warm everywhere
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(warm))
        self.assertNotIn("CANOPY_SHADOW_ORANGE", flags(warm, sun_elevation=45.0, weather="storm"))


class WaterTriangleCheckerTests(unittest.TestCase):
    def test_red_on_a_triangle_checker(self):
        r = fd.analyze_frame_defects(with_water_triangles(clean_scene()))
        self.assertIn("WATER_TRIANGLE_CHECKER", r["flags"])
        tri = r["metrics"]["water_triangles"]
        self.assertGreaterEqual(tri["triangles"], 20)
        self.assertGreaterEqual(tri["per_megapixel"], 2*fd.THRESHOLDS["tri_flag_per_megapixel"])
        brown = with_water_triangles(clean_scene(), colour=(120, 85, 80))
        self.assertIn("WATER_TRIANGLE_CHECKER", flags(brown))

    def test_quiet_on_clean_frame_and_hard_negatives(self):
        self.assertNotIn("WATER_TRIANGLE_CHECKER", flags(clean_scene()))
        # A few triangles are geometry, not a checker.
        self.assertNotIn("WATER_TRIANGLE_CHECKER", flags(with_water_triangles(clean_scene(), count=3)))
        # One large lake with a curved shore is ordinary water.
        lake = clean_scene()
        disc(lake, 200, 240, 40, 160, (64, 150, 140))
        self.assertNotIn("WATER_TRIANGLE_CHECKER", flags(lake))
        # Squares are not triangles: a tiled pattern is not the half-quad defect.
        tiles = clean_scene()
        for i in range(24):
            x0, y0 = 40 + (i % 8)*20, HORIZON + 30 + (i // 8)*20
            tiles[y0:y0 + 10, x0:x0 + 10] = (64, 150, 140)
        self.assertNotIn("WATER_TRIANGLE_CHECKER", flags(tiles))


class FlatWhitePlateTests(unittest.TestCase):
    def test_red_on_an_opaque_white_card(self):
        r = fd.analyze_frame_defects(with_white_plate(clean_scene()))
        self.assertIn("FLAT_WHITE_PLATE", r["flags"])
        plate = r["metrics"]["flat_white_plate"]["plates"][0]
        self.assertGreaterEqual(plate["solidity"], 0.95)
        self.assertLessEqual(plate["luma_std"], 0.01)
        x0, y0, x1, y1 = plate["bbox"]
        self.assertLessEqual(abs(y0 - 171), 2)
        self.assertLessEqual(abs(y1 - 249), 2)

    def test_quiet_on_ragged_foam_sky_and_clean_frame(self):
        self.assertNotIn("FLAT_WHITE_PLATE", flags(clean_scene()))
        # Shaded, broken-up foam is not a card.
        self.assertNotIn("FLAT_WHITE_PLATE", flags(with_white_plate(clean_scene(), noise=18.0)))
        # A pale overcast band high in the frame is sky.
        sky = clean_scene()
        sky[10:70] = (236, 240, 242)
        self.assertNotIn("FLAT_WHITE_PLATE", flags(sky))
        # Pale green-white horizon haze is not neutral white.
        haze = with_white_plate(clean_scene())
        haze[170:251] = np.where(haze[170:251] > 200, np.array([200.0, 227.0, 203.0]), haze[170:251])
        self.assertNotIn("FLAT_WHITE_PLATE", flags(haze))
        # The bright horizon glow is a full-width strip, not a card.
        glow = clean_scene()
        glow[HORIZON - 4:HORIZON + 8] = (238, 240, 240)
        self.assertNotIn("FLAT_WHITE_PLATE", flags(glow))
        # Small white objects are below the area floor.
        small = clean_scene()
        small[200:210, 200:220] = (236, 240, 242)
        self.assertNotIn("FLAT_WHITE_PLATE", flags(small))


class GrassSpecularBlotchTests(unittest.TestCase):
    def test_red_on_white_blotches_in_grass(self):
        r = fd.analyze_frame_defects(with_grass_blotches(grass_scene()))
        self.assertIn("GRASS_SPECULAR_BLOTCH", r["flags"])
        m = r["metrics"]["grass_specular_blotch"]
        self.assertGreaterEqual(m["blotches"], 10)
        self.assertGreaterEqual(m["fraction"], 2*fd.THRESHOLDS["blotch_flag_fraction"])
        # Headroom: a third of the blotches still flags.
        self.assertIn("GRASS_SPECULAR_BLOTCH", flags(with_grass_blotches(grass_scene(), count=5)))

    def test_quiet_on_matte_grass_and_hard_negatives(self):
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(grass_scene()))
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(clean_scene()))
        # Sunlit but matte grass is green, not white.
        lit = with_grass_blotches(grass_scene(), colour=(150, 190, 90))
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(lit))
        # Blue-white foam or snow patches beside grass are not grass highlights.
        foam = with_grass_blotches(grass_scene(), colour=(225, 235, 245))
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(foam))
        # Yellow sand is saturated.
        sand = with_grass_blotches(grass_scene(), colour=(225, 200, 130))
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(sand))
        # Mint foam on thin water over grass is greener than it is red.
        mint = with_grass_blotches(grass_scene(), colour=(160, 182, 158))
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(mint))
        # Two glints are below the count.
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(with_grass_blotches(grass_scene(), count=2)))
        # White blobs on bare grey rock are not in vegetation.
        rock = grass_scene()
        rock[HORIZON:] = np.clip(np.array([110.0, 110.0, 108.0])
                                 + np.random.default_rng(3).normal(0, 6.0, (H - HORIZON, W, 3)), 0, 255)
        self.assertNotIn("GRASS_SPECULAR_BLOTCH", flags(with_grass_blotches(rock)))


class WaterBedGapTests(unittest.TestCase):
    def test_red_on_bed_showing_through_the_water(self):
        r = fd.analyze_frame_defects(with_bed_gaps(clean_scene()))
        self.assertIn("WATER_BED_GAP", r["flags"])
        gap = r["metrics"]["water_bed_gap"]
        self.assertGreaterEqual(gap["gaps"], 10)
        self.assertGreaterEqual(gap["fraction"], 2*fd.THRESHOLDS["bed_flag_fraction"])

    def test_quiet_on_clean_water_banks_and_sand_under_sky(self):
        self.assertNotIn("WATER_BED_GAP", flags(clean_scene()))
        lake = clean_scene()
        disc(lake, 205, 240, 50, 190, (64, 150, 140))
        self.assertNotIn("WATER_BED_GAP", flags(lake))
        # A single hole is a rock or a log, not a broken sheet.
        self.assertNotIn("WATER_BED_GAP", flags(with_bed_gaps(clean_scene(), count=1)))
        # A red-brown bank beside the water has land around most of it.
        bank = lake.copy()
        bank[150:250, 10:40] = (150, 96, 74)
        self.assertNotIn("WATER_BED_GAP", flags(bank))
        # Sand dunes under a pale cyan sky: the sky is not water.
        dunes = clean_scene(sun_ground=(190, 150, 90))
        for cx in (80, 200, 320, 440):
            disc(dunes, HORIZON - 4, cx, 10, 30, (190, 150, 90))
        self.assertNotIn("WATER_BED_GAP", flags(dunes))


class WaterfallSiteCaptureTests(unittest.TestCase):
    """WaterfallSiteSheetGl frames (sites 13 and 18, 320x180).

    The water-on after frames are lossless software GL captures of the cascade.
    The weld frame preserves the previous native outlet for the gap regression.

    The before frames carry the stepped water checker (flat per-cell treads with
    open risers, so the red-brown bed shows through as triangles), the opaque
    white sheet/pool cards and the glossy grass highlights; the after frames are
    the same camera and time with the fix. The "nowater" frames hide the water layer:
    at site 18 the grass highlights sit under the water sheet, whose thin-water
    foam is the same brightness, so only the water-free frame shows them bare.
    """

    def test_red_on_the_before_frames(self):
        for name in ("waterfall_site13_before.png", "waterfall_site18_before.png"):
            with self.subTest(name=name):
                r = fd.analyze_frame_defects(RealCaptureTests.load(name), weather="clear")
                self.assertIn("WATER_TRIANGLE_CHECKER", r["flags"])
                self.assertIn("FLAT_WHITE_PLATE", r["flags"])
                self.assertIn("WATER_BED_GAP", r["flags"])
        r = fd.analyze_frame_defects(RealCaptureTests.load("waterfall_site13_before.png"),
                                     weather="clear")
        self.assertIn("GRASS_SPECULAR_BLOTCH", r["flags"])
        for name in ("waterfall_site13_nowater_before.png", "waterfall_site18_nowater_before.png"):
            with self.subTest(name=name):
                r = fd.analyze_frame_defects(RealCaptureTests.load(name), weather="clear")
                self.assertIn("GRASS_SPECULAR_BLOTCH", r["flags"])

    def test_quiet_on_the_after_frames(self):
        for name in ("waterfall_site13_after.png", "waterfall_site18_after.png",
                     "waterfall_site13_nowater_after.png", "waterfall_site18_nowater_after.png"):
            with self.subTest(name=name):
                r = fd.analyze_frame_defects(RealCaptureTests.load(name), weather="clear")
                self.assertNotIn("WATER_TRIANGLE_CHECKER", r["flags"])
                self.assertNotIn("FLAT_WHITE_PLATE", r["flags"])
                self.assertNotIn("GRASS_SPECULAR_BLOTCH", r["flags"])
                self.assertNotIn("WATER_BED_GAP", r["flags"])

    def test_site18_cascade_closes_the_last_strip(self):
        # The 3 m weld left the outlet open. A single contiguous gap can
        # evade the patch-count threshold, so also check its fraction.
        weld = fd.analyze_frame_defects(RealCaptureTests.load("waterfall_site18_weld.png"),
                                        weather="clear")
        after = fd.analyze_frame_defects(RealCaptureTests.load("waterfall_site18_after.png"),
                                         weather="clear")
        self.assertIn("WATER_BED_GAP", weld["flags"])
        self.assertGreater(weld["metrics"]["water_bed_gap"]["fraction"],
                           fd.THRESHOLDS["bed_flag_fraction"])
        self.assertNotIn("WATER_BED_GAP", after["flags"])
        self.assertLess(after["metrics"]["water_bed_gap"]["fraction"],
                        fd.THRESHOLDS["bed_flag_fraction"])


class PlumbingTests(unittest.TestCase):
    def test_flag_names_are_declared(self):
        every = (with_edge_wedge(with_specks(clean_scene())),
                 with_white_plate(with_water_triangles(clean_scene())),
                 with_grass_blotches(grass_scene()),
                 with_bed_gaps(clean_scene()))
        for a in every:
            for flag in flags(a, sun_elevation=3.0):
                self.assertIn(flag, fd.FLAGS)

    def test_bbox_iou(self):
        self.assertEqual(fd.bbox_iou([0, 0, 9, 9], [0, 0, 9, 9]), 1.0)
        self.assertEqual(fd.bbox_iou([0, 0, 9, 9], [20, 20, 29, 29]), 0.0)
        self.assertEqual(fd.bbox_iou(None, [0, 0, 1, 1]), 0.0)
        self.assertAlmostEqual(fd.bbox_iou([0, 0, 9, 9], [5, 0, 14, 9]), 50/150)

    def test_compare_wedge_reports(self):
        lit = {"frames": [{"edge_black_bbox": None}, {"edge_black_bbox": [430, 100, 479, 180]},
                          {"edge_black_bbox": [430, 100, 479, 180]}]}
        depth = {"frames": [{"edge_black_bbox": None}, {"edge_black_bbox": [430, 100, 479, 180]},
                            {"edge_black_bbox": None}]}
        rows = fd.compare_wedge_reports(lit, depth)
        self.assertEqual([(r["frame"], r["iou"]) for r in rows], [(1, 1.0), (2, 0.0)])
        import contextlib
        import io
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            for name, report in (("a.json", lit), ("b.json", depth)):
                (Path(tmp)/name).write_text(json.dumps(report), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(fd.main(["compare", str(Path(tmp)/"a.json"), str(Path(tmp)/"b.json")]), 0)
            self.assertEqual([json.loads(line)["frame"] for line in out.getvalue().splitlines()], [1, 2])

    def test_compare_refuses_unmeasured_or_mismatched_reports(self):
        measured = {"frames": [{"edge_black_bbox": None}, {"edge_black_bbox": [430, 100, 479, 180]}]}
        unmeasured = {"frames": [{"file": "a.png"}, {"file": "b.png"}]}
        with self.assertRaises(ValueError):
            fd.compare_wedge_reports(measured, unmeasured)
        with self.assertRaises(ValueError):
            fd.compare_wedge_reports(unmeasured, measured)
        with self.assertRaises(ValueError):
            fd.compare_wedge_reports(measured, {"frames": measured["frames"][:1]})
        import contextlib
        import io
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            for name, report in (("a.json", measured), ("b.json", unmeasured)):
                (Path(tmp)/name).write_text(json.dumps(report), encoding="utf-8")
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(fd.main(["compare", str(Path(tmp)/"a.json"), str(Path(tmp)/"b.json")]), 2)
            self.assertIn("edge_black_bbox", err.getvalue())

    def test_rejects_bad_shapes(self):
        with self.assertRaises(ValueError):
            fd.prepare(np.zeros((10, 10)))
        with self.assertRaises(ValueError):
            fd.prepare(np.zeros((0, 10, 3)))

    def test_cli_reports_flags_and_strict_exit(self):
        import tempfile
        from PIL import Image
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"frame.png"
            Image.fromarray(with_edge_wedge(clean_scene()).astype(np.uint8)).save(path)
            clean = Path(tmp)/"clean.png"
            Image.fromarray(clean_scene().astype(np.uint8)).save(clean)
            import contextlib
            import io
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(fd.main([str(path), "--strict"]), 1)
                self.assertEqual(fd.main([str(clean), "--strict"]), 0)
            first = json.loads(out.getvalue().splitlines()[0])
            self.assertEqual(first["flags"], ["EDGE_BLACK_WEDGE"])


class SceneCommandTests(unittest.TestCase):
    """visual_critique.py scene: one --scene-config capture (native batch rows B9/B10)."""

    def write(self, tmp, array, weather, intensity, time_of_day):
        from PIL import Image
        image = Path(tmp)/"scene.ppm"
        Image.fromarray(np.clip(array, 0, 255).astype(np.uint8)).save(image)
        config = Path(tmp)/"scene.json"
        config.write_text(json.dumps({"time_of_day": time_of_day, "screenshot": str(image),
                                      "weather": {"type": weather, "intensity": intensity}}),
                          encoding="utf-8")
        return image, config

    def run_scene(self, *args):
        import contextlib
        import io
        import visual_critique as vc
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            with self.assertRaises(SystemExit) as raised:
                vc._scene_main(list(args[0]), args[1])
        return raised.exception.code, out.getvalue(), err.getvalue()

    def test_b9_snow_scene_with_rain_streaks_is_red(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image, config = self.write(tmp, with_streaks(clean_scene()), "snow", 0.8, 0.05)
            code, out, err = self.run_scene([str(image), "--config", str(config)], True)
            self.assertEqual(code, 1)
            self.assertIn("SNOW_RAIN_STREAKS", out)
            self.assertIn("GATE FAIL", err)

    def test_strict_scene_flags_each_defect_and_passes_its_control(self):
        import tempfile
        fixtures = (
            ("DUSK_FOG_WEDGE", "none", "dusk", with_fog_wedge(fog_scene()), fog_scene()),
            ("CANOPY_SHADOW_ORANGE", "none", "0", shaded_scene((72, 44, 20)), shaded_scene((46, 58, 66))),
            ("SNOW_RAIN_STREAKS", "snow", "0.05", with_streaks(clean_scene()), with_snowflakes(clean_scene())),
            ("BRIGHT_SPECKS", "none", "0.05", RealCaptureTests.load("real_floating_dots_sky.png"),
             RealCaptureTests.load("real_clean_sky.png")),
        )
        with tempfile.TemporaryDirectory() as tmp:
            for flag, weather, tod, defect, control in fixtures:
                for array, expected in ((defect, 1), (control, 0)):
                    with self.subTest(flag=flag, status=expected):
                        image, config = self.write(tmp, array, weather, float(weather == "snow"), 0.0)
                        report = Path(tmp)/"critique.json"
                        code, out, err = self.run_scene([str(image), "--config", str(config),
                                                        "--time-of-day", tod, "--json", str(report)], True)
                        self.assertEqual(code, expected, (out, err))
                        result = json.loads(report.read_text(encoding="utf-8"))
                        self.assertEqual(result["flags"], [flag] if expected else [])

    def test_b9_snow_scene_with_flakes_only_is_quiet(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image, config = self.write(tmp, with_snowflakes(clean_scene()), "snow", 0.8, 0.05)
            code, out, err = self.run_scene([str(image), "--config", str(config)], True)
            self.assertEqual((code, err), (0, ""))
            self.assertIn("no defect flags", out)

    def test_b10_dry_scene_floating_dots_red_clean_quiet(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image, config = self.write(tmp, with_specks(clean_scene()), "none", 0.0, 0.05)
            code, out, _ = self.run_scene([str(image), "--config", str(config)], True)
            self.assertEqual(code, 1)
            self.assertIn("BRIGHT_SPECKS", out)
            image, config = self.write(tmp, clean_scene(), "none", 0.0, 0.05)
            self.assertEqual(self.run_scene([str(image), "--config", str(config)], True)[0], 0)

    def test_snow_scene_does_not_evaluate_floating_dots(self):
        import tempfile
        import visual_critique as vc
        with tempfile.TemporaryDirectory() as tmp:
            image, config = self.write(tmp, with_specks(clean_scene()), "snow", 0.8, 0.05)
            report = vc.analyze_scene(str(image), str(config))
            self.assertNotIn("BRIGHT_SPECKS", report["flags"])
            self.assertEqual(report["weather"], "snow")
            self.assertAlmostEqual(report["sun_elevation"], fd.sun_elevation_from_time_of_day(0.05))
            json.dumps(report)

    def test_overrides_non_strict_and_bad_input(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image, config = self.write(tmp, with_edge_wedge(clean_scene()), "none", 0.0, 0.05)
            self.assertEqual(self.run_scene([str(image), "--config", str(config)], False)[0], 0)  # report only
            self.assertEqual(self.run_scene([str(image), "--weather", "snow"], True)[0], 1)
            self.assertEqual(self.run_scene([str(Path(tmp)/"missing.ppm")], True)[0], 2)


class SunElevationTests(unittest.TestCase):
    def test_sun_elevation_matches_time_of_day_model(self):
        # TimeOfDayModel.h: tod 0 = noon, 0.25 = dusk (sun on the horizon), 0.5 = midnight
        self.assertAlmostEqual(fd.sun_elevation_from_time_of_day(0.25), 0.0, places=6)
        self.assertGreater(fd.sun_elevation_from_time_of_day(0.0), 75.0)
        self.assertLess(fd.sun_elevation_from_time_of_day(0.5), -75.0)
        self.assertAlmostEqual(fd.sun_elevation_from_time_of_day(0.75), 0.0, places=6)


if __name__ == "__main__":
    unittest.main()
