#!/usr/bin/env python3
"""Unit tests for the offline audio loudness/spectral reference tool."""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FIXTURE_PATH = ROOT / "test" / "fixtures" / "audio" / "loudness_spectral_reference.json"
sys.path.insert(0, str(Path(__file__).resolve().parent))

import loudness_spectral_reference as ref


class LoudnessSpectralReferenceTests(unittest.TestCase):
    def test_refuses_unreviewed_overwrite(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "reference.json"
            target.write_text('{"sentinel": true}\n', encoding="utf-8")

            rc_missing_flags = ref.write_reference_file(target, confirm_reviewed=False, reason="")
            self.assertNotEqual(rc_missing_flags, 0)
            self.assertEqual(json.loads(target.read_text(encoding="utf-8")), {"sentinel": True})

            rc_missing_reason = ref.write_reference_file(target, confirm_reviewed=True, reason="  ")
            self.assertNotEqual(rc_missing_reason, 0)
            self.assertEqual(json.loads(target.read_text(encoding="utf-8")), {"sentinel": True})

    def test_allows_reviewed_overwrite_and_reports_diff(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "reference.json"
            target.write_text('{"scenarios": {"cave": {"metrics": {"integrated_lufs": -99.0}}}}\n', encoding="utf-8")
            rc = ref.write_reference_file(
                target,
                confirm_reviewed=True,
                reason="reviewed test update",
            )
            self.assertEqual(rc, 0)
            doc = json.loads(target.read_text(encoding="utf-8"))
            self.assertEqual(doc["schema"], ref.SCHEMA)
            self.assertEqual(doc["review_reason"], "reviewed test update")

    def test_all_six_scenarios_match_committed_fixture(self) -> None:
        computed = ref.build_reference_document()
        if not FIXTURE_PATH.exists():
            self.fail(
                f"Missing committed reference fixture: {FIXTURE_PATH}\n"
                f"{json.dumps(computed, indent=2)}\n"
                f"Negative controls:\n"
                f"{json.dumps(ref.evaluate_negative_controls(computed), indent=2)}"
            )
        committed = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
        self.assertEqual(committed["schema"], ref.SCHEMA)
        self.assertEqual(set(committed["scenarios"].keys()), set(computed["scenarios"].keys()))
        self.assertEqual(
            set(committed["scenarios"]["thunder_three_distances"]["distances"].keys()),
            {"near", "mid", "far"},
        )
        self.assertEqual(ref.diff_documents(committed, computed), [])

    def test_negative_controls_exceed_tolerances(self) -> None:
        committed = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
        report = ref.evaluate_negative_controls(committed)
        for control_name in ("reverb_wet", "bus_gain", "filter_cutoff_hz"):
            with self.subTest(control=control_name):
                self.assertGreater(report[control_name]["max_tolerance_ratio"], 1.0)

    def test_scenario_physical_ordering(self) -> None:
        committed = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
        scenarios = committed["scenarios"]
        self.assertGreater(
            scenarios["rain_to_storm"]["metrics"]["short_term_lra_lu"],
            scenarios["open"]["metrics"]["short_term_lra_lu"] + 3.0,
        )
        self.assertGreater(
            scenarios["open"]["metrics"]["band_high_db"],
            scenarios["indoor"]["metrics"]["band_high_db"] + 3.0,
        )
        thunder = scenarios["thunder_three_distances"]["distances"]
        self.assertGreater(thunder["near"]["metrics"]["integrated_lufs"], thunder["mid"]["metrics"]["integrated_lufs"])
        self.assertGreater(thunder["mid"]["metrics"]["integrated_lufs"], thunder["far"]["metrics"]["integrated_lufs"])
        self.assertGreater(thunder["near"]["metrics"]["band_high_db"], thunder["far"]["metrics"]["band_high_db"])
        self.assertLess(thunder["near"]["flash_to_bang_s"], thunder["mid"]["flash_to_bang_s"])
        self.assertLess(thunder["mid"]["flash_to_bang_s"], thunder["far"]["flash_to_bang_s"])


if __name__ == "__main__":
    unittest.main()
