#!/usr/bin/env python3
"""Tests for the regional field pages native evidence family."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402

MODULE = np_.load_family("fields")

BLOCKED = {"packet-absent", "storm-save-absent", "seal-absent"}
# Cases that make the storm pair disagree also fail the other process of the pair.
PAIRED = {"storm-load-drops-storm", "storm-load-reseeded", "storm-load-reset", "storm-other-session"}


def build():
    fixtures = MODULE.dry_fixtures()
    inputs = dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
    plan = np_.build_plan(inputs, mode="dry", families=("fields",), required_families=())
    good = {job.id: np_.validate_observations(MODULE.observe(job, fixtures["files"][job.id]), job.id)
            for job in plan.jobs}
    return fixtures, plan, good


class FieldsFamilyTests(unittest.TestCase):
    def test_plan_shape(self):
        _, plan, _ = build()
        names = sorted(job.id.rsplit("/", 1)[1] for job in plan.jobs)
        self.assertEqual(names, ["gtest.pages", "gtest.regional", "gtest.save", "gtest.session",
                                 "gtest.storm", "packet", "storm.load", "storm.save", "storm.seal"])
        by_name = {job.id.rsplit("/", 1)[1]: job for job in plan.jobs}
        self.assertEqual(by_name["storm.seal"].depends, (by_name["storm.save"].id,))
        self.assertEqual(by_name["storm.load"].depends, (by_name["storm.seal"].id,))
        self.assertEqual(by_name["storm.save"].role, "client_qa")
        self.assertIn("{dir_storm_session}/session", by_name["storm.save"].attributes["fresh_paths"])
        self.assertNotIn("fresh_paths", by_name["storm.load"].attributes)
        for job in plan.jobs:
            self.assertEqual(job.issues, (136, 138))

    def test_positive_fixtures_pass(self):
        _, plan, good = build()
        self.assertEqual(set(MODULE.reduce(plan, good)["jobs"].values()), {"pass"})

    def test_field_page_and_storm_oracles(self):
        fixtures, plan, good = build()
        by_id = {job.id: job for job in plan.jobs}
        seen = set()
        for case in fixtures["broken"]:
            seen.add(case["name"])
            with self.subTest(case["name"]):
                job = by_id[case["job"]]
                document = np_.validate_observations(MODULE.observe(job, case["files"]), job.id)
                states = MODULE.reduce(plan, dict(good, **{job.id: document}))["jobs"]
                expected = "blocked" if case["name"] in BLOCKED else "fail"
                self.assertEqual(states[job.id], expected)
                failing = {key for key, value in states.items() if value != "pass"}
                if case["name"] in PAIRED:
                    self.assertEqual({key.rsplit("/", 1)[1] for key in failing}, {"storm.save", "storm.load"})
                elif job.attributes["unit"] == "storm":
                    # A lone or failed phase leaves its partner unproven (blocked), never a pass.
                    self.assertIn(job.id, failing)
                    self.assertTrue({key.rsplit("/", 1)[1] for key in failing} <= {"storm.save", "storm.load"})
                else:
                    self.assertEqual(failing, {job.id})
        self.assertTrue({"packet-truncated-route", "storm-load-reseeded", "storm-load-reset",
                         "storm-load-drops-storm", "packet-reopen-not-exact"} <= seen)

    def test_absent_jobs_stay_blocked(self):
        _, plan, good = build()
        job = next(item.id for item in plan.jobs if item.id.endswith("/packet"))
        self.assertEqual(MODULE.reduce(plan, {k: v for k, v in good.items() if k != job})["jobs"][job],
                         "blocked")

    def test_missing_evidence_is_never_zero(self):
        _, plan, _ = build()
        for job in plan.jobs:
            document = MODULE.observe(job, {})
            self.assertTrue(all(entry["status"] == "missing" and entry["value"] is None
                                for entry in document["observations"]), job.id)

    def test_storm_seed_is_a_plan_input(self):
        fixtures = MODULE.dry_fixtures()
        inputs = json.loads(json.dumps(fixtures["inputs"]))
        inputs["families"]["fields"]["storm_seed"] = "1337"
        inputs.update(schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        plan = np_.build_plan(inputs, mode="dry", families=("fields",), required_families=())
        job = next(item for item in plan.jobs if item.id.endswith("storm.save"))
        document = MODULE.observe(job, fixtures["files"][job.id])
        by_name = {entry["name"]: entry["value"] for entry in document["observations"]}
        self.assertEqual(by_name["world_ok"], 0)

    def test_seal_wrapper_hashes_the_session_tree(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            (base / "session/chunks/region").mkdir(parents=True)
            (base / "session/chunks/region/field-pages.fpg").write_bytes(b"pages")
            out = base / "seal.json"
            self.assertEqual(MODULE.main(["seal", "--session", str(base / "session"), "--out", str(out)]), 0)
            document = json.loads(out.read_text("utf-8"))
            self.assertEqual([item["path"] for item in document["files"]], ["chunks/region/field-pages.fpg"])
            empty = base / "empty"
            empty.mkdir()
            self.assertEqual(MODULE.main(["seal", "--session", str(empty), "--out", str(base / "e.json")]), 1)


if __name__ == "__main__":
    unittest.main()
