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


class RefusesManifests(PackCase):
    def test_duplicate_id_is_refused(self):
        self.edit_pack(lambda doc: doc["clips"].append(copy.deepcopy(doc["clips"][0])))
        self.assertIn("duplicate-id", self.codes())

    def test_two_clips_in_one_take_slot_are_refused(self):
        self.edit_pack(lambda doc: doc["clips"][1].update(line=doc["clips"][0]["line"], take=doc["clips"][0]["take"]))
        self.assert_only("duplicate-take")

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


class TextRules(PackCase):
    def test_text_that_ends_in_a_newline_is_refused_like_the_client_does(self):
        patterns = (voice_pack.CLIP_ID, voice_pack.SHA256, voice_pack.LOCALE_ID,
                    voice_perf.IDENTIFIER, voice_perf.TEXT_KEY)
        samples = ("abc", "a" * 64, "en", "abc", "abc")
        for pattern, text in zip(patterns, samples):
            with self.subTest(pattern.pattern):
                self.assertIsNotNone(pattern.fullmatch(text))
                self.assertIsNone(pattern.fullmatch(text + "\n"))
        model = voice_perf.from_bytes((self.root / "lines" / "line_c.perf").read_bytes())
        model["voice"] += "\n"
        with self.assertRaises(voice_perf.PerfError):
            voice_perf.to_bytes(model)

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
