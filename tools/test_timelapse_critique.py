#!/usr/bin/env python3
"""Synthetic array/manifest regressions for the time-lapse capture gates."""
import contextlib
import io
import json
import math
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import timelapse_critique as tc


def manifest(elevation, tick=0, **settings):
    radians = math.radians(elevation)
    render = dict(sun_direction_x=math.cos(radians), sun_direction_y=-math.sin(radians),
                  sun_direction_z=0, cloud_coverage=0.2, wind_strength=0.3,
                  wind_direction_x=1, wind_direction_z=0, weather_type=0,
                  weather_intensity=0, storm_intensity=0, rain_intensity=0,
                  moon_illumination=1)
    render.update(settings)
    return dict(simulation_tick=tick, render_settings=render)


def image(value):
    return np.full((10, 12, 3), value, dtype=np.float32)


def sequence(elevations=(6, 2, -5, -18), values=(120, 100, 55, 40), ticks=1800):
    return [(image(value), manifest(elevation, i*ticks))
            for i, (elevation, value) in enumerate(zip(elevations, values))]


class TemporalTests(unittest.TestCase):
    def test_sun_sign_and_frame_metrics(self):
        a = image(20)
        a[:3] = 100
        result = tc.analyze_frame(a, manifest(30))
        self.assertAlmostEqual(result['sun_elevation'], 30)
        self.assertAlmostEqual(result['mean_luma'], 44)
        self.assertAlmostEqual(result['top_luma'], 100)
        self.assertEqual(result['cloud_coverage'], 0.2)
        self.assertEqual(result['wind_strength'], 0.3)
        self.assertEqual(result['wind_direction_degrees'], 0)
        self.assertEqual(result['weather_intensity'], 0)
        self.assertAlmostEqual(tc.analyze_frame(a, manifest(-30))['sun_elevation'], -30)

    def test_twilight_smooth_and_cliff(self):
        smooth = tc.analyze_frames(sequence())
        self.assertNotIn('TWILIGHT_CLIFF', smooth['flags'])
        self.assertAlmostEqual(smooth['twilight_crossings'][0]['ratio'], .55)
        cliff = tc.analyze_frames(sequence(values=(120, 100, 20, 15)))
        self.assertIn('TWILIGHT_CLIFF', cliff['flags'])
        self.assertAlmostEqual(cliff['largest_twilight_drop_per_degree'], 80/7)
        self.assertIn('TWILIGHT_CLIFF', tc.HARD_FLAGS)
        self.assertNotIn('TWILIGHT_CLIFF', tc.analyze_frames(sequence(values=(120, 100, 40, 40)))['flags'])

    def test_twilight_slope_is_invariant_under_subdivision(self):
        for frames in (sequence((30, -30), (120, 40)),
                       sequence((30, 6, -18, -30), (120, 88, 56, 40)),
                       sequence((-30, 30), (40, 120))):
            result = tc.analyze_frames(frames)
            # Frame luma is float32; retain its output precision in the comparison.
            self.assertAlmostEqual(result['largest_twilight_drop_per_degree'], 80/60, places=6)

    def test_interpolation_rising_and_both_crossings(self):
        rising = tc.analyze_frames(sequence((-10, 0, 4), (10, 30, 90)))
        crossing = rising['twilight_crossings'][0]
        self.assertEqual(crossing['direction'], 'rising')
        self.assertAlmostEqual(crossing['luma_minus5'], 20)
        self.assertAlmostEqual(crossing['luma_plus2'], 60)
        self.assertIn('TWILIGHT_CLIFF', rising['flags'])
        both = tc.analyze_frames(sequence((6, 2, -5, -20, -5, 2, 6), (120, 100, 20, 15, 30, 100, 120)))
        self.assertEqual([c['direction'] for c in both['twilight_crossings']], ['setting', 'rising'])
        self.assertEqual(tc.analyze_frames(sequence((0, -10, 0), (50, 20, 50)))['twilight_crossings'], [])
        plateau = tc.analyze_frames(sequence((3, 3, -6), (100, 100, 20)))
        self.assertEqual(len(plateau['twilight_crossings']), 1)
        self.assertIn('TWILIGHT_CLIFF', tc.analyze_frames(sequence(values=(0, 0, 0, 0)))['flags'])
        self.assertEqual(tc.analyze_frames(sequence((3, 3), (100, 100)))['largest_twilight_drop_per_degree'], 0)

    def test_clear_moon_and_exclusions(self):
        flag = 'CLEAR_MOON_NIGHT_UNDEREXPOSED'
        self.assertIn(flag, tc.analyze_frame(image(20), manifest(-30))['flags'])
        self.assertIn(flag, tc.HARD_FLAGS)
        for overrides in (dict(cloud_coverage=.6), dict(moon_illumination=.89),
                          dict(storm_intensity=.1), dict(rain_intensity=.1)):
            self.assertNotIn(flag, tc.analyze_frame(image(20), manifest(-30, **overrides))['flags'])
        self.assertNotIn(flag, tc.analyze_frame(image(35), manifest(-30))['flags'])
        self.assertNotIn(flag, tc.analyze_frame(image(20), manifest(-18))['flags'])

    def test_weather_slow_churn_and_one_front(self):
        slow = [(image(80), manifest(10, i*1800, wind_strength=.1+i*.03,
                 cloud_coverage=.2+i*.01, weather_intensity=i*.02,
                 wind_direction_x=math.cos(i*.05), wind_direction_z=math.sin(i*.05))) for i in range(12)]
        self.assertNotIn('WEATHER_CHURN', tc.analyze_frames(slow)['flags'])
        self.assertIn('WEATHER_CHURN', tc.HARD_FLAGS)
        # Each independent channel can raise the gate; tick cadence is authoritative.
        for channel in ('wind_strength', 'cloud_coverage', 'weather_intensity', 'wind_direction'):
            churn = []
            for i in range(12):
                changes = ({'wind_direction_x': (-1)**i} if channel == 'wind_direction'
                           else {channel: .2 + .5*(i % 2)})
                churn.append((image(80), manifest(10, i*30, **changes)))
            self.assertIn('WEATHER_CHURN', tc.analyze_frames(churn)['flags'], channel)
        front = [(image(80), manifest(10, i*30, wind_strength=.1 if i < 6 else .9)) for i in range(12)]
        self.assertNotIn('WEATHER_CHURN', tc.analyze_frames(front)['flags'])
        brief = [(image(80), manifest(10, i*30, wind_strength=.1 + .8*(i % 2))) for i in range(3)]
        self.assertNotIn('WEATHER_CHURN', tc.analyze_frames(brief)['flags'])
        angles = [179, -179]*6
        wrapped = [(image(80), manifest(10, i*1800, wind_direction_x=math.cos(math.radians(a)),
                    wind_direction_z=math.sin(math.radians(a)))) for i, a in enumerate(angles)]
        self.assertAlmostEqual(tc.analyze_frames(wrapped)['weather_rates']['wind_direction_degrees']['p90_per_minute'], 2)

    def test_invalid_inputs_and_single_frame(self):
        with self.assertRaises(ValueError):
            tc.analyze_frames([])
        self.assertEqual(tc.analyze_frames([(image(80), manifest(0))])['flags'], [])
        for a in (np.zeros((0, 3, 3)), np.zeros((3, 3)), image(float('nan')), image(-1), image(256),
                  np.full((2, 2, 3), 'x'), np.zeros((2, 2, 3), dtype=complex)):
            with self.assertRaises(ValueError):
                tc.analyze_frame(a, manifest(0))
        for key in manifest(0)['render_settings']:
            bad = manifest(0)
            del bad['render_settings'][key]
            with self.assertRaises(KeyError, msg=key):
                tc.analyze_frame(image(80), bad)
        for changes in (dict(sun_direction_y=2), dict(wind_strength=float('inf')),
                        dict(cloud_coverage=-.1), dict(wind_direction_x=0),
                        dict(sun_direction_x=0), dict(weather_intensity=True)):
            with self.assertRaises(ValueError):
                tc.analyze_frame(image(80), manifest(0, **changes))
        for ticks in ((0, 0), (2, 1)):
            with self.assertRaises(ValueError):
                tc.analyze_frames([(image(80), manifest(0, tick)) for tick in ticks])
        for tick in (-1, .5, float('nan'), '30'):
            with self.assertRaises(ValueError):
                tc.analyze_frame(image(80), manifest(0, tick))

    def test_loader_reports_and_cli(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root/'report.json'
            def run(*args):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    return tc.main(['analyze', str(root), *args])
            self.assertEqual(run('--strict', '--json', str(output)), 2)
            self.assertFalse(output.exists())
            for i, (a, m) in enumerate(sequence(values=(120, 100, 20, 15))):
                Image.fromarray(a.astype(np.uint8)).save(root/f'frame_{i:04}.ppm')
                (root/f'frame_{i:04}.manifest.json').write_text(json.dumps(m), encoding='utf-8')
            self.assertEqual(run('--json', str(output)), 0)
            self.assertEqual(run('--strict'), 1)
            self.assertIn('TWILIGHT_CLIFF', json.loads(output.read_text())['flags'])
            self.assertIn('| setting |', tc.md(json.loads(output.read_text())))
            (root/'frame_0000.manifest.json').write_text('{', encoding='utf-8')
            saved = output.read_bytes()
            self.assertEqual(run('--json', str(output)), 2)
            self.assertEqual(output.read_bytes(), saved)
            (root/'frame_0000.manifest.json').unlink()
            self.assertEqual(run(), 2)
            (root/'frame_0000.manifest.json').write_text(json.dumps(manifest(6)), encoding='utf-8')
            (root/'frame_0000.ppm').unlink()
            self.assertEqual(run(), 2)  # orphan manifest
            (root/'frame_0000.ppm').write_bytes(b'P6\n12 10\n255\n')
            self.assertEqual(run(), 2)  # truncated image payload
            for i in range(4):
                Image.fromarray(image(80).astype(np.uint8)).save(root/f'frame_{i:04}.ppm')
            self.assertEqual(run('--strict'), 0)
            (root/'frame_0000.ppm').rename(root/'frame_0.ppm')
            (root/'frame_0000.manifest.json').rename(root/'frame_0.manifest.json')
            self.assertEqual(run('--strict'), 0)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0000.ppm')
            (root/'frame_0000.manifest.json').write_text(json.dumps(manifest(6)), encoding='utf-8')
            self.assertEqual(run(), 2)  # duplicate numerical index
            (root/'frame_0000.ppm').unlink()
            (root/'frame_0000.manifest.json').unlink()
            (root/'frame_bad.ppm').write_bytes(b'bad')
            self.assertEqual(run(), 2)
            (root/'frame_bad.ppm').unlink()
            # Directory inputs must be refused using the opened file descriptor.
            with self.assertRaises((ValueError, OSError)):
                with tc.regular_file(root):
                    self.fail('directory accepted')

    def test_bounds_and_file_refusals(self):
        with patch.object(tc, 'MAX_PIXELS', 1), self.assertRaises(ValueError):
            tc.analyze_frame(image(80), manifest(0))
        with patch.object(tc, 'MAX_FRAMES', 1):
            with self.assertRaises(ValueError):
                tc.analyze_frames(sequence())
            with self.assertRaises(ValueError):
                tc.summarize([{}, {}])
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for i in (2, 10):
                Image.fromarray(image(80).astype(np.uint8)).save(root/f'frame_{i}.ppm')
                (root/f'frame_{i}.manifest.json').write_text(json.dumps(manifest(0, i)), encoding='utf-8')
            self.assertEqual([m['simulation_tick'] for _, m in tc.load_pairs(root)], [2, 10])
            for constant in ('MAX_DIRECTORY_ENTRIES', 'MAX_FRAMES', 'MAX_MANIFEST_BYTES', 'MAX_PIXELS'):
                with patch.object(tc, constant, 1), self.assertRaises(ValueError, msg=constant):
                    list(tc.load_pairs(root))
            if hasattr(os, 'mkfifo'):
                fifo = root/'pipe'
                os.mkfifo(fifo)
                with self.assertRaises(ValueError):
                    with tc.regular_file(fifo):
                        self.fail('FIFO accepted')


if __name__ == '__main__':
    unittest.main()
