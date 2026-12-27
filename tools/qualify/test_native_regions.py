#!/usr/bin/env python3
"""Tests for the active-regions native evidence family."""

from __future__ import annotations

import hashlib
import json
import os
import stat
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402

MODULE = np_.load_family("regions")

EXPECTED = {
    "golden-bytes-changed": "fail",
    "golden-absent": "blocked",
    "worker-end-hash-differs": "fail",
    "moving-authority-differs": "fail",
    "schedule-checksum-wrong": "fail",
    "schedule-missing-for-enabled": "blocked",
    "worker-count-mismatch": "fail",
    "record-incomplete": "fail",
    "disabled-gate-still-on": "fail",
    "disabled-systems-extra-change": "fail",
    "enabled-systems-modified": "fail",
    "revision-stale": "fail",
    "binary-revision-stale": "fail",
    "version-probe-absent": "blocked",
    "parity-test-failed": "fail",
    "parity-test-not-run": "fail",
    "parity-test-skipped": "fail",
}


def build():
    fixtures = MODULE.dry_fixtures()
    inputs = dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
    plan = np_.build_plan(inputs, mode="dry", families=("regions",), required_families=())
    good = {}
    for job in plan.jobs:
        good[job.id] = np_.validate_observations(MODULE.observe(job, fixtures["files"][job.id]), job.id)
    return fixtures, plan, good


class RegionsFamilyTests(unittest.TestCase):
    def test_plan_shape(self):
        _, plan, _ = build()
        units = sorted(job.attributes["unit"] for job in plan.jobs)
        self.assertEqual(units.count("cell"), 6)
        self.assertEqual(units.count("golden"), 6)
        self.assertEqual(units.count("gtest"), 2)
        for job in plan.jobs:
            self.assertEqual(job.issues, (136, 138))
        cells = {job.id.rsplit("/", 1)[1]: job for job in plan.jobs if job.attributes["unit"] == "cell"}
        self.assertEqual(sorted(cells), ["disabled.w1", "disabled.w2", "disabled.w4",
                                         "enabled.w1", "enabled.w2", "enabled.w4"])
        self.assertEqual(cells["enabled.w4"].attributes["expected_revision"], 19)
        self.assertEqual(cells["disabled.w4"].attributes["expected_revision"], 17)

    def test_positive_fixtures_pass(self):
        fixtures, plan, good = build()
        states = MODULE.reduce(plan, good)["jobs"]
        self.assertEqual(set(states.values()), {"pass"})
        self.assertEqual(len(states), len(plan.jobs))

    def test_off_bytes_and_worker_oracles(self):
        """Every broken fixture is red or blocked while the good fixtures stay green."""
        fixtures, plan, good = build()
        self.assertEqual({case["name"] for case in fixtures["broken"]}, set(EXPECTED))
        by_id = {job.id: job for job in plan.jobs}
        for case in fixtures["broken"]:
            with self.subTest(case["name"]):
                job = by_id[case["job"]]
                document = np_.validate_observations(MODULE.observe(job, case["files"]), job.id)
                states = MODULE.reduce(plan, dict(good, **{job.id: document}))["jobs"]
                self.assertEqual(states[job.id], EXPECTED[case["name"]])
                # The other cells and goldens are never blamed for one broken input, except
                # that a cross-worker disagreement fails the whole state it breaks.
                others = {k: v for k, v in states.items() if k != job.id}
                if case["name"] != "worker-end-hash-differs":
                    self.assertEqual(set(others.values()), {"pass"})

    def test_cross_worker_disagreement_blames_the_state(self):
        fixtures, plan, good = build()
        case = next(item for item in fixtures["broken"] if item["name"] == "worker-end-hash-differs")
        job = next(item for item in plan.jobs if item.id == case["job"])
        document = np_.validate_observations(MODULE.observe(job, case["files"]), job.id)
        states = MODULE.reduce(plan, dict(good, **{job.id: document}))["jobs"]
        failed = sorted(key.rsplit("/", 1)[1] for key, value in states.items() if value == "fail")
        self.assertEqual(failed, ["enabled.w1", "enabled.w2", "enabled.w4"])

    def test_absent_jobs_stay_blocked(self):
        _, plan, good = build()
        cell = next(job.id for job in plan.jobs if job.id.endswith("enabled.w1"))
        partial = {key: value for key, value in good.items() if key != cell}
        self.assertEqual(MODULE.reduce(plan, partial)["jobs"][cell], "blocked")

    def test_missing_evidence_is_never_zero(self):
        _, plan, _ = build()
        for job in plan.jobs:
            document = MODULE.observe(job, {})
            self.assertTrue(all(entry["status"] == "missing" and entry["value"] is None
                                for entry in document["observations"]), job.id)

    def test_equal_revisions_are_refused(self):
        fixtures = MODULE.dry_fixtures()
        inputs = json.loads(json.dumps(fixtures["inputs"]))
        inputs["families"]["regions"]["revisions"] = {"enabled": 18, "disabled": 18}
        inputs.update(schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        with self.assertRaises(np_.PlanError) as caught:
            np_.build_plan(inputs, mode="dry", families=("regions",), required_families=())
        self.assertEqual(caught.exception.reason, "regions-revisions-equal")

    def test_revision_follows_the_input_not_a_constant(self):
        fixtures = MODULE.dry_fixtures()
        inputs = json.loads(json.dumps(fixtures["inputs"]))
        inputs["families"]["regions"]["revisions"] = {"enabled": 23, "disabled": 17}
        inputs.update(schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        plan = np_.build_plan(inputs, mode="dry", families=("regions",), required_families=())
        job = next(item for item in plan.jobs if item.id.endswith("enabled.w1"))
        document = MODULE.observe(job, fixtures["files"][job.id])
        by_name = {entry["name"]: entry for entry in document["observations"]}
        self.assertEqual(by_name["authority_revision"]["value"], 19)
        self.assertEqual(by_name["authority_revision"]["limit"], 23)

    def test_bad_golden_pin_is_refused(self):
        fixtures = MODULE.dry_fixtures()
        inputs = json.loads(json.dumps(fixtures["inputs"]))
        inputs["families"]["regions"]["goldens"][0]["sha256"] = "zz"
        inputs.update(schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        with self.assertRaises(np_.PlanError):
            np_.build_plan(inputs, mode="dry", families=("regions",), required_families=())

    def test_header_parse_round_trip(self):
        raw = MODULE.build_lrec(revision=19, preset="default", seed="1337", engine_version="9.9",
                                start_hash="a" * 16, identity="ident")
        header = MODULE.parse_lrec_header(raw)
        self.assertEqual(header["authority_boot"]["authority_rules_revision"], 19)
        self.assertEqual((header["preset"], header["seed_string"], header["engine_version"]),
                         ("default", "1337", "9.9"))
        with self.assertRaises(ValueError):
            MODULE.parse_lrec_header(raw[:30])
        with self.assertRaises(ValueError):
            MODULE.parse_lrec_header(b"XXXXX" + raw[5:])

    def test_header_with_packages(self):
        def recording(packages, version=5):
            return MODULE.build_lrec(revision=22, preset="default", seed="1337",
                                     engine_version="9.9", start_hash="a" * 16, identity="ident",
                                     version=version, packages=packages)
        good = [("body_packs", 7), ("containers", 1 << 63)]
        raw = recording(good)
        header = MODULE.parse_lrec_header(raw)
        self.assertEqual(header["version"], 5)
        self.assertEqual([(entry["id"], entry["digest"]) for entry in header["packages"]], good)
        self.assertEqual(header["preset"], "default")
        self.assertEqual(header["authority_boot"]["authority_rules_revision"], 22)
        for size in range(len(raw)):
            with self.subTest(size=size), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(raw[:size])
        for packages in ([("Bad Id", 1)], [("", 1)], [("a", 0)], [("a", 1), ("a", 2)],
                         [(f"p{index}", 1) for index in range(65)]):
            with self.subTest(packages=packages[0]), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(recording(packages))
        for version in (2, 11, 12):
            with self.subTest(version=version), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(recording(good, version))
        with self.assertRaises(ValueError):
            MODULE.parse_lrec_header(recording((), 12))

    def test_damaged_packaged_boot_header(self):
        raw = MODULE.build_lrec(revision=22, preset="default", seed="1337",
                                engine_version="9.9", start_hash="a" * 16, identity="ident",
                                packages=[("containers", 1)])
        boot = raw.index(b"AUBD")
        for offset, fmt, value in (
                (5, "B", 1), (boot + 4, "H", 0), (boot + 6, "I", 0),
                (boot + 14, "I", 2), (boot + 18, "I", 257), (boot + 22, "B", ord("X")),
                (boot + 27, "H", 24), (boot + 29, "B", 2)):
            damaged = bytearray(raw)
            struct.pack_into("<" + fmt, damaged, offset, value)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(bytes(damaged))
        for size in (18, 19, 20, 21, 27, 28, 29, 53, 54):
            damaged = bytearray(raw)
            struct.pack_into("<I", damaged, boot - 4, size)
            with self.subTest(size=size), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(bytes(damaged))

    def test_boot_descriptor_ends_before_the_first_record(self):
        # Two spawns, one parent key. Use a synthetic profile for the wire framing test.
        hello = struct.pack("<BI5sHIBHII128x4HQBIB", 16, 172, b"BODY1", 1, 22, 1, 30,
                            1000, 1000, 32, 1024, 64, 16, 0, 0, 1, 0)
        roster = (hello + struct.pack("<IB", 1, 2)
                  + struct.pack("<IBQIB3iB", 1, 1, 7, 1, 0, 0, 0, 0, 0)
                  + struct.pack("<IBQIB3iB", 2, 2, 8, 1, 1, 1, 0, -1, 1)
                  + struct.pack("<BQI", 1, 7, 1))
        bodies = roster + struct.pack("<Q", MODULE._fnv1a64(roster))
        for version in (5, 6, 9, 10):
            for lifetimes in ((), (1, 2, 75, 0)):
                body = bodies if version in (9, 10) else b""
                raw = MODULE.build_lrec(revision=22, preset="default", seed="1337",
                                        engine_version="9.9", start_hash="a" * 16, identity="ident",
                                        version=version, packages=[("containers", 1)],
                                        lifetimes=lifetimes, body_boot=body)
                boot = raw.index(b"AUBD")
                size = len(raw) - boot
                with self.subTest(version=version, lifetimes=lifetimes):
                    # Independent byte counts from the native field widths.
                    self.assertEqual(size, 54 + 922 + 54 + (35 if lifetimes else 0) + len(body))
                    recording = raw + struct.pack("<BQI", 1, 1, 0)
                    parsed = MODULE.parse_lrec_header(recording)
                    expected = 3 if lifetimes else 2 if body else 1
                    self.assertEqual(parsed["authority_boot"]["version"], expected)
                    for declared in (54, 976, 1029, size - 1, size + 1, size + 13):
                        damaged = bytearray(recording)
                        struct.pack_into("<I", damaged, boot - 4, declared)
                        with self.assertRaises(ValueError, msg=f"declared {declared}"):
                            MODULE.parse_lrec_header(bytes(damaged))
                    if body:
                        with self.assertRaisesRegex(ValueError, "digest"):
                            MODULE.parse_lrec_header(raw[:-1] + bytes([raw[-1] ^ 1]))

    def test_boot_descriptor_refuses_invalid_tail_fields(self):
        raw = MODULE.build_lrec(revision=22, preset="default", seed="1337", engine_version="9.9",
                                start_hash="a" * 16, identity="ident", lifetimes=(1, 0, 75, 0))
        params = raw.index(b"AUBD") + 54
        settings = params + 922
        lifetimes = settings + 54
        for offset, fmt, value in (
                (params, "H", 45), (params + 2, "d", float("inf")),
                (params + 2 + 46 * 8, "f", float("nan")), (settings, "B", 2),
                (settings + 13, "I", 0), (settings + 17, "B", 17),
                (settings + 18, "I", 0), (settings + 46, "I", 1025),
                (settings + 53, "B", 2), (lifetimes, "H", 3),
                (lifetimes + 2, "d", 0), (lifetimes + 2, "d", float("inf")),
                (lifetimes + 34, "B", 1), (lifetimes + 34, "B", 2)):
            damaged = bytearray(raw)
            struct.pack_into("<" + fmt, damaged, offset, value)
            with self.subTest(offset=offset, value=value), self.assertRaises(ValueError):
                MODULE.parse_lrec_header(bytes(damaged))

    def test_disable_only_touches_the_regional_gate(self):
        check = MODULE._check_module()
        baseline = MODULE._systems_baseline()
        modified = MODULE.disable_regions(baseline, check)
        self.assertTrue(modified.startswith(b"\xef\xbb\xbf"))
        delta = MODULE.systems_delta(baseline, modified, "disabled", check)["delta"]
        self.assertEqual(delta, {"sim.active_regions.enabled": [True, False]})
        with self.assertRaises(ValueError):
            MODULE.disable_regions(modified, check)

    def test_real_golden_pins_are_current(self):
        root = HERE.parents[1]
        if not (root / MODULE.GOLDEN_PATHS[0]).is_file():
            self.skipTest("golden fixtures are not part of this checkout")
        pins = MODULE.golden_pins(root)
        self.assertEqual([entry["path"] for entry in pins], list(MODULE.GOLDEN_PATHS))
        fixtures = MODULE.dry_fixtures()
        self.assertEqual(fixtures["inputs"]["families"]["regions"]["goldens"], pins)

    def test_golden_wrapper_hashes_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            source, out = Path(directory, "f.bin"), Path(directory, "golden.json")
            source.write_bytes(b"abc")
            self.assertEqual(MODULE.main(["golden", "--file", str(source), "--name", "x/f.bin",
                                          "--out", str(out)]), 0)
            self.assertEqual(json.loads(out.read_text("utf-8")),
                             {"length": 3, "path": "x/f.bin",
                              "sha256": hashlib.sha256(b"abc").hexdigest()})

    @unittest.skipIf(os.name == "nt", "needs an executable stand-in server")
    def test_cell_wrapper_scrubs_environment_and_stops_at_first_failure(self):
        check = MODULE._check_module()
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            runtime, out, work = base / "runtime", base / "out", base / "work"
            (runtime / "data/common").mkdir(parents=True)
            (runtime / "data/common/systems.json").write_bytes(MODULE._systems_baseline())
            out.mkdir()
            work.mkdir()
            server = base / "server"
            server.write_text(
                "#!%s\nimport json, os, sys\n"
                "if '--version-json' in sys.argv:\n"
                "    print(json.dumps({'leak': [k for k in os.environ if k.upper().startswith('LUMINUMBRA_')]}))\n"
                "    sys.exit(0)\n"
                "sys.exit(3)\n" % sys.executable, "utf-8")
            server.chmod(server.stat().st_mode | stat.S_IXUSR)
            os.environ["LUMINUMBRA_LEAK_PROBE"] = "1"
            try:
                code = MODULE.main(["cell", "--state", "disabled", "--workers", "2", "--server", str(server),
                                    "--runtime", str(runtime), "--out", str(out), "--work", str(work),
                                    "--preset", "default", "--seed", "1337", "--ticks", "90"])
            finally:
                del os.environ["LUMINUMBRA_LEAK_PROBE"]
            self.assertEqual(code, 1)
            self.assertEqual(json.loads((out / "version.json").read_text("utf-8")), {"leak": []})
            commands = check.parse((out / "commands.json").read_bytes())
            self.assertEqual(sorted(commands["processes"]), ["record", "version"])
            record = commands["processes"]["record"]
            self.assertEqual(record["returncode"], 3)
            self.assertEqual(record["environment"],
                             {"LUMINUMBRA_JOB_WORKERS": "2", "LUMINUMBRA_JOB_THROTTLE": "0"})
            self.assertEqual(record["command"][record["command"].index("--systems-config") + 1],
                             str(work / "systems.json"))
            delta = check.parse((out / "systems-delta.json").read_bytes())
            self.assertEqual(delta["delta"], {"sim.active_regions.enabled": [True, False]})
            self.assertFalse((out / "replay.log").exists())


if __name__ == "__main__":
    unittest.main()
