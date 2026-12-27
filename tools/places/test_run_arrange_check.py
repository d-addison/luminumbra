#!/usr/bin/env python3
"""Tests for run_arrange_check.py: the sweep must be able to fail, and must say where."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import places_common as pc  # noqa: E402
import run_arrange_check as sweep_tool  # noqa: E402


def empty_arrangement(place_id: str) -> str:
    return json.dumps({"schema": pc.ARRANGEMENT_SCHEMA, "place": place_id, "seed": 1,
                       "site": {"x_mm": 0, "z_mm": 0, "quarter_turns": 0},
                       "things": [], "groups": [], "wear": []})


class SweepTests(unittest.TestCase):
    def test_empty_arrangements_fail_every_place_and_name_it(self):
        def run(tool, places_dir, place_id, seed, ground):
            return empty_arrangement(place_id)
        failures = sweep_tool.sweep(Path("unused"), pc.PLACES_DIR, 1, run=run)
        for place_id in pc.load_places(pc.PLACES_DIR):
            self.assertTrue(any(f.startswith(f"{place_id} seed 1") for f in failures), place_id)
        self.assertTrue(any("small things" in f for f in failures))

    def test_output_that_changes_between_runs_is_reported(self):
        calls = []

        def run(tool, places_dir, place_id, seed, ground):
            calls.append((place_id, seed, ground))
            return empty_arrangement(place_id).replace('"seed": 1', f'"seed": {len(calls)}')
        failures = sweep_tool.sweep(Path("unused"), pc.PLACES_DIR, 1, run=run)
        self.assertTrue(any("two runs differ" in f for f in failures))

    def test_stable_output_is_not_reported_as_differing(self):
        def run(tool, places_dir, place_id, seed, ground):
            return empty_arrangement(place_id)
        failures = sweep_tool.sweep(Path("unused"), pc.PLACES_DIR, 1, run=run)
        self.assertFalse(any("two runs differ" in f for f in failures))

    def test_every_ground_is_swept(self):
        seen = set()

        def run(tool, places_dir, place_id, seed, ground):
            seen.add(ground)
            return empty_arrangement(place_id)
        sweep_tool.sweep(Path("unused"), pc.PLACES_DIR, 1, run=run)
        self.assertEqual(seen, set(sweep_tool.GROUNDS))

    def test_unreadable_arrangement_is_a_failure_not_a_crash(self):
        def run(tool, places_dir, place_id, seed, ground):
            return json.dumps({"schema": "wrong"})
        failures = sweep_tool.sweep(Path("unused"), pc.PLACES_DIR, 1, run=run)
        self.assertTrue(failures)
        self.assertTrue(all("unreadable" in f or "two runs" in f for f in failures))

    def test_missing_tool_exits_two(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(sweep_tool.main([str(Path(tmp) / "no-such-tool")]), 2)


if __name__ == "__main__":
    unittest.main()
