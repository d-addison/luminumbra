#!/usr/bin/env python3
"""Tests for the regional cadence native evidence family."""

from __future__ import annotations

import json
import os
import stat
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402

MODULE = np_.load_family("cadence")


def build(config_change=None):
    fixtures = MODULE.dry_fixtures()
    inputs = json.loads(json.dumps(fixtures["inputs"]))
    if config_change:
        config_change(inputs["families"]["cadence"])
    inputs.update(schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
    plan = np_.build_plan(inputs, mode="dry", families=("cadence",), required_families=())
    good = {}
    for job in plan.jobs:
        if job.id in fixtures["files"]:
            good[job.id] = np_.validate_observations(MODULE.observe(job, fixtures["files"][job.id]), job.id)
    return fixtures, plan, good


def judge(plan, good, case):
    job = next(item for item in plan.jobs if item.id == case["job"])
    document = np_.validate_observations(MODULE.observe(job, case["files"]), job.id)
    return job, document, MODULE.reduce(plan, dict(good, **{job.id: document}))["jobs"]


class CadenceFamilyTests(unittest.TestCase):
    def test_plan_shape_and_default_matrix(self):
        _, plan, _ = build()
        cells = [job for job in plan.jobs if job.attributes["unit"] == "cell"]
        self.assertEqual(len(cells), 8)
        self.assertEqual(sorted({job.attributes["anchors"] for job in cells}), [1, 8, 32, 64])
        self.assertEqual({job.attributes["repeat"] for job in cells}, {1, 2})
        for job in plan.jobs:
            self.assertEqual(job.issues, (136, 138))

        def real(config):
            for key in ("presets", "ticks"):
                config.pop(key)
        _, full, _ = build(real)
        full_cells = [job for job in full.jobs if job.attributes["unit"] == "cell"]
        self.assertEqual(len(full_cells), 24)
        self.assertEqual({job.attributes["ticks"] for job in full_cells}, {3600})

    def test_oversized_matrix_is_refused(self):
        def too_many(config):
            config["seeds"] = ["1337", "1338"]
            config.pop("presets")
        with self.assertRaises(np_.PlanError) as caught:
            build(too_many)
        self.assertEqual(caught.exception.reason, "cadence-matrix")

    def test_positive_fixtures_pass(self):
        _, plan, good = build()
        self.assertEqual(set(MODULE.reduce(plan, good)["jobs"].values()), {"pass"})

    def test_owner_control_and_cadence_repeats(self):
        """Each named defect is refused while the clean pair is accepted."""
        fixtures, plan, good = build()
        by_name = {case["name"]: case for case in fixtures["broken"]}
        named = {
            "water-cells-over-cap": "exceeded water cell cap",
            "advanced-zero-service-control": "unanchored frozen control advanced or unobserved",
            "removed-interior-grant": "missing remote plant/resource or water work",
        }
        for name, reason in named.items():
            with self.subTest(name):
                job, document, states = judge(plan, good, by_name[name])
                self.assertEqual(states[job.id], "fail")
                self.assertIn(reason, document["evidence"]["refusals"]["artifact_ok"])
        # The repeat defects are only visible across the two passes: both are failed.
        for name in ("pass-one-repeated-as-pass-two", "one-changed-trace-item"):
            with self.subTest(name):
                job, document, states = judge(plan, good, by_name[name])
                self.assertEqual(document["evidence"]["refusals"], {})
                failed = sorted(key.rsplit("/", 1)[1] for key, value in states.items() if value != "pass")
                self.assertEqual(failed, ["default.1337.a64.r1", "default.1337.a64.r2"])

    def test_every_broken_fixture_is_red_or_blocked(self):
        fixtures, plan, good = build()
        for case in fixtures["broken"]:
            with self.subTest(case["name"]):
                job, _, states = judge(plan, good, case)
                expected = "blocked" if case["name"] == "artifact-absent" else "fail"
                self.assertEqual(states[job.id], expected)

    def test_absent_jobs_stay_blocked_and_missing_is_never_zero(self):
        _, plan, good = build()
        cell = next(job.id for job in plan.jobs if job.id.endswith("a8.r1"))
        self.assertEqual(MODULE.reduce(plan, {k: v for k, v in good.items() if k != cell})["jobs"][cell],
                         "blocked")
        for job in plan.jobs:
            document = MODULE.observe(job, {})
            self.assertTrue(all(entry["status"] == "missing" and entry["value"] is None
                                for entry in document["observations"]), job.id)

    def test_durations_are_never_scored(self):
        fixtures, plan, good = build()
        names = {entry["name"] for document in good.values() for entry in document["observations"]}
        self.assertFalse([name for name in names if "ms" in name.split("_") or "duration" in name])
        slow = _slow_variant(fixtures["files"], plan)
        document = np_.validate_observations(MODULE.observe(*slow), slow[0].id)
        self.assertEqual(MODULE.reduce(plan, dict(good, **{slow[0].id: document}))["jobs"][slow[0].id], "pass")

    @unittest.skipIf(os.name == "nt", "needs an executable stand-in server")
    def test_cell_wrapper_runs_a_fresh_scrubbed_process(self):
        capture = MODULE._perf("capture_regional_cadence")
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            out, runtime = base / "out", base / "runtime"
            out.mkdir()
            runtime.mkdir()
            server = base / "server"
            artifact = MODULE._artifact(8)
            server.write_text(
                "#!%s\nimport json, os, sys\n"
                "assert not [k for k in os.environ if k.upper().startswith('LUMINUMBRA_')]\n"
                "path = sys.argv[sys.argv.index('--artifact') + 1]\n"
                "open(path, 'w').write(%r)\nprint('smoke done')\n"
                % (sys.executable, capture.canonical(artifact)), "utf-8")
            server.chmod(server.stat().st_mode | stat.S_IXUSR)
            os.environ["LUMINUMBRA_LEAK_PROBE"] = "1"
            try:
                code = MODULE.main(["cell", "--server", str(server), "--runtime", str(runtime), "--out",
                                    str(out), "--preset", "default", "--seed", "1337", "--anchors", "8",
                                    "--repeat", "1", "--ticks", "2"])
            finally:
                del os.environ["LUMINUMBRA_LEAK_PROBE"]
            self.assertEqual(code, 0)
            _, plan, _ = build()
            job = next(item for item in plan.jobs if item.id.endswith("a8.r1"))
            files = {name: (out / name).read_bytes()
                     for name in ("cell.json", "command.json", "cell.log", "cell.log.json")}
            self.assertEqual((out / "cell.log").read_bytes().strip(), b"smoke done")
            document = MODULE.observe(job, files)
            self.assertEqual({e["name"]: e["value"] for e in document["observations"]}["artifact_ok"], 1)
            self.assertEqual(document["evidence"]["refusals"], {})
            # A second fresh process draws a different nonce.
            second = base / "out2"
            second.mkdir()
            MODULE.main(["cell", "--server", str(server), "--runtime", str(runtime), "--out", str(second),
                         "--preset", "default", "--seed", "1337", "--anchors", "8", "--repeat", "2",
                         "--ticks", "2"])
            self.assertNotEqual(json.loads((out / "command.json").read_text("utf-8"))["run_nonce"],
                                json.loads((second / "command.json").read_text("utf-8"))["run_nonce"])


def _slow_variant(files, plan):
    """The second 8-anchor repeat with very different durations: still the same integer evidence."""
    job = next(item for item in plan.jobs if item.id.endswith("a8.r2"))
    value = json.loads(files[job.id]["cell.json"])
    for stage in value["sim_budget"]["stages"]:
        if stage["duration_ms"]:
            stage["duration_ms"] = {"p50": 50.0, "p95": 60.0, "p99": 70.0, "maximum": 80.0}
    changed = dict(files[job.id], **{"cell.json": np_.canonical_bytes(value)})
    return job, changed


if __name__ == "__main__":
    unittest.main()
