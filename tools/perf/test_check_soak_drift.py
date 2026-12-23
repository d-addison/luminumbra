#!/usr/bin/env python3
"""Deterministic drift and CLI contracts using synthetic engine exports only."""

from __future__ import annotations

import contextlib
import copy
import functools
import io
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path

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


def smoke() -> dict:
    _, script, ticks = checker.fixture(checker.profile("smoke"))
    return {"schema": checker.SMOKE_SCHEMA, "script": script,
            "frame_samples": [{"frame": tick, "heap_allocated_bytes": 100 * MIB,
                               "gpu_memory_bytes": 32 * MIB, "chunk_geometry_quarantine": 1,
                               "frame_wall_ms": 1} for tick in range(1, ticks + 1)],
            "far_budget": {"frames": [
                {"phase": "measured", "timing_frame": tick, "elapsed_ms": tick * 1000 / 30,
                 "tiers": [{"tier": tier, "wanted": 20, "covering": 20} for tier in range(1, 6)]}
                for tick in range(1, ticks + 1)]}}


@functools.lru_cache(maxsize=1)
def _full_capture_base() -> tuple[dict, dict, dict, dict, int]:
    spec = checker.profile("full")
    _, script, ticks = checker.fixture(spec)
    route = checker.render_contract.traversal_manifest(script)
    base = capture([20] * ticks)
    workload = dict(route, kind="traversal", script=script, actual_ticks=ticks)
    far_budget = dict(base["far_budget"], storage_complete=True)
    far_world = {"frames": [{"effective_mode": "ladder"}] * ticks}
    return spec, workload, far_budget, far_world, ticks


class SoakDriftBase(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)

    def report(self, data: dict, samples: dict | None = None, **overrides: float) -> dict:
        limits = dict(checker.tolerances([]), **overrides)
        return checker.make_report(data, samples, limits, False)

    def row(self, report: dict, name: str) -> dict:
        return next(row for row in report["series"] if row["name"] == name)

    def cli(self, data: dict | str, *options: str) -> subprocess.CompletedProcess:
        path = self.directory / "capture.json"
        path.write_text(data if isinstance(data, str) else json.dumps(data), encoding="utf-8")
        argv = [str(path), *options]
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            try:
                code = checker.main(argv)
            except SystemExit as exc:
                code = exc.code if isinstance(exc.code, int) else 2
        return subprocess.CompletedProcess([str(SCRIPT), *argv], code,
                                           stdout.getvalue(), stderr.getvalue())


class SoakDriftTest(SoakDriftBase):

    def test_route_and_policy_match_far_default(self) -> None:
        for name, status, ticks, drift in (("full", "approved", 18000, 47442.6),
                                           ("smoke", "enforce", 1800, 2240.8)):
            spec = checker.profile(name)
            self.assertEqual((spec["status"], spec["drift_m"]), (status, drift))
            _, script, count = checker.fixture(spec)
            self.assertEqual(count, ticks)
            route = checker.render_contract.traversal_manifest(script)
            points = route["path"]
            # Both lobes close at the crossing before the final straight.
            middle = (len(points) - 2) // 2
            self.assertEqual(points[0][:3], points[middle][:3])
            self.assertEqual(points[0][:3], points[-2][:3])
            self.assertTrue(all(p[2] > 0 for p in points[1:middle]))
            self.assertTrue(all(p[2] < 0 for p in points[middle + 1:-2]))
            with self.assertRaises(checker.InvalidInput):
                checker.fixture(dict(spec, drift_m=drift + 1))
        self.assertEqual(checker.tolerances([]), {
            "memory_pct": 5, "memory_abs": 16 * MIB, "heap_pct": 5, "heap_abs": 64 * MIB,
            "quarantine_abs": 8, "residency_pct": 10, "residency_abs": 8,
            "monotonic_fraction": 0.8, "settle_fraction": 0.10, "buckets": 10})

    def test_smoke_exit_for_slow_leaks_and_steps(self) -> None:
        output = self.directory / "report.json"
        for metric in ("heap_allocated_bytes", "gpu_memory_bytes", "chunk_geometry_quarantine",
                       "far.tier4.covering"):
            with self.subTest(metric=metric):
                data = smoke()
                for index, row in enumerate(data["frame_samples"]):
                    if metric.startswith("far."):
                        data["far_budget"]["frames"][index]["tiers"][3]["covering"] += (
                            40 if index >= 900 else 0)
                    elif metric == "chunk_geometry_quarantine":
                        row[metric] += 80 if index >= 900 else 0
                    else:
                        row[metric] += 32 * index  # below both smoke floors
                result = self.cli(data, "--json-out", str(output))
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                report = checker.load_json(output)
                self.assertEqual(report["mode"], "enforce")
                self.assertIn(metric, report["findings"])
                row = self.row(report, metric)
                self.assertEqual(row["monotonic"], metric.endswith("_bytes"))
                self.assertEqual(row["drift"], not metric.endswith("_bytes"))

    def test_smoke_flat_and_bounded_noise_with_rising_times(self) -> None:
        output = self.directory / "report.json"
        data = smoke()
        for row in data["frame_samples"]:
            row["chunk_geometry_quarantine"] = 0
        self.assertEqual(self.cli(data).returncode, 0)
        for index, row in enumerate(data["frame_samples"]):
            row["heap_allocated_bytes"] += index % 7
            row["gpu_memory_bytes"] += index % 3
            row["chunk_geometry_quarantine"] = index % 4
            data["far_budget"]["frames"][index]["tiers"][1]["covering"] += index % 3
            row["frame_wall_ms"] = 10 + index
            row["gpu_frame_ms"] = 8 + index
        result = self.cli(data, "--json-out", str(output))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = checker.load_json(output)
        self.assertEqual(report["findings"], [])
        self.assertIsNone(report["gl_renderer"])
        for metric in ("frame_wall_ms", "gpu_frame_ms"):
            for percentile in (50, 95, 99):
                row = self.row(report, f"{metric}.p{percentile}")
                self.assertEqual(row["verdict"], "report-only")
                self.assertGreater(row["absolute_growth"], 0)
                self.assertEqual(len(row["buckets"]), 10)
        self.assertEqual(self.row(report, "heap_allocated_peak_bytes")["end_value"], 100 * MIB + 6)
        self.assertEqual(self.row(report, "gpu_memory_peak_bytes")["end_value"], 32 * MIB + 2)

    def test_smoke_cannot_skip_observations_or_disable_enforcement(self) -> None:
        data = smoke()
        for mutate in (lambda d: d.update(script=d["script"] + " "),
                       lambda d: d["frame_samples"].pop(),
                       lambda d: d["frame_samples"][0].update(frame=2),
                       lambda d: d["far_budget"]["frames"][0].update(timing_frame=2),
                       lambda d: d["far_budget"]["frames"][0]["tiers"].pop(),
                       lambda d: d["far_budget"]["frames"][0].update(phase="cold"),
                       *(lambda d, key=key: d["frame_samples"][0].pop(key)
                         for key in checker.RESOURCE_FIELDS)):
            invalid = copy.deepcopy(data)
            mutate(invalid)
            self.assertEqual(self.cli(invalid).returncode, 2)
        self.assertEqual(self.cli(data, "--tolerance", "buckets=2").returncode, 2)
        self.assertEqual(self.cli(data, "--full").returncode, 2)
        self.assertEqual(self.cli(data, "--enforce").returncode, 0)
        for frame in data["frame_samples"]:
            frame["gpu_memory_bytes"] = 0
        self.assertEqual(self.cli(data).returncode, 2)

    def test_approved_full_limits_cannot_change_silently(self) -> None:
        spec = checker.profile("full")
        self.assertEqual(spec["status"], "approved")
        self.assertEqual(spec["approved"], "owner 2026-12-15")
        self.assertEqual({k: v for k, v in spec.items() if k != "limits"}, {
            "status": "approved", "approved": "owner 2026-12-15", "fixture": "soak.traversal",
            "duration_seconds": 600, "speed_mps": 100, "drift_m": 47442.6})
        self.assertEqual(spec["limits"], {
            "settle_fraction": 0.10, "buckets": 10, "monotonic_fraction": 0.8,
            "heap_pct": 5, "heap_abs": 64 * MIB, "memory_pct": 5, "memory_abs": 16 * MIB,
            "quarantine_abs": 8, "residency_pct": 10, "residency_abs": 8})
        self.assertEqual(checker.profile("smoke")["limits"], {
            "settle_fraction": 0.10, "buckets": 10, "monotonic_fraction": 1.0,
            "heap_pct": 20, "heap_abs": MIB, "memory_pct": 20, "memory_abs": 8 * MIB,
            "quarantine_abs": 16, "residency_pct": 25, "residency_abs": 12})

    def test_native_frame_resources_and_sparse_heap_high_water(self) -> None:
        data = capture()
        for index, frame in enumerate(data["frame_samples"]):
            if index % 10 == 0:
                frame["heap_allocated_bytes"] = 100 * MIB + index * 1024
            frame["gpu_memory_bytes"] = 50 * MIB + index * 1024
            frame["chunk_geometry_quarantine"] = 1 if index < 500 else 20
        report = self.report(data)
        for name in (*checker.RESOURCE_FIELDS, "heap_allocated_peak_bytes", "gpu_memory_peak_bytes"):
            self.assertIn(name, report["findings"])
        self.assertEqual(self.row(report, "heap_allocated_peak_bytes")["sample_count"], 100)
        with self.assertRaisesRegex(checker.InvalidInput, "cannot replace"):
            self.report(data, sidecar([0]))
        self.assertEqual(self.cli(data, "--full").returncode, 2)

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
                            if row["sample_count"] and row["kind"] != "frame"))

    def test_step_and_staircase_are_growth(self) -> None:
        for values, expected in [([0] * 500 + [100] * 500, "finding"),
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
        self.assertEqual(report["findings"], [])
        self.assertGreater(self.row(report, "frame_wall_ms.p99")["relative_growth"], 0)
        self.assertEqual(self.row(report, "frame_wall_ms.p50")["relative_growth"], 0)
        self.assertEqual(self.row(report, "gpu_frame_ms.p99")["relative_growth"], 0)
        self.assertEqual(self.report(capture())["findings"], [])
        for row in data["frame_samples"]:
            row["frame_wall_ms"] = None
        self.assertEqual(self.row(self.report(data), "frame_wall_ms.p99")["verdict"], "unavailable")

    def test_frame_p50_drift(self) -> None:
        data = capture()
        for index, row in enumerate(data["frame_samples"]):
            row["frame_wall_ms"] = 10 + index / 100
        report = self.report(data)
        self.assertEqual(report["findings"], [])
        self.assertGreater(self.row(report, "frame_wall_ms.p50")["relative_growth"], 0)
        self.assertGreater(self.row(report, "frame_wall_ms.p99")["relative_growth"], 0)

    def test_nearest_rank_and_equal_count_buckets(self) -> None:
        entry = {"kind": "frame", "samples": list(enumerate(range(101)))}
        limits = dict(checker.tolerances([]), settle_fraction=0, buckets=2)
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
        self.assertIn("GPU memory", report["unavailable_groups"])
        self.assertIn("ChunkGeometryPool quarantine", report["unavailable_groups"])
        self.assertEqual(self.row(self.report(capture([10] * 54)), "far.tier1.wanted")["verdict"],
                         "insufficient")
        self.assertEqual(self.row(self.report(capture([10] * 55)), "far.tier1.wanted")["verdict"],
                         "ok")
        self.assertEqual(self.cli({"schema": "luminumbra.render_benchmark.v3", "gl_renderer": HARDWARE},
                                  "--enforce").returncode, 2)

    def test_floors_relative_tolerance_and_strict_rising_steps(self) -> None:
        limits = dict(checker.tolerances([]), settle_fraction=0)
        for values, name, expected in [
                (list(range(100)), "far.tier1.wanted", "finding"),
                ([index / 20 for index in range(100)], "far.tier1.wanted", "finding"),
                ([10000 + index for index in range(100)], "far.tier1.wanted", "finding"),
                ([0] * 10 + [8] * 90, "chunk_geometry_quarantine", "ok"),
                ([0] * 10 + [9] * 90, "chunk_geometry_quarantine", "finding"),
                ([100] * 50 + [110] * 50, "far.tier1.wanted", "ok"),
                ([100] * 50 + [111] * 50, "far.tier1.wanted", "finding"),
                ([0] * 20 + [index // 10 for index in range(80)], "chunk_geometry_quarantine", "ok")]:
            entry = {"kind": "level", "samples": list(enumerate(values))}
            self.assertEqual(checker.evaluate(name, entry, limits)["verdict"], expected)
        self.assertEqual(checker.tolerances(["quarantine_abs=0"])["quarantine_abs"], 0)
        entry = {"kind": "level", "samples": list(enumerate([0] * 50 + [100] * 50))}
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
        self.assertIn("Findings: chunk_geometry_quarantine", result.stdout)
        report = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(report["schema"], "luminumbra.soak_drift_report.v1")
        self.assertEqual(report["mode"], "report-only")
        self.assertTrue(report["tolerances_approved"])
        for options in ([], ["--samples", str(samples)]):
            refused = self.cli(capture(), *options, "--enforce")
            self.assertEqual(refused.returncode, 2)
            self.assertIn("requires --full", refused.stderr)
        self.assertEqual(list(self.directory.glob("*.tmp")), [])
        zero_override = self.cli(capture(), "--tolerance", "memory_pct=0")
        self.assertEqual(zero_override.returncode, 0, zero_override.stderr)
        self.assertIn('"memory_pct": 0', zero_override.stdout)

    def test_invalid_inputs_in_both_modes_preserve_output(self) -> None:
        output = self.directory / "report.json"
        output.write_text("unchanged", encoding="utf-8")
        # Exercise the rejection matrix in process. The growth controls above
        # test the isolated executable and its real exit codes.
        path = self.directory / "input.json"
        valid = json.dumps(capture([10]))
        for mode in ([], ["--enforce"]):
            for data, options in [
                    ("{", []), ('{"schema": 1, "schema": 2}', []),
                    ('{"x": NaN}', []), ('{"x": Infinity}', []), ("[]", []),
                    *((valid, ["--tolerance", value]) for value in (
                        "unknown=1", "frame_p99_pct=1", "buckets=1e38", "buckets=0", "buckets=2.5",
                        "settle_fraction=1", "monotonic_fraction=-1", "memory_pct=nan")),
                    (valid, ["--samples", str(self.directory / "missing")]),
                    ('{"schema": "wrong"}', []),
                    (json.dumps(dict(capture([]), frame_samples=[{}, 1])), []),
                    (json.dumps(dict(capture([]), far_budget=[])), [])]:
                with self.subTest(mode=mode, data=data[:50], options=options):
                    path.write_text(data, encoding="utf-8")
                    with patch("sys.stderr", new_callable=io.StringIO) as error:
                        code = checker.main([str(path), *mode, *options, "--json-out", str(output)])
                    self.assertEqual(code, 2, error.getvalue())
                    self.assertIn("check_soak_drift:", error.getvalue())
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
        data = capture([10])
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


class FullSoakDriftTest(SoakDriftBase):
    def full_capture(self, leak_per_second: int = 0, quarantine: bool = True) -> tuple[dict, dict]:
        spec, workload, far_budget, far_world, ticks = _full_capture_base()
        tick_rate = workload["tick_rate"]
        frames = []
        for tick in range(1, ticks + 1):
            frame = {"frame_wall_ms": 10, "gpu_frame_ms": 8,
                     "gpu_memory_bytes": 100 * MIB,
                     "chunk_geometry_quarantine": tick if quarantine else 1}
            if tick % tick_rate == 0:
                frame["heap_allocated_bytes"] = 200 * MIB + leak_per_second * (tick // tick_rate)
            frames.append(frame)
        data = {"schema": "luminumbra.render_benchmark.v3", "gl_renderer": HARDWARE.copy(),
                "frame_samples": frames, "far_budget": far_budget,
                "workload": workload, "far_world": far_world}
        return spec, data

    def run_main(self, data: dict, *options: str) -> tuple[int, str]:
        original = checker.load_json
        path = self.directory / "full-capture.json"

        def load(requested: Path) -> dict:
            return data if same_path(requested, path) else original(requested)

        with patch.object(checker, "load_json", side_effect=load), \
                patch("sys.stderr", new_callable=io.StringIO) as error, \
                patch("sys.stdout", new_callable=io.StringIO):
            return checker.main([str(path), *options]), error.getvalue()

    def test_full_policy_reports_findings_without_enforcement_unless_asked(self) -> None:
        spec, data = self.full_capture()
        # Exercise all 18,000 frames in memory without writing two large captures.
        report = checker.make_report(data, None, spec["limits"], False, full=True)
        self.assertEqual(report["mode"], "report-only")
        self.assertEqual(report["traversal"]["status"], "approved")
        self.assertTrue(report["tolerances_approved"])
        self.assertEqual(report["findings"], ["chunk_geometry_quarantine"])
        self.assertEqual(self.row(report, "heap_allocated_peak_bytes")["sample_count"], 600)
        data["frame_samples"][-1].pop("heap_allocated_bytes")
        with self.assertRaisesRegex(checker.InvalidInput, "heap sample"):
            checker.make_report(data, None, spec["limits"], False, full=True)

    def test_full_enforcement_passes_flat_and_fails_slow_leaks(self) -> None:
        spec, flat = self.full_capture(quarantine=False)
        report = checker.make_report(flat, None, spec["limits"], True, full=True)
        self.assertEqual((report["mode"], report["findings"], report["tolerances_approved"]),
                         ("enforce", [], True))
        self.assertEqual(self.run_main(flat, "--full", "--enforce")[0], 0)
        # 16 KiB per second is far below the 64 MiB heap floor but rises every second.
        _, leaking = self.full_capture(leak_per_second=16 * 1024, quarantine=False)
        report = checker.make_report(leaking, None, spec["limits"], True, full=True)
        self.assertIn("heap_allocated_bytes", report["findings"])
        self.assertTrue(self.row(report, "heap_allocated_bytes")["monotonic"])
        self.assertEqual(self.run_main(leaking, "--full", "--enforce")[0], 1)
        # The same leak is only informational without --enforce.
        self.assertEqual(self.run_main(leaking, "--full")[0], 0)
        _, growing = self.full_capture()
        self.assertEqual(self.run_main(growing, "--full", "--enforce")[0], 1)

    def test_full_enforcement_needs_complete_evidence_and_configured_limits(self) -> None:
        spec, data = self.full_capture(quarantine=False)
        for options in (["--enforce"], ["--full", "--enforce", "--tolerance", "heap_abs=1e12"],
                        ["--full", "--enforce", "--samples", str(self.directory / "none.json")]):
            code, message = self.run_main(data, *options)
            self.assertEqual(code, 2, options)
            self.assertIn("check_soak_drift:", message)
        with self.assertRaisesRegex(checker.InvalidInput, "configured limits"):
            checker.make_report(data, None, dict(spec["limits"], heap_pct=500), True, full=True)

    def test_proposed_policy_is_never_enforced(self) -> None:
        spec, data = self.full_capture(leak_per_second=16 * 1024, quarantine=False)
        original = checker.profile

        def proposed(name: str) -> dict:
            result = original(name)
            if name == "full":
                result = {k: v for k, v in result.items() if k != "approved"}
                result["status"] = "proposed"
            return result

        with patch.object(checker, "profile", side_effect=proposed):
            with self.assertRaisesRegex(checker.InvalidInput, "proposed"):
                checker.make_report(data, None, spec["limits"], True, full=True)
            code, message = self.run_main(data, "--full", "--enforce")
            self.assertEqual(code, 2)
            self.assertIn("proposed", message)
            report = checker.make_report(data, None, spec["limits"], False, full=True)
            self.assertEqual((report["mode"], report["tolerances_approved"]), ("report-only", False))
            self.assertEqual(self.run_main(data, "--full")[0], 0)
        # Smoke stays enforced; an approval claim needs a record.
        self.assertEqual(checker.profile("smoke")["status"], "enforce")
        spec = dict(original("full"))
        spec.pop("approved")
        with patch.object(checker, "load_json", return_value={
                "schema": "luminumbra.traversal_soak.v1", "full": spec}):
            with self.assertRaisesRegex(checker.InvalidInput, "approval"):
                checker.profile("full")


if __name__ == "__main__":
    unittest.main()
