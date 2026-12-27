#!/usr/bin/env python3
"""The binary performance format: exact round trip, a fixed byte layout, and refusal of hostile input."""

from __future__ import annotations

import copy
import random
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import voice_perf as perf  # noqa: E402

MODEL = {
    "schema": perf.SCHEMA, "duration_ms": 1000, "gain_cdb": -250, "level_pct": 90, "distance_dm": 22,
    "voice": "va", "mask": "mk", "feeling": "fe", "text_key": "speech.one",
    "subtitle": {"start_ms": 10, "end_ms": 900},
    "channels": [{"name": "c0", "keys": [[0, 0], [500, 1000], [1000, 250]]},
                 {"name": "c1", "keys": [[20, 7]]}],
    "events": [{"start_ms": 0, "end_ms": 100, "source": "s0", "style": None},
               {"start_ms": 100, "end_ms": 200, "source": "s1", "style": "st0"}],
    "words": [{"index": 0, "beat": 1, "start_ms": 50, "end_ms": 150},
              {"index": 1, "beat": 2, "start_ms": 160, "end_ms": 300}],
    "contour": {"hop_ms": 10, "pitch_cst": [-100, 0, 100], "loudness_cdb": [-5000, -4000, 32767]},
}

# The bytes of MODEL. test/audio/voice_performance_test.cpp holds the same bytes and
# expects the same fields, so the two readers cannot drift apart.
GOLDEN_HEX = (
    "4c56504601000000e803000006ff16005a0000000100020003000a000000840300000a00090002000200020003000000"
    "027661026d6b0266650a7370656563682e6f6e650263300263310273300273310373743004000300000000000000f401"
    "0000e803e8030000fa000500010014000000070000000000640000000600ffff64000000c80000000700080000000100"
    "320000009600000001000200a00000002c0100009cff0000640078ec60f0ff7f")


def broken(**changes):
    model = copy.deepcopy(MODEL)
    model.update(changes)
    return model


class RoundTrip(unittest.TestCase):
    def test_every_field_survives_and_the_bytes_are_canonical(self):
        for model in (MODEL, broken(mask=None, contour=None), broken(events=[], words=[])):
            data = perf.to_bytes(model)
            self.assertEqual(perf.from_bytes(data), model)
            self.assertEqual(perf.to_bytes(perf.from_bytes(data)), data)

    def test_layout_is_the_documented_little_endian_bytes(self):
        self.assertEqual(perf.to_bytes(MODEL), bytes.fromhex(GOLDEN_HEX))
        self.assertEqual(perf.from_bytes(bytes.fromhex(GOLDEN_HEX)), MODEL)

    def test_worst_case_file_stays_under_the_size_limit(self):
        names = [f"n{i}" for i in range(perf.MAX_CHANNELS)]
        model = broken(
            channels=[{"name": n, "keys": [[t, 1] for t in range(perf.MAX_KEYS_PER_CHANNEL)]} for n in names],
            events=[{"start_ms": 0, "end_ms": 1, "source": "e", "style": None}] * perf.MAX_EVENTS,
            words=[{"index": 0, "beat": 0, "start_ms": 0, "end_ms": 1}] * perf.MAX_WORDS,
            contour={"hop_ms": 1, "pitch_cst": [0] * perf.MAX_CONTOUR_SAMPLES,
                     "loudness_cdb": [0] * perf.MAX_CONTOUR_SAMPLES})
        model["duration_ms"] = 5000
        self.assertLessEqual(len(perf.to_bytes(model)), perf.MAX_FILE_BYTES)


class ModelRules(unittest.TestCase):
    def assert_rejected(self, model, text):
        problems = perf.validate_performance(model)
        self.assertTrue(any(text in item for item in problems), (text, problems))
        with self.assertRaises(perf.PerfError):
            perf.to_bytes(model)

    def test_rules_refuse_what_the_player_cannot_use(self):
        late = copy.deepcopy(MODEL)
        late["events"][1]["end_ms"] = 1001
        cases = {
            "events[1]: time 1001 ms is past the clip end": late,
            "subtitle: time 1500 ms is past the clip end": broken(subtitle={"start_ms": 0, "end_ms": 1500}),
            "keys[1]: time 1200 ms is past the clip end": broken(channels=[{"name": "c0", "keys": [[0, 1], [1200, 1]]}]),
            "times must increase": broken(channels=[{"name": "c0", "keys": [[10, 1], [10, 2]]}]),
            "must be [time ms, value": broken(channels=[{"name": "c0", "keys": [[0, 1001]]}]),
            "duplicate channel": broken(channels=[{"name": "c0", "keys": [[0, 1]]}, {"name": "c0", "keys": [[0, 1]]}]),
            "ordered by start time": broken(words=list(reversed(MODEL["words"]))),
            "ends before it starts": broken(subtitle={"start_ms": 500, "end_ms": 400}),
            "same length": broken(contour={"hop_ms": 10, "pitch_cst": [0, 0], "loudness_cdb": [0]}),
            "last sample at": broken(contour={"hop_ms": 600, "pitch_cst": [0, 0, 0], "loudness_cdb": [0, 0, 0]}),
            "unknown field": broken(extra=1),
            "level_pct": broken(level_pct=101),
            "too many distinct strings": broken(events=[
                {"start_ms": 0, "end_ms": 1, "source": f"s{i}", "style": None} for i in range(perf.MAX_STRINGS)]),
        }
        for text, model in cases.items():
            with self.subTest(text):
                self.assert_rejected(model, text)


class HostileInput(unittest.TestCase):
    GOOD = bytes.fromhex(GOLDEN_HEX)

    def patched(self, offset, fmt, value):
        data = bytearray(self.GOOD)
        struct.pack_into(fmt, data, offset, value)
        return bytes(data)

    def test_header_and_counts_are_checked_before_anything_is_allocated(self):
        cases = {
            "bad magic": b"XXXX" + self.GOOD[4:],
            "unsupported version": self.patched(4, "<H", 2),
            "reserved": self.patched(6, "<H", 1),
            "channels: count": self.patched(38, "<H", perf.MAX_CHANNELS + 1),
            "events: count": self.patched(40, "<H", perf.MAX_EVENTS + 1),
            "words: count": self.patched(42, "<H", perf.MAX_WORDS + 1),
            "contour samples: count": self.patched(44, "<H", perf.MAX_CONTOUR_SAMPLES + 1),
            "strings: count": self.patched(36, "<H", perf.MAX_STRINGS + 1),
            "outside the table": self.patched(18, "<H", 60),
            "file is": self.GOOD + bytes(perf.MAX_FILE_BYTES),
            "unread bytes": self.GOOD + b"\0",
        }
        for text, data in cases.items():
            with self.subTest(text):
                with self.assertRaisesRegex(perf.PerfError, text):
                    perf.from_bytes(data)

    def test_a_channel_cannot_claim_more_keys_than_the_file_holds(self):
        offset = perf.HEADER_SIZE + sum(1 + len(s) for s in ("va", "mk", "fe", "speech.one", "c0", "c1", "s0", "s1", "st0")) + 2
        with self.assertRaisesRegex(perf.PerfError, "file ends inside channel keys"):
            perf.from_bytes(self.patched(offset, "<H", perf.MAX_KEYS_PER_CHANNEL))

    def test_every_truncation_is_refused(self):
        for length in range(len(self.GOOD)):
            with self.assertRaises(perf.PerfError):
                perf.from_bytes(self.GOOD[:length])

    def test_random_damage_is_a_clean_refusal_or_a_valid_model(self):
        rng = random.Random(7)
        for _ in range(3000):
            data = bytearray(self.GOOD)
            for _ in range(rng.randint(1, 4)):
                data[rng.randrange(len(data))] = rng.randrange(256)
            try:
                model = perf.from_bytes(bytes(data))
            except perf.PerfError:
                continue
            self.assertEqual(perf.validate_performance(model), [])
            self.assertEqual(perf.to_bytes(model), bytes(data))


if __name__ == "__main__":
    unittest.main()
