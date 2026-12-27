#!/usr/bin/env python3
"""Synthetic array/manifest regressions for the time-lapse capture gates."""
import ast
import contextlib
import io
import json
import math
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import timelapse
import timelapse_critique as tc
import test_frame_defects as tfd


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


def native_verdict(**fields):
    native = dict(schema='luminumbra.verdict.v1', frames=1,
                  frame_records=[blank_record()])
    native.update(fields)
    return native


def worst_case_native_verdict():
    # Stress the encoding budget with independent extrema. Negative unit metrics
    # cannot coexist in a valid capture; the native size test covers real frames.
    value = -1.2345678901234567e-300
    assert len(json.dumps(value)) == 24
    reason = '\x01'*512
    weather = dict.fromkeys(('cloud_coverage', 'weather_intensity', 'storm_intensity',
                             'rain_intensity'), value)
    records = []
    passages = []
    for index in range(10000):
        records.append(dict(
            simulation_tick=2**64-10000+index,
            sun_elevation_degrees=-6 if index % 2 == 0 else 2,
            moon_illumination=value, cloud_coverage=value, storm_intensity=value,
            rain_intensity=value, wind_strength=value, wind_direction_degrees=value,
            weather_intensity=value, mean_display_luma=value, ground_band_luma=value,
            sky_band_luma=value, horizon_row_step_excess=value, horizon_bright_band_excess=value,
            horizon_band_unsupported=False, horizon_band_unjudged=False,
            horizon_glow=dict(judged=False, excess_rgb=[value]*3, excess_luma=value,
                              chroma_ratio=value, peak_column_fraction=value),
            water_mesh_horizon=dict.fromkeys(('above_horizon_triangles', 'tilted_above_horizon_triangles',
                'near_vertical_triangles', 'triangles', 'unaudited_chunks'), 2**64-1),
            frame_health=reason, frame_health_flags=dict.fromkeys(
                ('anomalous', 'likely_black_frame', 'likely_unlit', 'likely_blown',
                 'likely_edge_black_wedge', 'likely_bright_specks'), False),
            analysis_width=2**31-1, analysis_height=2**31-1,
            edge_black=dict(pixels=2**64-1, fraction=value,
                            bbox=[2**31-1]*4, ring_luma=value,
                            touches=dict.fromkeys(('left', 'right', 'top', 'bottom'), False)),
            bright_specks=dict(count=2**64-1, per_megapixel=value, brightest_luma=value,
                               evaluated=False, precipitation_particles=2**64-1)))
        if index:
            passages.append(dict(
                direction='rising' if index % 2 else 'setting',
                first_frame=index-1, last_frame=index, whole_frame_ratio=value,
                ground_band_ratio=value, sky_band_ratio=value, weather_eligible=False,
                weather_ineligible_reason='cloud coverage >= 0.6 or storm/rain > 0',
                weather_plus2=weather, weather_minus5=weather))
    checks = [
        dict(id='twilight_cliff', measured=value, limit=.4, status='unmeasured',
             detail='weather eligibility: one or more passages are ineligible',
             weather_pin='clear', weather_eligible=False, ground_band_ratio=value,
             ground_band_below_limit=False, sky_band_ratio=value, sky_band_below_limit=False,
             failed_layers=["whole_frame", "ground_band", "sky_band"], passages=passages),
        dict(id='clear_moon_night_underexposed', measured=value, limit=35., status='unmeasured',
             detail='minimum display luma: sun < -18, moon >= 0.9, clouds < 0.6, storm/rain == 0',
             sky_band_min_luma=value, ground_band_min_luma=value),
        dict(id='weather_churn', measured={key: dict(p90=value, exceedances=9999) for key in (
            'wind_strength', 'wind_direction_degrees', 'cloud_coverage', 'weather_intensity')},
             limit=dict(wind_strength=1., wind_direction_degrees=90., cloud_coverage=.5,
                        weather_intensity=1.), status='unmeasured',
             detail='rates/minute (1800 ticks); fail quantity iff p90 > bound and >= 3 exceedances; direction wraps'),
        dict(id='frame_health', measured=10000, limit=0, status='fail',
             detail='first anomalous frame index 9999: '+reason),
        dict(id='edge_black_wedge', measured=10000, limit=0, status='fail',
             detail='first flagged frame index 9999: pixels=18446744073709551615, '
                    'fraction=0.020000, ring_luma=1.000000'),
        dict(id='bright_specks', measured=10000, limit=0, status='fail',
             detail='first flagged frame index 9999: count=18446744073709551615, '
                    'per_megapixel=1000000.000000'),
        dict(id='run_complete', measured=None, limit=None, status='unmeasured', detail=reason)]
    checks += [dict(id=identifier, measured=value, limit=2., status='fail', detail='audit')
               for identifier in ('predawn_glow', 'night_horizon_row_step', 'night_horizon_bright_band',
                                  'water_above_horizon', 'water_near_vertical')]
    checks[-5].update(achromatic_frames=10000, max_chroma_ratio=value, first_flagged_frame=9999)
    checks[-4]['bright_band_max_excess'] = value
    checks[-2]['max_above_horizon_triangles'] = 2**64-1
    return dict(schema='luminumbra.verdict.v1' , engine_version='0.3.2-dev', git_sha='0'*12,
                rules_revision=2**32-1, mode='timelapse', weather_pin='clear', frames=10000,
                frame_records=records, checks=checks, verdict='fail')


def blank_record():
    """A strict-complete frame record: every band input null and both coverage flags false."""
    return dict(dict.fromkeys(tc.BAND_CHECK_INPUTS), horizon_band_unsupported=False, horizon_band_unjudged=False,
                simulation_tick=0, sun_elevation_degrees=0.0, mean_display_luma=80.0,
                moon_illumination=1.0, cloud_coverage=0.2, storm_intensity=0.0,
                rain_intensity=0.0, wind_strength=0.3, wind_direction_degrees=0.0,
                weather_intensity=0.0)


def capture_records(pairs):
    records = []
    for pixels, metadata in pairs:
        metrics = tc.analyze_frame(pixels, metadata)
        entry = blank_record()
        entry.update({key: metrics[key] for key in entry.keys() & metrics.keys()})
        entry.update(sun_elevation_degrees=metrics['sun_elevation'],
                     mean_display_luma=metrics['mean_luma'])
        records.append(entry)
    return records


def band_parity_mismatches(fixture, owed_fn):
    """Names whose owed check set differs from the shared producer expectations."""
    defaults = dict(horizon_glow=None, horizon_row_step_excess=None,
                    horizon_bright_band_excess=None, horizon_band_unsupported=False,
                    horizon_band_unjudged=False, water_mesh_horizon=None)
    return [case['name'] for case in fixture['cases']
            if set(owed_fn([dict(defaults, **frame) for frame in case['frames']]))
            != set(case['expected_checks'])]


def horizon_band_parity_fixture():
    return json.loads((Path(__file__).resolve().parents[1] /
                       'test/rendering/fixtures/horizon_band_parity.json').read_text(encoding='utf-8'))


class TemporalTests(unittest.TestCase):
    def test_season_requires_a_leaf_shift_even_with_moving_background(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            result = root/'report.json'
            for i in (0, 1):
                (root/f'frame_{i:04}.manifest.json').write_text(
                    json.dumps(manifest(30, i*60)), encoding='utf-8')
                # The remaining material is grass, deliberately the old shared ID.
                (root/f'frame_{i:04}.season.pgm').write_bytes(
                    b'P5\n12 10\n255\n' + bytes([201])*24 + bytes([3])*96)

            def write_frame(i, leaf, grass):
                (root/f'frame_{i:04}.ppm').write_bytes(
                    b'P6\n12 10\n255\n' + bytes(leaf)*24 + bytes(grass)*96)

            def run(*args):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    return tc.main(['analyze', str(root), '--strict', '--json', str(result), *args])

            green, amber = (70, 130, 64), (145, 95, 56)
            write_frame(0, green, green)
            write_frame(1, green, green)
            self.assertEqual(run(), 1)
            self.assertIn('NO_AUTUMN_SHIFT', json.loads(result.read_text(encoding='utf-8'))['flags'])
            write_frame(1, green, amber)
            self.assertEqual(run('--season'), 1)
            write_frame(1, (95, 130, 64), green)  # +25/130 falls short of 0.20.
            self.assertEqual(run('--season'), 1)
            write_frame(1, (97, 130, 64), green)
            self.assertEqual(run('--season'), 0)
            write_frame(1, amber, green)
            self.assertEqual(run('--season'), 0)
            report = json.loads(result.read_text(encoding='utf-8'))
            self.assertAlmostEqual(report['leaf_rg_increase'], 145/95 - 70/130)
            self.assertEqual(report['frames'][0]['leaf_pixels'], 24)
            (root/'frame_0001.season.pgm').write_bytes(b'P5\n12 10\n255\n' + bytes([3])*120)
            self.assertEqual(run(), 2)
            (root/'frame_0001.season.pgm').unlink()
            self.assertEqual(run('--season'), 2)

    def test_fixed_daystep_ground_continuity_and_civil_twilight_balance(self):
        # Same cadence as the showcase. Only change the bottom 40% so whole-frame
        # and +/- endpoint ratios cannot stand in for a ground continuity check.
        def measure(ground, sky=120, skip=None):
            pairs = []
            for index, value in enumerate(ground):
                if index == skip:
                    continue
                angle = (22 + index)*math.tau/96
                elevation = math.degrees(math.asin(math.cos(angle)/math.sqrt(1.04)))
                pixels = image(sky)
                pixels[-4:] = value
                pairs.append((pixels, manifest(elevation, index*60)))
            return tc.analyze_frames(pairs)

        step = "TWILIGHT_GROUND_STEP"
        dark = "TWILIGHT_DARK_GROUND"
        stepped = [85, 80, 75, 40, 35, 30, 25, 20]
        report = measure(stepped)
        self.assertIn(step, report["flags"])
        self.assertNotIn(dark, report["flags"])
        passage, = report["twilight_continuity"]
        self.assertAlmostEqual(passage["max_step"], 35)
        self.assertAlmostEqual(passage["median_step"], 5)
        self.assertEqual(passage["step_frame"], 3)
        self.assertIn("| 35.00 | 3 | 5.00 |", tc.md(report))
        dawn, = tc.twilight_continuity(report["frames"][::-1])
        self.assertEqual(dawn["flags"], [step])
        self.assertEqual(dawn["step_frame"], 5)
        dim = measure([30, 25, 20, 15, 10, 5, 0, 0])
        self.assertIn(dark, dim["flags"])
        self.assertNotIn(step, dim["flags"])
        self.assertAlmostEqual(dim["twilight_continuity"][0]["min_ground_sky"], .125)
        smooth = measure([85, 75, 65, 55, 45, 35, 25, 15])
        self.assertFalse({step, dark}.intersection(smooth["flags"]))
        self.assertTrue({step, dark} <= tc.HARD_FLAGS)
        self.assertEqual(measure(stepped, skip=2)["twilight_continuity"], [])
        report["frames"][2]["rain_intensity"] = 1
        self.assertEqual(tc.twilight_continuity(report["frames"]), [])
        self.assertIn(step, measure([60]*4 + [30]*4)["flags"])
        self.assertNotIn(step, measure([60]*8)["flags"])

    def test_strict_requires_complete_native_frame_records(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_1.ppm')
            (root/'frame_1.manifest.json').write_text(json.dumps(manifest(0, 1800)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'
            record = blank_record()
            complete = dict(schema='luminumbra.verdict.v1', verdict='pass', frames=2,
                            frame_records=[dict(record), dict(record, simulation_tick=1800)], checks=[
                                dict(id=identifier, status='pass')
                                for identifier in tc.MANDATORY_CHECKS['timelapse']])

            def run(native, strict):
                verdict.write_text(json.dumps(native), encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as error:
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict),
                                      '--json', str(output)] + (['--strict'] if strict else []))
                return result, error.getvalue()

            self.assertEqual(run(complete, True), (0, ''))
            for frames in (1, tc.MAX_FRAMES):
                with self.subTest(valid_frames=frames):
                    verdict.write_text(json.dumps(dict(complete, frames=frames,
                        frame_records=[dict(record) for _ in range(frames)])), encoding='utf-8')
                    self.assertIsNone(tc.read_native_verdict(verdict, strict=True)['flags'])
            for value in (0, 0.0):
                with self.subTest(valid_step=value):
                    measured = dict(complete, frame_records=[dict(record),
                                    dict(record, simulation_tick=1800, horizon_row_step_excess=value)],
                                    checks=complete['checks'] + [dict(id=identifier, status='pass') for identifier in
                                                                  ('night_horizon_row_step', 'night_horizon_bright_band')])
                    self.assertEqual(run(measured, True), (0, ''))
            cases = []
            missing_frames = dict(complete)
            del missing_frames['frames']
            cases.append(('missing frame count', missing_frames, 'frames'))
            missing = dict(complete)
            del missing['frame_records']
            cases.append(('missing records', missing, 'frame_records'))
            for records in (None, [], [dict(record)], [dict(record)] * 3):
                cases.append(('record count', dict(complete, frame_records=records), 'frame_records'))
            for frames in (None, True, '2', 0, -1, tc.MAX_FRAMES + 1):
                cases.append(('frame count', dict(complete, frames=frames), 'frames'))
            for key in tc.BAND_CHECK_INPUTS:
                incomplete = dict(record)
                del incomplete[key]
                cases.append((key, dict(complete, frame_records=[dict(record), incomplete]),
                              rf'frame_records\[1\].*{key}'))
                for value in ('invalid', False, [], 1.0 if tc.BAND_CHECK_INPUTS[key][1] == (dict,) else {}):
                    cases.append((key, dict(complete, frame_records=[dict(record), dict(record, **{key: value})]),
                                  rf'frame_records\[1\].*{key}'))
            for value in (float('nan'), float('inf'), -float('inf'), 10 ** 400):
                cases.append(('nonfinite step', dict(complete, frame_records=[dict(record),
                              dict(record, horizon_row_step_excess=value)]),
                              r'frame_records\[1\].*horizon_row_step_excess'))
            for label, native, reason in cases:
                for mode in ('timelapse', 'survey'):
                    with self.subTest(case=label, native=native, mode=mode):
                        native = dict(native, mode=mode)
                        output.write_text('previous report', encoding='utf-8')
                        result, error = run(native, True)
                        self.assertEqual(result, 2)
                        self.assertRegex(error, reason)
                        self.assertEqual(output.read_text(encoding='utf-8'), 'previous report')
                        self.assertEqual(run(native, False), (0, ''))
            for records, reason in (('x', 'frame_records'), ({}, 'frame_records'),
                                    ([dict(record), None], r'frame_records\[1\]'),
                                    ([dict(record), []], r'frame_records\[1\]'),
                                    ([dict(record), 0], r'frame_records\[1\]')):
                with self.subTest(records=records):
                    result, error = run(dict(complete, frame_records=records), True)
                    self.assertEqual(result, 2)
                    self.assertRegex(error, reason)
                    self.assertEqual(run(dict(complete, frame_records=records), False)[0], 2)

    def test_layer_cliffs_and_night_minima(self):
        for ground, sky, layer in ((34.3, 71.3, 'ground_band'), (71.3, 34.3, 'sky_band')):
            upper, lower = image(100).astype(np.float64), image(70).astype(np.float64)
            lower[:3] = sky
            lower[-4:] = ground
            report = tc.analyze_frames([(upper, manifest(2)), (lower, manifest(-5, 1800))])
            self.assertEqual(report['twilight_failed_layers'], [layer])
            crossing = report['twilight_crossings'][0]
            self.assertAlmostEqual(crossing['sky_ratio'], sky/100, places=6)
            self.assertAlmostEqual(crossing['ground_ratio'], ground/100, places=6)
            self.assertNotIn('TWILIGHT_CLIFF', report['flags'])
            night = tc.analyze_frames([(lower, manifest(-22))])['night_luma_min']
            self.assertAlmostEqual(night['ground_band'], ground, places=5)
            self.assertAlmostEqual(night['sky_band'], sky, places=5)

    def test_every_native_failure_is_hard_and_legacy_stays_quiet(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'
            for identifier in tc.NATIVE_CHECKS:
                check = dict(id=identifier, status='fail', failed_layers=['ground_band'])
                verdict.write_text(json.dumps(native_verdict(checks=[check])), encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()):
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict), '--json', str(output), '--strict'])
                self.assertEqual(result, 1, identifier)
                report = json.loads(output.read_text(encoding="utf-8"))
                flag = 'NATIVE_' + identifier.upper()
                self.assertIn(flag, report['flags'])
                self.assertIn(flag, tc.HARD_FLAGS)
                if identifier == 'twilight_cliff':
                    self.assertEqual(report['native_verdict']['failed_layers'], ['ground_band'])
            complete = [dict(id=identifier, status='pass') for identifier in tc.MANDATORY_CHECKS['timelapse']]
            verdict.write_text(json.dumps(native_verdict(verdict='pass', checks=complete)),
                               encoding='utf-8')
            self.assertIsNone(tc.read_native_verdict(verdict)['flags'])
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(tc.main(['analyze', str(root), '--verdict', str(verdict), '--strict']), 0)

    def test_strict_rejects_every_non_passing_native_verdict(self):
        # Issue #1771: --strict must not treat unmeasured/unjudged checks or a non-passing
        # top-level verdict as success; only an all-pass verdict qualifies.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'

            def run(native, *args):
                verdict.write_text(json.dumps(native_verdict(**native)), encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()):
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict),
                                      '--json', str(output), *args])
                return result, json.loads(output.read_text(encoding="utf-8"))['flags']

            passing = [dict(id=identifier, status='pass') for identifier in tc.NATIVE_CHECKS]
            self.assertEqual(run(dict(verdict='pass', checks=passing), '--strict')[0], 0)
            for identifier in tc.NATIVE_CHECKS:
                for status in ('unmeasured', None, 'skipped'):
                    check = dict(id=identifier) if status is None else dict(id=identifier, status=status)
                    others = [c for c in passing if c['id'] != identifier]
                    with self.subTest(check=identifier, status=status):
                        # Even a top-level pass cannot hide a check that was never measured.
                        result, flags = run(dict(verdict='pass', checks=others + [check]), '--strict')
                        self.assertEqual(result, 1)
                        flag = 'NATIVE_UNMEASURED_' + identifier.upper()
                        self.assertIn(flag, flags)
                        self.assertIn(flag, tc.HARD_FLAGS)
                        self.assertEqual(run(dict(verdict='pass', checks=others + [check]))[0], 0)
            for verdict_value, flag in (('unmeasured', 'NATIVE_VERDICT_UNMEASURED'),
                                        ('fail', 'NATIVE_VERDICT_FAIL'), (None, 'NATIVE_VERDICT_INVALID'),
                                        ('PASS', 'NATIVE_VERDICT_INVALID'), (['pass'], 'NATIVE_VERDICT_INVALID')):
                native = dict(checks=passing) if verdict_value is None else dict(verdict=verdict_value, checks=passing)
                with self.subTest(verdict=verdict_value):
                    result, flags = run(native, '--strict')
                    self.assertEqual(result, 1)
                    self.assertIn(flag, flags)
                    self.assertIn(flag, tc.HARD_FLAGS)
                    self.assertEqual(run(native)[0], 0)

    def test_strict_rejects_incomplete_and_unknown_check_lists(self):
        # A native verdict labelled pass must still carry every mandatory check, and
        # only known check ids: an empty or partial list cannot qualify.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'

            def run(native, *args):
                verdict.write_text(json.dumps(native_verdict(verdict='pass', **native)),
                                   encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()):
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict),
                                      '--json', str(output), *args])
                return result, json.loads(output.read_text(encoding="utf-8"))['flags']

            def passing(identifiers):
                return [dict(id=identifier, status='pass') for identifier in identifiers]

            timelapse = tc.MANDATORY_CHECKS['timelapse']
            self.assertEqual(run(dict(checks=passing(timelapse)), '--strict')[0], 0)
            # Optional band checks are allowed when present.
            optional = ('predawn_glow', 'night_horizon_row_step', 'water_above_horizon', 'water_near_vertical')
            self.assertEqual(run(dict(checks=passing(timelapse + optional)), '--strict')[0], 0)
            # An empty list and a missing list both fail strict and name every missing check.
            for native in (dict(checks=[]), dict()):
                with self.subTest(native=native):
                    result, flags = run(native, '--strict')
                    self.assertEqual(result, 1)
                    for identifier in timelapse:
                        self.assertIn('NATIVE_MISSING_' + identifier.upper(), flags)
                    self.assertEqual(run(native)[0], 0)
            # Dropping any single mandatory check fails strict; dropping an optional one does not.
            for missing in timelapse:
                with self.subTest(missing=missing):
                    result, flags = run(dict(checks=passing(i for i in timelapse if i != missing)), '--strict')
                    self.assertEqual(result, 1)
                    self.assertEqual(flags, ['NATIVE_MISSING_' + missing.upper()])
                    self.assertIn(flags[0], tc.HARD_FLAGS)
            # Only present optional checks are judged: a failing one is still hard.
            result, flags = run(dict(checks=passing(timelapse) + [dict(id='predawn_glow', status='fail')]),
                                '--strict')
            self.assertEqual((result, flags), (1, ['NATIVE_PREDAWN_GLOW']))
            # Unknown ids, including non-string ones, are rejected whatever their status.
            for unknown in ('made_up_check', 'run_complete', '', None, 7, 1.5, True, ['frame_health'], [['x']],
                            {}, {'id': 'frame_health'}):
                with self.subTest(unknown=unknown):
                    result, flags = run(dict(checks=passing(timelapse) + [dict(id=unknown, status='pass')]),
                                        '--strict')
                    self.assertEqual((result, flags), (1, ['NATIVE_UNKNOWN_CHECK']))
                    self.assertIn('NATIVE_UNKNOWN_CHECK', tc.HARD_FLAGS)
                    self.assertEqual(run(dict(checks=passing(timelapse) + [dict(id=unknown, status='pass')]))[0], 0)
            # A check object without an id is unknown too.
            result, flags = run(dict(checks=passing(timelapse) + [dict(status='pass')]), '--strict')
            self.assertEqual((result, flags), (1, ['NATIVE_UNKNOWN_CHECK']))
            # Survey verdicts need only the defect checks; any other mode keeps the full set.
            survey = tc.MANDATORY_CHECKS['survey']
            self.assertEqual(run(dict(mode='survey', checks=passing(survey)), '--strict')[0], 0)
            for mode in ('timelapse', 'bogus', None):
                with self.subTest(mode=mode):
                    result, flags = run(dict(mode=mode, checks=passing(survey)), '--strict')
                    self.assertEqual(result, 1)
                    self.assertIn('NATIVE_MISSING_TWILIGHT_CLIFF', flags)
            result, flags = run(dict(mode='survey', checks=passing(survey[:-1])), '--strict')
            self.assertEqual((result, flags), (1, ['NATIVE_MISSING_BRIGHT_SPECKS']))

    def test_non_boolean_band_coverage_flags_are_refused(self):
        # A truthy non-boolean coverage flag must not be read as false: that would drop the owed
        # band checks and let strict qualification pass without them.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'
            checks = [dict(id=identifier, status='pass') for identifier in tc.MANDATORY_CHECKS['timelapse']]

            def run(record):
                # Strict reading requires the frame count and every band input (#1930), so each
                # record starts complete and only the flag under test varies.
                record = dict(blank_record(), **record)
                verdict.write_text(json.dumps(dict(schema='luminumbra.verdict.v1', verdict='pass', checks=checks,
                                                   frames=1, frame_records=[record])), encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    return tc.main(['analyze', str(root), '--verdict', str(verdict), '--json', str(output),
                                    '--strict'])

            for key in ('horizon_band_unsupported', 'horizon_band_unjudged'):
                for value in (1, 0, 'true', 'false', None, 1.0, [], {}):
                    with self.subTest(key=key, value=value):
                        self.assertEqual(run({key: value}), 2)
                        with self.assertRaisesRegex(ValueError, 'coverage flags must be booleans'):
                            tc.read_native_verdict(verdict)
                with self.subTest(key=key, value=False):
                    self.assertEqual(run({key: False}), 0)
            # A real true owes the band checks, which this list lacks.
            self.assertEqual(run({'horizon_band_unsupported': True}), 1)
            self.assertEqual(run({}), 0)
            self.assertEqual(tc.BAND_COVERAGE_FLAGS, ('horizon_band_unsupported', 'horizon_band_unjudged'))

    def test_strict_requires_both_band_coverage_flags(self):
        # A record without a coverage flag could owe no band checks and still pass strict, and the
        # producer never writes both true (#1935 review).
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'
            checks = [dict(id=identifier, status='pass') for identifier in tc.MANDATORY_CHECKS['timelapse']]

            def run(record, strict=True):
                verdict.write_text(json.dumps(dict(schema='luminumbra.verdict.v1', verdict='pass', checks=checks,
                                                   frames=1, frame_records=[record])), encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as error:
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict), '--json', str(output)]
                                     + (['--strict'] if strict else []))
                return result, error.getvalue()

            self.assertEqual(run(blank_record()), (0, ''))
            for key in tc.BAND_COVERAGE_FLAGS:
                with self.subTest(missing=key):
                    record = blank_record()
                    del record[key]
                    result, error = run(record)
                    self.assertEqual(result, 2)
                    self.assertIn(f'missing field {key}', error)
                    self.assertEqual(run(record, strict=False)[0], 0)
            both = dict(blank_record(), horizon_band_unsupported=True, horizon_band_unjudged=True)
            result, error = run(both)
            self.assertEqual(result, 2)
            self.assertIn('mutually exclusive', error)

    def test_strict_requires_the_band_checks_that_frame_records_owe(self):
        # A time-lapse verdict that carries a band input in its frame records must carry the
        # matching band check; omitting it cannot qualify as a pass under --strict.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            verdict, output = root/'native.json', root/'report.json'

            def run(native, *args):
                complete = native_verdict(verdict='pass', **native)
                complete['frames'] = len(complete['frame_records'])
                for index, entry in enumerate(complete['frame_records']):
                    entry['simulation_tick'] = index * 1800
                if complete['frames'] == 2:
                    Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_1.ppm')
                    (root/'frame_1.manifest.json').write_text(json.dumps(manifest(0, 1800)), encoding='utf-8')
                else:
                    (root/'frame_1.ppm').unlink(missing_ok=True)
                    (root/'frame_1.manifest.json').unlink(missing_ok=True)
                verdict.write_text(json.dumps(complete),
                                   encoding='utf-8')
                with contextlib.redirect_stdout(io.StringIO()):
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict),
                                      '--json', str(output), *args])
                return result, json.loads(output.read_text(encoding="utf-8"))['flags']

            def passing(identifiers):
                return [dict(id=identifier, status='pass') for identifier in identifiers]

            timelapse = tc.MANDATORY_CHECKS['timelapse']
            glow = dict(judged=True, excess_rgb=[0, 0, 0], excess_luma=0.0, chroma_ratio=0.0,
                        peak_column_fraction=0.0)
            water = dict(above_horizon_triangles=0, tilted_above_horizon_triangles=0,
                         near_vertical_triangles=0, triangles=4, unaudited_chunks=0)
            owed = {'horizon_glow': (glow, ('predawn_glow',)),
                    'horizon_row_step_excess': (0.0, ('night_horizon_row_step', 'night_horizon_bright_band')),
                    'horizon_bright_band_excess': (0.0, ('night_horizon_row_step', 'night_horizon_bright_band')),
                    'water_mesh_horizon': (water, ('water_above_horizon', 'water_near_vertical'))}
            for key, (value, checks) in owed.items():
                base = blank_record()
                records = [dict(base), dict(base, **{key: value})]
                with self.subTest(key=key):
                    # Complete lists qualify; explicitly null inputs owe no band checks.
                    self.assertEqual(run(dict(checks=passing(timelapse + checks), frame_records=records),
                                         '--strict')[0], 0)
                    quiet = [dict(base)]
                    self.assertEqual(run(dict(checks=passing(timelapse), frame_records=quiet),
                                         '--strict')[0], 0)
                    # Dropping every owed check, or any one of them, fails strict and names it.
                    for dropped in [checks] + [(check,) for check in checks if len(checks) > 1]:
                        kept = timelapse + tuple(check for check in checks if check not in dropped)
                        result, flags = run(dict(checks=passing(kept), frame_records=records), '--strict')
                        self.assertEqual(result, 1)
                        self.assertEqual(flags, sorted('NATIVE_MISSING_' + check.upper() for check in dropped))
                        for flag in flags:
                            self.assertIn(flag, tc.HARD_FLAGS)
                        # Without --strict the flags are still reported but do not block.
                        self.assertEqual(run(dict(checks=passing(kept), frame_records=records))[0], 0)
            # Survey mode never owes band checks, but still requires complete records.
            records = [blank_record()]
            records[0]['horizon_glow'] = glow
            survey = tc.MANDATORY_CHECKS['survey']
            self.assertEqual(run(dict(mode='survey', checks=passing(survey), frame_records=records),
                                 '--strict')[0], 0)
            self.assertEqual(run(dict(checks=passing(timelapse)), '--strict')[0], 0)
            # A malformed frame_records field is refused rather than ignored.
            for bad in ('x', {}, [1], [[]]):
                verdict.write_text(json.dumps(dict(schema='luminumbra.verdict.v1', verdict='pass',
                                                   checks=passing(timelapse), frame_records=bad)),
                                   encoding='utf-8')
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    tc.read_native_verdict(verdict)

    def test_owed_band_checks_match_the_release_validator(self):
        # The strict reader and the release gate must derive the same owed band checks.
        sys.path.insert(0, str(Path(__file__).resolve().parent/'release'))
        try:
            import validate_release_gates as gates
        finally:
            sys.path.pop(0)
        self.assertEqual({key: set(checks) for key, (checks, _) in tc.BAND_CHECK_INPUTS.items()},
                         {'horizon_glow': {'predawn_glow'},
                          'horizon_row_step_excess': {'night_horizon_row_step', 'night_horizon_bright_band'},
                          'horizon_bright_band_excess': {'night_horizon_row_step', 'night_horizon_bright_band'},
                          'water_mesh_horizon': {'water_above_horizon', 'water_near_vertical'}})
        glow = dict(judged=True, excess_rgb=[0, 0, 0], excess_luma=0.0, chroma_ratio=0.0,
                    peak_column_fraction=0.0)
        water = dict(above_horizon_triangles=0, tilted_above_horizon_triangles=0,
                     near_vertical_triangles=0, triangles=4, unaudited_chunks=0)
        base = {'sun_elevation_degrees': -30.0, 'horizon_glow': None, 'horizon_row_step_excess': None,
                'horizon_bright_band_excess': None, 'water_mesh_horizon': None,
                'horizon_band_unsupported': False, 'horizon_band_unjudged': False}
        for inputs in ({}, {'horizon_glow': glow}, {'horizon_row_step_excess': 0.1},
                       {'horizon_bright_band_excess': 0.1},
                       {'horizon_band_unjudged': True},
                       {'horizon_band_unjudged': True, 'water_mesh_horizon': water},
                       {'water_mesh_horizon': water},
                       {'horizon_glow': glow, 'horizon_row_step_excess': 0.1, 'water_mesh_horizon': water},
                       {'horizon_band_unsupported': True},
                       {'horizon_band_unsupported': True, 'water_mesh_horizon': water}):
            with self.subTest(inputs=sorted(inputs)):
                records = [dict(base), dict(base, **inputs)]
                self.assertEqual(set(tc.owed_band_checks(records)),
                                 set(gates.recompute_band_checks(records)))

    def test_shared_input_family_owes_each_check_once_in_stable_order(self):
        for coverage in ('horizon_band_unsupported', 'horizon_band_unjudged'):
            records = [{'horizon_row_step_excess': 0.5, 'horizon_bright_band_excess': 1.0},
                       {coverage: True}]
            self.assertEqual(tc.owed_band_checks(records),
                             ('predawn_glow', 'night_horizon_row_step', 'night_horizon_bright_band'))

    def test_owed_band_checks_match_the_shared_engine_parity_fixture(self):
        fixture = horizon_band_parity_fixture()
        self.assertGreaterEqual(len(fixture['cases']), 16)
        for case in fixture['cases']:
            with self.subTest(case=case['name']):
                self.assertEqual(set(tc.owed_band_checks(case['frames'])), set(case['expected_checks']))

    def test_shared_parity_helper_detects_the_old_input_contract(self):
        old_mapping = {
            'horizon_glow': (('predawn_glow',), (dict,)),
            'horizon_row_step_excess': (('night_horizon_row_step', 'night_horizon_bright_band'), (int, float)),
            'water_mesh_horizon': (('water_above_horizon', 'water_near_vertical'), (dict,)),
        }
        # Reproduce the old reader's absence of unjudged handling as well as its old mapping.
        def old_owed(records):
            return tc.owed_band_checks([dict(record, horizon_band_unjudged=False) for record in records])

        with patch.object(tc, 'BAND_CHECK_INPUTS', old_mapping), patch.object(
                tc, 'UNSUPPORTED_BAND_INPUTS', ('horizon_glow', 'horizon_row_step_excess')):
            mismatches = band_parity_mismatches(horizon_band_parity_fixture(), old_owed)
        self.assertTrue({'lone_bright_without_row_step', 'unjudged_night',
                         'bright_only_at_night_boundary'} <= set(mismatches))

    def test_shared_parity_helper_accepts_the_current_input_contract(self):
        self.assertEqual(band_parity_mismatches(horizon_band_parity_fixture(), tc.owed_band_checks), [])

    def test_edge_black_wedge_failure_blocks_strict(self):
        self.assert_native_failure_blocks_strict("edge_black_wedge")

    def test_bright_specks_failure_blocks_strict(self):
        self.assert_native_failure_blocks_strict("bright_specks")

    def assert_native_failure_blocks_strict(self, identifier):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            Image.fromarray(image(80).astype(np.uint8)).save(root / "frame_0.ppm")
            (root / "frame_0.manifest.json").write_text(json.dumps(manifest(0)), encoding="utf-8")
            verdict, output = root / "native.json", root / "report.json"
            verdict.write_text(json.dumps(native_verdict(checks=[
                dict(id=identifier, status="fail")])), encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                result = tc.main(["analyze", str(root), "--verdict", str(verdict),
                                  "--json", str(output), "--strict"])
            self.assertEqual(result, 1, identifier)
            self.assertIn("NATIVE_" + identifier.upper(), json.loads(output.read_text(encoding="utf-8"))["flags"])

    def test_repeated_elevations_match_native_first_segment(self):
        # Mirrors CaptureVerdict.RepeatedElevationsUseFirstContainingSegment.
        self.assertEqual(tc.twilight_crossings([]), [])
        for elevations, lumas, ratio, minus_cloud, plus_cloud in (
                ((-6, -5, -5, 2), (50, 20, 80, 100), .2, .2, .4),
                ((2, -5, -5, -6), (100, 80, 20, 50), .8, .2, .1)):
            with self.subTest(elevations=elevations):
                frames = []
                for index, (elevation, luma) in enumerate(zip(elevations, lumas)):
                    frames.append(dict(sun_elevation=elevation, mean_luma=luma,
                                       ground_luma=luma*.5, sky_luma=luma*.7, cloud_coverage=(index+1)*.1,
                                       weather_intensity=(index+1)*.05,
                                       storm_intensity=0., rain_intensity=0.))
                crossing, = tc.twilight_crossings(frames)
                self.assertEqual(crossing['ratio'], ratio)
                self.assertEqual(crossing['ground_ratio'], ratio)
                self.assertEqual(crossing['luma_minus5'], lumas[1])
                self.assertEqual(crossing['ground_luma_minus5'], lumas[1]*.5)
                upper = 100
                self.assertEqual(crossing['luma_plus2'], upper)
                self.assertEqual(crossing['ground_luma_plus2'], upper*.5)
                for key, cloud in (('weather_minus5', minus_cloud), ('weather_plus2', plus_cloud)):
                    self.assertEqual(crossing[key], dict(cloud_coverage=cloud,
                                                        weather_intensity=cloud*.5,
                                                        storm_intensity=0., rain_intensity=0.))
                self.assertEqual(crossing['direction'], 'rising' if elevations[0] < 0 else 'setting')
                # Rising spans .1--.4 and is ineligible; setting crosses within .1--.2.
                self.assertEqual(crossing['weather_eligible'], elevations[0] > 0)
                self.assertEqual(crossing['weather_reason'], None if elevations[0] > 0
                                 else 'cloud coverage change exceeds 0.20')

    def test_native_verdict_byte_limit_matches_producer_test(self):
        source = (Path(__file__).resolve().parents[1] /
                  'test/rendering/capture_verdict_test.cpp').read_text(encoding='utf-8')
        match = re.search(r'constexpr\s+std::size_t\s+kPythonVerdictByteLimit\s*=\s*([0-9\']+)\s*;', source)
        self.assertIsNotNone(match)
        self.assertEqual(int(match[1].replace("'", '')), tc.MAX_VERDICT_BYTES)
        validator = (Path(__file__).resolve().parent / "release/validate_release_gates.py").read_text(encoding="utf-8")
        limit = next(node.value for node in ast.parse(validator).body if isinstance(node, ast.Assign)
                     and any(isinstance(target, ast.Name) and target.id == "VERDICT_LIMIT" for target in node.targets))
        self.assertEqual(ast.literal_eval(limit), tc.MAX_VERDICT_BYTES)

    def test_maximum_native_verdict_is_read_and_analyzed(self):
        payload = json.dumps(worst_case_native_verdict(), separators=(',', ':')).encode('utf-8')
        self.assertLessEqual(len(payload), tc.VERDICT_PRODUCER_BYTES)
        self.assertGreaterEqual(len(payload), 5*4*1024*1024)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            verdict = root/'native.json'
            verdict.write_bytes(payload)
            with self.subTest(path='reader'):
                self.assertEqual(tc.read_native_verdict(verdict)['verdict'], 'fail')
                self.assertEqual(tc.read_native_verdict(verdict)['weather_pin'], 'clear')
            with self.subTest(path='cli'):
                Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
                (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
                output = root/'report.json'
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as error:
                    result = tc.main(['analyze', str(root), '--verdict', str(verdict), '--json', str(output)])
                self.assertEqual(result, 0, error.getvalue())
                native = json.loads(output.read_text(encoding='utf-8'))['native_verdict']
                self.assertEqual((native['verdict'], native['weather_pin']), ('fail', 'clear'))
        self.assertLessEqual(len(payload), tc.MAX_VERDICT_BYTES)

    def test_native_verdict_producer_bytes_match_producer_test(self):
        source = (Path(__file__).resolve().parents[1] /
                  'test/rendering/capture_verdict_test.cpp').read_text(encoding='utf-8')
        match = re.search(r'constexpr\s+std::size_t\s+kPythonVerdictProducerBytes\s*=\s*([0-9\']+)\s*;', source)
        self.assertIsNotNone(match)
        self.assertEqual(int(match[1].replace("'", '')), tc.VERDICT_PRODUCER_BYTES)

    def test_worst_case_covers_native_frame_keys_and_check_ids(self):
        source = (Path(__file__).resolve().parents[1] /
                  'src/luminumbra_client/rendering/CaptureVerdict.cpp').read_text(encoding='utf-8')
        record_source = source.split('records.push_back(', 1)[1].split('Json checks', 1)[0]
        keys = set(re.findall(r'\{"(\w+)",', record_source))
        keys.update(re.findall(r'\brecord\["(\w+)"\]\s*=', record_source))

        def flattened_keys(value):
            if isinstance(value, dict):
                return set(value).union(*(flattened_keys(child) for child in value.values()))
            if isinstance(value, list):
                return set().union(*(flattened_keys(child) for child in value))
            return set()

        worst = worst_case_native_verdict()
        self.assertTrue(keys)
        self.assertEqual(keys - flattened_keys(worst['frame_records'][0]), set())
        identifiers = set(re.findall(r'Check\(\s*"(\w+)"', source))
        identifiers.update(re.findall(r'Check\(specks\s*\?\s*"(\w+)"', source))
        identifiers.update(re.findall(r'Check\(specks\s*\?\s*"\w+"\s*:\s*"(\w+)"', source))
        self.assertTrue(identifiers)
        self.assertEqual(identifiers - {check['id'] for check in worst['checks']}, set())

    def test_native_verdict_exact_byte_boundary(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            verdict = root/'native.json'
            payload = json.dumps(dict(schema='luminumbra.verdict.v1', verdict='pass')).encode('utf-8')
            verdict.write_bytes(payload + b' '*(tc.MAX_VERDICT_BYTES-len(payload)))
            self.assertEqual(verdict.stat().st_size, tc.MAX_VERDICT_BYTES)
            self.assertEqual(tc.read_native_verdict(verdict)['verdict'], 'pass')
            Image.fromarray(image(80).astype(np.uint8)).save(root/'frame_0.ppm')
            (root/'frame_0.manifest.json').write_text(json.dumps(manifest(0)), encoding='utf-8')
            output = root/'report.json'
            args = ['analyze', str(root), '--verdict', str(verdict), '--json', str(output)]
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(tc.main(args), 0)
            saved = output.read_bytes()
            with verdict.open('ab') as stream:
                stream.write(b' ')
            self.assertEqual(verdict.stat().st_size, tc.MAX_VERDICT_BYTES+1)
            with self.assertRaisesRegex(ValueError, 'native verdict exceeds byte bound'):
                tc.read_native_verdict(verdict)
            with contextlib.redirect_stderr(io.StringIO()) as error:
                self.assertEqual(tc.main(args), 2)
            self.assertIn('native verdict exceeds byte bound', error.getvalue())
            self.assertEqual(output.read_bytes(), saved)

    def test_ground_band_rows_and_crossing_report(self):
        for rows in (1, 2, 3, 7, 10):
            a = np.full((rows, 2, 3), 100, dtype=np.uint8)
            count = max(1, int(rows*.40))
            a[-count:] = (10, 20, 30)
            result = tc.analyze_frame(a, manifest(2))
            self.assertAlmostEqual(result['ground_luma'], .2126*10 + .7152*20 + .0722*30)
        pairs = sequence((2, -5), (100, 60))
        pairs[1][0][-4:] = 10
        report = tc.analyze_frames(pairs)
        crossing = report['twilight_crossings'][0]
        self.assertAlmostEqual(crossing['ground_luma_plus2'], 100)
        self.assertAlmostEqual(crossing['ground_luma_minus5'], 10)
        self.assertAlmostEqual(crossing['ground_ratio'], .1)
        self.assertAlmostEqual(report['ground_ratio_min'], .1)
        self.assertNotIn('TWILIGHT_CLIFF', report['flags'])
        self.assertTrue(report['twilight_weather_eligible'])
        self.assertIn('Ground ratio', tc.md(report))
        self.assertIn('Weather eligible', tc.md(report))
        zero = tc.analyze_frames(sequence((2, -5), (0, 0)))
        self.assertEqual(zero['ground_ratio_min'], 0)
        single = tc.analyze_frames(sequence((0,), (50,)))
        self.assertIsNone(single['twilight_weather_eligible'])
        self.assertIsNone(single['ground_ratio_min'])

    def test_twilight_weather_eligibility_and_span_boundaries(self):
        self.assertNotIn('TWILIGHT_WEATHER_INELIGIBLE', tc.HARD_FLAGS)
        for changes in (dict(cloud_coverage=.7), dict(rain_intensity=.1),
                        dict(storm_intensity=.1), dict(cloud_coverage=.5),
                        dict(weather_intensity=.3)):
            pairs = sequence((2, -5), (100, 20))
            pairs[1][1]['render_settings'].update(changes)
            report = tc.analyze_frames(pairs)
            self.assertIn('TWILIGHT_WEATHER_INELIGIBLE', report['flags'], changes)
            self.assertNotIn('TWILIGHT_CLIFF', report['flags'], changes)
            self.assertFalse(report['twilight_weather_eligible'])
            self.assertIsNone(report['ground_ratio_min'])
            crossing = report['twilight_crossings'][0]
            self.assertFalse(crossing['weather_eligible'])
            self.assertTrue(crossing['weather_reason'])
        for key, baseline in (('cloud_coverage', .2), ('weather_intensity', 0)):
            pairs = sequence((2, -5), (100, 20))
            pairs[1][1]['render_settings'][key] = baseline + .2
            report = tc.analyze_frames(pairs)
            self.assertTrue(report['twilight_weather_eligible'])
            self.assertIn('TWILIGHT_CLIFF', report['flags'])
            self.assertIsNone(report['twilight_crossings'][0]['weather_reason'])
        # Only the segment endpoints around the crossings enter the span test.
        for elevations in ((10, 6, 2, -5, -10), (-10, -5, 2, 6, 10)):
            pairs = sequence(elevations, (100, 100, 100, 100, 100))
            pairs[0 if elevations[0] == 10 else -1][1]['render_settings']['cloud_coverage'] = .5
            self.assertTrue(tc.analyze_frames(pairs)['twilight_weather_eligible'])
        pairs = sequence((4, -10), (100, 20))
        pairs[1][1]['render_settings'].update(cloud_coverage=.4, weather_intensity=.2)
        crossing = tc.analyze_frames(pairs)['twilight_crossings'][0]
        self.assertAlmostEqual(crossing['weather_plus2']['cloud_coverage'], .2 + .2/7)
        self.assertAlmostEqual(crossing['weather_minus5']['weather_intensity'], .2*9/14)
        self.assertEqual(set(crossing['weather_plus2']),
                         {'cloud_coverage', 'weather_intensity', 'storm_intensity', 'rain_intensity'})
        mixed = sequence((2, -5, 2), (100, 60, 100))
        mixed[-1][1]['render_settings']['rain_intensity'] = .1
        report = tc.analyze_frames(mixed)
        self.assertFalse(report['twilight_weather_eligible'])
        self.assertAlmostEqual(report['ground_ratio_min'], .6)

    def test_native_verdict_cli_bounds_schema_and_strict(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root/'report.json'
            verdict = root/'native.json'
            for i, (a, m) in enumerate(sequence()):
                Image.fromarray(a.astype(np.uint8)).save(root/f'frame_{i}.ppm')
                (root/f'frame_{i}.manifest.json').write_text(json.dumps(m), encoding='utf-8')
            def run(*args):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    return tc.main(['analyze', str(root), '--verdict', str(verdict),
                                    '--json', str(output), *args])
            for status, expected in (('fail', 1), ('pass', 0)):
                twilight = dict(id='twilight_cliff', status=status, measured=.5,
                                ground_band_ratio=.2, weather_eligible=True)
                native = native_verdict(verdict=status, weather_pin='clear', frames=4,
                              frame_records=capture_records(sequence()),
                              checks=[twilight] + [dict(id=identifier, status='pass')
                                                   for identifier in tc.MANDATORY_CHECKS['timelapse'][1:]])
                verdict.write_text(json.dumps(native), encoding='utf-8')
                self.assertEqual(run('--strict'), expected)
                self.assertEqual(run(), 0)
                report = json.loads(output.read_text(encoding="utf-8"))
                self.assertEqual(report['native_verdict'],
                                 dict(checks={check['id']: check for check in native['checks']},
                                      flags=['NATIVE_TWILIGHT_CLIFF', 'NATIVE_VERDICT_FAIL'] if status == 'fail' else None,
                                      failed_layers=None, verdict=status, weather_pin='clear', twilight_status=status,
                                      twilight_measured=.5, ground_band_ratio=.2, weather_eligible=True))
                self.assertEqual('NATIVE_TWILIGHT_CLIFF' in report['flags'], status == 'fail')
            # A native pass preserves the independent pixel gate; weather softness stays non-hard.
            Image.fromarray(image(20).astype(np.uint8)).save(root/'frame_2.ppm')
            self.assertEqual(run('--strict'), 2)
            native['frame_records'] = capture_records(tc.load_pairs(root))
            verdict.write_text(json.dumps(native), encoding='utf-8')
            self.assertEqual(run('--strict'), 1)
            (root/'frame_2.manifest.json').write_text(json.dumps(manifest(-5, 3600, cloud_coverage=.7)), encoding='utf-8')
            native['frame_records'] = capture_records(tc.load_pairs(root))
            verdict.write_text(json.dumps(native), encoding='utf-8')
            self.assertEqual(run('--strict'), 0)
            self.assertIn('TWILIGHT_WEATHER_INELIGIBLE', json.loads(output.read_text(encoding="utf-8"))['flags'])
            (root/'frame_2.manifest.json').write_text(json.dumps(manifest(-5, 3600)), encoding='utf-8')
            Image.fromarray(image(55).astype(np.uint8)).save(root/'frame_2.ppm')
            native['frame_records'] = capture_records(tc.load_pairs(root))
            self.assertIn('NATIVE_TWILIGHT_CLIFF', tc.HARD_FLAGS)
            # Incomplete native verdicts carry no measurements, and strict mode fails closed on them.
            for native in (native_verdict(), native_verdict(checks=[dict(id='twilight_cliff')]),
                           native_verdict(checks=[dict(id='weather_churn')])):
                native.update(frames=4, frame_records=capture_records(tc.load_pairs(root)))
                verdict.write_text(json.dumps(native), encoding='utf-8')
                self.assertEqual(run(), 0)
                self.assertEqual(run('--strict'), 1)
                summary = json.loads(output.read_text(encoding="utf-8"))['native_verdict']
                self.assertEqual(summary['checks'], {check['id']: check for check in native.get('checks', [])} or None)
                self.assertTrue(all(value is None for key, value in summary.items() if key not in ('checks', 'flags')))
                self.assertIn('NATIVE_VERDICT_INVALID', summary['flags'])
            saved = output.read_bytes()
            for payload in ('{"schema":"wrong"}', '{', '[]', '['*2000 + ']'*2000,
                            '{"schema":"luminumbra.verdict.v1","checks":null}',
                            '{"schema":"luminumbra.verdict.v1","checks":[null]}',
                            json.dumps(native_verdict(checks=[dict(id='weather_churn', status='fail'),
                                                             dict(id='weather_churn', status='pass')]))):
                verdict.write_text(payload, encoding='utf-8')
                self.assertEqual(run('--strict'), 2)
                self.assertEqual(output.read_bytes(), saved)
            verdict.unlink()
            self.assertEqual(run(), 2)
            verdict.mkdir()
            self.assertEqual(run(), 2)
            verdict.rmdir()
            if hasattr(os, 'mkfifo'):
                os.mkfifo(verdict)
                self.assertEqual(run(), 2)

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
            self.assertIn('TWILIGHT_CLIFF', json.loads(output.read_text(encoding="utf-8"))['flags'])
            self.assertIn('| setting |', tc.md(json.loads(output.read_text(encoding="utf-8"))))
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


class MoonCameraTests(unittest.TestCase):
    def moon_frames(self):
        # Native sun travel points toward the moon, including the season's tilt.
        # At this pitch the disc centre is one third of the way down the frame.
        m = manifest(-60, time_of_day=.5, cloud_coverage=0, timelapse_camera="moon")
        pitch = math.radians(60) - math.atan(math.tan(math.radians(45)/2)/3)
        m["camera"] = dict(forward=[math.cos(pitch), math.sin(pitch), 0],
                           vertical_fov_degrees=45)
        sky = np.full((90, 120, 3), (40, 48, 75), dtype=np.uint8)
        yy, xx = np.indices(sky.shape[:2])
        disc = sky.copy()
        disc[(xx-60)**2 + (yy-30)**2 <= 4**2] = (224, 222, 211)
        return m, sky, disc

    def landscape_frame(self, view):
        m, sky, _ = self.moon_frames()
        del m["render_settings"]["timelapse_camera"]
        # Target minus position from TimelapseVista, with the horizon row counted
        # from the top at 45 degrees vertical FOV and 90 pixels high.
        delta, horizon = {"grove": ((0, -4.875, -20), 18),
                          "vista": ((-126, -8, -48), 38)}[view]
        length = math.hypot(*delta)
        m["camera"]["forward"] = [component / length for component in delta]
        if view == "vista":
            sky += 10
        return m, sky, horizon

    def test_showcase_requires_measurable_landscape_horizons(self):
        for view in ("grove", "vista"):
            for forward in ([0, -0.8, -0.6], [0, 0.8, -0.6]):
                m, sky, _ = self.landscape_frame(view)
                m["camera"]["forward"] = forward
                with self.subTest(view=view, forward=forward), self.assertRaisesRegex(
                        ValueError, "horizon"):
                    tc.analyze_frame(sky, m, showcase_view=view)
            # The horizon is in frame but there is no open sky to measure the dark strip.
            m, sky, _ = self.landscape_frame(view)
            with self.subTest(view=view, sky=False), self.assertRaisesRegex(ValueError, "horizon"):
                tc.analyze_frame(np.full_like(sky, 50), m, showcase_view=view)

    def test_showcase_rejects_moon_tag_on_landscapes(self):
        for view in ("grove", "vista"):
            m, sky, _ = self.landscape_frame(view)
            m["render_settings"]["timelapse_camera"] = "moon"
            with self.subTest(view=view), self.assertRaisesRegex(
                    ValueError, "unexpected.*camera tag"):
                tc.analyze_frame(sky, m, showcase_view=view)

    def test_showcase_requires_recorded_midnight_in_every_view(self):
        moon, _, disc = self.moon_frames()
        for view in ("grove", "vista", "moon"):
            m, pixels = (moon, disc) if view == "moon" else self.landscape_frame(view)[:2]
            m["render_settings"]["time_of_day"] = 0.45
            with self.subTest(view=view), self.assertRaisesRegex(ValueError, "midnight"):
                tc.analyze_frame(pixels, m, showcase_view=view)

    def test_moon_camera_requires_a_disc_at_the_projected_position(self):
        m, sky, disc = self.moon_frames()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / 'report.json'
            (root / 'frame_0000.manifest.json').write_text(json.dumps(m), encoding='utf-8')
            for pixels, count in ((sky, 0), (disc, 49)):
                with self.subTest(count=count), contextlib.redirect_stdout(io.StringIO()):
                    Image.fromarray(pixels).save(root / 'frame_0000.ppm')
                    status = tc.main(['analyze', directory, '--strict', '--json', str(output)])
                    self.assertEqual(status, 1 if count == 0 else 0)
                    report = json.loads(output.read_text(encoding='utf-8'))
                    self.assertEqual(report["flags"], ["MOON_DISC_MISSING"] if count == 0 else [])
                    self.assertEqual(report["frames"][0]["moon_disc_pixels"], count)
        # A framing regression must not turn the moon check into a skipped check.
        m["camera"]["forward"] = [-1, 0, 0]
        self.assertIn("MOON_DISC_MISSING", tc.analyze_frame(disc, m)["flags"])
        aimed = tc.analyze_frame(disc, m, showcase_view="moon")
        self.assertIn("MOON_DISC_MISSING", aimed["flags"])
        del m["render_settings"]["timelapse_camera"]
        self.assertEqual(tc.analyze_frame(sky, m)["flags"], [])

    def test_midnight_showcase_captures_and_checks_all_three_views(self):
        def capture(command, *, env, check, stdout, stderr):
            self.assertTrue(check)
            self.assertEqual(stderr, timelapse.subprocess.STDOUT)
            stdout.write("Far world: requested=ladder effective=ladder refusal=None\n")
            self.assertEqual(env["LUMIN_MOON"], "1")
            for flag in ("--hidden-window", "--no-audio", "--no-ui"):
                self.assertIn(flag, command)
            for option, value in (("--timelapse-frames", "1"), ("--timelapse-tod", "0.5"),
                                  ("--timelapse-weather", "clear"), ("--world-preset", "default")):
                self.assertEqual(command[command.index(option)+1], value)
            frames = Path(command[command.index("--timelapse-dir")+1])
            saves = Path(command[command.index("--save-root")+1])
            frames.mkdir()
            saves.mkdir()
            self.assertEqual("--timelapse-vista" in command, frames.name == "vista")
            self.assertEqual("--timelapse-moon" in command, frames.name == "moon")
            if frames.name == "moon":
                m, sky, disc = self.moon_frames()
                if case == "untagged":
                    del m["render_settings"]["timelapse_camera"]
                pixels = sky if case == "missing" else disc
            else:
                m, pixels, horizon = self.landscape_frame(frames.name)
                if frames.name == "vista" and case == "step":
                    # Inside the projected step window, above the midpoint window.
                    pixels[horizon-10:horizon-5] -= 24
                if frames.name == "grove" and case == "dip":
                    pixels[:horizon] -= np.linspace(0, 22, horizon, dtype=np.uint8)[:, None, None]
                if frames.name == "vista" and case == "rectangle":
                    pixels[5:25, 30:90] = (30, 114, 100)
            Image.fromarray(pixels).save(frames / "frame_0000.ppm")
            (frames / "frame_0000.manifest.json").write_text(json.dumps(m), encoding="utf-8")

        errors = {"missing": "MOON_DISC_MISSING", "untagged": "camera tag",
                  "step": "vista.*NIGHT_HORIZON_BAND", "dip": "grove.*NIGHT_HORIZON_DARK_BAND",
                  "rectangle": "vista.*AURORA_STRAIGHT_EDGE"}
        for case in (*errors, "pass"):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as directory, \
                    patch.object(timelapse.subprocess, "run", side_effect=capture) as run:
                root = Path(directory) / "showcase"
                gif = root / "midnight.gif"
                args = [str(root), "--midnight-showcase", "capture-stub", "-o", str(gif)]
                if case == "pass":
                    self.assertEqual(timelapse.main(args), 0)
                    with Image.open(gif) as result:
                        self.assertEqual(result.n_frames, 3)
                else:
                    with self.assertRaisesRegex(SystemExit, errors[case]):
                        timelapse.main(args)
                    self.assertFalse(gif.exists())
                self.assertEqual(run.call_count, 3)


class PixelDefectTests(unittest.TestCase):
    """Issue #1873: per-frame pixel detectors run on every time-lapse frame, so frames
    without a native verdict.json are still judged (red on the defect, quiet when clean)."""

    def series(self, frames, elevation, **settings):
        return [(a, manifest(elevation, i*1800, **settings)) for i, a in enumerate(frames)]

    def flags(self, frames, elevation, **settings):
        return tc.analyze_frames(self.series(frames, elevation, **settings))

    def test_edge_black_wedge_is_flagged_on_the_frame_that_has_it(self):
        clean = tfd.clean_scene()
        report = self.flags([clean, tfd.with_edge_wedge(clean), clean], 30)
        self.assertIn('EDGE_BLACK_WEDGE', report['flags'])
        self.assertEqual([('EDGE_BLACK_WEDGE' in f['flags']) for f in report['frames']], [False, True, False])
        self.assertIsNone(report['frames'][0]['edge_black_bbox'])
        x0, y0, x1, y1 = report['frames'][1]['edge_black_bbox']
        self.assertEqual((x1, y0, y1), (tfd.W - 1, 100, 180))
        self.assertNotIn('EDGE_BLACK_WEDGE', self.flags([clean]*3, 30)['flags'])
        self.assertIn('EDGE_BLACK_WEDGE', tc.HARD_FLAGS)

    def test_floating_dots_only_in_dry_weather(self):
        dots = tfd.with_specks(tfd.clean_scene())
        self.assertIn('BRIGHT_SPECKS', self.flags([dots], 30)['flags'])
        self.assertGreaterEqual(self.flags([dots], 30)['frames'][0]['bright_speck_per_megapixel'], 80)
        self.assertNotIn('BRIGHT_SPECKS', self.flags([dots], 30, rain_intensity=0.5)['flags'])
        self.assertNotIn('BRIGHT_SPECKS', self.flags([dots], 30, weather_intensity=0.4)['flags'])
        # Weather can clear while the last precipitation particles are still visible.
        clearing = self.flags([dots], 30, precipitation_particles=12)
        self.assertNotIn('BRIGHT_SPECKS', clearing['flags'])
        self.assertIsNone(clearing['frames'][0]['bright_speck_per_megapixel'])
        self.assertIn('BRIGHT_SPECKS', self.flags([dots], 30, precipitation_particles=0)['flags'])
        self.assertNotIn('BRIGHT_SPECKS', self.flags([tfd.clean_scene()], 30)['flags'])
        self.assertIn('BRIGHT_SPECKS', tc.HARD_FLAGS)

    def test_invalid_particle_count_cannot_silence_speck_check(self):
        for value in (-1, 0.5, True, None, "0"):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "precipitation_particles"):
                self.flags([image(120)], 30, precipitation_particles=value)

    def test_snow_streaks_need_snow_weather_without_rain(self):
        streaks = tfd.with_streaks(tfd.clean_scene())
        snow = dict(weather_type=2, weather_intensity=0.8)
        report = self.flags([streaks], 30, **snow)
        self.assertIn('SNOW_RAIN_STREAKS', report['flags'])
        self.assertGreater(report['frames'][0]['snow_streaks_per_megapixel'], 100)
        self.assertNotIn('SNOW_RAIN_STREAKS', self.flags([tfd.with_snowflakes(tfd.clean_scene())], 30, **snow)['flags'])
        # rain_intensity > 0 is real rain: streaks are expected, not a snow defect
        self.assertNotIn('SNOW_RAIN_STREAKS', self.flags([streaks], 30, rain_intensity=0.6, **snow)['flags'])
        self.assertNotIn('SNOW_RAIN_STREAKS', self.flags([streaks], 30, weather_type=1, weather_intensity=0.8)['flags'])
        self.assertIsNone(self.flags([streaks], 30)['frames'][0]['snow_streaks_per_megapixel'])
        self.assertIn('SNOW_RAIN_STREAKS', tc.HARD_FLAGS)

    def test_dusk_fog_wedge_needs_low_sun(self):
        wedge = tfd.with_fog_wedge(tfd.fog_scene())
        report = self.flags([wedge], 3)
        self.assertIn('DUSK_FOG_WEDGE', report['flags'])
        self.assertIsNotNone(report['frames'][0]['dusk_fog_wedge']['bbox'])
        self.assertNotIn('DUSK_FOG_WEDGE', self.flags([wedge], 40)['flags'])
        self.assertNotIn('DUSK_FOG_WEDGE', self.flags([tfd.fog_scene()], 3)['flags'])
        self.assertIn('DUSK_FOG_WEDGE', tc.HARD_FLAGS)

    def test_orange_canopy_shadow_needs_high_sun(self):
        shaded = tfd.shaded_scene((72, 44, 20))
        report = self.flags([shaded], 45)
        self.assertIn('CANOPY_SHADOW_ORANGE', report['flags'])
        self.assertTrue(report['frames'][0]['canopy_shadow']['detected'])
        self.assertNotIn('CANOPY_SHADOW_ORANGE', self.flags([shaded], 4)['flags'])
        self.assertNotIn('CANOPY_SHADOW_ORANGE', self.flags([tfd.shaded_scene((46, 58, 66))], 45)['flags'])
        self.assertIn('CANOPY_SHADOW_ORANGE', tc.HARD_FLAGS)

    def test_cli_strict_blocks_a_defect_series_and_passes_the_clean_one(self):
        def run(root, *args):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                return tc.main(['analyze', str(root), *args])
        for name, frames, expected in (('clean', [tfd.clean_scene()]*3, 0),
                                       ('wedge', [tfd.clean_scene(), tfd.with_edge_wedge(tfd.clean_scene())], 1)):
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                output = root/'report.json'
                for i, (a, m) in enumerate(self.series(frames, 30)):
                    Image.fromarray(np.clip(a, 0, 255).astype(np.uint8)).save(root/f'frame_{i:04}.ppm')
                    (root/f'frame_{i:04}.manifest.json').write_text(json.dumps(m), encoding='utf-8')
                self.assertEqual(run(root, '--strict', '--json', str(output)), expected, name)
                self.assertEqual('EDGE_BLACK_WEDGE' in json.loads(output.read_text(encoding='utf-8'))['flags'], bool(expected))


if __name__ == '__main__':
    unittest.main()
