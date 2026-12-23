#!/usr/bin/env python3
"""Tests for the `server` family: historical import, candidate smoke, strict CI and promotion."""

from __future__ import annotations

import hashlib
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
import native_server as ns  # noqa: E402
import repeat_qualification as rq  # noqa: E402

LANE = "msvc-lane"
CANDIDATE = "c" * 40
FAKE_SERVER = b"fake candidate server binary\n"
SERVER_SHA = hashlib.sha256(FAKE_SERVER).hexdigest()
SMOKE_NAME = "server_smoke_registered_name"
BASE = f"{LANE}/server"
HISTORY_TEXT = ns.FIXTURE_HISTORY_TEXT
BINARIES = ns.FIXTURE_BINARIES


def live():
    """The module instance that owns the registered handlers.

    `native_plan.load_family` loads the adapter again under the same name, and that
    instance re-registers the in-process handlers. Patches must hit that instance.
    """
    return sys.modules[np_.INPROC_HANDLERS["server_ci_receipt"].__module__]


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def plan_inputs(*, chain=None, pinned=SERVER_SHA, executable=SERVER_SHA) -> dict:
    def gate(key: str) -> dict:
        entry = {name: f"ci/{key}-{name}" for name in ("receipt", "artifact", "junit")}
        entry["executable_sha256"] = executable
        if chain:
            entry["chain"] = list(chain)
        return entry

    return {
        "schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
        "lanes": {LANE: {"platform": "windows",
                         "roles": {"server": {"requirement": "required", "sha256": pinned}}}},
        "families": {"server": {
            "lane": LANE,
            "history": {"files": {role: f"history/{role}" for role in ns.HISTORY_ROLES},
                        "digests": {role: sha(data) for role, data in HISTORY_TEXT.items()},
                        "binaries": {role: f"history/bin-{role}" for role in ns.HISTORY_BINARIES},
                        "binary_digests": {role: sha(data) for role, data in BINARIES.items()}},
            "ci": {"smoke_name": SMOKE_NAME, "strict": gate("strict"), "promotion": gate("promotion")}}}}


def build(**kwargs):
    return np_.build_plan(plan_inputs(**kwargs), mode="native", families=("server",),
                          required_families=("server",))


def job_of(plan, name: str) -> np_.Job:
    return plan.job(f"{BASE}/{name}")


def good_files() -> dict[str, dict[str, bytes]]:
    ci = {gate: ns.synthetic_ci(gate, candidate=CANDIDATE, name=SMOKE_NAME, executable=SERVER_SHA)
          for gate in ns.GATES}
    return {
        "history-import": ns.synthetic_history(),
        "smoke-424242": {ns.ARTIFACT_NAME: ns.synthetic_artifact(424242)},
        "smoke-1337": {ns.ARTIFACT_NAME: ns.synthetic_artifact(1337)},
        "ci-strict": ci["strict-ci"], "ci-promotion": ci["main-promotion"]}


def observe_all(plan, files: dict[str, dict[str, bytes]]) -> dict[str, dict]:
    return {job_of(plan, name).id: np_.validate_observations(ns.observe(job_of(plan, name), data),
                                                              job_of(plan, name).id)
            for name, data in files.items()}


def clean_campaign(**changes) -> dict:
    campaign = {"clean": True, "mode": "native", "planned": 2000, "passed": 2000, "failed": 0,
                "unstarted": 0, "first_fault": None}
    campaign.update(changes)
    return {"campaigns": {LANE: campaign}}


class ArgvAndArtifactTests(unittest.TestCase):
    def test_registered_command_is_exact_and_has_90_ticks(self):
        self.assertEqual(ns.smoke_argv(424242), (
            "{executable}", "--smoke", "--seed", "424242", "--preset", "default", "--radius", "4",
            "--collision-radius", "2", "--ticks", "90", "--autosave-ticks", "30",
            "--artifact", "{job_dir}/server-smoke.json"))
        self.assertEqual(ns.GUARD_SECONDS, int(rq.DEFAULT_TIMEOUT_SECONDS))

    def test_recorded_argv_must_match_the_registered_command(self):
        good = ["C:\\ci\\luminumbra_server_app.exe", *ns.smoke_tail(424242), "out.json"]
        self.assertIsNone(ns.argv_problem(good, 424242))
        cases = {
            "argv-arguments-differ": [good[0], *[("89" if item == "90" else item) for item in good[1:]]],
            "argv-executable-name": ["C:\\ci\\other_app.exe", *good[1:]],
            "argv-length": [*good, "--extra"],
        }
        for reason, argv in cases.items():
            self.assertEqual(ns.argv_problem(argv, 424242), reason, argv)
        self.assertEqual(ns.argv_problem(good, 1337), "argv-arguments-differ")
        self.assertEqual(ns.argv_problem("not a list", 424242), "argv-not-a-string-list")

    def test_artifact_checks(self):
        self.assertEqual(ns.artifact_problems(ns.synthetic_artifact(424242), 424242), [])
        cases = {
            "89-ticks": ns.synthetic_artifact(424242, ticks=89),
            "one-run": ns.synthetic_artifact(424242, one_run=True),
            "wrong-seed": ns.synthetic_artifact(1337),
            "sub-hash-drift": ns.synthetic_artifact(424242, sub_hash_drift=True),
            "not-json": b"{",
            "not-an-object": b"[]",
        }
        for name, raw in cases.items():
            self.assertTrue(ns.artifact_problems(raw, 424242), name)
        self.assertEqual(ns.artifact_problems(None, 424242), ["artifact-absent"])
        drift = ns.artifact_problems(cases["sub-hash-drift"], 424242)
        self.assertIn("sub-hash-differs:terrain", drift)
        self.assertIn("sub-hashes-not-matching", drift)

        document = np_.loads_strict(ns.synthetic_artifact(424242))
        for section in ("sub_hashes", "sub_hashes_replay"):
            document[section].update(regions="r", creatures="", items="", pages="p", plants="")
        for run in document["runs"]:
            run["sub_hashes"] = dict(document["sub_hashes"])
        self.assertEqual(ns.artifact_problems(np_.canonical_bytes(document), 424242), [])
        for key in ("regions", "creatures", "items", "pages", "plants"):
            for section in (document["sub_hashes_replay"], document["runs"][0]["sub_hashes"]):
                old = section.pop(key)
                with self.subTest(missing=key):
                    self.assertIn("sub-hash-differs:" + key,
                                  ns.artifact_problems(np_.canonical_bytes(document), 424242))
                section[key] = old + "changed"
                with self.subTest(changed=key):
                    self.assertIn("sub-hash-differs:" + key,
                                  ns.artifact_problems(np_.canonical_bytes(document), 424242))
                section[key] = old

    def test_the_render_only_mesh_hash_is_not_required_to_match(self):
        # The artifact writer states the mesh hash is non-deterministic; only sim hashes gate.
        raw = ns.synthetic_artifact(424242)
        document = np_.loads_strict(raw)
        self.assertNotEqual(document["sub_hashes"]["mesh"], document["sub_hashes_replay"]["mesh"])
        self.assertEqual(ns.artifact_problems(raw, 424242), [])

    def test_neutral_subsystems_must_be_explicit_and_match_both_runs(self):
        document = np_.loads_strict(ns.synthetic_artifact(424242))
        for run, key in zip(document["runs"], ("sub_hashes", "sub_hashes_replay")):
            document[key].update(aether_state="", scents="")
            run["sub_hashes"].update(aether_state="", scents="")
        self.assertEqual(ns.artifact_problems(np_.canonical_bytes(document), 424242), [])
        for key in ("aether_state", "scents", "plants", "terrain"):
            with self.subTest(missing=key):
                changed = np_.loads_strict(np_.canonical_bytes(document))
                del changed["runs"][0]["sub_hashes"][key]
                self.assertTrue(ns.artifact_problems(np_.canonical_bytes(changed), 424242))
        del document["runs"][0]["sub_hashes"]
        self.assertIn("run-sub-hashes-absent", ns.artifact_problems(np_.canonical_bytes(document), 424242))

    def test_consistent_summaries_cannot_mask_changed_or_invalid_per_run_hashes(self):
        for key in ("plants", "scents", "water", "aether_state", "ecology", "world_hash"):
            document = np_.loads_strict(ns.synthetic_artifact(424242))
            if key == "world_hash":
                for run in document["runs"]:
                    run[key] = "f" * 16
            else:
                document["runs"][1]["sub_hashes"][key] = "f" * 16
            with self.subTest(drift=key):
                self.assertTrue(ns.artifact_problems(np_.canonical_bytes(document), 424242))
        for key, bad in (("water", "bad"), ("weather", ""), ("aether_state", True), ("scents", "x")):
            document = np_.loads_strict(ns.synthetic_artifact(424242))
            for run, name in zip(document["runs"], ("sub_hashes", "sub_hashes_replay")):
                document[name][key] = bad
                run["sub_hashes"][key] = bad
            with self.subTest(invalid=key):
                self.assertTrue(ns.artifact_problems(np_.canonical_bytes(document), 424242))


class PlanTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = build()

    def test_five_independent_jobs_with_the_explicit_seed_separate(self):
        ids = sorted(job.id for job in self.plan.jobs)
        self.assertEqual(ids, sorted(f"{BASE}/{name}" for name in (
            "history-import", "smoke-424242", "smoke-1337", "ci-strict", "ci-promotion")))
        for job in self.plan.jobs:
            self.assertEqual(job.depends, (), "no server job depends on the crash campaign")
            self.assertEqual(job.issues, (69,))
        strict, explicit = job_of(self.plan, "smoke-424242"), job_of(self.plan, "smoke-1337")
        self.assertEqual((strict.seed, strict.required, strict.argv), (424242, True, ns.smoke_argv(424242)))
        self.assertEqual((explicit.seed, explicit.required), (1337, False))
        self.assertEqual(explicit.attributes["substitutes_for"], [])
        self.assertEqual((strict.role, strict.timeout_seconds, strict.timeout_source),
                         ("server", 120, ns.TIMEOUT_SOURCE))
        self.assertEqual(strict.attributes["exe_sha256"], SERVER_SHA)
        self.assertEqual(job_of(self.plan, "history-import").kind, "import")
        self.assertEqual(job_of(self.plan, "history-import").role, "inproc")

    def test_native_plan_refuses_an_unpinned_server_and_bad_inputs(self):
        with self.assertRaises(np_.PlanError) as caught:
            build(pinned=None)
        self.assertTrue(str(caught.exception).startswith("server-binary-unpinned"))
        bad = plan_inputs()
        bad["families"]["server"]["history"]["digests"]["log"] = "nothex"
        with self.assertRaises(np_.PlanError):
            np_.build_plan(bad, mode="native", families=("server",), required_families=("server",))
        bad = plan_inputs()
        bad["families"]["server"]["ci"]["smoke_name"] = "has space"
        with self.assertRaises(np_.PlanError):
            np_.build_plan(bad, mode="native", families=("server",), required_families=("server",))
        bad = plan_inputs()
        del bad["families"]["server"]["ci"]["promotion"]
        with self.assertRaises(np_.PlanError):
            np_.build_plan(bad, mode="native", families=("server",), required_families=("server",))


class ObserveTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = build()

    def states(self, files):
        observed = observe_all(self.plan, files)
        return ns.reduce(self.plan, observed)["jobs"]

    def test_complete_evidence_passes_every_job(self):
        states = self.states(good_files())
        self.assertEqual(set(states.values()), {"pass"})
        self.assertEqual(len(states), 5)

    def mutated(self, name, files):
        data = good_files()
        data[name] = files
        return self.states(data)[job_of(self.plan, name).id]

    def test_history_must_be_pinned_and_binary_digests_must_match(self):
        self.assertEqual(self.mutated("history-import", ns.synthetic_history(tamper="log")), "fail")
        self.assertEqual(self.mutated("history-import", ns.synthetic_history(tamper="binary")), "fail")
        self.assertEqual(self.mutated("history-import", {}), "blocked")
        history = ns.synthetic_history()
        report = np_.loads_strict(history["history.json"])
        report["errors"] = [{"role": "log", "error": "OSError"}]
        history["history.json"] = np_.canonical_bytes(report)
        self.assertEqual(self.mutated("history-import", history), "fail")

    def test_the_archived_iterations_are_recorded_as_history_only(self):
        document = ns.observe(job_of(self.plan, "history-import"), good_files()["history-import"])
        self.assertTrue(document["evidence"]["history_only"])
        self.assertEqual(document["evidence"]["same_debuggee_iterations"], 1)

    def test_smoke_artifact_failures(self):
        for label, raw in (("89 ticks", ns.synthetic_artifact(424242, ticks=89)),
                           ("one run", ns.synthetic_artifact(424242, one_run=True)),
                           ("drift", ns.synthetic_artifact(424242, sub_hash_drift=True)),
                           ("other seed", ns.synthetic_artifact(1337))):
            self.assertEqual(self.mutated("smoke-424242", {ns.ARTIFACT_NAME: raw}), "fail", label)
        self.assertEqual(self.mutated("smoke-424242", {}), "blocked")

    def test_the_seed_1337_smoke_cannot_stand_in_for_the_strict_gate(self):
        data = good_files()
        data["smoke-424242"] = {ns.ARTIFACT_NAME: ns.synthetic_artifact(1337)}
        states = self.states(data)
        self.assertEqual(states[job_of(self.plan, "smoke-424242").id], "fail")
        self.assertEqual(states[job_of(self.plan, "smoke-1337").id], "pass")
        gates = ns.reduce(self.plan, observe_all(self.plan, data))["gates"][LANE]
        self.assertFalse(gates["complete"])
        self.assertEqual(gates["additional_seed_1337"], "pass")
        self.assertEqual(gates["candidate_smoke"], "fail")

    def ci(self, job_name, **changes):
        gate = "strict-ci" if job_name == "ci-strict" else "main-promotion"
        arguments = {"candidate": CANDIDATE, "name": SMOKE_NAME, "executable": SERVER_SHA, **changes}
        return self.mutated(job_name, ns.synthetic_ci(gate, **arguments))

    def test_ci_receipt_must_bind_name_argv_artifact_candidate_and_executable(self):
        for name in ("ci-strict", "ci-promotion"):
            self.assertEqual(self.ci(name), "pass")
            self.assertEqual(self.ci(name, name="another_green_test"), "fail")
            self.assertEqual(self.ci(name, ticks=89), "fail")
            self.assertEqual(self.ci(name, executable="1" * 64), "fail")
            self.assertEqual(self.ci(name, candidate="d" * 40), "fail")
            self.assertEqual(self.ci(name, skipped=True), "fail")
            self.assertEqual(self.ci(name, producer_ok=False), "fail")
            self.assertEqual(self.ci(name, tamper_artifact=True), "fail")
        self.assertEqual(self.mutated("ci-strict", ns.synthetic_ci(
            "main-promotion", candidate=CANDIDATE, name=SMOKE_NAME, executable=SERVER_SHA)), "fail")
        self.assertEqual(self.mutated("ci-promotion", {}), "blocked")

    def test_the_receipt_itself_must_name_the_registered_smoke(self):
        # The JUnit names the right test, but the receipt claims another one: not bound.
        for name in ("ci-strict", "ci-promotion"):
            gate = "strict-ci" if name == "ci-strict" else "main-promotion"
            files = ns.synthetic_ci(gate, candidate=CANDIDATE, name=SMOKE_NAME, executable=SERVER_SHA)
            receipt = np_.loads_strict(files["ci-receipt.json"])
            receipt["smoke"]["name"] = "generic_ci_green"
            files["ci-receipt.json"] = np_.canonical_bytes(receipt)
            self.assertEqual(self.mutated(name, files), "fail")

    def test_unverified_producer_is_missing_evidence(self):
        files = ns.synthetic_ci("main-promotion", candidate=CANDIDATE, name=SMOKE_NAME, executable=SERVER_SHA)
        del files["verification.json"]
        self.assertEqual(self.mutated("ci-promotion", files), "blocked")

    def test_junit_skip_rules_match_the_ctest_gate(self):
        self.assertEqual(ns.junit_problems(ns.synthetic_junit(SMOKE_NAME), SMOKE_NAME), [])
        self.assertIn("case-skipped:" + SMOKE_NAME,
                      ns.junit_problems(ns.synthetic_junit(SMOKE_NAME, skipped=True), SMOKE_NAME))
        self.assertIn("smoke-case-missing", ns.junit_problems(ns.synthetic_junit("x"), SMOKE_NAME))
        self.assertEqual(ns.junit_problems(b"<testsuite", SMOKE_NAME), ["junit-unparseable"])
        self.assertEqual(ns.junit_problems(None, SMOKE_NAME), ["junit-absent"])


class PromotionIndependenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = build()

    def server(self, files):
        return ns.reduce(self.plan, observe_all(self.plan, files))

    def test_promotion_is_independent_of_repeats(self):
        clean = clean_campaign()
        good = self.server(good_files())
        self.assertEqual(ns.join_qualification(clean, good)[LANE]["verdict"], "qualified")

        # An absent final promotion is never made up by a clean 2,000 start campaign.
        data = good_files()
        del data["ci-promotion"]
        absent = self.server(data)
        self.assertEqual(absent["jobs"][job_of(self.plan, "ci-promotion").id], "blocked")
        self.assertEqual(ns.join_qualification(clean, absent)[LANE]["verdict"], "incomplete")

        # A different executable, or 89 ticks, fails promotion whatever the campaign says.
        for label, files in (
                ("different executable", ns.synthetic_ci("main-promotion", candidate=CANDIDATE,
                                                         name=SMOKE_NAME, executable="2" * 64)),
                ("89 ticks", ns.synthetic_ci("main-promotion", candidate=CANDIDATE, name=SMOKE_NAME,
                                             executable=SERVER_SHA, ticks=89))):
            data = good_files()
            data["ci-promotion"] = files
            reduced = self.server(data)
            self.assertEqual(reduced["jobs"][job_of(self.plan, "ci-promotion").id], "fail", label)
            joined = ns.join_qualification(clean, reduced)[LANE]
            self.assertEqual(joined["verdict"], "not_qualified", label)
            self.assertEqual(joined["server"]["gates"]["main-promotion"], "fail", label)

        # And the reverse: a failed campaign changes no server verdict and blocks qualification.
        broken = clean_campaign(clean=False, passed=6, failed=1, unstarted=1993,
                                first_fault={"job": "x", "campaign_index": 6})
        self.assertEqual(self.server(good_files()), good)
        joined = ns.join_qualification(broken, good)[LANE]
        self.assertEqual(joined["verdict"], "not_qualified")
        self.assertTrue(joined["server"]["complete"])
        self.assertEqual(joined["repeats"]["first_fault"], {"job": "x", "campaign_index": 6})

    def test_complete_receipts_are_qualified_with_the_cause_unresolved(self):
        joined = ns.join_qualification(clean_campaign(), self.server(good_files()))[LANE]
        self.assertEqual((joined["verdict"], joined["cause"]), ("qualified", "unresolved"))
        self.assertIn("reviewed reproduction", joined["resolution"])

    def test_a_resolved_claim_in_the_evidence_never_resolves_the_cause(self):
        data = good_files()
        document = ns.observe(job_of(self.plan, "ci-promotion"), data["ci-promotion"])
        document["evidence"]["cause"] = "resolved"
        observed = observe_all(self.plan, data)
        observed[job_of(self.plan, "ci-promotion").id] = document
        joined = ns.join_qualification(clean_campaign(), ns.reduce(self.plan, observed))[LANE]
        self.assertEqual(joined["cause"], "unresolved")

    def test_unstarted_or_unplanned_campaign_is_never_qualified(self):
        good = self.server(good_files())
        for changes in ({"clean": False, "passed": 0, "unstarted": 2000},
                        {"mode": "dry"}, {"clean": "yes"}):
            joined = ns.join_qualification(clean_campaign(**changes), good)[LANE]
            self.assertNotEqual(joined["verdict"], "qualified", changes)
        self.assertEqual(ns.join_qualification({"campaigns": {}}, good)[LANE]["verdict"], "incomplete")

    def test_a_failed_history_import_blocks_qualification(self):
        data = good_files()
        data["history-import"] = ns.synthetic_history(tamper="binary")
        joined = ns.join_qualification(clean_campaign(), self.server(data))[LANE]
        self.assertEqual(joined["verdict"], "not_qualified")


class FakeExecutor:
    """Writes the smoke artifact the real server would; never starts a process."""

    def __init__(self, ticks: int = ns.TICKS):
        self.requests: list[proc.ExecRequest] = []
        self.ticks = ticks

    def __call__(self, request: proc.ExecRequest) -> proc.ExecResult:
        self.requests.append(request)
        seed = int(request.argv[request.argv.index("--seed") + 1])
        (request.job_dir / ns.ARTIFACT_NAME).write_bytes(ns.synthetic_artifact(seed, ticks=self.ticks))
        request.stdout_path.write_bytes(b"smoke ok\n")
        request.stderr_path.write_bytes(b"")
        return proc.ExecResult(exit_code=0)


class RunnerTests(unittest.TestCase):
    """Real runner, real in-process handlers and a fake process executor."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="native server "))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.marker = self.tmp / "archived-command-ran"
        files = {}

        def put(logical: str, data: bytes) -> None:
            path = self.tmp / "bound" / logical.replace("/", "__")
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(data)
            files[logical] = str(path)

        # An archived command that would leave a marker if anything executed it.
        script = f"#!/bin/sh\ntouch '{self.marker}'\n".encode()
        history = dict(HISTORY_TEXT)
        history["cmd"] = script
        self.history = history
        for role, data in history.items():
            put(f"history/{role}", data)
        for role, data in BINARIES.items():
            put(f"history/bin-{role}", data)
        for key, gate in (("strict", "strict-ci"), ("promotion", "main-promotion")):
            made = ns.synthetic_ci(gate, candidate=CANDIDATE, name=SMOKE_NAME, executable=SERVER_SHA)
            put(f"ci/{key}-receipt", made["ci-receipt.json"])
            put(f"ci/{key}-artifact", made["ci-artifact.json"])
            put(f"ci/{key}-junit", made["ci-junit.xml"])
        self.server = self.tmp / "bin" / "luminumbra_server_app.exe"
        self.server.parent.mkdir()
        self.server.write_bytes(FAKE_SERVER)
        self.bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA, "files": files, "lock_wait_seconds": 1,
            "executables": {f"{LANE}/server": str(self.server)}})
        inputs = plan_inputs()
        inputs["families"]["server"]["history"]["digests"] = {
            role: sha(data) for role, data in history.items()}
        self.plan = np_.build_plan(inputs, mode="native", families=("server",), required_families=("server",))
        self.root = self.tmp / "batch"

    def run_all(self, executor, producer=None, chain=None):
        verifier = producer or (lambda document: None)
        statuses = {}
        with mock.patch.object(live(), "PRODUCER_VERIFIER", verifier), \
                mock.patch.object(live(), "CHAIN_VALIDATOR", chain or (lambda expected, paths: None)):
            for shard in sorted(self.plan.document["shards"][LANE]):
                statuses.update(proc.run_lane(self.plan, LANE, shard, self.root, self.bindings, executor))
        return statuses

    def files_of(self, job):
        directory = proc.job_dir(self.root, job.id)
        return {out.path: (directory / out.path).read_bytes() for out in job.outputs
                if (directory / out.path).is_file()}

    def test_full_lane_through_the_runner_never_executes_the_archive(self):
        executor = FakeExecutor()
        statuses = self.run_all(executor)
        self.assertEqual(set(statuses.values()), {"completed"})
        self.assertFalse(self.marker.exists(), "the archived command was executed")
        self.assertEqual(sorted(request.argv[request.argv.index("--seed") + 1] for request in executor.requests),
                         ["1337", "424242"])
        for request in executor.requests:
            self.assertEqual(request.timeout_seconds, 120)
            self.assertEqual(request.argv[0], str(self.server))
            self.assertEqual(request.argv[-1], str(request.job_dir) + "/" + ns.ARTIFACT_NAME)
            seed = int(request.argv[request.argv.index("--seed") + 1])
            self.assertEqual(tuple(request.argv[1:-1]), ns.smoke_tail(seed))
            self.assertIn("--ticks", request.argv)
            self.assertEqual(request.argv[request.argv.index("--ticks") + 1], "90")
        observed = {job.id: np_.validate_observations(ns.observe(job, self.files_of(job)), job.id)
                    for job in self.plan.jobs}
        reduced = ns.reduce(self.plan, observed)
        self.assertEqual(set(reduced["jobs"].values()), {"pass"})
        self.assertTrue(reduced["gates"][LANE]["complete"])
        self.assertEqual(ns.join_qualification(clean_campaign(), reduced)[LANE]["verdict"], "qualified")

    def test_reloaded_plan_imports_history_without_prior_adapter_registration(self):
        plan = np_.Plan.load(self.plan.to_bytes())
        job = job_of(plan, "history-import")
        shard = next(name for name, members in plan.document["shards"][LANE].items() if job.id in members)
        # The CLI runs a saved plan in a new interpreter, without calling recipes().
        with mock.patch.dict(np_._FAMILY_CACHE, clear=True), mock.patch.dict(np_.INPROC_HANDLERS, clear=True), \
                mock.patch.dict(sys.modules):
            receipt = proc.run_job(plan, job, self.root, shard, self.bindings)
            self.assertEqual(receipt["status"], "completed", receipt["reason"])
            self.assertIn("server_ci_receipt", np_.INPROC_HANDLERS)
        self.assertFalse(self.marker.exists())
        self.assertEqual(self.files_of(job)["history-cmd.txt"], self.history["cmd"])

    def test_a_rejected_producer_fails_both_ci_jobs_and_the_join(self):
        def refuse(document):
            raise RuntimeError("GitHub producer run identity differs")

        self.run_all(FakeExecutor(), producer=refuse)
        observed = {job.id: np_.validate_observations(ns.observe(job, self.files_of(job)), job.id)
                    for job in self.plan.jobs}
        reduced = ns.reduce(self.plan, observed)
        self.assertEqual(reduced["jobs"][job_of(self.plan, "ci-strict").id], "fail")
        self.assertEqual(reduced["jobs"][job_of(self.plan, "ci-promotion").id], "fail")
        self.assertEqual(reduced["jobs"][job_of(self.plan, "smoke-424242").id], "pass")
        self.assertEqual(ns.join_qualification(clean_campaign(), reduced)[LANE]["verdict"], "not_qualified")

    def test_a_server_that_wrote_89_ticks_fails_the_smoke(self):
        self.run_all(FakeExecutor(ticks=89))
        job = job_of(self.plan, "smoke-424242")
        document = ns.observe(job, self.files_of(job))
        self.assertEqual(ns.reduce(self.plan, {job.id: document})["jobs"][job.id], "fail")
        self.assertTrue(any("perf-validator" in item for item in document["evidence"]["problems"]))

    def test_a_declared_chain_is_validated_and_a_rejection_fails(self):
        inputs = plan_inputs(chain=["history/log"])
        self.plan = np_.build_plan(inputs, mode="native", families=("server",), required_families=("server",))
        seen = []

        def chain(expected, paths):
            seen.append((expected, [Path(p).name for p in paths]))
            raise ValueError("chain differs")

        self.run_all(FakeExecutor(), chain=chain)
        self.assertEqual(seen[0][0], CANDIDATE)
        job = job_of(self.plan, "ci-strict")
        observed = ns.observe(job, self.files_of(job))
        self.assertEqual(ns.reduce(self.plan, {job.id: observed})["jobs"][job.id], "fail")
        self.assertIn("chain-rejected", observed["evidence"]["problems"])

    def test_missing_bound_ci_files_leave_the_job_without_a_pass(self):
        files = dict(self.bindings.files)
        for name in [key for key in files if key.startswith("ci/promotion")]:
            del files[name]
        self.bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA, "files": files, "lock_wait_seconds": 1,
            "executables": {f"{LANE}/server": str(self.server)}})
        self.run_all(FakeExecutor())
        job = job_of(self.plan, "ci-promotion")
        observed = np_.validate_observations(ns.observe(job, self.files_of(job)), job.id)
        self.assertEqual(ns.reduce(self.plan, {job.id: observed})["jobs"][job.id], "blocked")

    def test_the_default_verifiers_are_the_repository_ci_functions(self):
        # Never called here (they need the network); only the wiring is checked.
        self.assertIs(live().PRODUCER_VERIFIER, live()._default_producer_verifier)
        self.assertIs(live().CHAIN_VALIDATOR, live()._default_chain_validator)


class DryFixtureTests(unittest.TestCase):
    def test_dry_fixtures_pass_positive_and_fail_every_broken_case(self):
        import native_batch

        inputs, fixtures = native_batch.merged_dry_inputs(["server"])
        with np_.no_processes():
            plan = np_.build_plan(inputs, mode="dry", families=["server"], required_families=())
            report = native_batch.check_dry_contracts(plan, fixtures)["server"]
        self.assertTrue(report["ok"], report)
        self.assertEqual(set(report["positive"].values()), {"pass"})
        for name, state in report["broken"].items():
            self.assertNotEqual(state, "pass", name)
        for name in ("ci-different-executable", "ci-89-ticks", "ci-other-test-name", "ci-skipped",
                     "ci-producer-rejected", "smoke-sub-hash-drift", "smoke-89-ticks", "smoke-one-run"):
            self.assertEqual(report["broken"][name], "fail", name)
        self.assertEqual(report["broken"]["ci-absent"], "blocked")

    def test_fixtures_contain_no_local_paths_or_numbered_references(self):
        text = Path(ns.__file__).read_text(encoding="utf-8")
        for needle in ("/home/", "/lum/", "/scratch/", "@"):
            self.assertNotIn(needle, text)


if __name__ == "__main__":
    unittest.main()
