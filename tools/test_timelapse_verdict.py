#!/usr/bin/env python3
"""Stdlib regressions for binding strict verdicts to analyzed capture records."""
import contextlib
import copy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import timelapse
import timelapse_critique as tc

IDENTITY_FIELDS = ('simulation_tick', 'sun_elevation_degrees', 'mean_display_luma', 'moon_illumination')


def frame(tick=1800):
    return dict(simulation_tick=tick, sun_elevation=0.0, mean_luma=80.0,
                moon_illumination=1.0, cloud_coverage=0.2, storm_intensity=0.0,
                rain_intensity=0.0, wind_strength=0.3, wind_direction_degrees=0.0,
                weather_intensity=0.0)


def record(tick=1800):
    result = frame(tick)
    result['sun_elevation_degrees'] = result.pop('sun_elevation')
    result['mean_display_luma'] = result.pop('mean_luma')
    result.update(dict.fromkeys(tc.BAND_CHECK_INPUTS))
    result.update(horizon_band_unsupported=False, horizon_band_unjudged=False)
    return result


class CaptureVerdictTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.verdict = self.root / 'native.json'
        self.output = self.root / 'report.json'
        self.native = dict(schema='luminumbra.verdict.v1', verdict='pass', frames=2,
                           frame_records=[record(), record(3600)], checks=[
                               dict(id=identifier, status='pass')
                               for identifier in tc.MANDATORY_CHECKS['timelapse']])

    def test_showcase_refuses_a_ladder_fallback_in_any_view(self):
        def capture(command, **options):
            if "stdout" not in options:
                return
            self.assertEqual(options["stderr"], timelapse.subprocess.STDOUT)
            log = options["stdout"]
            log.write("Far world: requested=legacy effective=legacy refusal=None\n")
            log.write("SLOWFRAME far_requested=ladder far_effective=pending\n")
            if "--timelapse-vista" in command:
                log.write(fallback + "\n")
            log.write("Far world: requested=ladder effective=ladder refusal=None\n")

        report = dict(n_frames=1, frames=[dict(moon_disc_pixels=1)], flags=[])
        for label, fallback in (
                ("transition", "[info] Far world: requested=ladder effective=legacy refusal=WaterUnavailable"),
                ("slow", "SLOWFRAME far_requested=ladder far_effective=legacy far_refusal=WaterUnavailable")):
            with self.subTest(label=label), patch.object(timelapse.subprocess, "run", side_effect=capture), \
                    patch.object(tc, "load_pairs"), patch.object(tc, "analyze_frames", return_value=report):
                with self.assertRaisesRegex(ValueError, "vista.*WaterUnavailable"):
                    timelapse.capture_midnight_showcase(self.root / label, "capture-stub")

    def run_capture(self, native, strict=True, frames=None):
        self.verdict.write_text(json.dumps(native), encoding='utf-8')
        self.output.write_bytes(b'previous report\r\n')
        frames = [frame(), frame(3600)] if frames is None else frames
        report = dict(n_frames=len(frames), frames=frames, flags=[])
        # Pixel decoding and analysis have their own array tests. Keep this suite stdlib-only;
        # the real reader, validation, main argument wiring and output transaction run here.
        with patch.object(tc, 'load_pairs', return_value=iter(())), \
                patch.object(tc, 'analyze_frames', return_value=report), \
                patch.object(tc, 'md', return_value='report'), \
                contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()) as errors:
            result = tc.main(['analyze', str(self.root), '--verdict', str(self.verdict),
                              '--json', str(self.output)] + (['--strict'] if strict else []))
        if result == 2:
            self.assertEqual(self.output.read_bytes(), b'previous report\r\n')
        return result, errors.getvalue()

    def test_matching_capture_qualifies_in_both_modes(self):
        for mode in ('timelapse', 'survey'):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_capture(dict(self.native, mode=mode)), (0, ''))

    def test_zero_and_maximum_capture_values_match(self):
        frames = [frame(0), frame(2**64 - 1)]
        records = [record(0), record(2**64 - 1)]
        for index, (sun, luma, moon) in enumerate(((-90.0, 0.0, 0.0), (90.0, 255.0, 1.0))):
            frames[index].update(sun_elevation=sun, mean_luma=luma, moon_illumination=moon)
            records[index].update(sun_elevation_degrees=sun, mean_display_luma=luma,
                                  moon_illumination=moon)
        self.assertEqual(self.run_capture(dict(self.native, frame_records=records), frames=frames), (0, ''))
        frames = [frame(index) for index in range(tc.MAX_FRAMES)]
        native = dict(self.native, frames=tc.MAX_FRAMES,
                      frame_records=[record(index) for index in range(tc.MAX_FRAMES)])
        self.assertEqual(self.run_capture(native, frames=frames), (0, ''))

    def test_different_frame_count_is_refused(self):
        for count in (1, 3):
            native = dict(self.native, frames=count,
                          frame_records=[record(i * 1800) for i in range(count)])
            with self.subTest(count=count):
                code, error = self.run_capture(native)
                self.assertEqual(code, 2)
                self.assertIn('capture', error)
                self.assertEqual(self.run_capture(native, strict=False), (0, ''))

    def test_same_count_different_capture_is_refused(self):
        for key in IDENTITY_FIELDS:
            native = copy.deepcopy(self.native)
            native['frame_records'][1][key] += 1
            with self.subTest(field=key):
                code, error = self.run_capture(native)
                self.assertEqual(code, 2)
                self.assertIn(key, error)
                self.assertEqual(self.run_capture(native, strict=False), (0, ''))
        native = dict(self.native, frame_records=list(reversed(self.native['frame_records'])))
        self.assertEqual(self.run_capture(native)[0], 2)

    def test_capture_identity_fields_are_required_and_typed(self):
        for key in IDENTITY_FIELDS:
            for value in (None, True, '0', [], {}, float('nan'), float('inf'), 10 ** 400):
                native = copy.deepcopy(self.native)
                native['frame_records'][0][key] = value
                with self.subTest(field=key, value=value):
                    self.assertEqual(self.run_capture(native)[0], 2)
            native = copy.deepcopy(self.native)
            del native['frame_records'][0][key]
            with self.subTest(missing=key):
                self.assertEqual(self.run_capture(native)[0], 2)
        native = copy.deepcopy(self.native)
        native['frame_records'][0]['simulation_tick'] = 1800.0
        self.assertEqual(self.run_capture(native)[0], 2)

    def test_float_rounding_and_raw_weather_differences_match(self):
        native = copy.deepcopy(self.native)
        native['frame_records'][0]['mean_display_luma'] += 1e-6
        native['frame_records'][0]['sun_elevation_degrees'] += 1e-6
        # Disabled clouds and direct weather controls retain raw manifest settings,
        # whereas the native producer records effective overlays.
        native['frame_records'][0].update(cloud_coverage=0.0, wind_strength=0.0)
        self.assertEqual(self.run_capture(native), (0, ''))

    def test_existing_coverage_flag_refusals(self):
        for key in tc.BAND_COVERAGE_FLAGS:
            native = copy.deepcopy(self.native)
            del native['frame_records'][0][key]
            with self.subTest(missing=key):
                self.assertEqual(self.run_capture(native)[0], 2)
            for value in (None, 0, 1, 'false', [], {}):
                native['frame_records'][0][key] = value
                with self.subTest(field=key, value=value):
                    self.assertEqual(self.run_capture(native)[0], 2)

    def test_empty_capture_and_unreadable_or_partial_verdict_refuse(self):
        self.assertEqual(self.run_capture(dict(self.native, frames=0, frame_records=[]), frames=[])[0], 2)
        for payload in (b'', b'{', b'{}'):
            self.verdict.write_bytes(payload)
            with self.subTest(payload=payload), self.assertRaises(ValueError):
                tc.read_native_verdict(self.verdict, strict=True)
        self.verdict.unlink()
        with self.assertRaises(OSError):
            tc.read_native_verdict(self.verdict, strict=True)


if __name__ == '__main__':
    unittest.main()
