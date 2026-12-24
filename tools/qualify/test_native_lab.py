#!/usr/bin/env python3
"""Contract tests for the recovery lab family (native_lab)."""

from __future__ import annotations

import dataclasses
import hashlib
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_batch  # noqa: E402
import native_lab as lab  # noqa: E402
import native_plan as np_  # noqa: E402
import windows_guest_controller as guest_lab  # noqa: E402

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


class WindowsGuestTests(unittest.TestCase):
    CASE = "abort_previous_commit"

    def plan(self, lane: str) -> np_.Plan:
        inputs = native_inputs()
        inputs["families"] = {"lab": {"lane": lab.DRY_LANE, "guest_lane": lane}}
        return np_.build_plan(inputs, required_families=("lab",))

    def test_windows_guests_run_the_same_cells_from_a_linux_host(self):
        posix = {job.id: job for job in plan_for("native").jobs}
        for lane in lab.WINDOWS_LANES:
            jobs = self.plan(lane).jobs
            self.assertEqual([job.argv for job in jobs], [job.argv for job in posix.values()])
            for job in jobs:
                self.assertEqual((job.blocked_reason, job.required), ("", True))
                self.assertEqual(job.attributes["guest_lane"], lane)
                self.assertNotIn(job.id, posix)
                self.assertLessEqual({"red_control", "red_control_trace"},
                                     {output.role for output in job.outputs})
        for job in posix.values():
            self.assertNotIn("guest_lane", job.attributes)
        with self.assertRaises(np_.PlanError) as caught:
            self.plan("windows")
        self.assertEqual(caught.exception.reason, "lab-guest-lane-unknown")

    def test_a_windows_cell_needs_its_red_control_toolchain_and_power_loss(self):
        mechanism = "abrupt_vm_reset"
        for forgery, reason in (("missing_red_control", "red-control-missing"),
                                ("red_control_passed", "red-control-not-red"),
                                ("red_control_swapped", "red-control-unbound"),
                                ("other_toolchain", "wrong-guest-toolchain"),
                                ("no_unexpected_shutdown", "unexpected-shutdown-unproven")):
            with self.subTest(forgery=forgery):
                files = lab.synthetic_exchange(self.CASE, mechanism, forgery=forgery,
                                               binding_class="lab", lane="windows-msvc")
                reasons, _info = lab.validate_exchange(self.CASE, mechanism, files, "windows-msvc")
                self.assertIn(reason, reasons)
        for lane in lab.WINDOWS_LANES:
            plan = self.plan(lane)
            for job in plan.jobs:
                case, mechanism = job.attributes["case"], job.attributes["mechanism"]
                files = lab.synthetic_exchange(case, mechanism, binding_class="lab", lane=lane)
                self.assertEqual(lab.validate_exchange(case, mechanism, files, lane)[0], [])
                document = np_.validate_observations(lab.observe(job, files), job.id)
                self.assertEqual(lab.reduce(plan, {job.id: document})["jobs"][job.id], "pass")

    def test_one_guest_never_stands_in_for_another(self):
        files = lab.synthetic_exchange(self.CASE, "injected_fault", binding_class="lab",
                                       lane="windows-msvc")
        self.assertIn("wrong-guest-lane", lab.validate_exchange(
            self.CASE, "injected_fault", files, "windows-ucrt64")[0])
        self.assertIn("windows-guest-seam", lab.validate_exchange(
            self.CASE, "injected_fault", files)[0])


class FakeGuest:
    """A Windows guest reduced to what the controller sees of it."""

    def __init__(self, binding: dict, *, sound: bool = False, reboots: bool = True,
                 logs_event: bool = True):
        self.binding = binding
        self.sound, self.reboots, self.logs_event = sound, reboots, logs_event
        self.boot, self.records, self.pid = 1, [5], 700
        self.events_by_trace: dict[str, list[str]] = {}
        self.pid_files: set[str] = set()
        self.resets, self.killed, self.closed = 0, [], 0

    def _arm(self, args: list[str]) -> None:
        case = args[args.index("--case") + 1]
        cuts = 2 if case in lab.CUT_DURING_RECOVERY else 1
        events = self.events_by_trace[args[args.index("--trace") + 1]]
        events += ["arming"] + ["cut_reached"] * cuts
        if "--break-commit-point" in args:
            events.append("commit_point_broken")
        if "--hold" not in args:
            events.append("armed")
        self.pid_files.add(args[args.index("--pid-file") + 1])

    def run(self, args):
        if "--identify" in args:
            return 0, np_.canonical_bytes({
                "toolchain": self.binding["lane"], "boot_id": f"boot-{self.boot}",
                "executable_sha256": self.binding["guest_executable_sha256"],
                "volume_id": self.binding["volume_id"]}), b""
        phase, trace = args[args.index("--phase") + 1], args[args.index("--trace") + 1]
        if phase == "prepare":
            self.events_by_trace[trace] = ["prepare_started", "oracle_ready", "seeded"]
        elif phase == "arm":
            self._arm(args)
        elif phase == "inspect":
            if "commit_point_broken" in self.events_by_trace[trace] and not self.sound:
                return 1, b"", b"retired-before-retry\r\n"
            self.events_by_trace[trace].append("inspected")
        else:
            self.events_by_trace[trace] += ["retry_started", "retry_complete"]
        return 0, b"", b""

    def start(self, args):
        self._arm(args)

        def close():
            self.closed += 1
        return close

    def fetch(self, source, destination):
        if source in self.pid_files:
            destination.write_text(f"{self.pid}\r\n", "ascii")
            return True
        trace = source.removesuffix("\\external-trace.jsonl")
        case = trace.rsplit("\\", 1)[1].partition(".")[0]
        cuts = [lab.CUT_STEPS[case]]
        if case in lab.CUT_DURING_RECOVERY:
            cuts.insert(0, "before-replace")
        raw = b"".join(np_.canonical_bytes({
            "seq": seq, "event": event,
            "detail": cuts.pop(0) if event == "cut_reached" else case})
            for seq, event in enumerate(self.events_by_trace[trace], start=1))
        if trace == source:
            destination.mkdir()
            destination = destination / "external-trace.jsonl"
        destination.write_bytes(raw)
        return True

    def terminate(self, pid):
        self.killed.append(pid)
        return True

    def reset(self):
        self.resets += 1
        self.boot += self.reboots
        if self.logs_event:
            self.records.append(self.records[-1] + 3)
        return True

    def events(self):
        return 0, b"".join(b"<EventRecordID>%d</EventRecordID>" % item for item in self.records)


class WindowsGuestControllerTests(unittest.TestCase):
    CASE = "matching_restore"

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="windows_guest_lab_"))
        self.addCleanup(shutil.rmtree, self.root, True)
        self.binding = {
            "schema": "luminumbra.recovery_lab_binding.v1", "class": "lab",
            "plan_digest": "1" * 64, "lane": "windows-msvc", "candidate": "2" * 40,
            "exchange": str(self.root / "exchange"), "red_control": str(self.root / "red"),
            "guest_id": "guest", "guest_executable_sha256": "3" * 64,
            "volume_id": "ntfs:" + "4" * 32, "storage_fingerprint": "storage",
            "controller_id": "controller"}
        self.config = {
            "schema": guest_lab.CONFIG_SCHEMA, "disposable": True,
            "binding": str(self.root / "binding.json"),
            "guest": {"executable": "C:\\lab\\guest.exe", "volume": "T:\\lab",
                      "work": "C:\\lab\\work"},
            "transport": {"exec": ["ssh", "guest", "{args}"],
                          "fetch": ["scp", "-r", "guest:{source}", "{destination}"],
                          "terminate": ["ssh", "guest", "taskkill /F /PID {pid}"],
                          "reset": ["power-cut"], "events": ["ssh", "guest", "events"]}}

    def controller(self, guest: FakeGuest) -> guest_lab.Controller:
        now = [0.0]

        def sleep(seconds: float) -> None:
            now[0] += seconds
        return guest_lab.Controller(self.config, self.binding, guest, lambda: now[0], sleep)

    def request(self, name: str) -> Path:
        case, mechanism = name.split(".")
        directory = self.root / "exchange" / name
        (directory / "receipts").mkdir(parents=True)
        red = self.root / "red" / name
        shutil.copy(red / "red-control.json", directory / "red-control.json")
        shutil.copy(red / "trace" / "external-trace.jsonl", directory / "red-control-trace.jsonl")
        shared = {key: value for key, value in self.binding.items()
                  if key not in ("schema", "class", "exchange", "red_control")}
        (directory / "request.json").write_bytes(np_.canonical_bytes(dict(
            shared, schema=lab.REQUEST_SCHEMA, binding_class="lab", nonce="5" * 32, case=case,
            mechanism=mechanism, cut_step=lab.CUT_STEPS[case], host_executable_sha256="6" * 64,
            host_boot_id="host-boot", red_control_sha256=hashlib.sha256(
                (red / "red-control.json").read_bytes()).hexdigest())))
        return directory

    def test_every_cell_is_answered_with_evidence_the_reader_accepts(self):
        for case in lab.CASES:
            for mechanism in lab.MECHANISMS:
                with self.subTest(case=case, mechanism=mechanism):
                    name = f"{case}.{mechanism}"
                    guest = FakeGuest(self.binding)
                    controller = self.controller(guest)
                    controller.red_control(name)
                    self.request(name)
                    controller.serve(name, 1.0)
                    files = {path.relative_to(self.root).as_posix(): path.read_bytes()
                             for path in (self.root / "exchange").rglob("*") if path.is_file()}
                    # Only the host test, which is not part of this test, writes the verdict.
                    self.assertEqual(lab.validate_exchange(case, mechanism, files,
                                                           "windows-msvc")[0],
                                     ["missing-host-verdict"])
                    reset, kill = mechanism == "abrupt_vm_reset", mechanism == "process_termination"
                    self.assertEqual(guest.resets, 2 * reset)
                    self.assertEqual(guest.killed, [700, 700] if kill else [])
                    self.assertEqual(guest.closed, 2 * (reset or kill))

    def test_a_control_that_is_not_refused_records_nothing(self):
        name = f"{self.CASE}.process_termination"
        with self.assertRaisesRegex(guest_lab.LabError, "was not refused"):
            self.controller(FakeGuest(self.binding, sound=True)).red_control(name)
        self.assertFalse((self.root / "red" / name).exists())

    def test_a_reset_without_a_new_boot_or_event_is_not_recorded(self):
        name = f"{self.CASE}.abrupt_vm_reset"
        for options, message in (({"reboots": False}, "new boot"),
                                 ({"logs_event": False}, "Kernel-Power 41")):
            with self.subTest(**options), self.assertRaisesRegex(guest_lab.LabError, message):
                self.controller(FakeGuest(self.binding, **options)).red_control(name)
            self.assertFalse((self.root / "red" / name).exists())

    def test_a_guest_that_is_not_the_bound_one_is_never_touched(self):
        for key in ("lane", "volume_id", "guest_executable_sha256"):
            with self.subTest(key=key):
                guest = FakeGuest(dict(self.binding, **{key: "another"}))
                with self.assertRaisesRegex(guest_lab.LabError, "not the bound one"):
                    self.controller(guest).red_control(f"{self.CASE}.abrupt_vm_reset")
                self.assertEqual((guest.resets, guest.events_by_trace), (0, {}))

    def test_the_config_must_declare_a_disposable_guest(self):
        path = self.root / "config.json"
        (self.root / "binding.json").write_bytes(np_.canonical_bytes(self.binding))

        def load(**changes):
            path.write_bytes(np_.canonical_bytes(dict(self.config, **changes)))
            return guest_lab.load_config(path)
        guest, transport = self.config["guest"], self.config["transport"]
        for changes, message in (
                ({"disposable": False}, "disposable"),
                ({"guest": dict(guest, volume="T:\\my lab")}, "without spaces"),
                ({"guest": dict(guest, work="T:\\work")}, "another drive"),
                ({"transport": dict(transport, terminate=["kill"])}, "terminate"),
                ({"transport": dict(transport, exec=["ssh {args}"])}, "element of its own")):
            with self.subTest(message=message), self.assertRaisesRegex(guest_lab.LabError,
                                                                       message):
                load(**changes)
        self.assertEqual(load()[1]["lane"], "windows-msvc")
        command = guest_lab.CommandTransport(transport)
        self.assertEqual(command._exec_argv(["a", "b"]), ["ssh", "guest", "a", "b"])
        pid = "7"
        self.assertEqual(command._argv("terminate", pid=pid)[-1], f"taskkill /F /PID {pid}")


if __name__ == "__main__":
    unittest.main()
