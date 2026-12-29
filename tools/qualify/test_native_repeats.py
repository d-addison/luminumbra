#!/usr/bin/env python3
"""Tests for the `repeats` family: the frozen 100 x 20 crash roster and its first-fault evidence."""

from __future__ import annotations

import copy
import dataclasses
import hashlib
import json
import re
import shutil
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
import native_repeats as nr  # noqa: E402
import repeat_qualification as rq  # noqa: E402
import server_load_diagnostic as diagnostic  # noqa: E402
import server_load_qualification as qualification  # noqa: E402

ROOT = HERE.parents[1]
LANE = "msvc-lane"
CANDIDATE = "c" * 40
FAKE_EXE = b"fake gtest binary for the repeat roster\n"
EXE_SHA = hashlib.sha256(FAKE_EXE).hexdigest()
SOURCE = ROOT / "test" / "persistence" / "world_open_refusal_test.cpp"


def plan_inputs(discovery=None, pinned=EXE_SHA, **extra) -> dict:
    config = {"lane": LANE, **extra}
    if discovery is not None:
        config["discovery"] = discovery
    return {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
            "lanes": {LANE: {"platform": "windows",
                             "roles": {"gtest": {"requirement": "required", "sha256": pinned}}}},
            "families": {"repeats": config}}


def build(discovery=None, **kwargs):
    inputs = plan_inputs(nr.load_cases()["names"] if discovery is None else discovery, **kwargs)
    return np_.build_plan(inputs, mode="native", families=("repeats",), required_families=("repeats",))


def read_job_files(root: Path, job: np_.Job) -> dict:
    """Declared outputs the runner left behind, like the collector would read them."""
    directory = proc.job_dir(root, job.id)
    return {out.path: (directory / out.path).read_bytes() for out in job.outputs
            if (directory / out.path).is_file()}


class FakeQualify:
    """Stands in for `run_qualification`: writes what the real harness writes for one start."""

    def __init__(self, exe_sha: str, outcomes: dict[int, str] | None = None):
        self.calls: list = []
        self.outcomes = outcomes or {}
        self.exe_sha = exe_sha

    def __call__(self, parsed, extra) -> int:
        self.calls.append((parsed, list(extra)))
        number = len(self.calls)
        outcome = self.outcomes.get(number, "pass")
        case = parsed.gtest_filter
        scratch = Path(parsed.receipt).parent
        run = scratch / "run-fixture"
        iteration_dir = run / "iter-1"
        (iteration_dir / "wer").mkdir(parents=True)
        files = nr.synthetic_files(case, 1, outcome, exe_sha=self.exe_sha)
        receipt = json.loads(files[nr.RECEIPT_NAME])
        snapshot = run / "test.exe"
        snapshot.write_bytes(FAKE_EXE)
        receipt["exe"]["snapshot_path"] = str(snapshot)
        iteration = receipt["iterations"][0]
        (iteration_dir / "gtest.json").write_bytes(files["gtest.json"]) if "gtest.json" in files else None
        (run / "iter-1.log").write_bytes(files["iteration.log"])
        iteration.update(log_path=str(run / "iter-1.log"), gtest_json=str(iteration_dir / "gtest.json"),
                         crash_dir=str(iteration_dir / "crash"))
        artifacts = []
        for _ in iteration["crash_artifacts"]:
            dump = iteration_dir / "wer" / "test.dmp"
            dump.write_bytes(b"MDMP fixture")
            artifacts.append(str(dump))
        iteration["crash_artifacts"] = artifacts
        Path(parsed.receipt).write_text(json.dumps(receipt), encoding="utf-8")
        return 1 if iteration["failed"] else 0


def stack_analyzer(dumps, job_dir):
    return {"modules.txt": b"test.exe\n", "symbols.txt": b"matched symbols\n", "stack.txt": b"frame 0\n"}


class Scenario:
    """Runs the real runner over the full 2,000 start chain with an injected producer."""

    def __init__(self, test: unittest.TestCase, plan, outcomes: dict[int, str], analyzer=None):
        self.tmp = Path(tempfile.mkdtemp(prefix="native repeats "))
        test.addCleanup(shutil.rmtree, self.tmp, True)
        self.exe = self.tmp / "bin" / "world_open_refusal_test.exe"
        self.exe.parent.mkdir()
        self.exe.write_bytes(FAKE_EXE)
        self.root = self.tmp / "batch"
        self.plan = plan
        self.fake = FakeQualify(EXE_SHA, outcomes)
        self.executor = nr.RepeatExecutor(wer_dump_folder=self.tmp / "wer", qualify=self.fake,
                                          analyzer=analyzer)
        bindings = proc.Bindings({"schema": proc.BINDINGS_SCHEMA, "lock_wait_seconds": 1,
                                  "executables": {f"{LANE}/gtest": str(self.exe)},
                                  "directories": {"wer": str(self.tmp / "wer")}})
        shard = sorted(plan.document["shards"][LANE])[0]
        self.statuses = proc.run_lane(plan, LANE, shard, self.root, bindings, self.executor)
        self.observations = {}
        for job in plan.jobs:
            files = read_job_files(self.root, job)
            self.observations[job.id] = np_.validate_observations(nr.observe(job, files), job.id)
        self.reduced = nr.reduce(plan, self.observations)
        self.campaign = self.reduced["campaigns"][LANE]


class RosterTests(unittest.TestCase):
    def test_roster_is_frozen_and_pinned(self):
        cases = nr.load_cases()
        self.assertEqual(len(cases["names"]), 100)
        self.assertEqual(cases["roster_sha256"], nr.PINNED_ROSTER_SHA256)
        self.assertEqual(nr.roster_digest(cases["names"]), nr.PINNED_ROSTER_SHA256)
        self.assertEqual(len(cases["literal"]), 10)
        self.assertEqual(sum(1 for name in cases["names"] if name.startswith("PersistenceEntryPoints/")), 90)
        self.assertIn("PersistenceEntryPoints/WorldOpenRefusal.RefusesBeforeGenerationAndPreservesAllDiskBytes/89",
                      cases["names"])
        self.assertEqual(cases["focal"],
                         "WorldOpenRefusal.CurrentServerBootKeepsLoadedAuthorityAndSkipsWaterSettle")
        self.assertEqual(nr.GUARD_SECONDS, 120)

    def test_tampered_rosters_are_refused(self):
        original = json.loads(nr.CASES_PATH.read_text(encoding="utf-8"))

        def refused(mutate) -> str:
            document = copy.deepcopy(original)
            mutate(document)
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "cases.json"
                path.write_text(json.dumps(document), encoding="utf-8")
                with self.assertRaises(np_.PlanError) as caught:
                    nr.load_cases(path)
            return caught.exception.reason

        self.assertEqual(refused(lambda d: d["literal_methods"].__setitem__(0, "Renamed")), "roster-digest-mismatch")
        self.assertEqual(refused(lambda d: d["literal_methods"].pop()), "roster-count")
        self.assertEqual(refused(lambda d: d["parameterised"].__setitem__("last_index", 88)), "roster-count")
        self.assertEqual(refused(lambda d: d["literal_methods"].__setitem__(1, d["literal_methods"][0])),
                         "duplicate-roster-name")
        self.assertEqual(refused(lambda d: d.__setitem__("per_start_guard_seconds", 90)), "guard-changed")
        self.assertEqual(refused(lambda d: d.__setitem__("repetitions", 19)), "repetition-count-changed")
        self.assertEqual(refused(lambda d: d["literal_methods"].__setitem__(0, "Name*")), "roster-name-not-exact")

        def both(d):
            d["literal_methods"][0] = "Renamed"
            names = [f"{d['literal_suite']}.{m}" for m in d["literal_methods"]]
            names += [f"{d['parameterised']['suite']}.{d['parameterised']['test']}/{i}" for i in range(90)]
            d["roster_sha256"] = nr.roster_digest(names)
        self.assertEqual(refused(both), "roster-digest-mismatch")

    @unittest.skipUnless(SOURCE.is_file(), "the persistence test source is not in this tree")
    def test_roster_names_still_exist_in_current_source(self):
        text = SOURCE.read_text(encoding="utf-8")
        for name in nr.load_cases()["literal"]:
            method = name.split(".", 1)[1]
            self.assertRegex(text, rf"TEST_F\(WorldOpenRefusal,\s*{method}\)", method)
        self.assertRegex(text, r"TEST_P\(WorldOpenRefusal,\s*RefusesBeforeGenerationAndPreservesAllDiskBytes\)")
        self.assertRegex(text, r"INSTANTIATE_TEST_SUITE_P\(PersistenceEntryPoints,\s*WorldOpenRefusal,\s*"
                               r"testing::Combine\(testing::Range\(0, 3\), testing::Range\(0, 30\)\)\)")

    def test_order_is_focal_first_then_byte_order_with_ascending_repetitions(self):
        cases = nr.load_cases()
        order = nr.campaign_order(cases["names"], cases["focal"], 20)
        self.assertEqual(len(order), 2000)
        self.assertEqual(len(set(order)), 2000)
        self.assertEqual([item for item in order[:20]], [(cases["focal"], rep) for rep in range(1, 21)])
        rest = []
        for name, _ in order[20:]:
            if not rest or rest[-1] != name:
                rest.append(name)
        self.assertEqual(rest, sorted((n for n in cases["names"] if n != cases["focal"]),
                                      key=lambda text: text.encode()))
        # Byte order, not numeric: /10 sorts before /2.
        param = [n for n in rest if n.startswith("PersistenceEntryPoints/")]
        self.assertLess(param.index(param[0].rsplit("/", 1)[0] + "/10"),
                        param.index(param[0].rsplit("/", 1)[0] + "/2"))
        for _, group in __import__("itertools").groupby(order, key=lambda item: item[0]):
            self.assertEqual([rep for _, rep in group], list(range(1, 21)))


class PlanTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = build()

    def test_plan_has_2000_chained_exact_jobs_in_one_shard(self):
        plan = self.plan
        self.assertEqual(len(plan.jobs), 2000)
        self.assertEqual(len({job.id for job in plan.jobs}), 2000)
        self.assertEqual(plan.document["order"], sorted(plan.document["order"], key=lambda t: t.encode()))
        self.assertEqual(len(plan.document["shards"][LANE]), 1)
        previous = None
        for job in plan.jobs:
            self.assertEqual(job.depends, (previous.id,) if previous else ())
            self.assertEqual(job.argv, nr.expected_argv(job.attributes["case"]))
            self.assertEqual((job.role, job.timeout_seconds, job.seed, job.issues), ("gtest", 120, 1337, (69,)))
            self.assertFalse(job.attributes["allow_no_dumps"])
            self.assertEqual(job.attributes["exe_sha256"], EXE_SHA)
            self.assertEqual(job.blocked_reason, "")
            previous = job
        self.assertEqual(plan.jobs[0].attributes["case"], nr.load_cases()["focal"])
        self.assertEqual(plan.jobs[19].attributes["case"], nr.load_cases()["focal"])
        self.assertNotEqual(plan.jobs[20].attributes["case"], nr.load_cases()["focal"])

    def test_command_has_no_shuffle_repeat_random_seed_or_allow_no_dumps(self):
        banned = re.compile(r"shuffle|repeat|random_seed|allow|also_run|break_on|flagfile", re.I)
        for job in self.plan.jobs:
            self.assertEqual(len(job.argv), 4)
            self.assertFalse([item for item in job.argv if banned.search(item)], job.id)
            self.assertEqual(nr.argv_problem([job.argv[0], *job.argv[1:]]), None)
        for flag in ("--gtest_shuffle", "--gtest_repeat=2", "--gtest_random_seed=5", "--allow-no-dumps"):
            self.assertIsNotNone(nr.argv_problem([*self.plan.jobs[0].argv, flag]), flag)

    def test_workload_and_fixture_seed_are_recorded_separately(self):
        focal = self.plan.jobs[0].attributes
        self.assertEqual(focal["fixture_seed"], 1337)
        self.assertEqual(focal["workload"]["kind"], "server-boot")
        self.assertEqual(focal["workload"]["surface_radius"], 0)
        param = next(job for job in self.plan.jobs if job.attributes["case"].endswith("/37"))
        self.assertEqual(param.attributes["workload"],
                         {"kind": "parameterised", "param_index": 37, "entry_point": 1, "damage_kind": 7})
        self.assertIsNone(param.sampling_seed)
        self.assertIn("shuffle seed never selects world content", param.seed_note)

    def test_discovery_checks_each_name_and_ignores_additions(self):
        names = nr.load_cases()["names"]
        missing = names[5]
        plan = build(discovery=[n for n in names if n != missing] + ["Other.AdditionOutsideTheRoster"])
        blocked = [job for job in plan.jobs if job.blocked_reason]
        self.assertEqual({job.attributes["case"] for job in blocked}, {missing})
        self.assertEqual(len(blocked), 20)
        self.assertEqual({job.blocked_reason for job in blocked}, {"case-absent-from-same-build-discovery"})
        self.assertEqual(len(plan.jobs), 2000)

    def test_native_plan_refuses_missing_discovery_unpinned_binary_and_dry_overrides(self):
        for inputs, reason in (
                (plan_inputs(None), "discovery-required"),
                (plan_inputs(nr.load_cases()["names"], pinned=None), "gtest-binary-unpinned"),
                (plan_inputs(nr.load_cases()["names"], dry_repetitions=2), "dry-overrides-in-native-plan")):
            with self.assertRaises(np_.PlanError) as caught:
                np_.build_plan(inputs, mode="native", families=("repeats",), required_families=("repeats",))
            self.assertEqual(caught.exception.reason, reason)


class ObserveReduceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.plan = build()
        cls.jobs = {job.id: job for job in cls.plan.jobs}

    def observe_all(self, outcomes: dict[int, str] | None = None, drop_after: int | None = None):
        outcomes = outcomes or {}
        observed = {}
        for position, job in enumerate(self.plan.jobs):
            if drop_after is not None and position >= drop_after:
                continue
            case, rep = job.attributes["case"], job.attributes["repetition"]
            files = nr.synthetic_files(case, rep, outcomes.get(position, "pass"), exe_sha=EXE_SHA)
            observed[job.id] = np_.validate_observations(nr.observe(job, files), job.id)
        return observed

    def test_all_clean_covers_2000_distinct_ids(self):
        observed = self.observe_all()
        reduced = nr.reduce(self.plan, observed)
        self.assertEqual(len(reduced["jobs"]), 2000)
        self.assertEqual(set(reduced["jobs"].values()), {"pass"})
        campaign = reduced["campaigns"][LANE]
        self.assertTrue(campaign["clean"])
        self.assertEqual((campaign["planned"], campaign["started"], campaign["passed"],
                          campaign["failed"], campaign["unstarted"]), (2000, 2000, 2000, 0, 0))
        self.assertEqual(len({start["job"] for start in campaign["starts"]}), 2000)
        self.assertEqual(len({(start["case"], start["repetition"]) for start in campaign["starts"]}), 2000)
        self.assertIsNone(campaign["first_fault"])
        suite = ET.fromstring(reduced["junit"][LANE])
        self.assertEqual((suite.get("tests"), suite.get("failures"), suite.get("skipped")), ("2000", "0", "0"))

    def test_unstarted_starts_are_blocked_and_never_clean(self):
        observed = self.observe_all(drop_after=1500)
        reduced = nr.reduce(self.plan, observed)
        campaign = reduced["campaigns"][LANE]
        self.assertFalse(campaign["clean"])
        self.assertEqual((campaign["passed"], campaign["unstarted"]), (1500, 500))
        self.assertEqual(sum(1 for state in reduced["jobs"].values() if state == "pass"), 1500)
        self.assertEqual(sum(1 for state in reduced["jobs"].values() if state == "blocked"), 500)
        suite = ET.fromstring(reduced["junit"][LANE])
        self.assertEqual((suite.get("skipped"), suite.get("failures")), ("500", "0"))
        self.assertEqual(len(suite.findall("testcase/skipped")), 500)
        self.assertEqual(suite.find("properties/property[@name='clean']").get("value"), "false")

    def test_each_single_start_fault_is_a_failure(self):
        for outcome in ("crash", "crash-no-dump", "wrong-name", "nonzero-exit", "collection-error",
                        "extra-flag", "allow-no-dumps", "missing-gtest"):
            with self.subTest(outcome=outcome):
                observed = self.observe_all({3: outcome}, drop_after=4)
                reduced = nr.reduce(self.plan, observed)
                self.assertEqual(reduced["jobs"][self.plan.jobs[3].id], "fail")
                self.assertEqual([s for s in list(reduced["jobs"].values())[:3]], ["pass"] * 3)
                self.assertFalse(reduced["campaigns"][LANE]["clean"])

    def test_wrong_executable_is_a_failure(self):
        job = self.plan.jobs[0]
        files = nr.synthetic_files(job.attributes["case"], 1, exe_sha="1" * 64)
        document = nr.observe(job, files)
        self.assertEqual(nr.local_state(document)[0], "fail")
        self.assertIn("exe_identity", nr.local_state(document)[1])

    def test_success_summary_cannot_hide_a_crash_or_lost_observation(self):
        job = self.plan.jobs[0]
        for update in ({"exit_code": nr.CRASH_EXIT_CODE}, {"signal": "SIGSEGV"}, {"timed_out": True},
                       {"crash_artifacts": ["wer/test.dmp"]}, {"executable_identity_error": "changed"}):
            with self.subTest(update=update):
                files = nr.synthetic_files(job.attributes["case"], 1, exe_sha=EXE_SHA)
                receipt = json.loads(files[nr.RECEIPT_NAME])
                receipt["iterations"][0].update(update)
                files[nr.RECEIPT_NAME] = np_.canonical_bytes(receipt)
                document = nr.observe(job, files)
                self.assertEqual(nr.local_state(document)[0], "fail")
                self.assertEqual(document["evidence"]["outcome"], "fault")
        for missing in ("iteration.log", "dumps.json"):
            files = nr.synthetic_files(job.attributes["case"], 1, exe_sha=EXE_SHA)
            del files[missing]
            self.assertEqual(nr.local_state(nr.observe(job, files))[0], "fail", missing)

    def test_malformed_dump_inventory_does_not_hide_the_original_crash(self):
        job = self.plan.jobs[0]
        for key, value in (("schema", "unknown"), ("collection_errors", None),
                           ("collected", "missing"), ("uncollected", False)):
            with self.subTest(key=key):
                files = nr.synthetic_files(job.attributes["case"], 1, "crash", exe_sha=EXE_SHA)
                inventory = json.loads(files["dumps.json"])
                inventory[key] = value
                files["dumps.json"] = np_.canonical_bytes(inventory)
                evidence = nr.observe(job, files)["evidence"]
                self.assertEqual(evidence["exit_code"], nr.CRASH_EXIT_CODE)
                self.assertIn("dumps.json unreadable", evidence["gaps"])
                self.assertEqual(evidence["dumps"], [])

    def test_guard_and_count_changes_in_the_receipt_are_failures(self):
        job = self.plan.jobs[0]
        for field, value in (("timeout_seconds", 90.0), ("count", 2), ("expected_tests", 2)):
            files = nr.synthetic_files(job.attributes["case"], 1, exe_sha=EXE_SHA)
            receipt = json.loads(files[nr.RECEIPT_NAME])
            receipt[field] = value
            files[nr.RECEIPT_NAME] = np_.canonical_bytes(receipt)
            self.assertEqual(nr.local_state(nr.observe(job, files))[0], "fail", field)

    def test_client_exit_code_is_a_plain_repeat_failure_with_hex_form(self):
        job = self.plan.jobs[0]
        files = nr.synthetic_files(job.attributes["case"], 1, exe_sha=EXE_SHA)
        receipt = json.loads(files[nr.RECEIPT_NAME])
        receipt["iterations"][0].update(exit_code=0xCFFFFFFF, status=f"exit:{0xCFFFFFFF}", failed=True)
        files[nr.RECEIPT_NAME] = np_.canonical_bytes(receipt)
        document = nr.observe(job, files)
        self.assertEqual(nr.local_state(document)[0], "fail")
        self.assertEqual(document["evidence"]["exit_code_hex"], "0xCFFFFFFF")
        self.assertTrue(any("client exit" in note for note in nr.NOTES))

    def test_reduce_refuses_a_plan_that_is_not_the_frozen_campaign(self):
        observed = self.observe_all()
        for label, change in (("chain cut", {"depends": ()}),
                              ("command changed", {"argv": (*self.plan.jobs[5].argv, "--gtest_shuffle")}),
                              ("guard raised", {"timeout_seconds": 600})):
            jobs = list(self.plan.jobs)
            jobs[5] = dataclasses.replace(jobs[5], **change)
            tampered = np_.Plan(document=self.plan.document, jobs=tuple(jobs))
            reduced = nr.reduce(tampered, observed)
            self.assertEqual(set(reduced["jobs"].values()), {"blocked"}, label)
            self.assertTrue(reduced["campaigns"][LANE]["plan_problems"], label)
            self.assertFalse(reduced["campaigns"][LANE]["clean"], label)

    def test_launch_after_the_first_fault_is_a_failure_and_never_clean(self):
        observed = self.observe_all({6: "crash"})  # the seventh start crashes, the rest "ran" anyway
        reduced = nr.reduce(self.plan, observed)
        campaign = reduced["campaigns"][LANE]
        self.assertEqual(sum(1 for s in reduced["jobs"].values() if s == "pass"), 6)
        self.assertEqual(campaign["first_fault"]["campaign_index"], 6)
        self.assertEqual(len(campaign["launched_after_first_fault"]), 1993)
        self.assertEqual(reduced["jobs"][self.plan.jobs[7].id], "fail")
        self.assertFalse(campaign["clean"])


class FirstFaultRunnerTests(unittest.TestCase):
    """The real runner and executor over the 2,000 start chain with an injected producer."""

    @classmethod
    def setUpClass(cls):
        cls.plan = build()

    def test_repeat_first_failure_survives_partial_collection(self):
        # A crash at the seventh start whose dump collection was only partial.
        scenario = Scenario(self, self.plan, {7: "crash-partial-dump"}, analyzer=stack_analyzer)
        statuses = [scenario.statuses[job.id] for job in self.plan.jobs]
        self.assertEqual(statuses[:6], ["completed"] * 6)
        self.assertEqual(statuses[6], "failed")
        self.assertEqual(set(statuses[7:]), {"blocked"})
        self.assertEqual(len(scenario.fake.calls), 7, "no eighth launch")
        reasons = {np_.loads_strict((proc.job_dir(scenario.root, job.id) / "receipt.json").read_bytes())["reason"]
                   for job in self.plan.jobs[7:]}
        self.assertEqual(reasons, {f"dependency-not-completed:{self.plan.jobs[i].id}" for i in range(6, 1999)})
        states = scenario.reduced["jobs"]
        self.assertEqual([states[job.id] for job in self.plan.jobs[:6]], ["pass"] * 6)
        self.assertEqual(states[self.plan.jobs[6].id], "fail")
        self.assertEqual(sum(1 for state in states.values() if state == "pass"), 6)
        self.assertEqual(sum(1 for state in states.values() if state == "blocked"), 1993)
        campaign = scenario.campaign
        self.assertFalse(campaign["clean"])
        self.assertEqual((campaign["passed"], campaign["failed"], campaign["unstarted"]), (6, 1, 1993))
        fault = campaign["first_fault"]
        failed = self.plan.jobs[6]
        self.assertEqual((fault["job"], fault["campaign_index"], fault["state"]), (failed.id, 6, "fail"))
        evidence = fault["evidence"]
        self.assertEqual(evidence["exit_code_hex"], "0xC0000005")
        self.assertEqual(evidence["case"], failed.attributes["case"])
        self.assertEqual(evidence["fixture_seed"], 1337)
        self.assertEqual(evidence["job_argv"], list(failed.argv))
        self.assertEqual(evidence["observed_name"], failed.attributes["case"])
        self.assertTrue(is_hex(evidence["gtest_json_sha256"]) and is_hex(evidence["log_sha256"]))
        self.assertTrue(evidence["log_tail"].endswith("started\n"))
        self.assertEqual(len(evidence["dumps"]), 1)
        self.assertTrue(is_hex(evidence["dumps"][0]["sha256"]))
        self.assertTrue(is_hex(evidence["modules_sha256"]) and is_hex(evidence["symbols_sha256"])
                        and is_hex(evidence["stack_sha256"]))
        # The partial collection is an explicit gap, not silence.
        self.assertIn("dump collection partial", evidence["gaps"])
        self.assertTrue(any(gap["gap"].startswith("collection:") for gap in campaign["evidence_gaps"]))
        names = {entry["name"]: entry["status"] for entry in
                 scenario.observations[failed.id]["observations"]}
        self.assertEqual(names["dump_evidence"], "missing")
        # Immutable: later data cannot change the first fault record.
        before = np_.canonical_bytes(campaign["first_fault"])
        later = dict(scenario.observations)
        job8 = self.plan.jobs[7]
        later[job8.id] = np_.validate_observations(
            nr.observe(job8, nr.synthetic_files(job8.attributes["case"], 1, exe_sha=EXE_SHA)), job8.id)
        again = nr.reduce(self.plan, later)["campaigns"][LANE]
        self.assertEqual(np_.canonical_bytes(again["first_fault"]), before)
        self.assertEqual(again["launched_after_first_fault"], [job8.id])
        self.assertEqual(nr.reduce(self.plan, later)["jobs"][job8.id], "fail")
        self.assertFalse(again["clean"])

    def test_wrong_name_success_stops_the_chain_and_is_not_clean(self):
        scenario = Scenario(self, self.plan, {4: "wrong-name"})
        statuses = [scenario.statuses[job.id] for job in self.plan.jobs]
        self.assertEqual(statuses[:3], ["completed"] * 3)
        self.assertEqual(statuses[3], "failed", "the producer saw a clean run; the executor must not")
        self.assertEqual(len(scenario.fake.calls), 4)
        states = scenario.reduced["jobs"]
        self.assertEqual(states[self.plan.jobs[3].id], "fail")
        fault = scenario.campaign["first_fault"]
        self.assertEqual(fault["evidence"]["observed_name"], "WorldOpenRefusal.SomeOtherTest")
        self.assertIn("case_matches", fault["reasons"])
        self.assertFalse(scenario.campaign["clean"])
        self.assertEqual(sum(1 for state in states.values() if state == "pass"), 3)

    def test_missing_dump_is_an_explicit_gap_and_stops_the_chain(self):
        scenario = Scenario(self, self.plan, {5: "crash-no-dump"})
        self.assertEqual(len(scenario.fake.calls), 5)
        fault = scenario.campaign["first_fault"]
        self.assertEqual(fault["campaign_index"], 4)
        self.assertEqual(fault["evidence"]["dumps"], [])
        self.assertIn("no dump collected", fault["evidence"]["gaps"])
        for label in ("modules", "symbols", "stack"):
            self.assertIn(f"{label} not produced", fault["evidence"]["gaps"])
        self.assertFalse(scenario.campaign["clean"])
        self.assertEqual(scenario.reduced["jobs"][self.plan.jobs[4].id], "fail")

    def test_all_clean_chain_through_the_real_runner_is_2000_passes(self):
        scenario = Scenario(self, self.plan, {})
        self.assertEqual(len(scenario.fake.calls), 2000)
        self.assertEqual(set(scenario.statuses.values()), {"completed"})
        self.assertTrue(scenario.campaign["clean"])
        self.assertEqual(sum(1 for state in scenario.reduced["jobs"].values() if state == "pass"), 2000)
        for parsed, extra in scenario.fake.calls[:3]:
            self.assertEqual((parsed.count, parsed.expected_tests, parsed.timeout_seconds), (1, 1, 120.0))
            self.assertFalse(parsed.allow_no_dumps)
            self.assertEqual(extra, [])


class ExecutorTests(unittest.TestCase):
    def request(self, tmp: Path, argv, timeout=120) -> proc.ExecRequest:
        return proc.ExecRequest(argv=tuple(argv), cwd=str(tmp), environment={}, timeout_seconds=timeout,
                                job_dir=tmp, stdout_path=tmp / "stdout.log", stderr_path=tmp / "stderr.log",
                                role="gtest")

    def test_executor_refuses_anything_but_the_exact_single_case_command(self):
        case = nr.load_cases()["focal"]
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            good = ["/x/test.exe", f"--gtest_filter={case}", f"--gtest_output=json:{tmp}/gtest.json",
                    "--gtest_catch_exceptions=0"]
            fake = FakeQualify(EXE_SHA)
            executor = nr.RepeatExecutor(qualify=fake)
            for bad in (good + ["--gtest_shuffle"], good[:3], [good[0], "--gtest_filter=*", *good[2:]],
                        [good[0], good[1], "--gtest_output=json:/elsewhere/gtest.json", good[3]]):
                result = executor(self.request(tmp, bad))
                self.assertEqual(result.exit_code, 2, bad)
            self.assertEqual(executor(self.request(tmp, good, timeout=90)).exit_code, 2)
            self.assertEqual(fake.calls, [])

    def test_executor_passes_the_wer_folder_and_never_allows_missing_dumps(self):
        case = nr.load_cases()["focal"]
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            (tmp / "work").mkdir()
            good = ["/x/test.exe", f"--gtest_filter={case}", f"--gtest_output=json:{tmp}/gtest.json",
                    "--gtest_catch_exceptions=0"]
            fake = FakeQualify(EXE_SHA)
            executor = nr.RepeatExecutor(wer_dump_folder=tmp / "wer", qualify=fake)
            result = executor(self.request(tmp, good))
            self.assertEqual(result.exit_code, 0)
            parsed = fake.calls[0][0]
            self.assertEqual(parsed.wer_dump_folder, tmp / "wer")
            self.assertFalse(parsed.allow_no_dumps)
            self.assertEqual(parsed.gtest_filter, case)
            self.assertTrue((tmp / "repeat-receipt.json").is_file())
            self.assertTrue((tmp / "gtest.json").is_file())
            self.assertTrue((tmp / "dumps.json").is_file())
            self.assertFalse((tmp / "work" / "repeat").exists(), "a clean start leaves no snapshot behind")

    def test_default_runner_collects_dumps_after_reloading_the_plan(self):
        plan = np_.Plan.load(build().to_bytes())
        job = plan.jobs[0]
        shard = next(iter(plan.document["shards"][LANE]))
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            exe = root / "world_open_refusal_test.exe"
            exe.write_bytes(FAKE_EXE)
            bindings = proc.Bindings({"schema": proc.BINDINGS_SCHEMA,
                                      "executables": {f"{LANE}/gtest": str(exe)},
                                      "directories": {"wer": str(root / "wer")}})
            fake = FakeQualify(EXE_SHA, {1: "crash"})
            with mock.patch.object(rq, "run_qualification", fake), \
                    mock.patch.object(proc, "SubprocessExecutor", side_effect=AssertionError("raw gtest")) as direct:
                receipt = proc.run_job(plan, job, root / "batch", shard, bindings)
            direct.assert_not_called()
            self.assertEqual(len(fake.calls), 1)
            self.assertEqual(fake.calls[0][0].wer_dump_folder, root / "wer")
            self.assertEqual(receipt["exit_code"], nr.CRASH_EXIT_CODE)
            self.assertEqual(receipt["status"], "failed")
            files = read_job_files(root / "batch", job)
            evidence = nr.observe(job, files)["evidence"]
            self.assertEqual(evidence["dumps"][0]["sha256"], hashlib.sha256(b"MDMP fixture").hexdigest())

    def test_a_lost_receipt_is_a_nonzero_exit(self):
        case = nr.load_cases()["focal"]
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            (tmp / "work").mkdir()
            good = ["/x/test.exe", f"--gtest_filter={case}", f"--gtest_output=json:{tmp}/gtest.json",
                    "--gtest_catch_exceptions=0"]
            executor = nr.RepeatExecutor(qualify=lambda parsed, extra: 3)
            self.assertEqual(executor(self.request(tmp, good)).exit_code, 3)

            def aborts(parsed, extra):
                raise OSError("disk gone")
            self.assertEqual(nr.RepeatExecutor(qualify=aborts)(self.request(tmp, good)).exit_code, 1)
            self.assertIn("producer aborted", (tmp / "stderr.log").read_text(encoding="utf-8"))

    def test_failed_stack_analysis_preserves_exception_and_dump(self):
        case = nr.load_cases()["focal"]
        with tempfile.TemporaryDirectory() as raw:
            tmp = Path(raw)
            exe = tmp / "test.exe"
            exe.write_bytes(FAKE_EXE)
            command = rq.build_command(exe, case, [], tmp / "gtest.json")

            def broken_analyzer(dumps, directory):
                raise OSError("no symbols available")

            executor = nr.RepeatExecutor(qualify=FakeQualify(EXE_SHA, {1: "crash"}),
                                         analyzer=broken_analyzer)
            result = executor(self.request(tmp, command))
            self.assertEqual(result.exit_code, nr.CRASH_EXIT_CODE)
            evidence = json.loads((tmp / "dumps.json").read_bytes())
            self.assertIn("no symbols available", evidence["collection_errors"][0])
            retained = tmp / evidence["collected"][0]["path"]
            self.assertEqual(np_.file_sha256(retained), evidence["collected"][0]["sha256"])


class StandaloneQualificationTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.exe = self.root / "world_open_refusal_test.exe"
        self.exe.write_bytes(FAKE_EXE)
        self.output = self.root / "campaign"
        self.output.mkdir()
        self.fake = FakeQualify(EXE_SHA)
        self.changes = {}
        producer = mock.patch.object(rq, "run_qualification", side_effect=self.produce)
        producer.start()
        self.addCleanup(producer.stop)

    def produce(self, args, extra):
        code = self.fake(args, extra)
        receipt = json.loads(args.receipt.read_bytes())
        receipt["command"] = rq.build_command(Path(receipt["exe"]["snapshot_path"]),
                                              args.gtest_filter, extra,
                                              Path("<iter-N>") / "gtest.json")
        receipt["iterations"][0].update(self.changes.get(len(self.fake.calls), {}))
        args.receipt.write_bytes(np_.canonical_bytes(receipt))
        return code

    def campaign(self, batch_size=None):
        return qualification.run_campaign(self.exe, self.output, CANDIDATE,
                                          self.root / "wer", batch_size)

    def summary(self):
        return json.loads((self.output / qualification.SUMMARY).read_bytes())

    def test_only_the_last_start_completes_the_roster(self):
        checkpoints = []

        def record(path, summary):
            self.assertEqual(path, self.output / qualification.SUMMARY)
            checkpoints.append((summary["passed"], summary["clean"]))

        with mock.patch.object(qualification, "launch", return_value=0) as launch, \
                mock.patch.object(qualification, "check_start", return_value=EXE_SHA), \
                mock.patch.object(rq, "write_receipt", side_effect=record):
            self.assertEqual(self.campaign(), 0)
        cases = nr.load_cases()
        expected = nr.campaign_order(cases["names"], cases["focal"], 20)
        self.assertEqual([call.args[1] for call in launch.call_args_list],
                         [case for case, _ in expected])
        self.assertEqual(checkpoints, [(i, i == 2000) for i in range(2001)])

    def test_resume_crosses_case_boundary_without_repeating_a_start(self):
        self.assertEqual(self.campaign(19), 3)
        self.assertEqual(self.campaign(2), 3)
        receipt = self.summary()
        self.assertFalse(receipt["clean"])
        self.assertEqual(receipt["identity"]["planned"], 2000)
        self.assertEqual(receipt["passed"], 21)
        cases = nr.load_cases()
        order = nr.campaign_order(cases["names"], cases["focal"], nr.REPETITIONS)
        self.assertEqual([args.gtest_filter for args, _ in self.fake.calls],
                         [case for case, _ in order[:21]])
        self.assertEqual(len({args.cwd for args, _ in self.fake.calls}), 21)
        for args, extra in self.fake.calls:
            self.assertEqual((args.count, args.expected_tests, args.timeout_seconds), (1, 1, 120))
            self.assertEqual(args.wer_dump_folder, self.root / "wer")
            self.assertFalse(args.allow_no_dumps)
            self.assertEqual(extra, [])

    def test_first_fault_is_terminal_even_when_the_harness_reports_success(self):
        for outcome, changes, reason in (
                ("crash", {}, "crash dump"),
                ("crash-no-dump", {}, "abnormal exit"),
                ("pass", {"timed_out": True}, "hang"),
                ("pass", {"crash_artifacts": ["core"]}, "crash dump"),
                ("collection-error", {}, "collection failed"),
                ("wrong-name", {}, "observed")):
            with self.subTest(reason=reason):
                self.output = self.root / (outcome + reason)
                self.output.mkdir()
                self.fake = FakeQualify(EXE_SHA, {2: outcome})
                self.changes = {2: changes}
                self.assertEqual(self.campaign(3), 1)
                receipt = self.summary()
                self.assertFalse(receipt["clean"])
                self.assertEqual(receipt["passed"], 1)
                self.assertEqual(receipt["first_failure"]["repetition"], 2)
                self.assertIn(reason, receipt["first_failure"]["reason"])
                with self.assertRaisesRegex(ValueError, "stopped"):
                    self.campaign(1)
                self.assertEqual(len(self.fake.calls), 2)

    def test_resume_rechecks_executable_and_prior_evidence(self):
        self.assertEqual(self.campaign(1), 3)
        self.exe.write_bytes(b"other executable")
        with self.assertRaisesRegex(ValueError, "changed executable"):
            self.campaign(1)
        self.exe.write_bytes(FAKE_EXE)
        log = next(self.output.rglob("iter-1.log"))
        log.write_bytes(b"replaced")
        self.assertEqual(self.campaign(1), 1)
        self.assertIn("evidence changed", self.summary()["first_failure"]["reason"])
        self.assertEqual(len(self.fake.calls), 1)

    def test_incomplete_attempt_is_never_relaunched_or_skipped(self):
        self.assertEqual(self.campaign(1), 3)
        (self.output / "0002").mkdir()
        self.assertEqual(self.campaign(1), 1)
        self.assertEqual(len(self.fake.calls), 1)
        self.assertEqual(self.summary()["first_failure"]["repetition"], 2)


class LinuxDiagnosticTests(unittest.TestCase):
    def run_fixture(self, root, failure=None):
        exe = root / diagnostic.BINARY
        exe.write_bytes(FAKE_EXE)
        output = root / "shards"
        case = nr.load_cases()["focal"]

        def launch(command, cwd, env, log, timeout):
            self.assertEqual(timeout, 120)
            self.assertIn("--return-child-result", command)
            self.assertIn("thread apply all bt", (cwd / "capture.gdb").read_text(encoding="utf-8"))
            self.assertIn("print $_siginfo", (cwd / "capture.gdb").read_text(encoding="utf-8"))
            report = log.with_name("gtest.json")
            self.assertIn("set args " + " ".join(rq.build_command(exe, case, [], report.relative_to(cwd))[1:]),
                          command)
            self.assertEqual(Path(env[rq.CRASH_DIR_ENV]), log.parent / "crash")
            fault = failure if launcher.call_count == 7 else None
            log.write_text("signal SIGSEGV\nframe 0\n" if fault == "signal" else "run\n", encoding="utf-8")
            if fault != "signal":
                report.write_bytes(nr.synthetic_files(case, 1, fault or "pass")["gtest.json"])
            if fault == "missing-crash-directory":
                Path(env[rq.CRASH_DIR_ENV]).rmdir()
            if fault == "staged-image-drift":
                next(cwd.glob(f"executable-*/{diagnostic.BINARY}")).write_bytes(b"changed")
            return {"status": "exit:1" if fault == "signal" else "exit:0", "cleanup_errors": []}

        with mock.patch.object(rq, "run_iteration", side_effect=launch) as launcher:
            result = diagnostic.run_campaign(exe, output, CANDIDATE)
        self.assertEqual(launcher.call_count, 7 if failure else 200)
        self.assertEqual(result, int(bool(failure)))
        receipt = json.loads((output / "campaign.json").read_bytes())
        self.assertEqual(receipt["clean"], not failure)
        self.assertEqual(receipt["cause"], "unresolved")
        self.assertEqual(receipt["exe_sha256"], EXE_SHA)
        junit = ET.parse(output / "repeat.junit.xml").getroot()
        self.assertEqual(junit.get("skipped"), "193" if failure else "0")
        return output, receipt

    def test_shards_are_disjoint_and_keep_the_focal_workload(self):
        with tempfile.TemporaryDirectory() as tmp:
            output, campaign = self.run_fixture(Path(tmp))
            indices = []
            for shard in range(1, diagnostic.SHARDS + 1):
                receipt = json.loads((output / f"shard-{shard}" / "receipt.json").read_bytes())
                indices.extend(start["repetition"] for start in receipt["starts"])
            self.assertEqual(indices, list(range(1, 201)))
            self.assertEqual(indices, [start["repetition"] for start in campaign["starts"]])

    def test_campaign_stops_if_image_changes_between_shards(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / diagnostic.BINARY
            exe.write_bytes(FAKE_EXE)
            output = root / "shards"
            case = nr.load_cases()["focal"]

            def launch(command, cwd, env, log, timeout):
                log.write_text("ok", encoding="utf-8")
                report = nr.synthetic_files(case, 1)["gtest.json"]
                log.with_name("gtest.json").write_bytes(report)
                if launcher.call_count == 20:
                    exe.write_bytes(b"rebuilt")
                return {"status": "exit:0", "cleanup_errors": []}

            with mock.patch.object(rq, "run_iteration", side_effect=launch) as launcher:
                self.assertNotEqual(diagnostic.run_campaign(exe, output, CANDIDATE), 0)
            self.assertEqual(launcher.call_count, 20)
            aggregate = json.loads((output / "campaign.json").read_bytes())
            self.assertEqual(aggregate["exe_sha256"], EXE_SHA)
            self.assertFalse(aggregate["clean"])
            self.assertEqual(aggregate["first_failure"], 21)
            self.assertEqual(ET.parse(output / "repeat.junit.xml").getroot().get("skipped"), "180")

    def test_failure_keeps_first_fault_and_stops_before_start_eight(self):
        for failure in ("signal", "wrong-name", "missing-crash-directory", "staged-image-drift"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as tmp:
                root, receipt = self.run_fixture(Path(tmp), failure)
                output = root / "shard-1"
                self.assertFalse((root / "shard-2").exists())
                self.assertEqual(receipt["first_failure"], 7)
                retained = (output / diagnostic.BINARY).read_bytes()
                self.assertEqual(retained, b"changed" if failure == "staged-image-drift" else FAKE_EXE)
                self.assertEqual(receipt["starts"][6]["state"], "fail")
                self.assertTrue(all(s["state"] == "pass" for s in receipt["starts"][:6]))
                log = output / f"start-{receipt['first_failure']:03d}" / "debugger.log"
                self.assertEqual(receipt["starts"][6]["files"]["debugger.log"], rq.sha256_file(log))


class DryFixtureTests(unittest.TestCase):
    def test_dry_fixtures_pass_positive_and_fail_every_broken_case(self):
        fixture = nr.dry_fixtures()
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": np_.ZERO_SHA, **fixture["inputs"]}
        plan = np_.build_plan(inputs, mode="dry", families=("repeats",), required_families=())
        observed = {job_id: np_.validate_observations(nr.observe(plan.job(job_id), files), job_id)
                    for job_id, files in fixture["files"].items()}
        self.assertEqual(set(nr.reduce(plan, observed)["jobs"].values()), {"pass"})
        for case in fixture["broken"]:
            document = nr.observe(plan.job(case["job"]), case["files"])
            state = nr.reduce(plan, {case["job"]: document})["jobs"][case["job"]]
            self.assertNotEqual(state, "pass", case["name"])


def is_hex(text) -> bool:
    return isinstance(text, str) and re.fullmatch(r"[0-9a-f]{64}", text) is not None


if __name__ == "__main__":
    unittest.main()
