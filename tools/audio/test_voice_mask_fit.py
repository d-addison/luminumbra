#!/usr/bin/env python3
"""The mask filter fit on a synthetic pair made by a known transform (no real content)."""
from __future__ import annotations

import io
import json
import sys
import tempfile
import unittest
import wave
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np  # noqa: E402
import voice_mask_fit as fit  # noqa: E402
import voice_pack  # noqa: E402

TRUE = {"pitch_ratio": 0.9, "lowpass_hz": 2500.0, "gain_db": -4.0}


def base_clip(seed: int, seconds: float = 3.0) -> np.ndarray:
    """Noise with a falling spectrum, as int16: stands in for a rendered line."""
    rng = np.random.default_rng(seed)
    count = int(seconds * fit.SAMPLE_RATE)
    spectrum = np.fft.rfft(rng.standard_normal(count))
    freqs = np.fft.rfftfreq(count, 1.0 / fit.SAMPLE_RATE)
    shaped = np.fft.irfft(spectrum / (1.0 + freqs / 3000.0), count)
    return np.round(shaped / np.abs(shaped).max() * 0.4 * 32767).astype(np.int16)


def masked_of(base: np.ndarray, filt: dict) -> np.ndarray:
    """What the filter does to `base`: slower playback, one-pole low-pass (exact magnitude), gain."""
    slow = fit.resample(base, filt["pitch_ratio"]) * 32768.0
    freqs = np.fft.rfftfreq(len(slow), 1.0 / fit.SAMPLE_RATE)
    shaped = np.fft.irfft(np.fft.rfft(slow) * np.sqrt(fit.one_pole_power(freqs, filt["lowpass_hz"])), len(slow))
    shaped *= 10.0 ** (filt["gain_db"] / 20.0)
    return np.round(shaped).astype(np.int16)


def write_wav(path: Path, samples: np.ndarray) -> None:
    with wave.open(str(path), mode="wb") as handle:
        handle.setnchannels(1)
        handle.setsampwidth(2)
        handle.setframerate(fit.SAMPLE_RATE)
        handle.writeframes(samples.astype("<i2").tobytes())


class FitsAKnownFilter(unittest.TestCase):
    def setUp(self):
        self.pairs = [(base, masked_of(base, TRUE)) for base in (base_clip(1), base_clip(2, 2.0))]

    def test_the_three_numbers_come_back_within_a_small_error(self):
        found = fit.fit_mask_filter(self.pairs)
        self.assertAlmostEqual(found["pitch_ratio"], TRUE["pitch_ratio"], delta=0.002)
        self.assertAlmostEqual(found["lowpass_hz"], TRUE["lowpass_hz"], delta=TRUE["lowpass_hz"] * 0.1)
        self.assertAlmostEqual(found["gain_db"], TRUE["gain_db"], delta=0.5)

    def test_the_fitted_filter_passes_the_duration_and_centroid_check(self):
        self.assertEqual(fit.verify_mask_filter(self.pairs, fit.fit_mask_filter(self.pairs)), [])

    def test_a_pair_that_differs_by_nothing_fits_an_open_filter(self):
        clip = base_clip(3)
        found = fit.fit_mask_filter([(clip, clip)])
        self.assertAlmostEqual(found["pitch_ratio"], 1.0, delta=0.0001)
        self.assertGreaterEqual(found["lowpass_hz"], 15000.0)
        self.assertAlmostEqual(found["gain_db"], 0.0, delta=0.3)


class VerifyCatchesAWrongFilter(unittest.TestCase):
    def setUp(self):
        base = base_clip(4)
        self.pairs = [(base, masked_of(base, TRUE))]

    def test_a_filter_that_leaves_the_voice_bright_misses_the_spectral_centroid(self):
        wrong = {**TRUE, "lowpass_hz": 20000.0}
        problems = fit.verify_mask_filter(self.pairs, wrong)
        self.assertEqual([p for p in problems if "centroid" in p], problems)
        self.assertEqual(len(problems), 1)

    def test_a_filter_that_keeps_the_speed_misses_the_duration(self):
        problems = fit.verify_mask_filter(self.pairs, {**TRUE, "pitch_ratio": 1.0})
        self.assertTrue(any("duration" in p for p in problems))

    def test_numbers_outside_the_allowed_ranges_are_named(self):
        problems = fit.verify_mask_filter(self.pairs, {"pitch_ratio": 3.0, "lowpass_hz": 100.0, "gain_db": 30.0})
        self.assertEqual([p.split()[0] for p in problems if "outside" in p], ["pitch_ratio", "lowpass_hz", "gain_db"])


class CommandLine(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = Path(temporary.name)
        base = base_clip(5)
        write_wav(self.dir / "base.wav", base)
        write_wav(self.dir / "masked.wav", masked_of(base, TRUE))
        self.voices = self.dir / "voices.json"
        self.voices.write_text(json.dumps({"schema": voice_pack.VOICES_SCHEMA, "voices": [
            {"id": "a", "channels": ["x"], "masks": ["m"]}]}), encoding="utf-8")

    def run_cli(self, *extra, mask="m"):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = fit.main(["--voice", "a", "--mask", mask, "--pair", str(self.dir / "base.wav"),
                             str(self.dir / "masked.wav"), *extra])
        return code, out.getvalue(), err.getvalue()

    def test_a_good_fit_is_written_into_voices_json_and_that_file_stays_valid(self):
        code, _, err = self.run_cli("--into", str(self.voices))
        self.assertEqual((code, err), (0, ""))
        document = json.loads(self.voices.read_text(encoding="utf-8"))
        self.assertEqual(voice_pack.validate_voice_set(document), [])
        self.assertAlmostEqual(document["voices"][0]["mask_filters"]["m"]["pitch_ratio"], 0.9, delta=0.002)

    def test_a_mask_the_voice_does_not_declare_is_refused_and_the_file_is_untouched(self):
        before = self.voices.read_bytes()
        code, _, err = self.run_cli("--into", str(self.voices), mask="other")
        self.assertEqual(code, 2)
        self.assertIn("does not declare", err)
        self.assertEqual(self.voices.read_bytes(), before)

    def test_a_pair_the_filter_cannot_reproduce_exits_1_and_writes_nothing(self):
        write_wav(self.dir / "masked.wav", np.tile(base_clip(5), 3))  # three times as long: ratio 0.33
        before = self.voices.read_bytes()
        code, _, err = self.run_cli("--into", str(self.voices))
        self.assertEqual(code, 1)
        self.assertIn("pitch_ratio", err)
        self.assertEqual(self.voices.read_bytes(), before)

    def test_a_missing_file_exits_2(self):
        (self.dir / "base.wav").unlink()
        self.assertEqual(self.run_cli()[0], 2)


if __name__ == "__main__":
    unittest.main()
