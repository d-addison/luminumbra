#!/usr/bin/env python3
"""Plan, partition and CLI tests for the native evidence batch."""

from __future__ import annotations

import copy
import hashlib
import io
import json
import random
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_batch  # noqa: E402
import native_plan as np_  # noqa: E402
from native_plan import Job, OutputSpec, Recipe  # noqa: E402

FAMILY = "grid"
CANDIDATE = "e" * 40


def make_jobs(lane: str) -> list[Job]:
    """A prerequisite chain, an inseparable group and independent jobs in one lane."""
    def job(name: str, depends=(), group="", seconds=60):
        return Job(id=f"{lane}/{FAMILY}/{name}", family=FAMILY, issues=(2227,), kind="native",
                   role="python", argv=("{executable}", "-c", "pass"),
                   outputs=(OutputSpec("result", "result.json"),), timeout_seconds=seconds,
                   timeout_source="test fixture", seed_note="not applicable",
                   depends=tuple(f"{lane}/{FAMILY}/{d}" for d in depends),
                   group=f"{lane}/{FAMILY}/{group}" if group else "")
    return [job("prep"), job("main", depends=["prep"], seconds=120), job("tail", depends=["main"]),
            job("pair-a", group="pair-a"), job("pair-b", group="pair-a"),
            job("solo-1", seconds=30), job("solo-2", seconds=45), job("solo-3", seconds=90)]


def install_grid(order=None) -> None:
    def recipes(inputs):
        jobs = make_jobs("host-linux") + make_jobs("host-windows")
        if order is not None:
            random.Random(order).shuffle(jobs)
        return [Recipe(id=FAMILY, family=FAMILY, issues=(2227,), jobs=tuple(jobs))]
    module = types.ModuleType("grid_family")
    module.FAMILY = FAMILY
    module.recipes = recipes
    module.observe = lambda job, files: {}
    module.reduce = lambda plan, observations: {"jobs": {}}
    module.dry_fixtures = dict
    np_.register_family(FAMILY, module)


def grid_inputs(lane_order=("host-linux", "host-windows")) -> dict:
    lanes = {name: {"platform": "linux" if "linux" in name else "windows",
                    "roles": {"python": {"requirement": "required"}}} for name in lane_order}
    return {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE, "lanes": lanes,
            "shards": {"host-linux": 3, "host-windows": 2}, "families": {FAMILY: {}}}


def build(order=None, lane_order=("host-linux", "host-windows")) -> np_.Plan:
    install_grid(order)
    return np_.build_plan(grid_inputs(lane_order), families=(FAMILY,), required_families=(FAMILY,))


class PartitionTests(unittest.TestCase):
    def tearDown(self):
        np_._FAMILY_CACHE.pop(FAMILY, None)

    def test_partition_is_exact_on_both_hosts(self):
        baseline = build()
        digest = baseline.digest
        document = json.loads(baseline.to_bytes())
        for lane in ("host-linux", "host-windows"):
            placed = [member for members in document["shards"][lane].values() for member in members]
            self.assertEqual(len(placed), len(set(placed)))
            self.assertEqual(len(placed), 8)
        self.assertGreater(len(document["shards"]["host-linux"]), 1)

        # Dropping a prerequisite breaks the plan: the dependent names a job nobody runs.
        dropped = copy.deepcopy(document)
        victim = "host-linux/grid/prep"
        dropped["jobs"] = [job for job in dropped["jobs"] if job["id"] != victim]
        dropped["order"] = [name for name in dropped["order"] if name != victim]
        for members in dropped["shards"]["host-linux"].values():
            if victim in members:
                members.remove(victim)
        dropped["groups"].pop(victim, None)
        with self.assertRaises(np_.PlanError) as missing:
            np_.Plan.from_document(dropped)
        self.assertEqual(missing.exception.reason, "dependency-missing")

        # Duplicating a shard places jobs twice.
        duplicated = copy.deepcopy(document)
        shards = duplicated["shards"]["host-windows"]
        first = sorted(shards)[0]
        shards["s99"] = list(shards[first])
        with self.assertRaises(np_.PlanError) as caught:
            np_.Plan.from_document(duplicated)
        self.assertEqual(caught.exception.reason, "partition-not-exact")

        # Moving a dependent away from its prerequisite is refused too.
        split = copy.deepcopy(document)
        where = {member: name for name, members in split["shards"]["host-linux"].items() for member in members}
        other = next(name for name in split["shards"]["host-linux"] if name != where["host-linux/grid/main"])
        split["shards"]["host-linux"][where["host-linux/grid/main"]].remove("host-linux/grid/main")
        split["shards"]["host-linux"][other].append("host-linux/grid/main")
        with self.assertRaises(np_.PlanError):
            np_.Plan.from_document(split)

        # Only a permutation of discovery order keeps the canonical digest.
        for seed in (1, 2, 3):
            self.assertEqual(build(order=seed).digest, digest)
        self.assertEqual(build(lane_order=("host-windows", "host-linux")).digest, digest)
        self.assertEqual(np_.Plan.load(baseline.to_bytes()).digest, digest)
        self.assertNotEqual(np_.canonical_digest(dropped), digest)
        self.assertNotEqual(np_.canonical_digest(duplicated), digest)

    def test_groups_and_dependencies_share_a_shard(self):
        document = json.loads(build().to_bytes())
        for lane in ("host-linux", "host-windows"):
            where = {m: n for n, members in document["shards"][lane].items() for m in members}
            self.assertEqual(where[f"{lane}/grid/prep"], where[f"{lane}/grid/main"])
            self.assertEqual(where[f"{lane}/grid/main"], where[f"{lane}/grid/tail"])
            self.assertEqual(where[f"{lane}/grid/pair-a"], where[f"{lane}/grid/pair-b"])

    def test_plan_is_reproducible_and_carries_no_host_data(self):
        first, second = build(), build()
        self.assertEqual(first.to_bytes(), second.to_bytes())
        text = first.to_bytes().decode("utf-8")
        for needle in (tempfile.gettempdir(), "\\\\", "C:"):
            self.assertNotIn(needle, text)
        self.assertIsNone(re.search(r'"/[a-z]+/', text))
        self.assertTrue(text.endswith("}\n"))

    def test_cycles_and_cross_lane_dependencies_are_refused(self):
        jobs = make_jobs("host-linux")
        loop = [j if j.id != "host-linux/grid/prep" else Job(**{**{f: getattr(j, f) for f in (
            "id", "family", "issues", "kind", "role", "argv", "outputs", "timeout_seconds",
            "timeout_source", "seed_note")}, "depends": ("host-linux/grid/tail",)}) for j in jobs]
        with self.assertRaises(np_.PlanError):
            np_.partition(loop)
        with self.assertRaises(np_.PlanError):
            Job(id="host-linux/grid/x", family=FAMILY, issues=(1,), kind="native", role="python",
                argv=("x",), outputs=(), timeout_seconds=1, timeout_source="t", seed_note="n",
                depends=("host-windows/grid/y",))


class StrictnessTests(unittest.TestCase):
    def test_strict_json(self):
        for bad in (b'{"a":1,"a":2}', b'{"a":NaN}', b'\xef\xbb\xbf{}', b'{"a":Infinity}', b"\xff"):
            with self.subTest(bad=bad), self.assertRaises(np_.NativeBatchError):
                np_.loads_strict(bad)
        self.assertEqual(np_.canonical_bytes({"b": [1, "é"], "a": 0}), '{"a":0,"b":[1,"é"]}\n'.encode("utf-8"))
        with self.assertRaises(np_.NativeBatchError):
            np_.expect_int(True, "flag")

    def test_logical_names_reject_platform_aliases(self):
        for bad in ("a\\b", "C:/x", "/abs", "../up", "a/./b", "a/b.", "con", "nul.txt", "PROGRA~1/x", ""):
            with self.subTest(bad=bad), self.assertRaises(np_.NativeBatchError):
                np_.logical_path(bad)
        self.assertEqual(np_.logical_path("images/before/x.ppm"), "images/before/x.ppm")

    def test_case_aliases_between_job_ids_are_refused(self):
        def jobs(inputs):
            return [Recipe(id="alias", family="alias", issues=(1,), jobs=tuple(
                Job(id=f"host-a/alias/{name}", family="alias", issues=(1,), kind="native", role="python",
                    argv=("x",), outputs=(), timeout_seconds=1, timeout_source="t", seed_note="n")
                for name in ("Item", "item")))]
        module = types.ModuleType("alias_family")
        module.FAMILY, module.recipes = "alias", jobs
        module.observe = module.reduce = module.dry_fixtures = lambda *a, **k: {}
        np_.register_family("alias", module)
        self.addCleanup(np_._FAMILY_CACHE.pop, "alias", None)
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
                  "lanes": {"host-a": {"platform": "any", "roles": {"python": {"requirement": "required"}}}},
                  "families": {"alias": {}}}
        with self.assertRaises(np_.PlanError) as caught:
            np_.build_plan(inputs, families=("alias",), required_families=("alias",))
        self.assertEqual(caught.exception.reason, "job-id-alias")

    def test_states_combine_with_hard_failure_first(self):
        self.assertEqual(np_.combine_states(["pass", "pending_review"]), "pending_review")
        self.assertEqual(np_.combine_states(["pending_review", "blocked"]), "blocked")
        self.assertEqual(np_.combine_states(["blocked", "fail", "pass"]), "fail")
        self.assertEqual(np_.combine_states([]), "blocked")

    def test_timeouts_are_never_raised(self):
        self.assertEqual(np_.resolve_timeout(900, 600), 600)
        self.assertEqual(np_.resolve_timeout(300, 600), 300)
        self.assertEqual(np_.resolve_timeout(300, None), 300)


class FileVerifyRecipeTests(unittest.TestCase):
    """The small real recipe: a file is hashed in process and compared with a pinned digest."""

    def test_positive_and_negative_fixtures(self):
        module = np_.load_family("file_verify")
        fixtures = module.dry_fixtures()
        inputs = dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        plan = np_.build_plan(inputs, mode="dry", families=("file_verify",), required_families=())
        (job,) = plan.jobs
        observed = np_.validate_observations(module.observe(job, fixtures["files"][job.id]), job.id)
        self.assertEqual(module.reduce(plan, {job.id: observed})["jobs"], {job.id: "pass"})
        expected = {"swapped-digest": "fail", "absent-result": "blocked"}
        for case in fixtures["broken"]:
            document = np_.validate_observations(module.observe(job, case["files"]), job.id)
            self.assertEqual(module.reduce(plan, {job.id: document})["jobs"][job.id], expected[case["name"]])

    def test_missing_evidence_is_never_zero(self):
        module = np_.load_family("file_verify")
        fixtures = module.dry_fixtures()
        inputs = dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA)
        plan = np_.build_plan(inputs, mode="dry", families=("file_verify",), required_families=())
        document = module.observe(plan.jobs[0], {})
        self.assertTrue(all(entry["status"] == "missing" and entry["value"] is None
                            for entry in document["observations"]))


class CampaignTests(unittest.TestCase):
    def native_inputs(self) -> dict:
        fixtures = np_.load_family("file_verify").dry_fixtures()
        return dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=CANDIDATE)

    def test_incomplete_native_campaign_is_refused_until_every_family_exists(self):
        with self.assertRaises(np_.IncompleteCampaign) as caught:
            np_.build_plan(self.native_inputs())
        self.assertEqual(caught.exception.reason, "incomplete-campaign")
        plan = np_.build_plan(self.native_inputs(), required_families=("file_verify",))
        self.assertEqual(plan.mode, "native")

    def test_only_is_refused_for_a_native_plan(self):
        with self.assertRaises(np_.PlanError):
            np_.build_plan(self.native_inputs(), required_families=("file_verify",), only="dry-linux")

    def test_placeholder_candidate_is_refused_natively(self):
        inputs = dict(self.native_inputs(), candidate=np_.ZERO_SHA)
        with self.assertRaises(np_.PlanError):
            np_.build_plan(inputs, required_families=("file_verify",))


class CliTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="native cli "))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def invoke(self, *argv: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = native_batch.main(list(argv))
        return code, out.getvalue(), err.getvalue()

    def test_dry_run_reaches_no_process_api_and_cannot_pass_natively(self):
        saved = subprocess.Popen

        def refuse(*args, **kwargs):
            raise AssertionError("a process API was reached")
        subprocess.Popen = refuse
        try:
            code, out, _ = self.invoke("plan", "--dry-run", "--platform", "all", "--out", str(self.tmp / "dry"))
        finally:
            subprocess.Popen = saved
        self.assertEqual(code, 0, out)
        readiness = json.loads((self.tmp / "dry" / "readiness.json").read_text("utf-8"))
        self.assertFalse(readiness["native_pass_possible"])
        self.assertTrue(readiness["families"]["file_verify"]["ok"])
        self.assertEqual(np_.Plan.load((self.tmp / "dry" / "plan.json").read_bytes()).mode, "dry")
        again = self.invoke("plan", "--dry-run", "--out", str(self.tmp / "dry"))
        self.assertEqual(again[0], 1)
        self.assertIn("stale-output", again[2])

    def test_dry_plan_is_byte_identical_and_works_isolated(self):
        runs = []
        for name in ("one", "two"):
            done = subprocess.run([sys.executable, "-B", "-I", str(HERE / "native_batch.py"), "plan",
                                   "--dry-run", "--platform", "all", "--out", str(self.tmp / name)],
                                  capture_output=True, text=True, check=False, timeout=300)
            self.assertEqual(done.returncode, 0, done.stderr)
            runs.append((self.tmp / name / "plan.json").read_bytes())
        self.assertEqual(runs[0], runs[1])

    def test_native_plan_incomplete_exits_3_with_reason(self):
        inputs = self.tmp / "inputs.json"
        fixtures = np_.load_family("file_verify").dry_fixtures()
        inputs.write_bytes(np_.canonical_bytes(dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA,
                                                    candidate=CANDIDATE)))
        code, _, err = self.invoke("plan", "--inputs", str(inputs), "--out", str(self.tmp / "native"))
        self.assertEqual(code, 3)
        self.assertEqual(json.loads(err)["error"], "incomplete-campaign")
        self.assertFalse((self.tmp / "native" / "plan.json").exists())

    def test_usage_errors(self):
        self.assertEqual(self.invoke("plan", "--out", str(self.tmp / "x"))[0], 2)
        self.assertEqual(self.invoke("nonsense")[0], 2)
        self.assertEqual(self.invoke("plan", "--dry-run", "--inputs", "i", "--out", str(self.tmp / "y"))[0], 2)

    def test_plan_run_collect_round_trip_with_the_real_recipe(self):
        sample = self.tmp / "sample.bin"
        sample.write_bytes(b"native evidence fixture\n")
        fixtures = np_.load_family("file_verify").dry_fixtures()
        inputs = self.tmp / "inputs.json"
        inputs.write_bytes(np_.canonical_bytes(dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA,
                                                    candidate=CANDIDATE, reviewers={"owner-1": "owner"})))
        # The built-in recipe is the only family here, so name it as the campaign for this check.
        plan = np_.build_plan(json.loads(inputs.read_text("utf-8")), required_families=("file_verify",))
        (self.tmp / "plan").mkdir()
        (self.tmp / "plan" / "plan.json").write_bytes(plan.to_bytes())
        bindings = self.tmp / "bindings.json"
        bindings.write_bytes(np_.canonical_bytes({
            "schema": "luminumbra.native_bindings.v1", "files": {"fixtures/sample.bin": str(sample)}}))
        code, out, _ = self.invoke("run", "--plan", str(self.tmp / "plan"), "--lane", "dry-linux",
                                   "--bindings", str(bindings), "--out", str(self.tmp / "run"))
        self.assertEqual(code, 0, out)
        roots = self.tmp / "roots.json"
        roots.write_bytes(np_.canonical_bytes({"dry-linux": str(self.tmp / "run")}))
        code, out, _ = self.invoke("collect", "--plan", str(self.tmp / "plan"), "--roots", str(roots),
                                   "--out", str(self.tmp / "review"))
        self.assertEqual(code, 0, out)
        self.assertEqual(json.loads(out)["issues"], {"2227": "pass"})
        # A rerun of the same shard never starts a second attempt.
        code, _, _ = self.invoke("run", "--plan", str(self.tmp / "plan"), "--lane", "dry-linux",
                                 "--bindings", str(bindings), "--out", str(self.tmp / "run"))
        self.assertEqual(code, 0)
        self.assertEqual(hashlib.sha256((self.tmp / "plan" / "plan.json").read_bytes()).hexdigest(), plan.digest)


if __name__ == "__main__":
    unittest.main()
