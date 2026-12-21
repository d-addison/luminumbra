#!/usr/bin/env python3
"""Deterministic unit tests for the 1.0 soak bar config and evaluator."""

from __future__ import annotations

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().with_name("v1_soak_bar.py")
REPO_ROOT = SCRIPT.parents[2]
SHIPPED_CONFIG = REPO_ROOT / "config" / "v1-soak-bar.json"

sys.path.insert(0, str(SCRIPT.parent))
import v1_soak_bar as soak


def make_memory_samples(
    *,
    count: int = 13,
    span_hours: float = 2.0,
    base_rss_mib: float = 1600.0,
    rss_slope_mib_per_hour: float = 0.5,
    base_heap_mib: float = 720.0,
    heap_slope_mib_per_hour: float = 0.25,
) -> list[dict[str, float]]:
    if count < 1:
        return []
    step_seconds = (span_hours * 3600.0) / max(count - 1, 1)
    samples = []
    for index in range(count):
        elapsed = index * step_seconds
        hours = elapsed / 3600.0
        samples.append({
            "elapsed_seconds": elapsed,
            "rss_mib": base_rss_mib + rss_slope_mib_per_hour * hours,
            "heap_mib": base_heap_mib + heap_slope_mib_per_hour * hours,
        })
    return samples


def make_profile(
    *,
    duration_hours: float = 2.25,
    populated: bool = True,
    rss_slope_mib_per_hour: float = 0.5,
    heap_slope_mib_per_hour: float = 0.25,
    base_rss_mib: float = 1600.0,
    p95_frame_ms: float = 15.5,
    p99_frame_ms: float = 22.0,
    max_hitch_ms: float = 48.0,
    crashes: int = 0,
    hangs: int = 0,
    desyncs: int = 0,
    sample_count: int = 13,
    sample_span_hours: float = 2.0,
) -> dict:
    return {
        "duration_hours": duration_hours,
        "populated": populated,
        "memory_samples": make_memory_samples(
            count=sample_count,
            span_hours=sample_span_hours,
            base_rss_mib=base_rss_mib,
            rss_slope_mib_per_hour=rss_slope_mib_per_hour,
            heap_slope_mib_per_hour=heap_slope_mib_per_hour,
        ),
        "stability": {
            "crashes": crashes,
            "hangs": hangs,
            "desyncs": desyncs,
        },
        "frame_pacing": {
            "p95_frame_ms": p95_frame_ms,
            "p99_frame_ms": p99_frame_ms,
            "max_hitch_ms": max_hitch_ms,
        },
    }


def make_signoff() -> dict:
    return {
        "schema": soak.SIGNOFF_SCHEMA,
        "owner": "release-owner",
        "recorded_at": "2026-12-21T16:00:00Z",
        "verdicts": {
            "visual_composition": {
                "verdict": "pass",
                "notes": "Lighting, terrain seams, water, foliage, and HUD stayed coherent.",
            },
            "audio_coherence": {
                "verdict": "pass",
                "notes": "Ambient soundscape and spatial cues stayed clean without dropouts.",
            },
            "gameplay_feel": {
                "verdict": "pass",
                "notes": "Traversal, interaction latency, and peer motion stayed steady.",
            },
        },
    }


def make_passing_record(*, include_signoff: bool = True) -> dict:
    record = {
        "schema": soak.RECORD_SCHEMA,
        "profiles": {
            "single_player": make_profile(),
            "multiplayer": make_profile(
                base_rss_mib=1750.0,
                rss_slope_mib_per_hour=1.0,
                heap_slope_mib_per_hour=0.5,
                p95_frame_ms=17.0,
                p99_frame_ms=24.0,
                max_hitch_ms=55.0,
            ),
        },
    }
    if include_signoff:
        record["owner_playtest_signoff"] = make_signoff()
    return record


class V1SoakBarTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.config = soak.validate_config(soak.load_json(SHIPPED_CONFIG))

    def run_cli(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, "-I", "-B", str(SCRIPT), *args],
            cwd=self.directory,
            text=True,
            capture_output=True,
            check=False,
        )

    def write_json(self, name: str, payload: object) -> Path:
        path = self.directory / name
        path.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        return path

    def refusal_codes(self, report: dict) -> list[str]:
        return [entry["code"] for entry in report["refusals"]]

    def test_shipped_config_validates_cleanly(self) -> None:
        config = soak.validate_config(soak.load_json(SHIPPED_CONFIG))
        self.assertEqual(config["schema"], soak.CONFIG_SCHEMA)
        for name in ("single_player", "multiplayer"):
            profile = config["profiles"][name]
            self.assertTrue(profile["required"])
            self.assertGreaterEqual(profile["min_duration_hours"], 2.0)
            self.assertEqual(profile["stability"], {
                "max_crashes": 0,
                "max_hangs": 0,
                "max_desyncs": 0,
            })
        categories = {item["category"] for item in config["owner_playtest_signoff"]["required_items"]}
        self.assertEqual(categories, {"visual", "audio", "feel"})

        result = self.run_cli("--check-config", "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        parsed = json.loads(result.stdout)
        self.assertTrue(parsed["valid"])
        self.assertEqual(parsed["profiles"], ["multiplayer", "single_player"])

        default_result = self.run_cli("--check-config")
        self.assertEqual(default_result.returncode, 0, default_result.stderr)
        self.assertIn("PASS", default_result.stdout)

    def test_invalid_config_mutations_are_rejected(self) -> None:
        mutations = [
            lambda c: c.update(schema="wrong.schema"),
            lambda c: c["profiles"].pop("multiplayer"),
            lambda c: c["profiles"]["single_player"].update(required=False),
            lambda c: c["profiles"]["single_player"].update(min_duration_hours=0.0),
            lambda c: c["profiles"]["single_player"].update(min_sample_span_hours=3.0),
            lambda c: c["profiles"]["single_player"].update(min_rss_samples=1),
            lambda c: c["profiles"]["single_player"]["memory"].update(max_rss_growth_mib_per_hour=-1.0),
            lambda c: c["profiles"]["single_player"]["memory"].update(max_rss_mib=0.0),
            lambda c: c["profiles"]["single_player"]["stability"].update(max_crashes=True),
            lambda c: c["profiles"]["single_player"]["frame_pacing"].update(p95_frame_ms=40.0),
            lambda c: c["owner_playtest_signoff"].update(required_verdict="maybe"),
            lambda c: c["owner_playtest_signoff"]["required_items"].pop(),
            lambda c: c["owner_playtest_signoff"]["required_items"].append(
                dict(c["owner_playtest_signoff"]["required_items"][0])
            ),
        ]
        for index, mutate in enumerate(mutations):
            mutated = copy.deepcopy(self.config)
            mutate(mutated)
            with self.subTest(mutation=index):
                with self.assertRaises(soak.InvalidInput):
                    soak.validate_config(mutated)
                bad_path = self.write_json(f"bad-config-{index}.json", mutated)
                result = self.run_cli("--check-config", "--config", str(bad_path))
                self.assertEqual(result.returncode, 2)
                self.assertIn("v1_soak_bar:", result.stderr)

    def test_passing_populated_sp_and_mp_soak_record_passes(self) -> None:
        record = make_passing_record(include_signoff=True)
        report = soak.evaluate_soak(record, self.config)
        self.assertTrue(report["passed"], report["refusals"])
        self.assertEqual(report["refusals"], [])
        self.assertAlmostEqual(report["profiles"]["single_player"]["rss_growth_mib_per_hour"], 0.5, places=5)
        self.assertAlmostEqual(report["profiles"]["multiplayer"]["rss_growth_mib_per_hour"], 1.0, places=5)

        record_path = self.write_json("passing-record.json", record)
        out_path = self.directory / "report.json"
        result = self.run_cli(
            "--evaluate", str(record_path),
            "--config", str(SHIPPED_CONFIG),
            "--json-out", str(out_path),
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("1.0 soak bar: PASS", result.stdout)
        written = soak.load_json(out_path)
        self.assertTrue(written["passed"])
        self.assertEqual(written["schema"], soak.REPORT_SCHEMA)

    def test_separate_signoff_file_passes(self) -> None:
        record_path = self.write_json("record-no-signoff.json", make_passing_record(include_signoff=False))
        signoff_path = self.write_json("signoff.json", make_signoff())
        result = self.run_cli(
            "--evaluate", str(record_path),
            "--signoff", str(signoff_path),
            "--config", str(SHIPPED_CONFIG),
            "--json",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        parsed = json.loads(result.stdout)
        self.assertTrue(parsed["passed"])
        self.assertTrue(parsed["owner_playtest_signoff"]["passed"])

    def test_linear_regression_slope_exact_and_reclaimed(self) -> None:
        rising = [(hour * 3600.0, 1000.0 + 12.5 * hour) for hour in range(5)]
        self.assertAlmostEqual(soak.linear_regression_slope_per_hour(rising), 12.5, places=9)

        reclaimed = [(hour * 3600.0, 1500.0 - 4.0 * hour) for hour in range(5)]
        self.assertAlmostEqual(soak.linear_regression_slope_per_hour(reclaimed), -4.0, places=9)

        noisy = [
            (0.0, 1000.0),
            (1800.0, 1015.0),
            (3600.0, 1005.0),
            (5400.0, 1020.0),
            (7200.0, 1010.0),
        ]
        self.assertAlmostEqual(soak.linear_regression_slope_per_hour(noisy), 5.0, places=9)

    def test_fails_on_unbounded_rss_memory_leak_slope(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["memory_samples"] = make_memory_samples(
            base_rss_mib=1500.0,
            rss_slope_mib_per_hour=25.0,
            heap_slope_mib_per_hour=0.2,
        )
        record_path = self.write_json("rss-leak.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1, result.stderr)
        report = json.loads(result.stdout)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["memory.rss_growth_exceeded"])
        self.assertEqual(report["refusals"][0]["scope"], "single_player")
        self.assertAlmostEqual(report["refusals"][0]["observed"], 25.0, places=5)

    def test_fails_on_unbounded_heap_memory_leak_slope(self) -> None:
        record = make_passing_record()
        record["profiles"]["multiplayer"]["memory_samples"] = make_memory_samples(
            base_rss_mib=1500.0,
            rss_slope_mib_per_hour=1.0,
            heap_slope_mib_per_hour=12.0,
        )
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["memory.heap_growth_exceeded"])
        self.assertEqual(report["refusals"][0]["scope"], "multiplayer")

    def test_fails_on_peak_rss_cap_exceeded(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["peak_rss_mib"] = 4600.0
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["memory.peak_rss_exceeded"])
        self.assertEqual(report["refusals"][0]["observed"], 4600.0)

    def test_fails_on_single_crash(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["stability"]["crashes"] = 1
        record_path = self.write_json("crash.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertEqual(self.refusal_codes(report), ["stability.crashes_exceeded"])
        self.assertEqual(report["refusals"][0]["scope"], "single_player")

    def test_fails_on_single_hang(self) -> None:
        record = make_passing_record()
        record["profiles"]["multiplayer"]["stability"]["hangs"] = 1
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["stability.hangs_exceeded"])
        self.assertEqual(report["refusals"][0]["scope"], "multiplayer")

    def test_fails_on_single_desync(self) -> None:
        record = make_passing_record()
        record["profiles"]["multiplayer"]["stability"]["desyncs"] = 1
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["stability.desyncs_exceeded"])
        self.assertEqual(report["refusals"][0]["scope"], "multiplayer")

    def test_fails_on_p95_frame_pacing_regression(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["frame_pacing"]["p95_frame_ms"] = 26.0
        record["profiles"]["single_player"]["frame_pacing"]["p99_frame_ms"] = 29.0
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["frame_pacing.p95_exceeded"])

    def test_fails_on_p99_frame_pacing_regression(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["frame_pacing"]["p99_frame_ms"] = 41.5
        record_path = self.write_json("p99-regression.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertEqual(self.refusal_codes(report), ["frame_pacing.p99_exceeded"])
        self.assertEqual(report["refusals"][0]["observed"], 41.5)

    def test_fails_on_max_hitch_regression(self) -> None:
        record = make_passing_record()
        record["profiles"]["multiplayer"]["frame_pacing"]["max_hitch_ms"] = 185.0
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["frame_pacing.max_hitch_exceeded"])

    def test_fails_on_insufficient_duration(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["duration_hours"] = 1.5
        record_path = self.write_json("short-duration.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertEqual(self.refusal_codes(report), ["profile.duration_insufficient"])

    def test_fails_on_non_populated_profile(self) -> None:
        record = make_passing_record()
        record["profiles"]["single_player"]["populated"] = False
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["profile.not_populated"])

    def test_fails_on_insufficient_memory_samples_and_span(self) -> None:
        few = make_passing_record()
        few["profiles"]["single_player"]["memory_samples"] = make_memory_samples(
            count=4, span_hours=2.0
        )
        self.assertEqual(
            self.refusal_codes(soak.evaluate_soak(few, self.config)),
            ["memory.insufficient_samples"],
        )

        narrow = make_passing_record()
        narrow["profiles"]["multiplayer"]["memory_samples"] = make_memory_samples(
            count=12, span_hours=0.5
        )
        self.assertEqual(
            self.refusal_codes(soak.evaluate_soak(narrow, self.config)),
            ["memory.insufficient_sample_span"],
        )

    def test_fails_on_missing_multiplayer_profile(self) -> None:
        record = make_passing_record()
        del record["profiles"]["multiplayer"]
        record_path = self.write_json("missing-mp.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertEqual(self.refusal_codes(report), ["profile.missing"])
        self.assertEqual(report["refusals"][0]["scope"], "multiplayer")
        self.assertFalse(report["profiles"]["multiplayer"]["present"])

    def test_fails_on_missing_single_player_profile(self) -> None:
        record = make_passing_record()
        del record["profiles"]["single_player"]
        report = soak.evaluate_soak(record, self.config)
        self.assertFalse(report["passed"])
        self.assertEqual(self.refusal_codes(report), ["profile.missing"])
        self.assertEqual(report["refusals"][0]["scope"], "single_player")

    def test_fails_on_missing_owner_playtest_signoff(self) -> None:
        record = make_passing_record(include_signoff=False)
        record_path = self.write_json("missing-signoff.json", record)
        result = self.run_cli("--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json")
        self.assertEqual(result.returncode, 1)
        report = json.loads(result.stdout)
        self.assertEqual(self.refusal_codes(report), ["signoff.missing"])

    def test_fails_on_incomplete_owner_playtest_signoff(self) -> None:
        missing_item = make_passing_record()
        del missing_item["owner_playtest_signoff"]["verdicts"]["audio_coherence"]
        report = soak.evaluate_soak(missing_item, self.config)
        self.assertEqual(self.refusal_codes(report), ["signoff.missing_item"])
        self.assertEqual(report["refusals"][0]["metric"], "audio_coherence")

        blank_notes = make_passing_record()
        blank_notes["owner_playtest_signoff"]["verdicts"]["visual_composition"]["notes"] = "   "
        report = soak.evaluate_soak(blank_notes, self.config)
        self.assertEqual(self.refusal_codes(report), ["signoff.missing_notes"])

        missing_owner = make_passing_record()
        missing_owner["owner_playtest_signoff"]["owner"] = ""
        report = soak.evaluate_soak(missing_owner, self.config)
        self.assertEqual(self.refusal_codes(report), ["signoff.incomplete_metadata"])

    def test_fails_on_rejected_owner_playtest_signoff_verdict(self) -> None:
        for item_id in ("visual_composition", "audio_coherence", "gameplay_feel"):
            with self.subTest(item_id=item_id):
                record = make_passing_record()
                record["owner_playtest_signoff"]["verdicts"][item_id]["verdict"] = "fail"
                record_path = self.write_json(f"rejected-{item_id}.json", record)
                result = self.run_cli(
                    "--evaluate", str(record_path), "--config", str(SHIPPED_CONFIG), "--json"
                )
                self.assertEqual(result.returncode, 1)
                report = json.loads(result.stdout)
                self.assertEqual(self.refusal_codes(report), ["signoff.verdict_failed"])
                self.assertEqual(report["refusals"][0]["metric"], item_id)

    def test_malformed_inputs_return_exit_2_without_clobbering_json_out(self) -> None:
        out_path = self.directory / "preserved.json"
        out_path.write_text("unchanged", encoding="utf-8")

        nonmonotonic = make_passing_record()
        nonmonotonic["profiles"]["single_player"]["memory_samples"][2]["elapsed_seconds"] = 1.0

        inverted_pacing = make_passing_record()
        inverted_pacing["profiles"]["single_player"]["frame_pacing"]["p95_frame_ms"] = 30.0
        inverted_pacing["profiles"]["single_player"]["frame_pacing"]["p99_frame_ms"] = 20.0

        unknown_profile = make_passing_record()
        unknown_profile["profiles"]["extra_profile"] = make_profile()

        raw_cases = [
            "{",
            '{"schema": 1, "schema": 2}',
            '{"schema": "luminumbra.v1_soak_record.v1", "profiles": NaN}',
            json.dumps(nonmonotonic),
            json.dumps(inverted_pacing),
            json.dumps(unknown_profile),
        ]
        for index, text in enumerate(raw_cases):
            bad_path = self.directory / f"malformed-{index}.json"
            bad_path.write_text(text, encoding="utf-8")
            with self.subTest(case=index):
                result = self.run_cli(
                    "--evaluate", str(bad_path),
                    "--config", str(SHIPPED_CONFIG),
                    "--json-out", str(out_path),
                )
                self.assertEqual(result.returncode, 2)
                self.assertIn("v1_soak_bar:", result.stderr)
                self.assertEqual(out_path.read_text(encoding="utf-8"), "unchanged")

        # Supplying sign-off both embedded and via --signoff is refused.
        both_path = self.write_json("both-record.json", make_passing_record(include_signoff=True))
        signoff_path = self.write_json("extra-signoff.json", make_signoff())
        result = self.run_cli(
            "--evaluate", str(both_path),
            "--signoff", str(signoff_path),
            "--config", str(SHIPPED_CONFIG),
            "--json-out", str(out_path),
        )
        self.assertEqual(result.returncode, 2)
        self.assertEqual(out_path.read_text(encoding="utf-8"), "unchanged")

    def test_atomic_write_failure_preserves_target_and_cleans_temp(self) -> None:
        target = self.directory / "atomic.json"
        target.write_text("original", encoding="utf-8")
        with patch.object(soak.os, "replace", side_effect=OSError("blocked")):
            with self.assertRaises(OSError):
                soak.write_atomic(target, {"ok": True})
        self.assertEqual(target.read_text(encoding="utf-8"), "original")
        self.assertEqual(list(self.directory.glob("*.tmp")), [])


if __name__ == "__main__":
    unittest.main()
