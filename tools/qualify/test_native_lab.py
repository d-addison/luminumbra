#!/usr/bin/env python3
"""Contract tests for the recovery lab family (native_lab)."""

from __future__ import annotations

import dataclasses
import hashlib
import re
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_batch  # noqa: E402
import native_lab as lab  # noqa: E402
import native_plan as np_  # noqa: E402

ROOT = HERE.parents[1]
CANDIDATE = "c" * 40


def native_inputs() -> dict:
    fixtures = lab.dry_fixtures()
    return dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=CANDIDATE)


def plan_for(mode: str) -> np_.Plan:
    inputs = native_inputs()
    if mode == "dry":
        inputs["candidate"] = np_.ZERO_SHA
        return np_.build_plan(inputs, mode="dry", families=("lab",), required_families=())
    return np_.build_plan(inputs, required_families=("lab",))


def job_id(case: str, mechanism: str) -> str:
    return f"{lab.DRY_LANE}/lab/{case}/{mechanism}"


def reduce_one(plan: np_.Plan, case: str, mechanism: str, files: dict) -> str:
    job = plan.job(job_id(case, mechanism))
    document = np_.validate_observations(lab.observe(job, files), job.id)
    return lab.reduce(plan, {job.id: document})["jobs"][job.id]


class ExchangeTests(unittest.TestCase):
    def test_lab_cannot_replay_a_cut_or_substitute_a_kill(self):
        case = "abort_previous_commit"
        # Negative inputs first: every forged exchange blocks, with its own reason.
        forged = (
            ("stale_nonce", "process_termination", "stale-nonce"),
            ("reset_same_boot", "abrupt_vm_reset", "reset-same-boot"),
            ("cross_volume_retry", "abrupt_vm_reset", "cross-volume"),
            ("missing_acknowledgement", "process_termination", "missing-acknowledgement"),
            ("kill_across_boots", "process_termination", "kill-crossed-boot"),
            ("substituted_fault", "process_termination", "substituted-fault"),
        )
        for forgery, mechanism, reason in forged:
            with self.subTest(forgery=forgery):
                files = lab.synthetic_exchange(case, mechanism, forgery=forgery,
                                               binding_class="lab")
                reasons, _info = lab.validate_exchange(case, mechanism, files)
                self.assertIn(reason, reasons)
                job = plan_for("native").job(job_id(case, mechanism))
                evidence = lab.observe(job, files)["evidence"]
                self.assertEqual(evidence["status"], "blocked")
                self.assertEqual(reduce_one(plan_for("native"), case, mechanism, files), "blocked")
        # A receipt replayed from an earlier request blocks even with a matching chain.
        earlier = lab.synthetic_exchange("abort_initial_creation", "process_termination",
                                         binding_class="lab")
        files = lab.synthetic_exchange(case, "process_termination", binding_class="lab")
        base = lab.cell_directory(case, "process_termination")
        replayed = lab.cell_directory("abort_initial_creation", "process_termination")
        files[f"{base}/receipts/2-cut_acknowledged.json"] = earlier[
            f"{replayed}/receipts/2-cut_acknowledged.json"]
        reasons, _info = lab.validate_exchange(case, "process_termination", files)
        self.assertIn("stale-nonce", reasons)
        self.assertIn("request-digest-mismatch", reasons)
        # Then the passing case: honest kill and reset exchanges hold.
        for mechanism in ("process_termination", "abrupt_vm_reset"):
            with self.subTest(honest=mechanism):
                files = lab.synthetic_exchange(case, mechanism, binding_class="lab")
                self.assertEqual(lab.validate_exchange(case, mechanism, files)[0], [])
                self.assertEqual(reduce_one(plan_for("native"), case, mechanism, files), "pass")

    def test_synthetic_six_case_exchange_is_strictly_diagnostic(self):
        native = plan_for("native")
        dry = plan_for("dry")
        for case in lab.CASES:
            for mechanism in lab.MECHANISMS:
                with self.subTest(case=case, mechanism=mechanism):
                    files = lab.synthetic_exchange(case, mechanism)
                    reasons, info = lab.validate_exchange(case, mechanism, files)
                    self.assertEqual(reasons, [])
                    self.assertEqual(info["host_status"], "diagnostic")
                    job = native.job(job_id(case, mechanism))
                    self.assertEqual(lab.observe(job, files)["evidence"]["status"], "diagnostic")
                    # Never a native pass; the dry contract check alone accepts it.
                    self.assertEqual(reduce_one(native, case, mechanism, files), "blocked")
                    self.assertEqual(reduce_one(dry, case, mechanism, files), "pass")

    def test_a_synthetic_exchange_claiming_a_lab_pass_disagrees(self):
        case, mechanism = "cleanup_committed_journal", "abrupt_vm_reset"
        files = lab.synthetic_exchange(case, mechanism)
        base = lab.cell_directory(case, mechanism)
        verdict = np_.loads_strict(files[f"{base}/host-verdict.json"])
        verdict["status"] = "pass"
        files[f"{base}/host-verdict.json"] = np_.canonical_bytes(verdict)
        self.assertIn("verdict-disagrees", lab.validate_exchange(case, mechanism, files)[0])

    def test_reset_needs_the_controller_log_and_no_graceful_shutdown(self):
        case, mechanism = "matching_restore", "abrupt_vm_reset"
        base = lab.cell_directory(case, mechanism)
        files = lab.synthetic_exchange(case, mechanism, binding_class="lab")
        del files[f"{base}/controller.log"]
        self.assertIn("missing-controller-log", lab.validate_exchange(case, mechanism, files)[0])
        files = lab.synthetic_exchange(case, mechanism, binding_class="lab")
        files[f"{base}/controller.log"] += b"edited\n"
        self.assertIn("controller-log-digest", lab.validate_exchange(case, mechanism, files)[0])

    def test_the_receipt_chain_fixes_the_order(self):
        case, mechanism = "absent_create", "injected_fault"
        base = lab.cell_directory(case, mechanism)
        files = lab.synthetic_exchange(case, mechanism, binding_class="lab")
        third = f"{base}/receipts/3-interruption_observed.json"
        fourth = f"{base}/receipts/4-inspection.json"
        receipt = np_.loads_strict(files[third])
        receipt["previous_sha256"] = hashlib.sha256(files[fourth]).hexdigest()
        files[third] = np_.canonical_bytes(receipt)
        self.assertIn("out-of-order", lab.validate_exchange(case, mechanism, files)[0])

    def test_one_request_answering_two_cells_fails(self):
        plan = plan_for("native")
        first = lab.synthetic_exchange("absent_create", "injected_fault", binding_class="lab")
        second = lab.synthetic_exchange("absent_create", "process_termination", binding_class="lab")
        observed = {}
        for mechanism, files in (("injected_fault", first), ("process_termination", second)):
            job = plan.job(job_id("absent_create", mechanism))
            document = lab.observe(job, files)
            document["evidence"]["nonce"] = "f" * 32
            observed[job.id] = document
        states = lab.reduce(plan, observed)["jobs"]
        self.assertEqual({states[name] for name in observed}, {"fail"})


class RecipeTests(unittest.TestCase):
    def test_eighteen_cells_one_selector_each(self):
        jobs = [job for job in plan_for("native").jobs if job.family == "lab"]
        self.assertEqual(len(jobs), 18)
        selectors = [job.argv[1] for job in jobs]
        self.assertEqual(len(set(selectors)), 18)
        for job in jobs:
            case, mechanism = job.attributes["case"], job.attributes["mechanism"]
            self.assertEqual(job.argv, ("{executable}",
                                        f"--gtest_filter=RecoveryQualification_{case}.{mechanism}"))
            self.assertEqual(job.role, "gtest")
            self.assertEqual(job.timeout_seconds, 60)
            self.assertTrue(job.required)

    def test_each_host_phase_is_its_own_step_with_its_own_timeout(self):
        # Negative input first: a step longer than the job timeout, or a last step that is
        # not the cell selector, is refused at plan time.
        job = plan_for("native").job(job_id("absent_create", "abrupt_vm_reset"))
        steps = job.attributes["steps"]
        for broken in ([dict(steps[0], timeout_seconds=61)] + list(steps[1:]),
                       list(steps[:-1]),
                       list(steps) + [dict(steps[0], name="again")]):
            with self.subTest(broken=[step["name"] for step in broken]):
                attributes = dict(job.attributes, steps=broken)
                with self.assertRaises(np_.PlanError) as caught:
                    dataclasses.replace(job, attributes=attributes)
                self.assertEqual(caught.exception.reason, "bad-steps")
        # Then the planned steps: four phases of at most sixty seconds each, the verdict
        # phase last and identical to the job argv, so the job id and outputs stay put.
        for job in (job for job in plan_for("native").jobs if job.family == "lab"):
            case, mechanism = job.attributes["case"], job.attributes["mechanism"]
            steps = job.steps()
            self.assertEqual([step["name"] for step in steps], list(lab.PHASES))
            self.assertEqual(lab.PHASES, ("cut", "interruption", "inspection", "verdict"))
            self.assertTrue(all(step["timeout_seconds"] == 60 for step in steps))
            self.assertEqual(tuple(steps[-1]["argv"]), job.argv)
            self.assertEqual(steps[0]["argv"][1],
                             f"--gtest_filter=RecoveryQualification_{case}.{mechanism}_cut")

    def test_windows_lanes_are_planned_blocked(self):
        inputs = native_inputs()
        inputs["lanes"]["windows-msvc"] = {"platform": "windows",
                                           "roles": {"gtest": {"requirement": "required"}}}
        inputs["families"] = {"lab": {"lane": "windows-msvc"}}
        plan = np_.build_plan(inputs, required_families=("lab",))
        for job in plan.jobs:
            self.assertEqual(job.blocked_reason, "windows-guest-seam")
            self.assertFalse(job.required)

    def test_ctest_registrations_match_the_recipe(self):
        text = (ROOT / "test" / "CMakeLists.txt").read_text("utf-8")
        names = re.findall(r"add_test\(NAME (RecoveryQualification\.\S+)\s+COMMAND (\S+)\s+"
                           r"--gtest_filter=(\S+)\)", text)
        # One cell is also registered outside the lab; lab builds point its runner at the controller.
        runner = "_lum_matching_restore_runner"
        self.assertRegex(text, r"\n    set\(_lum_recovery_lab_controller ON\)\n"
                               rf"    set\({runner} {re.escape(lab.TARGET)}\)\nendif\(\)")
        lab_names = [(name, lab.TARGET, selector) for name, command, selector in names
                     if command in (lab.TARGET, f"${{{runner}}}")]
        expected = [(lab.ctest_name(case, mechanism), lab.TARGET, lab.selector(case, mechanism))
                    for case in lab.CASES for mechanism in lab.MECHANISMS]
        self.assertEqual(sorted(lab_names), sorted(expected))
        # The phase tests run ahead of each cell, chained so a failed phase never reads as
        # a skip: the CMake phase list is the lab phases before the verdict.
        phases = re.search(r"foreach\(_lum_phase IN ITEMS ([a-z ]+)\)", text)
        self.assertIsNotNone(phases)
        self.assertEqual(tuple(phases.group(1).split()), lab.PHASES[:-1])
        self.assertIn("--gtest_filter=RecoveryQualification_${_lum_case}.${_lum_mechanism}"
                      "_${_lum_phase}", text)
        self.assertIn("DEPENDS ${_lum_previous_phase}", text)
        # Default builds still run that cell, through the same selector, from frontier_gates_test.
        self.assertIn(f"\nset({runner} frontier_gates_test)\n", text)
        self.assertIn(("RecoveryQualification.matching_restore.injected_fault", f"${{{runner}}}",
                       "RecoveryQualification_matching_restore.injected_fault"), names)

    def test_dry_contract_holds(self):
        fixtures = lab.dry_fixtures()
        plan = plan_for("dry")
        report = native_batch.check_dry_contracts(plan, {"lab": fixtures})["lab"]
        self.assertTrue(report["ok"], report)
        self.assertEqual(set(report["broken"]), set(lab.FORGERIES) | {"absent-exchange"})


if __name__ == "__main__":
    unittest.main()
