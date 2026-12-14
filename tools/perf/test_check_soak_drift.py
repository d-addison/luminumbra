#!/usr/bin/env python3
"""Deterministic drift and CLI contracts using synthetic engine exports only."""

from __future__ import annotations

import copy
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().with_name("check_soak_drift.py")
sys.path.insert(0, str(SCRIPT.parent))
import check_soak_drift as checker

MIB = 1024**2
HARDWARE = dict(vendor="Intel", renderer="Intel Xe", version="4.5", software=False)


def capture(values: list[float] | None = None) -> dict:
    values = [1000] * 1000 if values is None else values
    peaks = []
    maximum = 0
    for value in values:
        maximum = max(maximum, value)
        peaks.append(maximum)
    return {"schema": "luminumbra.render_benchmark.v3", "gl_renderer": HARDWARE.copy(),
            "frame_samples": [{"frame_wall_ms": 10, "gpu_frame_ms": 8} for _ in values],
            "far_budget": {"frames": [
                {"phase": "measured", "elapsed_ms": index * 1000 / 30,
                 "tiers": [{"tier": tier, **dict.fromkeys(checker.COUNTS, value),
                            "memory": {**dict.fromkeys(checker.MEMORY, value * MIB),
                                       "peak_bytes": peaks[index] * MIB}}
                           for tier in range(1, 6)]} for index, value in enumerate(values)]}}


def sidecar(values: list[float], name: str = "chunk_geometry_quarantine",
            kind: str = "level") -> dict:
    return {"schema": "luminumbra.soak_samples.v1", "series": {
        name: {"kind": kind, "samples": [[index / 30, value] for index, value in enumerate(values)]}}}


class SoakDriftTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)

    def report(self, data: dict, samples: dict | None = None, **overrides: float) -> dict:
        limits = dict(checker.APPROVED_DEFAULTS, **overrides)
        return checker.make_report(data, samples, limits, False)

    def row(self, report: dict, name: str) -> dict:
        return next(row for row in report["series"] if row["name"] == name)

    def cli(self, data: dict | str, *options: str) -> subprocess.CompletedProcess:
        path = self.directory / "capture.json"
        path.write_text(data if isinstance(data, str) else json.dumps(data), encoding="utf-8")
        return subprocess.run([sys.executable, "-I", "-B", str(SCRIPT), str(path), *options],
                              cwd=self.directory, text=True, capture_output=True, check=False)

    def test_proposed_defaults_are_deliberate(self) -> None:
        self.assertEqual(checker.APPROVED_DEFAULTS, {
            "frame_p50_pct": 5, "frame_p99_pct": 10, "memory_pct": 5, "heap_pct": 5,
            "quarantine_abs": 8, "residency_pct": 10, "monotonic_fraction": 0.8,
            "settle_fraction": 0.10, "buckets": 10})
        self.assertEqual(checker.ABS_FLOORS, {"frame": 0.25, "memory": 16 * MIB,
                                            "heap": 64 * MIB, "residency": 8})

    def test_monotonic_growth_and_far_metric_coverage(self) -> None:
        report = self.report(capture([1000 + index for index in range(1000)]),
                             sidecar(list(range(1000))))
        for tier in range(1, 6):
            for field in checker.COUNTS + tuple("memory." + item for item in checker.MEMORY):
                with self.subTest(tier=tier, field=field):
                    self.assertEqual(self.row(report, f"far.tier{tier}.{field}")["verdict"], "finding")
        self.assertIn("chunk_geometry_quarantine", report["findings"])

    def test_bounded_noise_is_not_growth(self) -> None:
        generator = random.Random(424242)
        values = [1000 + generator.uniform(-50, 50) for _ in range(1000)]
        data = capture(values)
        for row, value in zip(data["frame_samples"], values):
            row.update(frame_wall_ms=value / 100, gpu_frame_ms=value / 100)
        report = self.report(data, sidecar(values))
        self.assertEqual(report["findings"], [])
        self.assertTrue(all(row["verdict"] == "ok" for row in report["series"]
                            if row["sample_count"]))

    def test_step_is_not_growth_but_staircase_is(self) -> None:
        for values, expected in [([0] * 500 + [100] * 500, "ok"),
                                 ([index // 100 * 10 for index in range(1000)], "finding")]:
            with self.subTest(expected=expected):
                report = self.report(capture(), sidecar(values))
                self.assertEqual(self.row(report, "chunk_geometry_quarantine")["verdict"], expected)

    def test_high_water_late_growth_and_early_plateau(self) -> None:
        for values, expected in [([index * MIB for index in range(1000)], "finding"),
                                 ([min(index, 200) * MIB for index in range(1000)], "ok")]:
            samples = sidecar(values, "heap_peak_working_set_bytes", "high_water")
            row = self.row(self.report(capture(), samples), "heap_peak_working_set_bytes")
            self.assertEqual(row["verdict"], expected)
            self.assertEqual(row["late_baseline_value"], values[700])
            self.assertEqual(row["end_value"], values[-1])

    def test_frame_p99_drift_without_p50_drift(self) -> None:
        data = capture()
        for index, row in enumerate(data["frame_samples"]):
            row["frame_wall_ms"] = 10 + index // 90 if index % 10 == 0 else 10
        report = self.report(data)
        self.assertIn("frame_wall_ms.p99", report["findings"])
        self.assertNotIn("frame_wall_ms.p50", report["findings"])
        self.assertNotIn("gpu_frame_ms.p99", report["findings"])
        self.assertEqual(self.report(capture())["findings"], [])
        for row in data["frame_samples"]:
            row["frame_wall_ms"] = None
        self.assertEqual(self.row(self.report(data), "frame_wall_ms.p99")["verdict"], "unavailable")

    def test_frame_p50_drift(self) -> None:
        data = capture()
        for index, row in enumerate(data["frame_samples"]):
            row["frame_wall_ms"] = 10 + index / 100
        report = self.report(data)
        self.assertIn("frame_wall_ms.p50", report["findings"])
        self.assertIn("frame_wall_ms.p99", report["findings"])

    def test_nearest_rank_and_equal_count_buckets(self) -> None:
        entry = {"kind": "frame", "samples": list(enumerate(range(101)))}
        limits = dict(checker.APPROVED_DEFAULTS, settle_fraction=0, buckets=2)
        row = checker.evaluate("frame_wall_ms.p99", entry, limits, 99)
        self.assertEqual((row["first_bucket_value"], row["last_bucket_value"]), (49, 100))
        self.assertEqual(row["usable_samples"], 101)

    def test_sidecar_high_water_gpu_and_heap_levels(self) -> None:
        for name in ("gpu_memory_bytes", "heap_private_bytes", "heap_working_set_bytes"):
            for kind in ("level", "high_water"):
                with self.subTest(name=name, kind=kind):
                    samples = sidecar([index * MIB for index in range(1000)], name, kind)
                    self.assertEqual(self.row(self.report(capture(), samples), name)["verdict"],
                                     "finding")

    def test_cold_rows_and_far_world_are_ignored(self) -> None:
        data = capture()
        cold = copy.deepcopy(data["far_budget"]["frames"][0])
        for phase in ("cold", "settling", "cold_or_settling"):
            cold["phase"] = phase
            cold["elapsed_ms"] = -999
            cold["tiers"] = [{"tier": 1, **dict.fromkeys(checker.COUNTS, 1e50),
                              "memory": dict.fromkeys(checker.MEMORY, 1e50)}]
            data["far_budget"]["frames"].append(copy.deepcopy(cold))
        data["far_world"] = {"frames": "out of scope"}
        report = self.report(data)
        self.assertEqual(report["findings"], [])
        self.assertEqual(self.row(report, "far.tier1.wanted")["sample_count"], 1000)

    def test_refuses_software_and_missing_renderer(self):
        data = capture([10])
        data["gl_renderer"]["software"] = True
        with self.assertRaisesRegex(ValueError, "software"):
            self.report(data)
        del data["gl_renderer"]
        with self.assertRaisesRegex(ValueError, "missing gl_renderer"):
            self.report(data)

    def test_unavailable_and_insufficient_are_distinct(self) -> None:
        report = self.report({"schema": "luminumbra.render_benchmark.v4", "gl_renderer": HARDWARE})
        self.assertTrue(all(row["verdict"] == "unavailable" for row in report["series"]))
        self.assertTrue(all(row["first_bucket_value"] is None for row in report["series"]))
        self.assertIn("heap", report["unavailable_groups"])
        self.assertIn("GPU memory total", report["unavailable_groups"])
        self.assertIn("ChunkGeometryPool quarantine", report["unavailable_groups"])
        self.assertEqual(self.row(self.report(capture([10] * 54)), "far.tier1.wanted")["verdict"],
                         "insufficient")
        self.assertEqual(self.row(self.report(capture([10] * 55)), "far.tier1.wanted")["verdict"],
                         "ok")
        self.assertEqual(self.cli({"schema": "luminumbra.render_benchmark.v3", "gl_renderer": HARDWARE},
                                  "--enforce").returncode, 0)

    def test_floors_relative_tolerance_and_strict_rising_steps(self) -> None:
        limits = dict(checker.APPROVED_DEFAULTS, settle_fraction=0)
        for values, name, expected in [
                (list(range(100)), "far.tier1.wanted", "finding"),
                ([index / 20 for index in range(100)], "far.tier1.wanted", "ok"),
                ([10000 + index for index in range(100)], "far.tier1.wanted", "ok"),
                ([0] * 10 + [9] * 90, "chunk_geometry_quarantine", "ok"),
                ([0] * 20 + [index // 10 for index in range(80)], "chunk_geometry_quarantine", "ok")]:
            entry = {"kind": "level", "samples": list(enumerate(values))}
            self.assertEqual(checker.evaluate(name, entry, limits)["verdict"], expected)
        self.assertEqual(checker.tolerances(["quarantine_abs=0"])["quarantine_abs"], 0)
        entry = {"kind": "level", "samples": list(enumerate(range(100)))}
        self.assertEqual(checker.evaluate("chunk_geometry_quarantine", entry,
                         dict(limits, quarantine_abs=200))["verdict"], "ok")

    def test_cli_modes_sidecar_and_atomic_json(self) -> None:
        samples = self.directory / "samples.json"
        samples.write_text(json.dumps(sidecar(list(range(1000)))), encoding="utf-8")
        output = self.directory / "report.json"
        output.write_text("old report", encoding="utf-8")
        result = self.cli(capture(), "--samples", str(samples), "--json-out", str(output))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("report-only", result.stdout)
        self.assertIn("tolerances are approved defaults", result.stdout)
        self.assertIn("Findings: chunk_geometry_quarantine", result.stdout)
        report = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(report["schema"], "luminumbra.soak_drift_report.v1")
        self.assertEqual(report["mode"], "report-only")
        self.assertTrue(report["tolerances_approved"])
        self.assertEqual(self.cli(capture(), "--samples", str(samples), "--enforce").returncode, 1)
        clean = self.cli(capture(), "--enforce")
        self.assertEqual(clean.returncode, 0, clean.stderr)
        self.assertIn("Soak drift: enforce", clean.stdout)
        self.assertEqual(list(self.directory.glob("*.tmp")), [])
        zero_override = self.cli(capture(), "--tolerance", "memory_pct=0")
        self.assertEqual(zero_override.returncode, 0, zero_override.stderr)
        self.assertIn("overridden, not the approved defaults", zero_override.stdout)

    def test_invalid_inputs_in_both_modes_preserve_output(self) -> None:
        output = self.directory / "report.json"
        output.write_text("unchanged", encoding="utf-8")
        for mode in ([], ["--enforce"]):
            for data, options in [
                    ("{", []), ('{"schema": 1, "schema": 2}', []),
                    ('{"x": NaN}', []), ('{"x": Infinity}', []), ("[]", []),
                    (capture(), ["--tolerance", "unknown=1"]),
                    (capture(), ["--tolerance", "buckets=1e38"]),
                    (capture(), ["--tolerance", "buckets=0"]),
                    (capture(), ["--tolerance", "buckets=2.5"]),
                    (capture(), ["--tolerance", "settle_fraction=1"]),
                    (capture(), ["--tolerance", "monotonic_fraction=-1"]),
                    (capture(), ["--tolerance", "memory_pct=nan"]),
                    (capture(), ["--samples", str(self.directory / "missing")]),
                    ({"schema": "wrong"}, []),
                    ({"schema": "luminumbra.render_benchmark.v3", "frame_samples": [{}, 1]}, []),
                    ({"schema": "luminumbra.render_benchmark.v3", "far_budget": []}, [])]:
                with self.subTest(mode=mode, data=str(data)[:50], options=options):
                    result = self.cli(data, *mode, *options, "--json-out", str(output))
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertNotIn("Traceback", result.stderr)
                    self.assertEqual(output.read_text(encoding="utf-8"), "unchanged")

    def test_sidecar_unknown_series_and_invalid_cases(self) -> None:
        extra = sidecar(list(range(1000)), "extra_counter")
        for name in ("heap_extra", "far.extra"):
            self.assertEqual(checker.group_for(name), "memory")
        self.assertEqual(self.row(self.report(capture(), extra), "extra_counter")["sample_count"], 1000)
        for samples in [
                {"schema": "wrong"}, {"schema": "luminumbra.soak_samples.v1", "series": []},
                sidecar([1], kind="unknown"),
                sidecar([1], "heap_peak_working_set_bytes"),
                sidecar([1], "frame_wall_ms"),
                sidecar([True]), sidecar([-1]), sidecar([float("inf")])]:
            with self.subTest(samples=samples), self.assertRaises(checker.InvalidInput):
                self.report(capture(), samples)
        for pairs in ([[1]], [[1, 2, 3]], [[1, 2], [0, 3]], [[False, 1]]):
            samples = sidecar([])
            samples["series"]["chunk_geometry_quarantine"]["samples"] = pairs
            with self.subTest(pairs=pairs), self.assertRaises(checker.InvalidInput):
                self.report(capture(), samples)

    def test_bad_capture_numbers_tiers_and_order(self) -> None:
        for value in (True, -1, "x", float("inf")):
            data = capture([1])
            data["frame_samples"][0]["frame_wall_ms"] = value
            with self.subTest(value=value), self.assertRaises(checker.InvalidInput):
                self.report(data)
        for indices in ([0], [6], [True], [1, 1]):
            data = capture([1])
            data["far_budget"]["frames"][0]["tiers"] = [{"tier": index} for index in indices]
            with self.subTest(indices=indices), self.assertRaises(checker.InvalidInput):
                self.report(data)
        data = capture([1, 2])
        data["far_budget"]["frames"][1]["elapsed_ms"] = -1
        with self.assertRaises(checker.InvalidInput):
            self.report(data)

    def test_bounded_regular_file_reads_and_unreadable_input(self) -> None:
        path = self.directory / "input.json"
        path.write_text("{}   ", encoding="utf-8")
        with patch.object(checker, "MAX_INPUT_BYTES", 4), self.assertRaises(checker.InvalidInput):
            checker.load_json(path)
        with self.assertRaises(OSError):
            checker.load_json(self.directory / "missing")
        with self.assertRaises((OSError, checker.InvalidInput)):
            checker.load_json(self.directory)
        path.write_bytes(b"\xff")
        with self.assertRaises(UnicodeError):
            checker.load_json(path)

    def test_atomic_failure_leaves_destination_and_cleans_temporary(self) -> None:
        path = self.directory / "output.json"
        path.write_text("old", encoding="utf-8")
        with patch.object(checker.os, "replace", side_effect=OSError("refused")):
            with self.assertRaises(OSError):
                checker.write_atomic(path, {"valid": True})
        self.assertEqual(path.read_text(encoding="utf-8"), "old")
        self.assertEqual(list(self.directory.glob("*.tmp")), [])
        result = self.cli(capture(), "--json-out", str(self.directory / "missing" / "report.json"))
        self.assertEqual(result.returncode, 2, result.stderr)

    def test_provenance_pins_required_and_matched(self) -> None:
        script = self.directory / "script.traversal"
        source = ("luminumbra.traversal.v1\nseed 424242\npreset_identity abc\n"
                  "content_identity 123\n")
        script.write_text(source, encoding="utf-8")
        data = capture()
        data["workload"] = {"kind": "traversal", "seed": 424242,
                            "preset_identity": "abc", "content_identity": "123"}
        self.assertEqual(self.cli(data, "--traversal", str(script)).returncode, 0)
        for key in ("kind", "seed", "preset_identity", "content_identity"):
            changed = copy.deepcopy(data)
            changed["workload"][key] = "mismatch"
            self.assertEqual(self.cli(changed, "--traversal", str(script)).returncode, 2)
        for key in ("seed", "preset_identity", "content_identity"):
            missing = copy.deepcopy(data)
            del missing["workload"][key]
            self.assertEqual(self.cli(missing, "--traversal", str(script)).returncode, 2)
        data["workload"] = {"kind": "traversal"}
        self.assertEqual(self.cli(data, "--traversal", str(script)).returncode, 2)
        for source in ("", "luminumbra.traversal.v2", "luminumbra.traversal.v1\nseed 1\n",
                       source + "seed 424242\n"):
            script.write_text(source, encoding="utf-8")
            self.assertEqual(self.cli(data, "--traversal", str(script)).returncode, 2)

    def test_documented_isolated_invocations_import_their_siblings(self) -> None:
        # The soak runbook runs both scripts with -I, which drops the script directory.
        for name in ("validate_render_capture.py", "check_soak_drift.py"):
            script = Path(checker.__file__).resolve().parent / name
            result = subprocess.run([sys.executable, "-I", "-B", str(script), "--help"],
                                    capture_output=True, text=True, timeout=60, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
