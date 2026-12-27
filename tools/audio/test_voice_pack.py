#!/usr/bin/env python3
"""The voice pack validator accepts a sound pack and refuses each kind of fault in it."""

from __future__ import annotations

import copy
import json
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np  # noqa: E402
import flac_codec  # noqa: E402
import voice_export  # noqa: E402
import voice_pack  # noqa: E402
import voice_pack_fixture  # noqa: E402
import voice_perf  # noqa: E402

_WORK = tempfile.TemporaryDirectory()
_BASE = Path(_WORK.name) / "pack"


def setUpModule():
    sources = Path(_WORK.name) / "source"
    voice_pack_fixture.write_sources(sources)
    report = voice_export.export_pack(sources, _BASE, "synthetic")
    assert report["problems"] == [], report["problems"]


def tearDownModule():
    _WORK.cleanup()


class PackCase(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name) / "pack"
        shutil.copytree(_BASE, self.root)

    def read(self, name):
        return json.loads((self.root / name).read_text(encoding="utf-8"))

    def write(self, name, document):
        (self.root / name).write_text(json.dumps(document), encoding="utf-8")

    def edit_pack(self, change):
        document = self.read("pack.json")
        change(document)
        self.write("pack.json", document)

    def rewrite_perf(self, clip_id, change):
        """Writes a changed performance file and keeps pack.json's hash right, so only the change is at fault."""
        path = self.root / "lines" / f"{clip_id}.perf"
        model = voice_perf.from_bytes(path.read_bytes())
        change(model)
        data = voice_perf.to_bytes(model)
        path.write_bytes(data)
        self.edit_pack(lambda doc: next(c for c in doc["clips"] if c["id"] == clip_id)
                       .update(perf_sha256=voice_pack.sha256_hex(data)))

    def codes(self, decode=False):
        return [finding.code for finding in voice_pack.validate_pack_dir(self.root, decode)]

    def assert_only(self, code, decode=False):
        self.assertEqual(self.codes(decode), [code], [str(f) for f in voice_pack.validate_pack_dir(self.root, decode)])


class Accepts(PackCase):
    def test_exported_pack_is_valid_down_to_the_samples(self):
        self.assertEqual(voice_pack.validate_pack_dir(self.root, decode=True), [])

    def test_command_line_exit_codes_follow_the_findings(self):
        self.assertEqual(voice_pack.main([str(self.root)]), 0)
        (self.root / "lines" / "line_a.perf").unlink()
        self.assertEqual(voice_pack.main([str(self.root)]), 1)


class RefusesPerformances(PackCase):
    def test_missing_channel_is_refused(self):
        voices = self.read("voices.json")
        voices["voices"][0]["channels"].append("extra_channel")
        self.write("voices.json", voices)
        self.assertEqual(sorted(set(self.codes())), ["missing-channel"])

    def test_channel_the_voice_does_not_declare_is_refused(self):
        voices = self.read("voices.json")
        voices["voices"][0]["channels"].remove("c2")
        self.write("voices.json", voices)
        self.assertEqual(sorted(set(self.codes())), ["extra-channel"])

    def test_time_past_the_clip_end_is_refused(self):
        # Shorten the stored duration so that the events and keys now lie past it.
        path = self.root / "lines" / "line_a.perf"
        data = bytearray(path.read_bytes())
        struct.pack_into("<I", data, 8, 700)
        path.write_bytes(bytes(data))
        self.edit_pack(lambda doc: doc["clips"][0].update(perf_sha256=voice_pack.sha256_hex(bytes(data))))
        findings = voice_pack.validate_pack_dir(self.root)
        self.assertEqual([f.code for f in findings], ["bad-performance"])
        self.assertIn("past the clip end", findings[0].message)

    def test_performance_that_is_not_as_long_as_its_audio_is_refused(self):
        self.rewrite_perf("line_a", lambda model: model.update(duration_ms=model["duration_ms"] + 5))
        self.assert_only("duration-mismatch")

    def test_performance_naming_another_voice_than_the_manifest_is_refused(self):
        self.rewrite_perf("line_a", lambda model: model.update(voice="beta"))
        self.assertIn("performance-mismatch", self.codes())

    def test_caption_missing_from_a_locale_is_refused(self):
        table = self.read("text/en-US.json")
        del table["strings"]["speech.line_a"]
        self.write("text/en-US.json", table)
        self.assert_only("missing-text")

    def test_caption_longer_than_the_subtitle_queue_takes_is_refused(self):
        table = self.read("text/en-US.json")
        table["strings"]["speech.line_a"] = "x" * (voice_pack.MAX_CAPTION_BYTES + 1)
        self.write("text/en-US.json", table)
        self.assert_only("bad-text")


class CaptionTiming(PackCase):
    """The caption rule is anchored on the last audible sample, not on the end of the file."""

    @staticmethod
    def voice_then_silence(voice_ms: int, silence_ms: int, level: int = 8000):
        voiced = (level * np.sin(np.arange(voice_ms * 48) * 0.3)).astype(np.int16)
        return np.concatenate([voiced, np.zeros(silence_ms * 48, dtype=np.int16)])

    @staticmethod
    def perf(word_end, caption_end, duration):
        return {"words": [{"end_ms": word_end}], "subtitle": {"end_ms": caption_end}, "duration_ms": duration}

    def codes_for(self, pcm, word_end, caption_end):
        duration = pcm.size // 48
        return [f.code for f in voice_pack.caption_timing_findings(self.perf(word_end, caption_end, duration), pcm, "x")]

    def test_padding_after_the_last_word_is_not_a_fault_by_itself(self):
        # Voice to 1000 ms, then 300 ms of padding; words end at 1000, caption at 1100.
        self.assertEqual(self.codes_for(self.voice_then_silence(1000, 300), 1000, 1100), [])

    def test_the_last_audible_sample_is_found_below_the_peak_not_at_the_noise_floor(self):
        pcm = self.voice_then_silence(500, 200)
        pcm[-2000:-1000] = 30  # about -60 dB re the peak: not audible by the rule
        self.assertAlmostEqual(voice_pack.last_audible_ms(pcm), 500, delta=0.1)
        self.assertIsNone(voice_pack.last_audible_ms(np.zeros(100, dtype=np.int16)))

    def test_a_last_word_that_ends_long_after_the_voice_is_refused_and_a_late_one_within_the_limit_is_not(self):
        pcm = self.voice_then_silence(1000, 500)
        self.assertEqual(self.codes_for(pcm, 1000 + voice_pack.WORD_LATE_MS, 1500), [])
        self.assertEqual(self.codes_for(pcm, 1000 + voice_pack.WORD_LATE_MS + 1, 1500), ["word-after-voice"])

    def test_a_caption_that_ends_while_the_voice_still_speaks_is_refused(self):
        pcm = self.voice_then_silence(1000, 100)
        self.assertEqual(self.codes_for(pcm, 700, 1000 - voice_pack.CAPTION_EARLY_MS), [])
        self.assertEqual(self.codes_for(pcm, 700, 1000 - voice_pack.CAPTION_EARLY_MS - 1), ["caption-ends-early"])

    def test_too_long_a_silence_after_the_voice_is_refused(self):
        self.assertEqual(self.codes_for(self.voice_then_silence(500, voice_pack.DEAD_TAIL_MS), 500, 600), [])
        self.assertEqual(self.codes_for(self.voice_then_silence(500, voice_pack.DEAD_TAIL_MS + 1), 500, 600),
                         ["dead-tail"])

    def test_a_caption_that_ends_before_the_last_word_is_refused(self):
        self.rewrite_perf("line_a", lambda model: model["subtitle"].update(end_ms=model["words"][-1]["end_ms"] - 1))
        self.assert_only("caption-before-words")

    def test_the_rule_runs_when_a_pack_is_decoded(self):
        def shorten(model):
            model["words"] = [{"index": 0, "beat": 0, "start_ms": 100, "end_ms": 150}]
            model["subtitle"].update(start_ms=100, end_ms=150)
        self.rewrite_perf("line_a", shorten)
        self.assertEqual(self.codes(), [])
        self.assertEqual(self.codes(decode=True), ["caption-ends-early"])


class RefusesManifests(PackCase):
    def test_duplicate_id_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"].append(copy.deepcopy(doc["clips"][0])))
        self.assertIn("duplicate-id", self.codes())

    def test_two_clips_in_one_take_slot_are_refused(self):
        self.edit_pack(lambda doc: doc["clips"][1].update(
            line=doc["clips"][0]["line"], take=doc["clips"][0]["take"], mask=doc["clips"][0]["mask"]))
        self.assertIn("duplicate-take", self.codes())

    def test_a_clip_id_that_is_a_windows_device_name_is_refused_but_a_longer_one_is_not(self):
        for name in ("con", "prn", "aux", "nul", "com1", "com9", "lpt1", "lpt9"):
            with self.subTest(name):
                self.edit_pack(lambda doc: doc["clips"][0].update(id=name, line=name))
                self.assertIn("bad-field", self.codes())
        for name in ("com0", "com10", "console", "nul_", "lpt"):
            with self.subTest(name):
                self.assertTrue(voice_pack.valid_clip_id(name), name)

    def test_unknown_voice_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(voice="nobody"))
        self.assertIn("unknown-voice", self.codes())

    def test_mask_the_voice_does_not_declare_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(mask="not_declared"))
        self.assertIn("unknown-mask", self.codes())

    def test_changed_file_is_refused_by_its_hash(self):
        path = self.root / "lines" / "line_b.perf"
        data = bytearray(path.read_bytes())
        data[-1] ^= 1
        path.write_bytes(bytes(data))
        self.assertIn("hash-mismatch", self.codes())

    def test_listed_clip_without_a_file_is_refused(self):
        (self.root / "lines" / "line_c.flac").unlink()
        self.assert_only("missing-file")

    def test_file_no_clip_uses_is_refused(self):
        (self.root / "lines" / "orphan.flac").write_bytes(b"x")
        self.assert_only("stray-file")

    def test_clip_longer_than_the_pack_allows_is_refused(self):
        self.edit_pack(lambda doc: doc.update(max_clip_ms=1000))
        self.assertIn("clip-too-long", self.codes())

    def test_memory_limit_that_cannot_hold_one_clip_is_refused(self):
        self.edit_pack(lambda doc: doc.update(resident_limit_bytes=1000))
        self.assert_only("limit-too-small")

    def test_loudness_outside_the_tolerance_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(loudness_lufs=-23.6))
        self.assertIn("loudness-off", self.codes())

    def test_peak_above_the_ceiling_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(peak_dbfs=-1.0))
        self.assert_only("peak-too-high")

    def test_json_with_a_repeated_key_or_nan_is_refused(self):
        for text in ('{"schema": "a", "schema": "b"}', '{"schema": NaN}'):
            with self.subTest(text):
                (self.root / "pack.json").write_text(text, encoding="utf-8")
                self.assertEqual(self.codes(), ["unreadable-json"])


class RefusesAudio(PackCase):
    def test_pack_that_misstates_the_frame_count_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(frames=doc["clips"][0]["frames"] + 1))
        self.assertIn("frames-mismatch", self.codes())

    def test_recorded_loudness_is_checked_against_the_decoded_clip(self):
        self.edit_pack(lambda doc: doc["clips"][0].update(loudness_lufs=-24.2))
        self.assertEqual(self.codes(), [])  # inside the tolerance, so the manifest alone passes ...
        self.assertEqual(self.codes(decode=True), ["loudness-measure"])  # ... and the samples do not


class VoiceSetRules(unittest.TestCase):
    def test_duplicate_voice_channel_and_mask_are_refused(self):
        def doc(voices):
            return {"schema": voice_pack.VOICES_SCHEMA, "voices": voices}
        cases = {
            "duplicate-voice": doc([{"id": "a", "channels": ["x"], "masks": []},
                                    {"id": "a", "channels": ["x"], "masks": []}]),
            "duplicate-channel": doc([{"id": "a", "channels": ["x", "x"], "masks": []}]),
            "duplicate-mask": doc([{"id": "a", "channels": ["x"], "masks": ["m", "m"]}]),
        }
        for code, document in cases.items():
            with self.subTest(code):
                self.assertEqual([f.code for f in voice_pack.validate_voice_set(document)], [code])


class MaskFilterRules(unittest.TestCase):
    """voices.json may give a mask a runtime filter; the engine applies exactly these three numbers."""

    @staticmethod
    def voices(filters):
        voice = {"id": "a", "channels": ["x"], "masks": ["m", "n"]}
        if filters is not None:
            voice["mask_filters"] = filters
        return {"schema": voice_pack.VOICES_SCHEMA, "voices": [voice]}

    def codes(self, filters):
        return [f.code for f in voice_pack.validate_voice_set(self.voices(filters))]

    def test_a_voice_without_filters_and_one_with_valid_filters_are_accepted(self):
        good = {"m": {"pitch_ratio": 0.9, "lowpass_hz": 3000, "gain_db": -3.5},
                "n": {"pitch_ratio": 2, "lowpass_hz": 20000, "gain_db": -24}}
        self.assertEqual(self.codes(None), [])
        self.assertEqual(self.codes(good), [])

    def test_a_filter_for_a_mask_the_voice_does_not_declare_is_refused(self):
        self.assertEqual(self.codes({"z": {"pitch_ratio": 1, "lowpass_hz": 3000, "gain_db": 0}}), ["unknown-mask"])

    def test_every_number_is_held_to_its_range_and_must_be_a_finite_number(self):
        base = {"pitch_ratio": 1.0, "lowpass_hz": 3000.0, "gain_db": 0.0}
        bad = {"pitch_ratio": (0.49, 2.01, True, "1", None), "lowpass_hz": (199, 20001, float("inf")),
               "gain_db": (-24.1, 12.1, float("nan"))}
        for name, values in bad.items():
            for value in values:
                with self.subTest(name, value=value):
                    self.assertEqual(self.codes({"m": {**base, name: value}}), ["bad-field"])

    def test_missing_extra_and_non_object_entries_are_refused(self):
        full = {"pitch_ratio": 1.0, "lowpass_hz": 3000.0, "gain_db": 0.0}
        for label, filters in (("missing", {"m": {"pitch_ratio": 1.0}}), ("extra", {"m": {**full, "q": 1}}),
                               ("entry", {"m": [1, 2, 3]}), ("table", [])):
            with self.subTest(label):
                self.assertEqual(set(self.codes(filters)), {"bad-field"})


class RefusesTakeSlots(PackCase):
    def test_a_masked_variant_may_use_the_take_number_of_the_bare_line(self):
        def add_variant(doc):
            original = doc["clips"][0]
            variant = copy.deepcopy(original)
            variant.update(id=original["id"] + "_v", mask="field")
            doc["clips"].append(variant)
        self.edit_pack(add_variant)
        self.assertNotIn("duplicate-take", self.codes())

    def test_two_voices_may_share_a_line_and_take_slot_without_mixing(self):
        def share_line(doc):
            # clips[1] is voice "alpha" (mask None) and clips[2] is voice "beta" (mask None).
            doc["clips"][2].update(line=doc["clips"][1]["line"], take=doc["clips"][1]["take"], mask=None)
        self.edit_pack(share_line)
        self.assertNotIn("duplicate-take", self.codes())


class TextRules(PackCase):
    def test_text_that_ends_in_a_newline_is_refused_like_the_client_does(self):
        # Each field goes through the validator or the writer, not through a pattern of the test,
        # so a pattern used with `match` and `$` (which takes a trailing newline) is caught.
        fields = {
            "clip id": lambda doc: doc["clips"][0].update(id=doc["clips"][0]["id"] + "\n"),
            "line id": lambda doc: doc["clips"][0].update(line=doc["clips"][0]["line"] + "\n"),
            "audio hash": lambda doc: doc["clips"][0].update(audio_sha256=doc["clips"][0]["audio_sha256"] + "\n"),
            "perf hash": lambda doc: doc["clips"][0].update(perf_sha256=doc["clips"][0]["perf_sha256"] + "\n"),
            "locale": lambda doc: doc.update(locales=[doc["locales"][0] + "\n"]),
            "kind": lambda doc: doc["clips"][0].update(kind=doc["clips"][0]["kind"] + "\n"),
        }
        for name, change in fields.items():
            with self.subTest(name):
                self.setUp()  # A fresh copy of the pack for each field.
                self.edit_pack(change)
                self.assertIn("bad-field", self.codes())
        model = voice_perf.from_bytes((self.root / "lines" / "line_c.perf").read_bytes())
        for name in ("voice", "feeling", "text_key"):
            with self.subTest("performance " + name):
                changed = dict(model)
                changed[name] = model[name] + "\n"
                with self.assertRaises(voice_perf.PerfError):
                    voice_perf.to_bytes(changed)

    def test_flac_cut_at_any_length_is_a_flac_error(self):
        data = flac_codec.encode([(k % 120) * 40 - 2400 for k in range(480)])
        for length in range(0, len(data)):
            try:
                flac_codec.decode(data[:length])
            except flac_codec.FlacError:
                continue
            self.fail(f"a stream cut to {length} bytes decoded")


if __name__ == "__main__":
    unittest.main()
