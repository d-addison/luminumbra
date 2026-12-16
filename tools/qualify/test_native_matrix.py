#!/usr/bin/env python3
"""Tests for the canonical matrix family: shard, seal, reassemble, never publish."""

from __future__ import annotations

import collections
import copy
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_batch  # noqa: E402
import native_matrix as nm  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402

LANE = "dry-win"
CANDIDATE = "1" * 40
EDITED = "edited.quality.3840x1600.traversal"
SETTLED = "forest-settled.quality.3840x1600"
SCRIPTED = "default.quality.3840x1600.settled"
POSIX = nm.Roots(*nm.SYNTHETIC_ROOTS)
WINDOWS = nm.Roots("C:\\lane\\matrix", "C:\\lane\\runtime", "C:\\lane\\bin\\luminumbra_client_app.exe")


def dry_plan(lane: str = LANE) -> np_.Plan:
    inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": np_.ZERO_SHA,
              "lanes": {lane: {"platform": "windows", "roles": {"client": {"requirement": "required"}}}},
              "families": {nm.FAMILY: {"lane": lane, "synthetic": True}}}
    return np_.build_plan(inputs, mode="dry", families=(nm.FAMILY,), required_families=())


def jid(cell: str, lane: str = LANE) -> str:
    return nm.job_id(lane, cell)


def reseal(job: np_.Job, files: dict) -> dict:
    """Recompute the seal file digests the way a careless producer would after a change."""
    seal = np_.loads_strict(files["seal.json"])
    for role, sealed in seal["files"].items():
        data = files[nm.EVIDENCE[role]]
        sealed["sha256"] = hashlib.sha256(data).hexdigest()
        sealed["bytes"] = len(data)
    return dict(files, **{"seal.json": np_.canonical_bytes(seal)})


class Fixture(unittest.TestCase):
    roots = POSIX

    @classmethod
    def setUpClass(cls) -> None:
        cls.plan = dry_plan()
        cls.jobs = {job.id: job for job in cls.plan.jobs}
        cls.files = {job.id: nm.synthetic_files(job, cls.roots) for job in cls.plan.jobs}

    def observed(self, files=None) -> dict:
        files = files or self.files
        return {job.id: nm.observe(job, files[job.id]) for job in self.plan.jobs if job.id in files}

    def inspect(self, cell: str, files: dict):
        return nm.inspect(self.jobs[jid(cell)], files)


class PlanTests(Fixture):
    def test_every_canonical_cell_is_one_client_job(self):
        names = sorted(job.attributes["cell"] for job in self.plan.jobs)
        self.assertEqual(len(names), 68)
        self.assertEqual(sum(job.attributes["kind"] != "far" for job in self.plan.jobs), 36)
        self.assertEqual(sum(job.attributes["kind"] == "far" for job in self.plan.jobs), 32)
        self.assertEqual(sum(bool(job.attributes["checkpoint"]) for job in self.plan.jobs), 20)
        self.assertEqual(sum(job.attributes["kind"] == "fixed_view" for job in self.plan.jobs), 24)
        for job in self.plan.jobs:
            self.assertEqual(job.id, f"{LANE}/matrix/{job.attributes['cell']}")
            self.assertEqual((job.role, job.kind, job.issues, job.seed), ("client", "native", (2227,), 424242))
            self.assertEqual(job.timeout_source, nm.TIMEOUT_SOURCE)
            self.assertEqual(job.depends, ())
            self.assertEqual(job.group, "")
            options = proc.check_client_argv(job.argv, "client")
            for flag in ("--hidden-window", "--no-audio", "--render-benchmark", "--save-root",
                         "--runtime-root", "--declare-render-overrides"):
                self.assertIn(flag, options)
            self.assertNotIn("--window-mode", options)
            self.assertNotIn("--enable-audio", options)

    def test_each_cell_has_an_exclusive_subtree(self):
        for job in self.plan.jobs:
            cell = job.attributes["cell"]
            mine = [token for token in job.argv if cell in token]
            self.assertTrue(all(token.startswith(("{dir_matrix_root}/cells/", "{dir_matrix_root}/work/"))
                                for token in mine), job.id)
            others = [name for name in (j.attributes["cell"] for j in self.plan.jobs)
                      if name != cell and any(name + "/" in t or t.endswith("/" + name + ".json")
                                              for t in job.argv)]
            self.assertEqual(others, [], job.id)
            self.assertIn(f"{{dir_matrix_root}}/work/{cell}", job.attributes["fresh_paths"])

    def test_plan_names_no_private_path_and_is_host_independent(self):
        text = self.plan.to_bytes().decode("utf-8")
        for marker in (str(np_.ROOT), "/home/", "/lum/", "C:\\", "\\\\"):
            self.assertNotIn(marker, text)
        self.assertEqual(dry_plan().digest, self.plan.digest)
        nm.reset_cache()
        with mock.patch.object(nm, "template_token", wraps=nm.template_token):
            self.assertEqual(dry_plan().digest, self.plan.digest)

    def test_timeout_is_never_raised_over_the_producer_or_the_budget(self):
        inputs = {"candidate": CANDIDATE, "families": {nm.FAMILY: {"lane": "win-ref"}}, "budgets": {}}
        limit = nm.perf().runner.DEFAULT_TIMEOUT_SECONDS
        for budget, expected in ((None, limit), (limit * 5, limit), (limit // 2, limit // 2)):
            if budget is not None:
                inputs["budgets"] = {nm.FAMILY: budget}
            timeouts = {job.timeout_seconds for recipe in nm.recipes(inputs) for job in recipe.jobs}
            self.assertEqual(timeouts, {expected})

    def test_synthetic_is_refused_in_a_native_plan(self):
        inputs = {"candidate": CANDIDATE, "families": {nm.FAMILY: {"lane": "win-ref", "synthetic": True}}}
        with self.assertRaises(np_.PlanError) as caught:
            nm.recipes(inputs)
        self.assertEqual(caught.exception.reason, "synthetic-matrix-in-native-plan")

    def test_dry_contract_and_no_process_creation(self):
        inputs, fixtures = native_batch.merged_dry_inputs([nm.FAMILY])
        with np_.no_processes():
            plan = np_.build_plan(inputs, mode="dry", families=(nm.FAMILY,), required_families=())
            report = native_batch.check_dry_contracts(plan, fixtures)
        self.assertTrue(report[nm.FAMILY]["ok"], report)
        self.assertEqual(report[nm.FAMILY]["broken"],
                         {"changed-evidence-byte": "fail", "absent-seal": "blocked"})


class ReconciliationTests(Fixture):
    """test_matrix_reconciliation_is_exact: each defect fails on its own, the green set joins."""

    def green(self) -> dict:
        return nm.reassemble(self.plan, self.files)

    def tweaked(self, cell: str, tweak) -> dict:
        job = self.jobs[jid(cell)]
        return nm.synthetic_files(job, self.roots, tweak=tweak)

    def refusals(self, cell: str, files: dict) -> dict:
        return self.inspect(cell, files).refusals

    def test_green_set_has_the_full_canonical_shape(self):
        result = self.green()
        self.assertEqual(result["report"]["summary"], {
            "cells": 68, "checkpoints": 20, "far": 32, "frames": 24, "pending": [],
            "poses": 6, "rendering": 36, "worlds": 4})
        self.assertEqual(sorted(result["native"]["poses"]), sorted(nm.perf().vq.VIEWS))
        self.assertEqual(len(result["native"]["worlds"]), 4)
        self.assertEqual(len(result["native"]["run"]["cells"]), 68)
        reduced = nm.reduce(self.plan, self.observed())
        self.assertEqual(collections.Counter(reduced["jobs"].values()),
                         {"pass": 44, "pending_review": 24})
        self.assertTrue(reduced["joins"]["ok"])
        pending = [identity for identity, state in reduced["jobs"].items() if state == "pending_review"]
        self.assertTrue(all(self.jobs[identity].attributes["kind"] == "fixed_view" for identity in pending))

    def test_matrix_reconciliation_is_exact(self):
        seen = {}
        # 1. one traversal byte changed in the sealed script
        files = dict(self.files[jid(EDITED)])
        files[nm.EVIDENCE["script"]] += b" "
        self.assertIn("seal_bound", self.refusals(EDITED, files))
        resealed = reseal(self.jobs[jid(EDITED)], files)
        seen["traversal-byte"] = self.refusals(EDITED, resealed)
        self.assertEqual(sorted(seen["traversal-byte"]), ["script_pinned"])
        # 2. another preset's content in the isolated settings
        files = dict(self.files[jid(SETTLED)])
        other = {"quality": "performance"}.get(self.jobs[jid(SETTLED)].attributes["graphics_preset"], "quality")
        files[nm.EVIDENCE["settings"]] = nm.expected_settings(other)
        self.assertIn("seal_bound", self.refusals(SETTLED, files))
        seen["preset-content"] = self.refusals(SETTLED, reseal(self.jobs[jid(SETTLED)], files))
        self.assertEqual(sorted(seen["preset-content"]), ["settings_exact"])
        # 3. a baked tier removed from the checkpoint
        files = self.tweaked(EDITED, lambda data: data["workload"]["checkpoint"]["tiers"].pop())
        seen["baked-tier"] = self.refusals(EDITED, files)
        self.assertEqual(sorted(seen["baked-tier"]), ["capture_contract"])
        self.assertIn("V1 through V5", seen["baked-tier"]["capture_contract"])
        # 4. a checkpoint moved beyond the sampled frame
        files = self.tweaked(EDITED, lambda data: data["workload"]["checkpoint"].update(frame=2200))
        seen["checkpoint-frame"] = self.refusals(EDITED, files)
        self.assertEqual(sorted(seen["checkpoint-frame"]), ["capture_contract"])
        self.assertIn("checkpoint frame", seen["checkpoint-frame"]["capture_contract"])
        # 5. an unrelated valid image substituted for a bound frame
        files = dict(self.files[jid(SETTLED)])
        original = files[nm.EVIDENCE["screenshot"]]
        files[nm.EVIDENCE["screenshot"]] = original[:-1] + bytes([(original[-1] + 1) % 256])
        self.assertIn("seal_bound", self.refusals(SETTLED, files))
        seen["unrelated-image"] = self.refusals(SETTLED, reseal(self.jobs[jid(SETTLED)], files))
        self.assertEqual(sorted(seen["unrelated-image"]), ["row_reproduced"])
        # 6. a dropped cell
        files = {key: value for key, value in self.files.items() if key != jid(EDITED)}
        with self.assertRaises(nm.JoinRefusal) as caught:
            nm.reassemble(self.plan, files)
        self.assertEqual((caught.exception.reason, caught.exception.cells), ("cells-incomplete", [EDITED]))
        # The six defects are distinguishable, and the green set above is untouched by them.
        flags = {name: tuple(sorted(value)) for name, value in seen.items()}
        reasons = {name: next(iter(value.values())) for name, value in seen.items()}
        self.assertEqual(len(set(reasons.values())), 5, reasons)
        self.assertEqual(len(set(flags.values())), 4, flags)
        self.green()

    def test_each_defect_also_fails_reassembly_and_the_per_job_verdict(self):
        job = self.jobs[jid(EDITED)]
        bad = self.tweaked(EDITED, lambda data: data["workload"]["checkpoint"]["tiers"].pop())
        files = dict(self.files, **{job.id: bad})
        with self.assertRaises(nm.MatrixRefusal) as caught:
            nm.reassemble(self.plan, files)
        self.assertEqual(sorted(caught.exception.failures), [EDITED])
        reduced = nm.reduce(self.plan, self.observed(files))
        self.assertEqual(reduced["jobs"][job.id], "fail")
        self.assertFalse(reduced["joins"].get("ok", False))

    def test_every_cell_catches_a_single_changed_byte(self):
        for job in self.plan.jobs:
            files = dict(self.files[job.id])
            files[nm.EVIDENCE["capture"]] += b" "
            self.assertIn("seal_bound", nm.inspect(job, files).refusals, job.id)

    def test_cameras_that_disagree_fail_only_that_view(self):
        def nudge(data):
            data["camera"]["yaw"] += 1.0
        name = "forest-settled.performance.3840x1600"
        files = dict(self.files, **{jid(name): self.tweaked(name, nudge)})
        reduced = nm.reduce(self.plan, self.observed(files))
        self.assertEqual(reduced["jobs"][jid(name)], "fail")
        self.assertEqual(reduced["jobs"][jid(SETTLED)], "pending_review")
        self.assertEqual(reduced["jobs"][jid("ground-settled.quality.3840x1600")], "pending_review")

    def test_a_world_that_disagrees_across_cells_fails_the_join(self):
        derived = {}
        for job in self.plan.jobs:
            inspection = nm.inspect(job, self.files[job.id])
            derived[job.attributes["cell"]] = (inspection.derived["row"], inspection.derived["pose"],
                                               inspection.derived["world"])
        row, pose, world = derived["edited.quality.3840x1600.traversal"]
        derived["edited.quality.3840x1600.traversal"] = (row, pose, dict(world, content_identity="0" * 16))
        with self.assertRaises(nm.JoinRefusal) as caught:
            nm.assemble(derived, nm.SYNTHETIC_BUILD)
        self.assertEqual(caught.exception.reason, "worlds-disagree")
        self.assertTrue(all(cell.startswith("edited.") for cell in caught.exception.cells))

    def test_cells_from_two_builds_never_join(self):
        job = self.jobs[jid(EDITED)]
        other = dict(nm.SYNTHETIC_BUILD, revision="2" * 40)
        files = dict(self.files, **{job.id: nm.synthetic_files(job, self.roots, other)})
        with self.assertRaises(nm.JoinRefusal) as caught:
            nm.reassemble(self.plan, files)
        self.assertEqual(caught.exception.reason, "builds-disagree")
        reduced = nm.reduce(self.plan, self.observed(files))
        self.assertFalse(reduced["joins"]["ok"])
        self.assertEqual(reduced["joins"]["reason"], "builds-disagree")

    def test_missing_evidence_stays_missing(self):
        job = self.jobs[jid(EDITED)]
        document = nm.observe(job, {})
        self.assertTrue(all(entry["status"] == "missing" for entry in document["observations"]))
        self.assertTrue(all(entry["value"] is None for entry in document["observations"]))
        reduced = nm.reduce(self.plan, {job.id: document})
        self.assertEqual(reduced["jobs"][job.id], "blocked")
        self.assertFalse(reduced["joins"]["complete"])

    def test_a_native_job_must_come_from_the_candidate_build(self):
        inputs = {"candidate": "9" * 40, "families": {nm.FAMILY: {"lane": "win-ref"}}}
        jobs = [job for recipe in nm.recipes(inputs) for job in recipe.jobs]
        job = next(job for job in jobs if job.attributes["cell"] == EDITED)
        files = nm.synthetic_files(job, self.roots)
        self.assertEqual(files["seal.json"][:1], b"{")
        refusals = nm.inspect(job, files).refusals
        self.assertIn("custody_exact", refusals)
        self.assertIn("build-is-not-the-candidate", refusals["custody_exact"])


class WindowsSyntaxTests(Fixture):
    roots = WINDOWS

    def test_original_lane_syntax_is_kept_and_compared_raw(self):
        job = self.jobs[jid(EDITED)]
        seal = np_.loads_strict(self.files[job.id]["seal.json"])
        self.assertEqual(seal["roots"]["syntax"], "windows")
        self.assertTrue(all("\\" in token for token in seal["request"] if token.startswith("C:")))
        self.assertIn("C:\\lane\\matrix\\cells\\" + EDITED + ".json", seal["request"])
        self.assertEqual(nm.reassemble(self.plan, self.files)["report"]["summary"]["cells"], 68)
        receipt = np_.loads_strict(self.files[job.id][nm.EVIDENCE["receipt"]])
        self.assertEqual(receipt["command"], seal["request"])

    def test_a_portable_looking_receipt_is_refused_not_rewritten(self):
        job = self.jobs[jid(EDITED)]
        files = dict(self.files[job.id])
        receipt = np_.loads_strict(files[nm.EVIDENCE["receipt"]])
        receipt["command"] = [token.replace("\\", "/") for token in receipt["command"]]
        files[nm.EVIDENCE["receipt"]] = np_.canonical_bytes(receipt)
        files = reseal(job, files)
        refusals = nm.inspect(job, files).refusals
        self.assertIn("custody_exact", refusals)
        self.assertIn("receipt-command-differs", refusals["custody_exact"])

    def test_a_seal_that_changes_the_request_syntax_is_refused(self):
        job = self.jobs[jid(EDITED)]
        files = dict(self.files[job.id])
        seal = np_.loads_strict(files["seal.json"])
        seal["request"] = [token.replace("\\", "/") for token in seal["request"]]
        files["seal.json"] = np_.canonical_bytes(seal)
        refusals = nm.inspect(job, files).refusals
        self.assertIn("request_exact", refusals)
        self.assertIn("request-differs-from-template", refusals["request_exact"])


class ImageTests(unittest.TestCase):
    def test_p6_frame_must_be_exact(self):
        good = b"P6\n4 2\n255\n" + bytes(24)
        self.assertEqual(nm.check_ppm(good, 4, 2), hashlib.sha256(good).hexdigest())
        for bad in (good[:-1], good + b"\x00", b"P5\n4 2\n255\n" + bytes(24), b"P6\n2 4\n255\n" + bytes(24)):
            with self.assertRaises(nm.MatrixRefusal):
                nm.check_ppm(bad, 4, 2)


class LaneTests(unittest.TestCase):
    """The executor, the lane `ingest` and the offline reassembly agree byte for byte."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="native matrix ")
        self.addCleanup(self.tmp.cleanup)
        base = Path(self.tmp.name).resolve()
        self.matrix_root, self.runtime = base / "lane root", base / "runtime"
        self.evidence = base / "evidence"
        self.client = base / "bin" / "luminumbra_client_app"
        self.client.parent.mkdir(parents=True)
        self.client.write_bytes(b"synthetic client\n")
        self.runtime.mkdir()
        self.roots = nm.Roots(str(self.matrix_root), str(self.runtime), str(self.client))
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
                  "lanes": {"win-ref": {"platform": "windows", "roles": {"client": {"requirement": "required"}}}},
                  "families": {nm.FAMILY: {"lane": "win-ref"}}}
        self.plan = np_.build_plan(inputs, mode="native", families=(nm.FAMILY,), required_families=(nm.FAMILY,))
        self.jobs = {job.id: job for job in self.plan.jobs}
        self.patches = [
            mock.patch.object(nm.perf().vq.capture, "validate"),
            mock.patch.object(nm.perf().far, "validate_capture"),
            mock.patch.object(nm.perf().vq, "screenshot_digest",
                              side_effect=lambda root, cell: nm.digest(
                                  (Path(root) / "cells" / (cell["id"] + ".ppm")).read_bytes())),
        ]
        for patch in self.patches:
            patch.start()
            self.addCleanup(patch.stop)

    def synthetic_for(self, job):
        """Synthetic bytes for real roots; fixed views shrink to a tiny frame."""
        shrunk = copy.deepcopy(job.attributes)
        if job.attributes["kind"] == "fixed_view":
            shrunk["image"] = {"height": 2, "width": 4}
        return nm.synthetic_cell(dataclass_replace(job, shrunk), self.roots)

    def write_lane(self, job, evidence):
        producer = nm.real_jobs(self.matrix_root, self.runtime, self.client)[job.attributes["cell"]]
        for role, path in nm.disk_layout(producer, self.matrix_root).items():
            if role in evidence:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(evidence[role])
        (self.matrix_root / "work" / job.attributes["cell"] / "storage").mkdir(parents=True, exist_ok=True)

    def test_executor_seals_one_cell_through_the_process_contract(self):
        job = self.jobs[jid(EDITED, "win-ref")]
        calls = []

        def launch(root, cell, request, source, **kwargs):
            calls.append((cell["id"], kwargs["timeout"], kwargs["preset"]))
            self.write_lane(job, self.synthetic_for(job))
            return []

        build = dict(nm.SYNTHETIC_BUILD)
        executor = nm.MatrixExecutor(self.plan.jobs, self.matrix_root, self.runtime,
                                     build_manifest="manifest", expected_revision=CANDIDATE,
                                     launch=launch, native_build=lambda *args: ({"manifest": 1}, build))
        bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA, "lock_wait_seconds": 1,
            "executables": {"win-ref/client": str(self.client)},
            "directories": {"matrix_root": str(self.matrix_root), "runtime_root": str(self.runtime)}})
        root = Path(self.tmp.name) / "batch"
        receipt = proc.run_job(self.plan, job, root, "s01", bindings, executor)
        self.assertEqual((receipt["status"], receipt["reason"]), ("completed", ""))
        self.assertEqual(calls, [(EDITED, 900, None)])
        directory = proc.job_dir(root, job.id)
        paths = {artifact["path"] for artifact in receipt["artifacts"]}
        self.assertLessEqual({"seal.json", nm.EVIDENCE["capture"], nm.EVIDENCE["receipt"],
                              nm.EVIDENCE["declaration"], nm.EVIDENCE["script"]}, paths)
        files = {output.path: (directory / output.path).read_bytes()
                 for output in job.outputs if (directory / output.path).is_file()}
        document = nm.observe(job, files)
        self.assertTrue(all(entry["value"] == 1 for entry in document["observations"]),
                        document["evidence"]["refusals"])
        seal = np_.loads_strict(files["seal.json"])
        self.assertEqual(seal["request"][0], str(self.client))
        self.assertEqual(seal["roots"]["matrix"], str(self.matrix_root))
        # A second attempt and stale outputs are refused before anything is launched.
        again = proc.run_job(self.plan, job, Path(self.tmp.name) / "batch2", "s01", bindings, executor)
        self.assertEqual((again["status"], again["reason"]), ("blocked", "stale-output"))
        self.assertEqual(len(calls), 1)

    def test_executor_refuses_a_request_that_differs_from_the_producer(self):
        job = self.jobs[jid(EDITED, "win-ref")]
        executor = nm.MatrixExecutor(self.plan.jobs, self.matrix_root, self.runtime,
                                     build_manifest="manifest", expected_revision=CANDIDATE,
                                     launch=mock.Mock(), native_build=mock.Mock())
        request = proc.ExecRequest(
            argv=(str(self.client), "--hidden-window", "--no-audio"), cwd=self.tmp.name, environment={},
            timeout_seconds=60, job_dir=Path(self.tmp.name) / np_.job_directory_name(job.id),
            stdout_path=Path(self.tmp.name) / "o", stderr_path=Path(self.tmp.name) / "e", role="client")
        with self.assertRaises(nm.MatrixRefusal) as caught:
            executor(request)
        self.assertEqual(caught.exception.reason, "request-differs-from-producer")

    def test_lane_ingest_and_offline_reassembly_propose_identical_bytes(self):
        dry = dry_plan()
        files = {}
        for job in dry.jobs:
            self.write_lane(job, nm.synthetic_cell(job, self.roots))
            files[job.id] = nm.synthetic_files(job, self.roots)
        before = {path.name: path.read_bytes() for path in nm.perf().vq.DIRECTORY.glob("*.json")}
        offline = nm.reassemble(dry, files, self.evidence / "offline")
        lane = nm.reconcile(self.matrix_root, self.runtime, self.client, nm.SYNTHETIC_BUILD,
                            self.evidence / "lane")
        for name in ("matrix.json", "native-identities.json"):
            self.assertEqual((self.evidence / "offline" / name).read_bytes(),
                             (self.evidence / "lane" / name).read_bytes(), name)
        self.assertEqual(lane["pending"], [])
        self.assertEqual(offline["report"]["summary"]["cells"], 68)
        after = {path.name: path.read_bytes() for path in nm.perf().vq.DIRECTORY.glob("*.json")}
        self.assertEqual(before, after, "the checked in qualification data must never change")

    def shrunk(self, job):
        attributes = copy.deepcopy(job.attributes)
        if attributes["kind"] == "fixed_view":
            attributes["image"] = {"height": 2, "width": 4}
        return attributes

    def test_proposals_are_refused_inside_the_checkout(self):
        target = np_.ROOT / "tools" / "perf" / "qualification"
        before = {path.name: path.read_bytes() for path in target.iterdir()}
        for inside in (target, np_.ROOT / "build-proposals"):
            with self.assertRaises(ValueError):
                nm.export_proposals(inside, {}, {}, {})
        self.assertFalse((np_.ROOT / "build-proposals").exists())
        self.assertEqual(before, {path.name: path.read_bytes() for path in target.iterdir()})


def dataclass_replace(job: np_.Job, attributes: dict) -> np_.Job:
    import dataclasses
    return dataclasses.replace(job, attributes=attributes)


if __name__ == "__main__":
    unittest.main()
