#!/usr/bin/env python3
"""Tests for check_start_landmarks.py: each rule must fail on a sample that breaks it."""

import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_start_landmarks as csl  # noqa: E402
import places_common as pc  # noqa: E402

LIMITS = pc.load_limits()


def good(seed: int, start: int) -> dict:
    return {"seed": seed, "start": {"x_mm": start * 1000, "z_mm": 0},
            "landmark": {"id": f"hill-{seed}", "x_mm": start * 1000 + 500_000, "z_mm": 0, "relief_m": 180},
            "in_sight": True, "path_length_m": 650.0}


def doc(samples) -> dict:
    return {"schema": csl.SCHEMA, "samples": samples}


def many(count: int = 120) -> dict:
    return doc([good(seed, seed) for seed in range(1, count + 1)])


class SampleTests(unittest.TestCase):
    def run_one(self, mutate) -> list[str]:
        sample = good(1, 1)
        mutate(sample)
        return csl.check_sample(sample, LIMITS)

    def test_a_good_sample_passes(self):
        self.assertEqual(csl.check_sample(good(1, 1), LIMITS), [])

    def test_the_limits_are_those_of_the_shared_file(self):
        self.assertEqual(LIMITS["start_landmark"], {"path_min_m": 400, "path_max_m": 900, "relief_min_m": 100})

    def test_edges_of_the_walk_pass_and_just_outside_fails(self):
        for length, ok in ((400.0, True), (900.0, True), (399.9, False), (900.1, False)):
            def set_length(s, length=length):
                s["path_length_m"] = length
                s["landmark"]["x_mm"] = s["start"]["x_mm"] + 300_000
            self.assertEqual(self.run_one(set_length) == [], ok, length)

    def test_too_near_and_too_far_are_named(self):
        near = self.run_one(lambda s: s.update(path_length_m=120.0))
        far = self.run_one(lambda s: s.update(path_length_m=2400.0))
        self.assertTrue(any("shorter than 400" in f for f in near), near)
        self.assertTrue(any("longer than 900" in f for f in far), far)

    def test_low_relief_fails_and_exactly_enough_passes(self):
        self.assertTrue(any("100 m" in f for f in self.run_one(lambda s: s["landmark"].update(relief_m=99.9))))
        self.assertEqual(self.run_one(lambda s: s["landmark"].update(relief_m=100)), [])

    def test_not_in_sight_fails(self):
        self.assertTrue(any("not in sight" in f for f in self.run_one(lambda s: s.update(in_sight=False))))
        self.assertTrue(any("not in sight" in f for f in self.run_one(lambda s: s.pop("in_sight"))))

    def test_missing_landmark_and_missing_path_fail(self):
        self.assertTrue(any("no great landmark" in f for f in self.run_one(lambda s: s.update(landmark=None))))
        self.assertTrue(any("no walkable path" in f for f in self.run_one(lambda s: s.update(path_length_m=None))))

    def test_a_path_shorter_than_the_straight_line_is_impossible(self):
        def short(s):
            s["landmark"]["x_mm"] = s["start"]["x_mm"] + 800_000
            s["path_length_m"] = 500.0
        self.assertTrue(any("shorter than the straight line" in f for f in self.run_one(short)))

    def test_malformed_samples_are_failures_not_crashes(self):
        for bad in (None, 3, {}, {"seed": "x"}, {"seed": 1, "start": {"x_mm": 1.5, "z_mm": 0}},
                    {"seed": 1, "start": {"x_mm": 0, "z_mm": 0}, "landmark": {"id": ""}},
                    {"seed": 1, "start": {"x_mm": 0, "z_mm": 0},
                     "landmark": {"id": "a", "x_mm": 0, "z_mm": 0, "relief_m": 200},
                     "in_sight": True, "path_length_m": float("nan")}):
            self.assertTrue(csl.check_sample(bad, LIMITS), bad)


class DocumentTests(unittest.TestCase):
    def test_many_good_samples_pass_and_are_summarised(self):
        failures, summary = csl.check(many(), LIMITS)
        self.assertEqual(failures, [])
        self.assertEqual((summary["seeds"], summary["starts"]), (120, 120))
        self.assertEqual(summary["path_median_m"], 650.0)

    def test_one_bad_sample_among_many_is_found_by_its_seed_and_start(self):
        document = many()
        document["samples"][41]["path_length_m"] = 1500.0
        failures, _ = csl.check(document, LIMITS)
        self.assertEqual(len(failures), 1)
        self.assertIn("seed 42", failures[0])
        self.assertIn("start 42000,0", failures[0])

    def test_too_few_seeds_or_starts_fail(self):
        failures, _ = csl.check(many(20), LIMITS)
        self.assertTrue(any("distinct seeds" in f for f in failures))
        self.assertTrue(any("distinct starts" in f for f in failures))
        one_start = doc([good(seed, 1) for seed in range(1, 150)])
        failures, _ = csl.check(one_start, LIMITS)
        self.assertTrue([f for f in failures if "distinct starts" in f])
        self.assertEqual([f for f in failures if "distinct seeds" in f], [])

    def test_a_repeated_sample_does_not_pad_the_count(self):
        document = many(99)
        document["samples"].append(copy.deepcopy(document["samples"][0]))
        failures, _ = csl.check(document, LIMITS)
        self.assertTrue(any("twice" in f for f in failures))
        self.assertTrue(any("distinct seeds" in f for f in failures))

    def test_wrong_schema_and_empty_list_fail(self):
        self.assertTrue(csl.check({"schema": "x", "samples": []}, LIMITS)[0])
        self.assertTrue(csl.check(doc([]), LIMITS)[0])


class CommandTests(unittest.TestCase):
    def write(self, directory, name, document) -> Path:
        path = Path(directory) / name
        path.write_text(json.dumps(document), encoding="utf-8")
        return path

    def test_exit_codes(self):
        with tempfile.TemporaryDirectory() as directory:
            first = self.write(directory, "a.json", many())
            self.assertEqual(csl.main([str(first)]), 0)
            self.assertEqual(csl.main([str(first), "--again", str(first)]), 0)
            bad = many()
            bad["samples"][0]["in_sight"] = False
            self.assertEqual(csl.main([str(self.write(directory, "b.json", bad))]), 1)
            self.assertEqual(csl.main([str(Path(directory) / "missing.json")]), 2)
            broken = Path(directory) / "broken.json"
            broken.write_text("{", encoding="utf-8")
            self.assertEqual(csl.main([str(broken)]), 2)

    def test_a_second_sampling_that_differs_is_not_deterministic(self):
        with tempfile.TemporaryDirectory() as directory:
            first = self.write(directory, "a.json", many())
            changed = many()
            changed["samples"][3]["landmark"]["relief_m"] = 181
            second = self.write(directory, "b.json", changed)
            self.assertEqual(csl.main([str(first), "--again", str(second)]), 1)


if __name__ == "__main__":
    unittest.main()
