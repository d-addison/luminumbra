#!/usr/bin/env python3
"""The FLAC codec, the loudness meter and the pack exporter, on synthetic audio only."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import flac_codec  # noqa: E402
import voice_export  # noqa: E402
import voice_loudness  # noqa: E402
import voice_pack  # noqa: E402
import voice_pack_fixture  # noqa: E402
import voice_perf  # noqa: E402

RATE = 48000


def sine(seconds: float, hertz: float, peak_dbfs: float) -> np.ndarray:
    time = np.arange(int(seconds * RATE)) / RATE
    return np.round(np.sin(2 * np.pi * hertz * time) * 10 ** (peak_dbfs / 20) * 32767).astype("<i2")


class FlacCodec(unittest.TestCase):
    def test_every_kind_of_signal_comes_back_sample_for_sample(self):
        rng = np.random.default_rng(7)
        cases = {
            "silence": np.zeros(5000, "<i2"),
            "constant": np.full(5000, -321, "<i2"),
            "noise": rng.integers(-32768, 32768, 9000).astype("<i2"),
            "sine": sine(0.3, 440, -6),
            "full-scale square": np.tile(np.array([32767, -32768], "<i2"), 3000),
        }
        for name, pcm in cases.items():
            with self.subTest(name):
                decoded, rate = flac_codec.decode(flac_codec.encode(pcm))
                self.assertEqual(rate, RATE)
                np.testing.assert_array_equal(decoded, pcm)

    def test_lengths_around_the_block_size_come_back_whole(self):
        for count in (1, 2, flac_codec.BLOCK_SIZE - 1, flac_codec.BLOCK_SIZE, flac_codec.BLOCK_SIZE + 1):
            with self.subTest(count=count):
                pcm = sine(1.0, 300, -10)[:count]
                np.testing.assert_array_equal(flac_codec.decode(flac_codec.encode(pcm))[0], pcm)

    def test_each_frame_is_read_from_its_own_bytes_so_a_long_stream_is_not_read_quadratically(self):
        noise = np.random.default_rng(3).integers(-3000, 3000, RATE).astype("<i2")
        pcm = (sine(1.0, 300, -10) // 2 + noise).astype("<i2")  # Several frames, each of a few KB.
        data = flac_codec.encode(pcm)
        given = []
        real = flac_codec._BitReader

        class Spy(real):
            def __init__(self, chunk, position):
                given.append(len(chunk))
                super().__init__(chunk, position)

        flac_codec._BitReader = Spy
        try:
            np.testing.assert_array_equal(flac_codec.decode(data)[0], pcm)
        finally:
            flac_codec._BitReader = real
        self.assertGreater(len(given), 3)
        self.assertLessEqual(max(given), flac_codec.BLOCK_SIZE * 4 + 1024)

    def test_a_smooth_signal_is_smaller_than_the_wav(self):
        pcm = sine(1.0, 300, -20)
        self.assertLess(len(flac_codec.encode(pcm)), pcm.nbytes // 2)

    def test_streaminfo_states_the_length_and_rate(self):
        info = flac_codec.read_streaminfo(flac_codec.encode(sine(0.25, 300, -10)))
        self.assertEqual((info.sample_rate, info.channels, info.bits, info.samples), (RATE, 1, 16, RATE // 4))

    def test_a_damaged_stream_is_refused(self):
        data = bytearray(flac_codec.encode(sine(0.2, 300, -10)))
        for position in (len(data) // 2, len(data) - 1):
            damaged = bytearray(data)
            damaged[position] ^= 0x10
            with self.subTest(position=position), self.assertRaises(flac_codec.FlacError):
                flac_codec.decode(bytes(damaged))
        with self.assertRaises(flac_codec.FlacError):
            flac_codec.decode(bytes(data[: len(data) // 2]))
        with self.assertRaises(flac_codec.FlacError):
            flac_codec.decode(b"nope")


class Loudness(unittest.TestCase):
    def test_a_997_hz_sine_reads_its_known_level(self):
        # BS.1770 states a -3.01 dBFS-peak 997 Hz mono sine as -3.01 LKFS; dual mono adds 3.01 LU.
        pcm = sine(4.0, 997, -23.0)
        self.assertAlmostEqual(voice_loudness.integrated_lufs(pcm), -23.0, delta=0.15)

    def test_a_gain_change_moves_the_reading_by_the_same_amount(self):
        quiet, loud = sine(3.0, 500, -30), sine(3.0, 500, -20)
        self.assertAlmostEqual(
            voice_loudness.integrated_lufs(loud) - voice_loudness.integrated_lufs(quiet), 10.0, delta=0.05)

    def test_silent_blocks_around_the_speech_are_gated_out(self):
        # Ungated, 6 s of silence around 8 s of signal would read about 2.4 LU lower; the
        # few blocks that straddle the edges account for the small remainder.
        speech = sine(8.0, 500, -24)
        padded = np.concatenate([np.zeros(RATE * 3, "<i2"), speech, np.zeros(RATE * 3, "<i2")])
        self.assertAlmostEqual(
            voice_loudness.integrated_lufs(padded), voice_loudness.integrated_lufs(speech), delta=0.3)

    def test_the_sample_peak_is_the_largest_sample(self):
        pcm = np.zeros(100, "<i2")
        pcm[10] = -16384
        self.assertAlmostEqual(voice_loudness.sample_peak_dbfs(pcm), -6.0206, places=3)


class Export(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.source = self.work / "source"
        self.out = self.work / "pack"

    def export(self, **options):
        return voice_export.export_pack(self.source, self.out, "synthetic", **options)

    def test_every_clip_decodes_within_the_loudness_tolerance_and_does_not_clip(self):
        ids = voice_pack_fixture.write_sources(self.source)
        report = self.export()
        self.assertEqual(report["problems"], [])
        self.assertEqual(report["clips_written"], len(ids))
        self.assertLessEqual(report["loudness_error_lu"]["max_abs"], 0.3)
        self.assertEqual(voice_pack.validate_pack_dir(self.out, decode=True), [])
        for clip in json.loads((self.out / "pack.json").read_text(encoding="utf-8"))["clips"]:
            pcm, _ = flac_codec.decode((self.out / voice_pack.clip_paths(clip["id"])[0]).read_bytes())
            self.assertAlmostEqual(voice_loudness.integrated_lufs(pcm), clip["loudness_lufs"], delta=0.01)
            self.assertLess(int(np.abs(pcm.astype(np.int32)).max()), 32767)

    def test_the_exported_audio_is_the_source_audio_and_smaller(self):
        voice_pack_fixture.write_sources(self.source)
        report = self.export()
        self.assertLess(report["flac_bytes"], report["wav_bytes"])
        import wave
        with wave.open(str(self.source / "line_a.wav"), mode="rb") as handle:
            original = np.frombuffer(handle.readframes(handle.getnframes()), "<i2")
        decoded, _ = flac_codec.decode((self.out / "lines" / "line_a.flac").read_bytes())
        np.testing.assert_array_equal(decoded, original)

    def test_a_clip_that_is_not_at_the_target_loudness_is_refused(self):
        voice_pack_fixture.write_sources(self.source, target_lufs=-30.0)
        report = self.export()
        self.assertTrue(any("loudness-off" in problem for problem in report["problems"]), report["problems"])

    def test_a_clip_with_a_peak_over_the_ceiling_is_refused(self):
        voice_pack_fixture.write_sources(self.source, peak_limit_dbfs=-0.5)
        report = self.export()
        self.assertTrue(any("peak-too-high" in problem for problem in report["problems"]), report["problems"])

    def test_times_past_the_clip_end_are_refused_unless_clamping_is_asked_for(self):
        voice_pack_fixture.write_sources(self.source, overshoot_s=0.2)
        report = self.export()
        self.assertEqual(report["clips_written"], 0)
        self.assertEqual(len(report["rejected"]), 3)
        self.assertIn("past", report["rejected"][0]["reason"])

    def test_clamping_cuts_to_the_clip_end_and_counts_what_it_changed(self):
        voice_pack_fixture.write_sources(self.source, overshoot_s=0.2)
        report = self.export(clamp=True)
        self.assertEqual(report["problems"], [])
        self.assertEqual(report["clips_written"], 3)
        self.assertGreater(sum(report["clamped"].values()), 0)
        model = voice_perf.from_bytes((self.out / "lines" / "line_a.perf").read_bytes())
        self.assertEqual(max(event["end_ms"] for event in model["events"]), model["duration_ms"])
        for channel in model["channels"]:
            self.assertLessEqual(channel["keys"][-1][0], model["duration_ms"])

    def test_a_clamped_channel_key_holds_the_interpolated_value(self):
        stats = voice_export.Stats()
        keys = voice_export._channel_keys([[0.0, 0.0], [1.0, 0.5], [2.0, 1.0]], 1500, True, stats)
        self.assertEqual(keys, [[0, 0], [1000, 500], [1500, 750]])
        self.assertEqual(stats.clamped, {"channel key": 1})

    def rename_source(self, old, new, keep=False):
        document = json.loads((self.source / f"{old}.json").read_text(encoding="utf-8"))
        document["id"] = new
        (self.source / f"{new}.json").write_text(json.dumps(document), encoding="utf-8")
        data = (self.source / f"{old}.wav").read_bytes()
        (self.source / f"{new}.wav").write_bytes(data)
        if not keep:
            (self.source / f"{old}.json").unlink()
            (self.source / f"{old}.wav").unlink()

    def test_a_source_id_with_capitals_becomes_a_lower_case_pack_id(self):
        voice_pack_fixture.write_sources(self.source)
        self.rename_source("line_a", "Line_A")
        report = self.export()
        self.assertEqual(report["problems"], [])
        ids = [clip["id"] for clip in json.loads((self.out / "pack.json").read_text(encoding="utf-8"))["clips"]]
        self.assertIn("line_a", ids)
        self.assertNotIn("Line_A", ids)

    def test_two_sources_that_differ_only_by_case_are_refused(self):
        voice_pack_fixture.write_sources(self.source)
        self.rename_source("line_a", "LINE_A", keep=True)
        report = self.export()
        self.assertEqual(len(report["rejected"]), 1)
        self.assertIn("lower-cased", report["rejected"][0]["reason"])

    def edit_source(self, clip_id, change):
        path = self.source / f"{clip_id}.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        path.write_text(json.dumps(change(document)), encoding="utf-8")

    def test_a_source_of_an_odd_shape_is_a_rejected_line_not_a_crash(self):
        voice_pack_fixture.write_sources(self.source)
        self.edit_source("line_a", lambda d: {**d, "events": None})
        self.edit_source("line_b", lambda d: {**d, "subtitle": [1, 2]})
        self.edit_source("line_c", lambda d: [d])
        report = self.export()
        self.assertEqual(sorted(item["id"] for item in report["rejected"]), ["line_a", "line_b", "line_c"])
        self.assertEqual(report["clips_written"], 0)

    def test_a_source_missing_a_field_is_rejected_by_name_and_the_others_are_written(self):
        voice_pack_fixture.write_sources(self.source)
        self.edit_source("line_a", lambda d: {key: value for key, value in d.items() if key != "kind"})
        report = self.export()
        self.assertEqual([item["id"] for item in report["rejected"]], ["line_a"])
        self.assertIn("kind", report["rejected"][0]["reason"])
        self.assertEqual(report["clips_written"], 2)

    def test_when_every_line_is_rejected_no_manifest_is_written(self):
        voice_pack_fixture.write_sources(self.source)
        for clip_id in ("line_a", "line_b", "line_c"):
            self.edit_source(clip_id, lambda d: {**d, "kind": 3})
        report = self.export()
        self.assertEqual(report["clips_written"], 0)
        self.assertNotEqual(report["problems"], [])
        self.assertFalse(self.out.exists() and any(self.out.iterdir()))

    def test_a_run_that_stops_with_an_error_leaves_no_half_pack(self):
        voice_pack_fixture.write_sources(self.source)
        real = voice_pack.validate_pack_dir
        voice_pack.validate_pack_dir = lambda *args, **kwargs: (_ for _ in ()).throw(RuntimeError("stop"))
        try:
            with self.assertRaises(RuntimeError):
                self.export()
        finally:
            voice_pack.validate_pack_dir = real
        self.assertFalse(self.out.exists() and any(self.out.iterdir()))

    def test_a_source_named_like_a_windows_device_is_rejected(self):
        voice_pack_fixture.write_sources(self.source)
        self.rename_source("line_a", "NUL", keep=False)
        report = self.export()
        self.assertEqual([item["id"] for item in report["rejected"]], ["NUL"])
        self.assertEqual(report["clips_written"], 2)

    def test_an_output_folder_that_has_files_is_not_overwritten(self):
        voice_pack_fixture.write_sources(self.source)
        self.out.mkdir()
        (self.out / "keep.txt").write_text("x", encoding="utf-8")
        with self.assertRaises(voice_export.ExportError):
            self.export()
        self.assertEqual((self.out / "keep.txt").read_text(encoding="utf-8"), "x")


if __name__ == "__main__":
    unittest.main()
